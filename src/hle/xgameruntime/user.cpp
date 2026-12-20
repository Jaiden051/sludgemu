// XUser: local users, sign-in and privileges.

#include "hle/xgameruntime/runtime_api.h"

#include <mmdeviceapi.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "common/log.h"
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
// Only a startup opt-in can change the session identity. An expired host sign-in must never
// switch a running title (or its saves) to the offline profile.
HostAccount g_host_account = {};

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
    g_host_account = account;
    return S_OK;
}

#define E_GAMEUSER_USER_NOT_FOUND ((HRESULT)0x89245104L)
#define E_GAMEUSER_FAILED_TO_RESOLVE ((HRESULT)0x89245107L)
#define E_GAMEUSER_FAILED_TO_GET_TOKEN ((HRESULT)0x89245111L)

#define LOCAL_USER_LOCAL_ID 1ull // the console's local ID for the session's users
#define LOCAL_USER_GAMERTAG "Player"

enum UserState : u32 { USER_SIGNED_IN = 0 };
enum UserAgeGroup : u32 { USER_AGE_ADULT = 3 };

// The handle titles get. Handles are reference counted; the user itself outlives them all.
struct LocalUser {
    volatile LONG refs;
};
static LocalUser g_local_user;

typedef LocalUser* UserHandle;

bool xuser_is_local(const void* user) {
    return user == &g_local_user;
}

static UserHandle duplicate_user() {
    InterlockedIncrement(&g_local_user.refs);
    return &g_local_user;
}

static HRESULT WINAPI XUserDuplicateHandle(RuntimeSelf, UserHandle user, UserHandle* duplicated) {
    if (user != &g_local_user || !duplicated)
        return E_INVALIDARG;
    *duplicated = duplicate_user();
    return S_OK;
}

static void WINAPI XUserCloseHandle(RuntimeSelf, UserHandle user) {
    if (user == &g_local_user)
        InterlockedDecrement(&g_local_user.refs);
}

static s32 WINAPI XUserCompare(RuntimeSelf, UserHandle a, UserHandle b) {
    return a == b ? 0 : (a < b ? -1 : 1);
}

static HRESULT WINAPI XUserGetMaxUsers(RuntimeSelf, u32* max_users) {
    if (!max_users)
        return E_INVALIDARG;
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
        if (g_host_account.xuid) {
            u32 state;
            HRESULT hr = g_host_account.state(&state);
            if (FAILED(hr))
                return hr;
            if (state != USER_SIGNED_IN)
                return E_GAMEUSER_USER_NOT_FOUND;
        }
        XAsyncComplete(nullptr, data->async, S_OK, sizeof(UserHandle));
        return S_OK;
    case XASYNC_OP_GET_RESULT:
        *(UserHandle*)data->buffer = duplicate_user();
        return S_OK;
    default:
        return S_OK;
    }
}

static HRESULT WINAPI XUserAddAsync(RuntimeSelf, u32 options, XAsyncBlock* async) {
    (void)options; // silently or with UI, the default user is already signed in
    return XAsyncBegin(nullptr, async, &g_local_user, k_add_user_identity, k_add_user_identity,
                       add_user_provider);
}

static HRESULT WINAPI XUserAddResult(RuntimeSelf, XAsyncBlock* async, UserHandle* user) {
    if (!user)
        return E_INVALIDARG;
    return XAsyncGetResult(nullptr, async, k_add_user_identity, sizeof(UserHandle), user, nullptr);
}

static HRESULT WINAPI XUserAddByIdWithUiAsync(RuntimeSelf, u64 id, XAsyncBlock* async) {
    // An invite names a specific account. Never substitute the default user for another XUID.
    UserHandle user = id == xuser_session_id() ? &g_local_user : nullptr;
    return XAsyncBegin(nullptr, async, user, k_add_by_id_identity, k_add_by_id_identity, add_user_provider);
}

static HRESULT WINAPI XUserAddByIdWithUiResult(RuntimeSelf, XAsyncBlock* async, UserHandle* user) {
    if (!user)
        return E_INVALIDARG;
    *user = nullptr;
    return XAsyncGetResult(nullptr, async, k_add_by_id_identity, sizeof(UserHandle), user, nullptr);
}

struct UserLocalId {
    u64 value;
};

static HRESULT WINAPI XUserGetLocalId(RuntimeSelf, UserHandle user, UserLocalId* id) {
    if (user != &g_local_user || !id)
        return E_INVALIDARG;
    id->value = LOCAL_USER_LOCAL_ID;
    return S_OK;
}

static HRESULT WINAPI XUserFindUserByLocalId(RuntimeSelf, UserLocalId id, UserHandle* user) {
    if (!user)
        return E_INVALIDARG;
    if (id.value != LOCAL_USER_LOCAL_ID)
        return E_GAMEUSER_USER_NOT_FOUND;
    *user = duplicate_user();
    return S_OK;
}

