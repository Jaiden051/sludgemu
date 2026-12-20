// XUser: local users, sign-in and privileges.

#include "hle/xgameruntime/runtime_api.h"

#include <mmdeviceapi.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "common/log.h"
#include "common/thread_slot.h"
#include "hle/input/gameinput.h"
#include "hle/xgameruntime/async.h"
#include "hle/xgameruntime/task_queue.h"
#include "hle/xgameruntime/user.h"

// --- audio endpoints -------------------------------------------------------------------------------
//
// A user's default audio endpoints are the devices for voice chat (their headset on console). Here
// they are the host's default communication devices. Endpoint IDs are host device IDs, which titles
// hand to the host's audio APIs unchanged.

enum AudioEndpointKind : u32 {
    ENDPOINT_COMMUNICATION_RENDER = 0,
    ENDPOINT_COMMUNICATION_CAPTURE = 1,
};

#define ENDPOINT_ID_MAX 56 // UTF-16 code units, terminator included

struct EndpointQuery {
    EDataFlow flow;
    wchar_t id[ENDPOINT_ID_MAX];
    HRESULT hr;
};

// On a thread of its own, so its COM apartment can't clash with the calling title thread's.
static DWORD WINAPI query_endpoint(void* param) {
    EndpointQuery* q = (EndpointQuery*)param;
    q->hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(q->hr))
        return 0;
    IMMDeviceEnumerator* devices = nullptr;
    IMMDevice* device = nullptr;
    wchar_t* id = nullptr;
    q->hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&devices));
    if (SUCCEEDED(q->hr))
        q->hr = devices->GetDefaultAudioEndpoint(q->flow, eCommunications, &device);
    if (SUCCEEDED(q->hr))
        q->hr = device->GetId(&id);
    if (SUCCEEDED(q->hr)) {
        if (wcslen(id) < ENDPOINT_ID_MAX)
            wcscpy(q->id, id);
        else
            q->hr = HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    }
    CoTaskMemFree(id);
    if (device)
        device->Release();
    if (devices)
        devices->Release();
    CoUninitialize();
    return 0;
}

static HRESULT WINAPI XUserGetDefaultAudioEndpointUtf16(RuntimeSelf, u64 user, u32 kind, usize capacity,
                                                        wchar_t* endpoint, usize* used) {
    if (!endpoint || kind > ENDPOINT_COMMUNICATION_CAPTURE)
        return E_INVALIDARG;
    EndpointQuery q = {};
    q.flow = kind == ENDPOINT_COMMUNICATION_RENDER ? eRender : eCapture;
    q.hr = E_FAIL;
    HANDLE thread = CreateThread(nullptr, 0, query_endpoint, &q, 0, nullptr);
    if (!thread)
        return E_OUTOFMEMORY;
    WaitForSingleObject(thread, INFINITE);
    CloseHandle(thread);
    if (FAILED(q.hr)) {
        // No such device (nothing plugged in, say): titles treat that as no endpoint.
        LOG_I("xgr", "XUserGetDefaultAudioEndpointUtf16(user %llu, kind %u): none (0x%08lx)", user, kind,
              (unsigned long)q.hr);
        return q.hr;
    }
    usize n = wcslen(q.id) + 1;
    if (capacity < n)
        return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    memcpy(endpoint, q.id, n * sizeof(wchar_t));
    if (used)
        *used = n;
    return S_OK;
}

struct RegistrationToken {
    u64 value;
};

// Default device changes aren't reported yet; titles keep the endpoint they asked for.
static HRESULT WINAPI XUserRegisterForDefaultAudioEndpointUtf16Changed(RuntimeSelf, void* queue,
                                                                       void* context, void* callback,
                                                                       RegistrationToken* token) {
    if (!callback || !token)
        return E_INVALIDARG;
    static volatile LONG64 next = 0;
    token->value = (u64)InterlockedIncrement64(&next);
    LOG_W_ONCE("xgr", "default audio endpoint changes are not reported yet");
    return S_OK;
}

static bool WINAPI XUserUnregisterForDefaultAudioEndpointUtf16Changed(RuntimeSelf, RegistrationToken token,
                                                                      bool wait) {
    return true;
}

// --- the local user ----------------------------------------------------------------------------------
//
// Only startup selects the backend. Signing out never silently selects the offline profile.
HostAccount g_host_account = {};
static ThreadSlot g_callback_hold;
static constexpr u64 LOCAL_USER_LOCAL_ID = 1;
static u64 g_pad_user = LOCAL_USER_LOCAL_ID;
static SRWLOCK g_change_lock = SRWLOCK_INIT;
static void associate_pad(u64 local_id, u64 removing = 0);