static HRESULT WINAPI XUserGetId(RuntimeSelf, UserHandle user, u64* id) {
    if (user != &g_local_user || !id)
        return E_INVALIDARG;
    *id = xuser_session_id();
    return S_OK;
}

static HRESULT WINAPI XUserFindUserById(RuntimeSelf, u64 id, UserHandle* user) {
    if (!user)
        return E_INVALIDARG;
    if (id != xuser_session_id())
        return E_GAMEUSER_USER_NOT_FOUND;
    *user = duplicate_user();
    return S_OK;
}

static HRESULT WINAPI XUserGetIsGuest(RuntimeSelf, UserHandle user, bool* guest) {
    if (user != &g_local_user || !guest)
        return E_INVALIDARG;
    if (g_host_account.xuid)
        return g_host_account.guest(guest);
    *guest = false;
    return S_OK;
}

static HRESULT WINAPI XUserGetState(RuntimeSelf, UserHandle user, u32* state) {
    if (user != &g_local_user || !state)
        return E_INVALIDARG;
    if (g_host_account.xuid)
        return g_host_account.state(state);
    *state = USER_SIGNED_IN;
    return S_OK;
}

// Only the offline gamertag is a single short name without a suffix.
static HRESULT WINAPI XUserGetGamertag(RuntimeSelf, UserHandle user, u32 component, usize size,
                                       char* gamertag, usize* used) {
    if (user != &g_local_user || !gamertag || component > 3)
        return E_INVALIDARG;
    if (g_host_account.xuid)
        return g_host_account.gamertag(component, size, gamertag, used);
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
    if (user != &g_local_user || !group)
        return E_INVALIDARG;
    if (g_host_account.xuid)
        return g_host_account.age(group);
    *group = USER_AGE_ADULT;
    return S_OK;
}

// Only the network account can decide privileges. There is no cached decision for offline saves.
static bool valid_privilege_request(UserHandle user, u32 options, u32 privilege) {
    constexpr u32 all_users = 1;
    return (user == &g_local_user || (!user && options == all_users)) && options <= all_users &&
           privilege && privilege <= 255;
}

static HRESULT WINAPI XUserCheckPrivilege(RuntimeSelf, UserHandle user, u32 options, u32 privilege, bool* has,
                                          u32* deny_reason) {
    if (!has || !valid_privilege_request(user, options, privilege))
        return E_INVALIDARG;
    if (g_host_account.xuid)
        return g_host_account.privilege(options, privilege, has, deny_reason);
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
    if (g_host_account.xuid)
        return async_begin_account(async, (void*)&XUserResolvePrivilegeWithUiAsync,
                                   {AccountCall::ResolvePrivilege, options, privilege});
    return XAsyncRun(nullptr, async, resolve_privilege);
}

static HRESULT WINAPI resolve_ui_result(RuntimeSelf, XAsyncBlock* async) {
    return XAsyncGetStatus(nullptr, async, false);
}

static bool WINAPI XUserIsStoreUser(RuntimeSelf, UserHandle user) {
    return user == &g_local_user;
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
    if (user != &g_local_user || (options & ~valid_options) || !method || !*method || !url || !*url ||
        (header_count && !headers) || (body_size && !body))
        return E_INVALIDARG;
    for (usize i = 0; i < header_count; ++i) {
        if (!headers[i].name || !headers[i].value)
            return E_INVALIDARG;
    }
    if (g_host_account.xuid) {
        auto call = sizeof(Char) == 1 ? AccountCall::Token : AccountCall::TokenWide;
        return async_begin_account(async, (void*)&XUserGetTokenAndSignatureAsync<Char>,
                                   {call, options, 0, method, url, header_count, headers, body_size, body});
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
    if (user != &g_local_user || !async || size > 3)
        return E_INVALIDARG;
    if (!g_host_account.xuid)
        return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    return async_begin_account(async, (void*)&XUserGetGamerPictureAsync, {AccountCall::Picture, size});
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
    if (user != &g_local_user || !async)
        return E_INVALIDARG;
    if (!g_host_account.xuid)
        return HRESULT_FROM_WIN32(ERROR_NETWORK_UNREACHABLE);
    auto call = sizeof(Char) == 1 ? AccountCall::ResolveIssue : AccountCall::ResolveIssueWide;
    return async_begin_account(async, (void*)&XUserResolveIssueWithUiAsync<Char>, {call, 0, 0, nullptr, url});
}

// Queued events carry the token, not a pointer to title data. Unregister can retire a subscription
// without waiting for a manual port to drain. Only callbacks already executing keep it alive.
using ChangeCallback = void CALLBACK(void*, UserLocalId, u32);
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
    ActiveChange* running;
};
struct ChangeDelivery {
    ChangeDelivery* next;
    TaskQueue* queue;
    u64 token;
    u32 event;
};
static SRWLOCK g_change_lock = SRWLOCK_INIT;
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
    if (canceled)
        return;
    AcquireSRWLockExclusive(&g_change_lock);
    Subscription* sub = *find_change(delivery.token);
    if (sub && sub->callback) {
        ChangeCallback* callback = sub->callback;
        ActiveChange active = {sub->running, GetCurrentThreadId()};
        sub->running = &active;
        ReleaseSRWLockExclusive(&g_change_lock);
        callback(sub->context, {LOCAL_USER_LOCAL_ID}, delivery.event);
        AcquireSRWLockExclusive(&g_change_lock);
        ActiveChange** link = &sub->running;
        while (*link != &active)
            link = &(*link)->next;
        *link = active.next;
        if (!sub->running && !sub->callback)
            retire_change(find_change(delivery.token));
    }
    ReleaseSRWLockExclusive(&g_change_lock);
}