HRESULT xuser_sign_in(const wchar_t* exe_dir, const char* title_id) {
    if (g_host_account.xuid)
        return HRESULT_FROM_WIN32(ERROR_ALREADY_INITIALIZED);
    if (!_strnicmp(title_id, "0x", 2))
        title_id += 2;
    usize digits = strspn(title_id, "0123456789abcdefABCDEF");
    if (!digits || digits > 8 || title_id[digits])
        return E_INVALIDARG;
    u32 expected = (u32)strtoul(title_id, nullptr, 16);
    if (!expected)
        return E_INVALIDARG;

    wchar_t path[MAX_PATH];
    int n = _snwprintf(path, ARRAY_COUNT(path), L"%s\\sludgemu_account.dll", exe_dir);
    if (n < 0 || (usize)n >= ARRAY_COUNT(path))
        return HRESULT_FROM_WIN32(ERROR_FILENAME_EXCED_RANGE);
    HMODULE module = LoadLibraryExW(path, nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module)
        return HRESULT_FROM_WIN32(GetLastError());
    auto sign_in = (AccountSignIn)GetProcAddress(module, "sludge_account_sign_in");
    HostAccount account = {};
    HRESULT hr = sign_in ? sign_in(expected, &account, sizeof(account), xuser_notify_change)
                         : HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
    if (SUCCEEDED(hr) && account.xuid == LOCAL_USER_XUID) {
        account.shutdown();
        hr = E_ACCESSDENIED;
    }
    if (FAILED(hr)) {
        FreeLibrary(module);
        return hr;
    }
    // Like the process queue, the host session lives until ExitProcess. Native completions may
    // still reference the DLL after the guest releases its last handle.
    g_callback_hold.init();
    AcquireSRWLockExclusive(&g_change_lock);
    g_pad_user = account.initial_local_id;
    g_host_account = account;
    ReleaseSRWLockExclusive(&g_change_lock);
    return S_OK;
}

#define E_GAMEUSER_USER_NOT_FOUND ((HRESULT)0x89245104L)
#define E_GAMEUSER_FAILED_TO_RESOLVE ((HRESULT)0x89245107L)
#define E_GAMEUSER_FAILED_TO_GET_TOKEN ((HRESULT)0x89245111L)

#define LOCAL_USER_GAMERTAG "Player"

enum UserState : u32 { USER_SIGNED_IN = 0 };
enum UserAgeGroup : u32 { USER_AGE_ADULT = 3 };

using UserHandle = AccountUser*;
// The offline profile has process lifetime. Its handle is never dereferenced by either backend.
static char g_offline;
static UserHandle const offline_user = (UserHandle)&g_offline;

bool xuser_is_local(const void* user) {
    return g_host_account.xuid ? g_host_account.valid((UserHandle)user) : user == offline_user;
}

HRESULT xuser_save_id(const void* user, u64* xuid) {
    if (!g_host_account.xuid) {
        if (user && user != offline_user)
            return E_INVALIDARG;
        *xuid = LOCAL_USER_XUID;
        return S_OK;
    }
    HRESULT hr = g_host_account.id((UserHandle)user, false, xuid);
    if (FAILED(hr))
        return hr;
    return !*xuid || *xuid == LOCAL_USER_XUID ? E_ACCESSDENIED : S_OK;
}

static HRESULT WINAPI XUserDuplicateHandle(RuntimeSelf, UserHandle user, UserHandle* duplicated) {
    if (!duplicated)
        return E_INVALIDARG;
    if (g_host_account.xuid)
        return g_host_account.duplicate(user, duplicated);
    if (user != offline_user)
        return E_INVALIDARG;
    *duplicated = user;
    return S_OK;
}

static void WINAPI XUserCloseHandle(RuntimeSelf, UserHandle user) {
    if (g_host_account.xuid)
        g_host_account.close(user);
}

static s32 WINAPI XUserCompare(RuntimeSelf, UserHandle a, UserHandle b) {
    if (g_host_account.xuid)
        return g_host_account.compare(a, b);
    return a == b ? 0 : (a < b ? -1 : 1);
}

static HRESULT WINAPI XUserGetMaxUsers(RuntimeSelf, u32* max_users) {
    if (!max_users)
        return E_INVALIDARG;
    if (g_host_account.xuid)
        return g_host_account.max_users(max_users);
    *max_users = 1;
    return S_OK;
}

static const char k_add_user_identity[] = "XUserAddAsync";
static const char k_add_by_id_identity[] = "XUserAddByIdWithUiAsync";

static HRESULT CALLBACK add_user_provider(XAsyncOp op, const XAsyncProviderData* data) {
    switch (op) {
    case XASYNC_OP_BEGIN:
        return XAsyncSchedule(nullptr, data->async, 0);
    case XASYNC_OP_DO_WORK:
        if (!data->context)
            return E_GAMEUSER_USER_NOT_FOUND;
        XAsyncComplete(nullptr, data->async, S_OK, sizeof(UserHandle));
        return S_OK;
    case XASYNC_OP_GET_RESULT:
        *(UserHandle*)data->buffer = offline_user;
        return S_OK;
    default:
        return S_OK;
    }
}

static HRESULT WINAPI XUserAddAsync(RuntimeSelf, u32 options, XAsyncBlock* async) {
    constexpr u32 silent = 1, guests = 2, default_ui = 4;
    if ((options & ~(silent | guests | default_ui)) || ((options & silent) && options != silent))
        return E_INVALIDARG;
    if (g_host_account.xuid)
        return async_begin_account(async, k_add_user_identity, {AccountCall::Add, options});
    return XAsyncBegin(nullptr, async, offline_user, k_add_user_identity, k_add_user_identity,
                       add_user_provider);
}

static HRESULT added_user(XAsyncBlock* async, const void* identity, UserHandle* user) {
    if (!user)
        return E_INVALIDARG;
    *user = nullptr;
    HRESULT hr = XAsyncGetResult(nullptr, async, identity, sizeof(UserHandle), user, nullptr);
    if (SUCCEEDED(hr) && *user && g_host_account.xuid) {
        u64 local_id;
        if (SUCCEEDED(g_host_account.id(*user, true, &local_id)))
            associate_pad(local_id);
    }
    return hr;
}

static HRESULT WINAPI XUserAddResult(RuntimeSelf, XAsyncBlock* async, UserHandle* user) {
    return added_user(async, k_add_user_identity, user);
}

static HRESULT WINAPI XUserAddByIdWithUiAsync(RuntimeSelf, u64 id, XAsyncBlock* async) {
    // An invite names a specific account. Never substitute the default user for another XUID.
    if (g_host_account.xuid) {
        AccountRequest request = {AccountCall::AddById};
        request.xuid = id;
        return async_begin_account(async, k_add_by_id_identity, request);
    }
    UserHandle user = id == LOCAL_USER_XUID ? offline_user : nullptr;
    return XAsyncBegin(nullptr, async, user, k_add_by_id_identity, k_add_by_id_identity, add_user_provider);
}

static HRESULT WINAPI XUserAddByIdWithUiResult(RuntimeSelf, XAsyncBlock* async, UserHandle* user) {
    return added_user(async, k_add_by_id_identity, user);
}

struct UserLocalId {
    u64 value;
};

static HRESULT WINAPI XUserGetLocalId(RuntimeSelf, UserHandle user, UserLocalId* id) {
    if (!xuser_is_local(user) || !id)
        return E_INVALIDARG;
    if (g_host_account.xuid)
        return g_host_account.id(user, true, &id->value);
    id->value = LOCAL_USER_LOCAL_ID;
    return S_OK;
}

static HRESULT WINAPI XUserFindUserByLocalId(RuntimeSelf, UserLocalId id, UserHandle* user) {
    if (!user)
        return E_INVALIDARG;
    *user = nullptr;
    if (g_host_account.xuid)
        return g_host_account.find(id.value, true, user);
    if (id.value != LOCAL_USER_LOCAL_ID)
        return E_GAMEUSER_USER_NOT_FOUND;
    *user = offline_user;
    return S_OK;
}

static HRESULT WINAPI XUserGetId(RuntimeSelf, UserHandle user, u64* id) {
    if (!xuser_is_local(user) || !id)
        return E_INVALIDARG;
    if (g_host_account.xuid)
        return g_host_account.id(user, false, id);
    *id = LOCAL_USER_XUID;
    return S_OK;
}

static HRESULT WINAPI XUserFindUserById(RuntimeSelf, u64 id, UserHandle* user) {
    if (!user)
        return E_INVALIDARG;
    *user = nullptr;
    if (g_host_account.xuid)
        return g_host_account.find(id, false, user);
    if (id != LOCAL_USER_XUID)
        return E_GAMEUSER_USER_NOT_FOUND;
    *user = offline_user;
    return S_OK;
}

static HRESULT WINAPI XUserGetIsGuest(RuntimeSelf, UserHandle user, bool* guest) {
    if (!xuser_is_local(user) || !guest)
        return E_INVALIDARG;
    if (g_host_account.xuid)
        return g_host_account.guest(user, guest);
    *guest = false;
    return S_OK;
}

static HRESULT WINAPI XUserGetState(RuntimeSelf, UserHandle user, u32* state) {
    if (!xuser_is_local(user) || !state)
        return E_INVALIDARG;
    if (g_host_account.xuid)
        return g_host_account.state(user, state);
    *state = USER_SIGNED_IN;
    return S_OK;
}

// Only the offline gamertag is a single short name without a suffix.
static HRESULT WINAPI XUserGetGamertag(RuntimeSelf, UserHandle user, u32 component, usize size,
                                       char* gamertag, usize* used) {
    if (!xuser_is_local(user) || !gamertag || component > 3)
        return E_INVALIDARG;
    if (g_host_account.xuid)
        return g_host_account.gamertag(user, component, size, gamertag, used);
    const char* name = component == 2 ? "" : LOCAL_USER_GAMERTAG; // the modern suffix is empty
    usize bytes = strlen(name) + 1;
    if (size < bytes)
        return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    memcpy(gamertag, name, bytes);
    if (used)
        *used = bytes;
    return S_OK;
}

static HRESULT WINAPI XUserGetAgeGroup(RuntimeSelf, UserHandle user, u32* group) {
    if (!xuser_is_local(user) || !group)
        return E_INVALIDARG;
    if (g_host_account.xuid)
        return g_host_account.age(user, group);
    *group = USER_AGE_ADULT;
    return S_OK;
}

// Only the network account can decide privileges. There is no cached decision for offline saves.
static bool valid_privilege_request(UserHandle user, u32 options, u32 privilege) {
    constexpr u32 all_users = 1;
    return (xuser_is_local(user) || (!user && options == all_users)) && options <= all_users &&
           privilege && privilege <= 255;
}