void xuser_notify_change(u32 event) {
    // Snapshot the targets under the lock, then submit outside it: dispatch may be immediate.
    ChangeDelivery* pending = nullptr;
    AcquireSRWLockShared(&g_change_lock);
    for (Subscription* sub = g_changes; sub; sub = sub->next) {
        if (!sub->callback)
            continue;
        auto* p = (ChangeDelivery*)malloc(sizeof(ChangeDelivery));
        if (!p)
            FATAL("out of memory dispatching a user change");
        *p = {pending, task_queue_acquire(sub->queue), sub->token, event};
        pending = p;
    }
    ReleaseSRWLockShared(&g_change_lock);
    while (pending) {
        ChangeDelivery* p = pending;
        pending = p->next;
        TaskQueue* queue = p->queue;
        if (FAILED(task_queue_submit(queue, TASK_PORT_COMPLETION, 0, p, deliver_change)))
            free(p);
        task_queue_release(queue);
    }
}

static HRESULT WINAPI XUserRegisterForChangeEvent(RuntimeSelf, TaskQueue* queue, void* context,
                                                  ChangeCallback* callback, RegistrationToken* token) {
    if (!callback || !token)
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
    *sub = {g_changes, ++g_next_change, target, context, callback, nullptr};
    g_changes = sub;
    token->value = sub->token;
    ReleaseSRWLockExclusive(&g_change_lock);
    return S_OK;
}

static bool WINAPI XUserUnregisterForChangeEvent(RuntimeSelf, RegistrationToken token, bool wait) {
    AcquireSRWLockExclusive(&g_change_lock);
    Subscription** link = find_change(token.value);
    bool done = true;
    if (*link) {
        (*link)->callback = nullptr;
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

static volatile LONG64 g_device_assoc_token = 0;

static HRESULT WINAPI XUserFindForDevice(RuntimeSelf, const u8* device_id, UserHandle* user) {
    if (!device_id || !user)
        return E_INVALIDARG;
    bool nonzero = false;
    for (u32 i = 0; i < 32; i++) {
        if (device_id[i]) {
            nonzero = true;
            break;
        }
    }
    if (!nonzero)
        return E_GAMEUSER_USER_NOT_FOUND;
    *user = duplicate_user();
    return S_OK;
}

static HRESULT WINAPI XUserRegisterForDeviceAssociationChanged(RuntimeSelf, void* queue, void* context,
                                                               void* callback, RegistrationToken* token) {
    (void)queue;
    (void)context;
    if (!callback || !token)
        return E_INVALIDARG;
    token->value = (u64)InterlockedIncrement64(&g_device_assoc_token);
    return S_OK;
}

static bool WINAPI XUserUnregisterForDeviceAssociationChanged(RuntimeSelf, RegistrationToken token,
                                                              bool wait) {
    (void)token;
    (void)wait;
    return true;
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
        memcpy(data->buffer, gameinput_virtual_gamepad_id(), 32);
        return S_OK;
    default:
        return S_OK;
    }
}

static HRESULT WINAPI XUserFindControllerForUserWithUiAsync(RuntimeSelf, UserHandle user,
                                                            XAsyncBlock* async) {
    if (user != &g_local_user || !async)
        return E_INVALIDARG;
    return XAsyncBegin(nullptr, async, nullptr, k_find_controller_identity, k_find_controller_identity,
                       find_controller_provider);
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
    {35, "XUserGetSignOutDeferral", nullptr},
    {36, "XUserCloseSignOutDeferralHandle", nullptr},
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
    {47, "XUserIsSignOutPresent", nullptr},
    {48, "XUserSignOutAsync", nullptr},
    {49, "XUserSignOutResult", nullptr},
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
    {5, "XUserUnregisterForDeviceAssociationChanged", (void*)&XUserUnregisterForDeviceAssociationChanged},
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