static HRESULT WINAPI XUserCheckPrivilege(RuntimeSelf, UserHandle user, u32 options, u32 privilege, bool* has,
                                          u32* deny_reason) {
    if (!has || !valid_privilege_request(user, options, privilege))
        return E_INVALIDARG;
    if (g_host_account.xuid)
        return g_host_account.privilege(user, options, privilege, has, deny_reason);
    *has = false;
    if (deny_reason)
        *deny_reason = 0xffffffffu; // Unknown
    return HRESULT_FROM_WIN32(ERROR_NETWORK_UNREACHABLE);
}

static HRESULT CALLBACK resolve_privilege(XAsyncBlock*) {
    return E_GAMEUSER_FAILED_TO_RESOLVE;
}

static HRESULT WINAPI XUserResolvePrivilegeWithUiAsync(RuntimeSelf, UserHandle user, u32 options,
                                                       u32 privilege, XAsyncBlock* async) {
    if (!valid_privilege_request(user, options, privilege))
        return E_INVALIDARG;
    if (g_host_account.xuid) {
        AccountRequest request = {AccountCall::ResolvePrivilege, options, privilege};
        request.user = user;
        return async_begin_account(async, (void*)&XUserResolvePrivilegeWithUiAsync, request);
    }
    return XAsyncRun(nullptr, async, resolve_privilege);
}

static HRESULT WINAPI resolve_ui_result(RuntimeSelf, XAsyncBlock* async) {
    return XAsyncGetStatus(nullptr, async, false);
}

static bool WINAPI XUserIsStoreUser(RuntimeSelf, UserHandle user) {
    return g_host_account.xuid ? g_host_account.store(user) : user == offline_user;
}

// Local sign-in provides a save identity, not a network credential. Report this through the
// operation's queue, not as a failure to start. No request strings or body survive the call.
static HRESULT CALLBACK token_provider(XAsyncOp op, const XAsyncProviderData* data) {
    switch (op) {
    case XASYNC_OP_BEGIN:
        return XAsyncSchedule(nullptr, data->async, 0);
    case XASYNC_OP_DO_WORK:
        return E_GAMEUSER_FAILED_TO_GET_TOKEN;
    default:
        return S_OK;
    }
}

template <typename Char> struct TokenHeader {
    const Char* name;
    const Char* value;
};

template <typename Char>
static HRESULT WINAPI XUserGetTokenAndSignatureAsync(RuntimeSelf, UserHandle user, u32 options,
                                                     const Char* method, const Char* url, usize header_count,
                                                     const TokenHeader<Char>* headers, usize body_size,
                                                     const void* body, XAsyncBlock* async) {
    constexpr u32 valid_options = 1 | 2; // ForceRefresh, AllUsers
    if (!xuser_is_local(user) || (options & ~valid_options) || !method || !*method || !url || !*url ||
        (header_count && !headers) || (body_size && !body))
        return E_INVALIDARG;
    for (usize i = 0; i < header_count; ++i) {
        if (!headers[i].name || !headers[i].value)
            return E_INVALIDARG;
    }
    if (g_host_account.xuid) {
        auto call = sizeof(Char) == 1 ? AccountCall::Token : AccountCall::TokenWide;
        return async_begin_account(async, (void*)&XUserGetTokenAndSignatureAsync<Char>,
                                   {call, options, 0, method, url, header_count, headers, body_size, body, user});
    }
    return XAsyncBegin(nullptr, async, nullptr, (void*)&XUserGetTokenAndSignatureAsync<Char>,
                       "XUserGetTokenAndSignatureAsync", token_provider);
}

template <typename Char>
static HRESULT WINAPI XUserGetTokenAndSignatureResult(RuntimeSelf, XAsyncBlock* async, usize size,
                                                      void* buffer, void** result, usize* used) {
    if (!result || (size && !buffer))
        return E_INVALIDARG;
    *result = nullptr;
    HRESULT hr = XAsyncGetResult(nullptr, async, (void*)&XUserGetTokenAndSignatureAsync<Char>, size, buffer,
                                 used);
    if (SUCCEEDED(hr))
        *result = buffer;
    return hr;
}

static HRESULT WINAPI XUserGetGamerPictureAsync(RuntimeSelf, UserHandle user, u32 size, XAsyncBlock* async) {
    if (!xuser_is_local(user) || !async || size > 3)
        return E_INVALIDARG;
    if (!g_host_account.xuid)
        return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    AccountRequest request = {AccountCall::Picture, size};
    request.user = user;
    return async_begin_account(async, (void*)&XUserGetGamerPictureAsync, request);
}

static HRESULT WINAPI XUserGetGamerPictureResult(RuntimeSelf, XAsyncBlock* async, usize size,
                                                 void* buffer, usize* used) {
    if (!buffer)
        return E_INVALIDARG;
    return XAsyncGetResult(nullptr, async, (void*)&XUserGetGamerPictureAsync, size, buffer, used);
}

template <typename Char>
static HRESULT WINAPI XUserResolveIssueWithUiAsync(RuntimeSelf, UserHandle user, const Char* url,
                                                   XAsyncBlock* async) {
    if (!xuser_is_local(user) || !async)
        return E_INVALIDARG;
    if (!g_host_account.xuid)
        return HRESULT_FROM_WIN32(ERROR_NETWORK_UNREACHABLE);
    auto call = sizeof(Char) == 1 ? AccountCall::ResolveIssue : AccountCall::ResolveIssueWide;
    AccountRequest request = {call, 0, 0, nullptr, url};
    request.user = user;
    return async_begin_account(async, (void*)&XUserResolveIssueWithUiAsync<Char>, request);
}

// Queued events carry the token, not a pointer to title data. Unregister can retire a subscription
// without waiting for a manual port to drain. Only callbacks already executing keep it alive.
using ChangeCallback = void CALLBACK(void*, UserLocalId, u32);
struct DeviceAssociation {
    u8 device_id[32];
    UserLocalId old_user;
    UserLocalId new_user;
};
using DeviceCallback = void CALLBACK(void*, const DeviceAssociation*);
struct ActiveChange {
    ActiveChange* next;
    DWORD thread;
};
struct Subscription {
    Subscription* next;
    u64 token;
    TaskQueue* queue;
    void* context;
    ChangeCallback* callback;
    DeviceCallback* device;
    ActiveChange* running;
};
// Windows only grants a deferral during its SigningOut callback. Guest callbacks run later
// on their own queues, so share the native deferral until every delivery and guest hold ends.
struct SignOutHold {
    volatile LONG refs;
    void* native;
};

static HRESULT WINAPI XUserGetSignOutDeferral(RuntimeSelf, SignOutHold** out) {
    if (!out)
        return E_INVALIDARG;
    *out = g_host_account.xuid ? (SignOutHold*)g_callback_hold.get() : nullptr;
    if (!*out)
        return (HRESULT)0x89245103L; // E_GAMEUSER_DEFERRAL_NOT_AVAILABLE
    InterlockedIncrement(&(*out)->refs);
    return S_OK;
}

static void WINAPI XUserCloseSignOutDeferralHandle(RuntimeSelf, SignOutHold* hold) {
    if (hold && !InterlockedDecrement(&hold->refs)) {
        g_host_account.close_deferral(hold->native);
        free(hold);
    }
}

static bool WINAPI XUserIsSignOutPresent(RuntimeSelf) {
    return g_host_account.xuid && g_host_account.sign_out_present();
}

static HRESULT WINAPI XUserSignOutAsync(RuntimeSelf self, UserHandle user, XAsyncBlock* async) {
    if (!xuser_is_local(user) || !async)
        return E_INVALIDARG;
    if (!XUserIsSignOutPresent(self))
        return E_NOTIMPL;
    AccountRequest request = {AccountCall::SignOut};
    request.user = user;
    return async_begin_account(async, (void*)&XUserSignOutAsync, request);
}

struct ChangeDelivery {
    ChangeDelivery* next;
    TaskQueue* queue;
    u64 token;
    u64 local_id;
    u32 event;
    SignOutHold* hold;
    u64 old_id;
};
static CONDITION_VARIABLE g_change_idle = CONDITION_VARIABLE_INIT;
static Subscription* g_changes;
static u64 g_next_change;

static Subscription** find_change(u64 token) {
    Subscription** link = &g_changes;
    while (*link && (*link)->token != token)
        link = &(*link)->next;
    return link;
}

static void retire_change(Subscription** link) {
    Subscription* sub = *link;
    *link = sub->next;
    task_queue_release(sub->queue);
    free(sub);
    WakeAllConditionVariable(&g_change_idle);
}

static void CALLBACK deliver_change(void* context, bool canceled) {
    ChangeDelivery delivery = *(ChangeDelivery*)context;
    free(context);
    AcquireSRWLockExclusive(&g_change_lock);
    Subscription* sub = *find_change(delivery.token);
    if (!canceled && sub && (sub->callback || sub->device)) {
        ChangeCallback* callback = sub->callback;
        DeviceCallback* device = sub->device;
        ActiveChange active = {sub->running, GetCurrentThreadId()};
        sub->running = &active;
        ReleaseSRWLockExclusive(&g_change_lock);
        uptr previous = 0;
        if (g_host_account.xuid) {
            previous = g_callback_hold.get();
            g_callback_hold.set((uptr)delivery.hold);
        }
        if (device) {
            DeviceAssociation change = {{}, {delivery.old_id}, {delivery.local_id}};
            memcpy(change.device_id, gameinput_virtual_gamepad_id(), sizeof(change.device_id));
            device(sub->context, &change);
        } else {
            callback(sub->context, {delivery.local_id}, delivery.event);
        }
        if (g_host_account.xuid)
            g_callback_hold.set(previous);
        AcquireSRWLockExclusive(&g_change_lock);
        ActiveChange** link = &sub->running;
        while (*link != &active)
            link = &(*link)->next;
        *link = active.next;
        if (!sub->running && !sub->callback && !sub->device)
            retire_change(find_change(delivery.token));
    }
    ReleaseSRWLockExclusive(&g_change_lock);
    XUserCloseSignOutDeferralHandle(nullptr, delivery.hold);
}

static ChangeDelivery* snapshot_change(Subscription* sub, ChangeDelivery* next, u64 id, u32 event, u64 old) {
    auto* p = (ChangeDelivery*)malloc(sizeof(ChangeDelivery));
    if (!p)
        FATAL("out of memory dispatching a user change");
    *p = {next, task_queue_acquire(sub->queue), sub->token, id, event, nullptr, old};
    return p;
}

// Submit outside the lock: dispatch may be immediate, including self-unregistration.
static void submit_changes(ChangeDelivery* pending, u32 event = 0) {
    SignOutHold* hold = nullptr;
    constexpr u32 signing_out = 1;
    // A guest subscription can only exist after the backend has been published.
    if (pending && event == signing_out && g_host_account.xuid) {
        void* native;
        if (SUCCEEDED(g_host_account.deferral(&native))) {
            hold = (SignOutHold*)malloc(sizeof(SignOutHold));
            if (!hold)
                g_host_account.close_deferral(native);
            else {
                hold->refs = 1;
                hold->native = native;
            }
        }
    }
    while (pending) {
        ChangeDelivery* p = pending;
        pending = p->next;
        TaskQueue* queue = p->queue;
        if (hold) {
            InterlockedIncrement(&hold->refs);
            p->hold = hold;
        }
        if (FAILED(task_queue_submit(queue, TASK_PORT_COMPLETION, 0, p, deliver_change)))
            deliver_change(p, true);
        task_queue_release(queue);
    }
    XUserCloseSignOutDeferralHandle(nullptr, hold);
}

static void associate_pad(u64 local_id, u64 removing) {
    ChangeDelivery* pending = nullptr;
    AcquireSRWLockExclusive(&g_change_lock);
    if (local_id != g_pad_user && (!removing || removing == g_pad_user)) {
        for (Subscription* sub = g_changes; sub; sub = sub->next)
            if (sub->device)
                pending = snapshot_change(sub, pending, local_id, 0, g_pad_user);
        g_pad_user = local_id;
    }
    ReleaseSRWLockExclusive(&g_change_lock);
    submit_changes(pending);
}

void xuser_notify_change(u64 local_id, u32 event) {
    constexpr u32 signed_out = 2;
    if (event == signed_out && local_id)
        associate_pad(0, local_id);
    ChangeDelivery* pending = nullptr;
    AcquireSRWLockShared(&g_change_lock);
    for (Subscription* sub = g_changes; sub; sub = sub->next)
        if (sub->callback)
            pending = snapshot_change(sub, pending, local_id, event, 0);
    ReleaseSRWLockShared(&g_change_lock);
    submit_changes(pending, event);
}

static HRESULT register_change(TaskQueue* queue, void* context, ChangeCallback* callback,
                               DeviceCallback* device, RegistrationToken* token) {
    if ((!callback && !device) || !token)
        return E_INVALIDARG;
    TaskQueue* target = task_queue_acquire(queue);
    if (!target)
        return E_INVALIDARG;
    Subscription* sub = (Subscription*)malloc(sizeof(Subscription));
    if (!sub) {
        task_queue_release(target);
        return E_OUTOFMEMORY;
    }
    AcquireSRWLockExclusive(&g_change_lock);
    *sub = {g_changes, ++g_next_change, target, context, callback, device, nullptr};
    g_changes = sub;
    token->value = sub->token;
    ChangeDelivery* replay = device && g_pad_user ? snapshot_change(sub, nullptr, g_pad_user, 0, 0) : nullptr;
    ReleaseSRWLockExclusive(&g_change_lock);
    submit_changes(replay);
    return S_OK;
}

static HRESULT WINAPI XUserRegisterForChangeEvent(RuntimeSelf, TaskQueue* queue, void* context,
                                                  ChangeCallback* callback, RegistrationToken* token) {
    return register_change(queue, context, callback, nullptr, token);
}

static bool WINAPI XUserUnregisterForChangeEvent(RuntimeSelf, RegistrationToken token, bool wait) {
    AcquireSRWLockExclusive(&g_change_lock);
    Subscription** link = find_change(token.value);
    bool done = true;
    if (*link) {
        (*link)->callback = nullptr;
        (*link)->device = nullptr;
        for (auto* active = (*link)->running; active; active = active->next) {
            if (active->thread == GetCurrentThreadId())
                wait = false; // a callback cannot join itself
        }
        if (!(*link)->running) {
            retire_change(link);
        } else if (wait) {
            while (*find_change(token.value))
                SleepConditionVariableSRW(&g_change_idle, &g_change_lock, INFINITE, 0);
        } else {
            done = false;
        }
    }
    ReleaseSRWLockExclusive(&g_change_lock);
    return done;
}

// --- device association --------------------------------------------------------------------------

static HRESULT WINAPI XUserFindForDevice(RuntimeSelf self, const u8* device_id, UserHandle* user) {
    if (!device_id || !user)
        return E_INVALIDARG;
    *user = nullptr;
    if (memcmp(device_id, gameinput_virtual_gamepad_id(), 32))
        return E_GAMEUSER_USER_NOT_FOUND;
    AcquireSRWLockShared(&g_change_lock);
    u64 id = g_pad_user;
    ReleaseSRWLockShared(&g_change_lock);
    return id ? XUserFindUserByLocalId(self, {id}, user) : E_GAMEUSER_USER_NOT_FOUND;
}

static HRESULT WINAPI XUserRegisterForDeviceAssociationChanged(RuntimeSelf, TaskQueue* queue, void* context,
                                                               DeviceCallback* callback, RegistrationToken* token) {
    return register_change(queue, context, nullptr, callback, token);
}

static const char k_find_controller_identity[] = "XUserFindControllerForUserWithUiAsync";

static HRESULT CALLBACK find_controller_provider(XAsyncOp op, const XAsyncProviderData* data) {
    switch (op) {
    case XASYNC_OP_BEGIN:
        return XAsyncSchedule(nullptr, data->async, 0);
    case XASYNC_OP_DO_WORK:
        XAsyncComplete(nullptr, data->async, S_OK, 32);
        return S_OK;
    case XASYNC_OP_GET_RESULT:
        associate_pad((u64)data->context);
        memcpy(data->buffer, gameinput_virtual_gamepad_id(), 32);
        return S_OK;
    default:
        return S_OK;
    }
}

static HRESULT WINAPI XUserFindControllerForUserWithUiAsync(RuntimeSelf, UserHandle user,
                                                            XAsyncBlock* async) {
    if (!xuser_is_local(user) || !async)
        return E_INVALIDARG;
    UserLocalId id;
    HRESULT hr = XUserGetLocalId(nullptr, user, &id);
    if (FAILED(hr))
        return hr;
    return XAsyncBegin(nullptr, async, (void*)id.value, k_find_controller_identity,
                       k_find_controller_identity, find_controller_provider);
}

static HRESULT WINAPI XUserFindControllerForUserWithUiResult(RuntimeSelf, XAsyncBlock* async,
                                                             u8* device_id) {
    if (!device_id)
        return E_INVALIDARG;
    return XAsyncGetResult(nullptr, async, k_find_controller_identity, 32, device_id, nullptr);
}

// --- interface tables ----------------------------------------------------------------------------

static const GUID k_XUser_provider = {
    0x01acd177, 0x91f9, 0x4763, {0xa3, 0x8e, 0xcc, 0xbb, 0x55, 0xce, 0x32, 0xe0}};
static const GUID k_XUser_iids[] = {
    {0x01acd177, 0x91f9, 0x4763, {0xa3, 0x8e, 0xcc, 0xbb, 0x55, 0xce, 0x32, 0xe0}},
    {0xeb9bf948, 0x18dc, 0x4d82, {0xbb, 0xcc, 0x40, 0xe0, 0xa8, 0x09, 0xc4, 0xc0}},
    {0x1bf2f8c5, 0xd507, 0x4e52, {0xbb, 0x05, 0xf7, 0x26, 0xd0, 0xe7, 0x11, 0x61}},
    {0x5131d685, 0x4394, 0x4ee6, {0x8c, 0x18, 0xbf, 0xb5, 0xd4, 0xae, 0xf1, 0xff}},
    {0x079415e3, 0x6727, 0x437f, {0x8e, 0x9d, 0x8f, 0x8f, 0x9b, 0x24, 0x39, 0xf7}},
    {0x26f3c674, 0xa2fe, 0x44fa, {0xb6, 0xc4, 0xa3, 0x23, 0xbc, 0x94, 0xff, 0x53}},
};
static const RuntimeMethod k_XUser_methods[] = {
    {3, "XUserDuplicateHandle", (void*)&XUserDuplicateHandle},
    {4, "XUserCloseHandle", (void*)&XUserCloseHandle},
    {5, "XUserCompare", (void*)&XUserCompare},
    {6, "XUserGetMaxUsers", (void*)&XUserGetMaxUsers},
    {7, "XUserAddAsync", (void*)&XUserAddAsync},
    {8, "XUserAddResult", (void*)&XUserAddResult},
    {9, "XUserGetLocalId", (void*)&XUserGetLocalId},
    {10, "XUserFindUserByLocalId", (void*)&XUserFindUserByLocalId},
    {11, "XUserGetId", (void*)&XUserGetId},
    {12, "XUserFindUserById", (void*)&XUserFindUserById},
    {13, "XUserGetIsGuest", (void*)&XUserGetIsGuest},
    {14, "XUserGetState", (void*)&XUserGetState},
    {16, "XUserGetGamerPictureAsync", (void*)&XUserGetGamerPictureAsync},
    {17, "XUserGetGamerPictureResultSize", (void*)&XAsyncGetResultSize},
    {18, "XUserGetGamerPictureResult", (void*)&XUserGetGamerPictureResult},
    {19, "XUserGetAgeGroup", (void*)&XUserGetAgeGroup},
    {20, "XUserCheckPrivilege", (void*)&XUserCheckPrivilege},
    {21, "XUserResolvePrivilegeWithUiAsync", (void*)&XUserResolvePrivilegeWithUiAsync},
    {22, "XUserResolvePrivilegeWithUiResult", (void*)&resolve_ui_result},
    {23, "XUserGetTokenAndSignatureAsync", (void*)&XUserGetTokenAndSignatureAsync<char>},
    {24, "XUserGetTokenAndSignatureResultSize", (void*)&XAsyncGetResultSize},
    {25, "XUserGetTokenAndSignatureResult", (void*)&XUserGetTokenAndSignatureResult<char>},
    {26, "XUserGetTokenAndSignatureUtf16Async", (void*)&XUserGetTokenAndSignatureAsync<wchar_t>},
    {27, "XUserGetTokenAndSignatureUtf16ResultSize", (void*)&XAsyncGetResultSize},
    {28, "XUserGetTokenAndSignatureUtf16Result", (void*)&XUserGetTokenAndSignatureResult<wchar_t>},
    {29, "XUserResolveIssueWithUiAsync", (void*)&XUserResolveIssueWithUiAsync<char>},
    {30, "XUserResolveIssueWithUiResult", (void*)&resolve_ui_result},
    {31, "XUserResolveIssueWithUiUtf16Async", (void*)&XUserResolveIssueWithUiAsync<wchar_t>},
    {32, "XUserResolveIssueWithUiUtf16Result", (void*)&resolve_ui_result},
    {33, "XUserRegisterForChangeEvent", (void*)&XUserRegisterForChangeEvent},
    {34, "XUserUnregisterForChangeEvent", (void*)&XUserUnregisterForChangeEvent},
    {35, "XUserGetSignOutDeferral", (void*)&XUserGetSignOutDeferral},
    {36, "XUserCloseSignOutDeferralHandle", (void*)&XUserCloseSignOutDeferralHandle},
    {37, "XUserAddByIdWithUiAsync", (void*)&XUserAddByIdWithUiAsync},
    {38, "XUserAddByIdWithUiResult", (void*)&XUserAddByIdWithUiResult},
    {39, "XUserGetMsaTokenSilentlyAsync", nullptr},
    {40, "XUserGetMsaTokenSilentlyResult", nullptr},
    {41, "XUserGetMsaTokenSilentlyResultSize", nullptr},
    {42, "XUserIsStoreUser", (void*)&XUserIsStoreUser},
    {43, "XUserPlatformRemoteConnectSetEventHandlers", nullptr},
    {44, "XUserPlatformRemoteConnectCancelPrompt", nullptr},
    {45, "XUserPlatformSpopPromptSetEventHandlers", nullptr},
    {46, "XUserPlatformSpopPromptComplete", nullptr},
    {47, "XUserIsSignOutPresent", (void*)&XUserIsSignOutPresent},
    {48, "XUserSignOutAsync", (void*)&XUserSignOutAsync},
    {49, "XUserSignOutResult", (void*)&resolve_ui_result},
};
extern const RuntimeApi g_runtime_api_XUser =
    RUNTIME_API("XUser", &k_XUser_provider, k_XUser_iids, k_XUser_methods);

static const GUID k_XUserGamertag_provider = {
    0x01acd177, 0x91f9, 0x4763, {0xa3, 0x8e, 0xcc, 0xbb, 0x55, 0xce, 0x32, 0xe0}};
static const GUID k_XUserGamertag_iids[] = {
    {0xcef4fac0, 0x7676, 0x4a94, {0xa1, 0x19, 0x4c, 0x43, 0xf9, 0xeb, 0x5b, 0x74}},
};
static const RuntimeMethod k_XUserGamertag_methods[] = {
    {3, "XUserGetGamertag", (void*)&XUserGetGamertag},
};
extern const RuntimeApi g_runtime_api_XUserGamertag =
    RUNTIME_API("XUserGamertag", &k_XUserGamertag_provider, k_XUserGamertag_iids, k_XUserGamertag_methods);

static const GUID k_XUserDevice_provider = {
    0x7d824997, 0x10dc, 0x45ab, {0x86, 0xb7, 0x27, 0x37, 0x76, 0x7c, 0x0b, 0xf1}};
static const GUID k_XUserDevice_iids[] = {
    {0x0cc6a956, 0xe7e1, 0x4fdf, {0x93, 0x41, 0x9d, 0x5d, 0xa6, 0x49, 0xeb, 0xc8}},
};
static const RuntimeMethod k_XUserDevice_methods[] = {
    {3, "XUserFindForDevice", (void*)&XUserFindForDevice},
    {4, "XUserRegisterForDeviceAssociationChanged", (void*)&XUserRegisterForDeviceAssociationChanged},
    {5, "XUserUnregisterForDeviceAssociationChanged", (void*)&XUserUnregisterForChangeEvent},
    {6, "XUserGetDefaultAudioEndpointUtf16", (void*)&XUserGetDefaultAudioEndpointUtf16},
    {7, "XUserRegisterForDefaultAudioEndpointUtf16Changed",
     (void*)&XUserRegisterForDefaultAudioEndpointUtf16Changed},
    {8, "XUserUnregisterForDefaultAudioEndpointUtf16Changed",
     (void*)&XUserUnregisterForDefaultAudioEndpointUtf16Changed},
    {9, "XUserFindControllerForUserWithUiAsync", (void*)&XUserFindControllerForUserWithUiAsync},
    {10, "XUserFindControllerForUserWithUiResult", (void*)&XUserFindControllerForUserWithUiResult},
};
extern const RuntimeApi g_runtime_api_XUserDevice =
    RUNTIME_API("XUserDevice", &k_XUserDevice_provider, k_XUserDevice_iids, k_XUserDevice_methods);
