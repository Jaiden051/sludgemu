// Only this optional DLL links the Windows Gaming Runtime. Its task queues and user handles
// stay on the host side of the boundary, separate from the console ABI in the executable.
#include "hle/xgameruntime/host_account.h"

#include <XGame.h>
#include <XGameErr.h>
#include <XGameRuntimeInit.h>
#include <XNetworking.h>
#include <XSystem.h>
#include <stdlib.h>

// Like the native session this table lives for the process. Re-initializing the same GDK
// library with default options is idempotent and does not change an existing user session.
extern "C" __declspec(dllexport) HRESULT sludge_local_network(LocalNetwork* api, usize size) {
    if (!api || size != sizeof(*api))
        return E_INVALIDARG;
    HRESULT hr = XGameRuntimeInitialize();
    if (FAILED(hr))
        return hr;
    *api = {
        XNetworkingQueryPreferredLocalUdpMultiplayerPort,
        [](void* context, PortChanged* callback, u64* token) {
            XTaskQueueRegistrationToken registration = {};
            HRESULT status = XNetworkingRegisterPreferredLocalUdpMultiplayerPortChanged(
                nullptr, context, callback, &registration);
            if (SUCCEEDED(status))
                *token = registration.token;
            return status;
        },
        [](u64 token) { XNetworkingUnregisterPreferredLocalUdpMultiplayerPortChanged({token}, false); },
        [](u32 key, u64* value) {
            return XNetworkingQueryConfigurationSetting((XNetworkingConfigurationSetting)key, value);
        },
        [](u32 key, u64 value) {
            return XNetworkingSetConfigurationSetting((XNetworkingConfigurationSetting)key, value);
        },
        [](u32 key, void* buffer) {
            static_assert(sizeof(XNetworkingStatisticsBuffer) == 5 * sizeof(u64));
            return XNetworkingQueryStatistics((XNetworkingStatisticsType)key, (XNetworkingStatisticsBuffer*)buffer);
        },
        [](NetworkHint* hint) {
            static_assert(sizeof(NetworkHint) == sizeof(XNetworkingConnectivityHint));
            XNetworkingConnectivityHint current = {};
            HRESULT status = XNetworkingGetConnectivityHint(&current);
            if (SUCCEEDED(status))
                memcpy(hint, &current, sizeof(current));
            return status;
        },
        [](void* context, NetworkChanged* callback, u64* token) {
            XTaskQueueRegistrationToken registration = {};
            HRESULT status = XNetworkingRegisterConnectivityHintChanged(nullptr, context,
                (XNetworkingConnectivityHintChangedCallback*)callback, &registration);
            if (SUCCEEDED(status))
                *token = registration.token;
            return status;
        },
        [](u64 token) { XNetworkingUnregisterConnectivityHintChanged({token}, false); },
    };
    return S_OK;
}

// Keep the launch user alive until the first guest selection takes ownership. Other users
// stay alive only through guest handles and outstanding requests against those handles.
static XUserHandle launch_user;
static u64 linked_user;
static SRWLOCK users_lock = SRWLOCK_INIT;
struct AccountUser {
    AccountUser* next;
    XUserHandle native;
    volatile LONG refs;
};
static AccountUser* users;

static void release_user(AccountUser* user) {
    if (user && !InterlockedDecrement(&user->refs)) {
        XUserCloseHandle(user->native);
        free(user);
    }
}

static HRESULT adopt(XUserHandle native, AccountUser** out, bool selected = false) {
    auto* entry = (AccountUser*)malloc(sizeof(AccountUser));
    if (!entry) {
        XUserCloseHandle(native);
        return E_OUTOFMEMORY;
    }
    AcquireSRWLockExclusive(&users_lock);
    *entry = {users, native, 1};
    users = entry;
    XUserHandle previous = nullptr;
    if (selected) {
        previous = launch_user;
        launch_user = nullptr;
    }
    ReleaseSRWLockExclusive(&users_lock);
    if (previous)
        XUserCloseHandle(previous);
    *out = entry;
    return S_OK;
}

static void close_user(AccountUser* user) {
    AcquireSRWLockExclusive(&users_lock);
    AccountUser** p = &users;
    while (*p && *p != user)
        p = &(*p)->next;
    AccountUser* removed = *p;
    if (removed)
        *p = removed->next;
    ReleaseSRWLockExclusive(&users_lock);
    release_user(removed);
}

// A guest handle is only a lookup key. Never call into the runtime under users_lock.
static AccountUser* acquire(AccountUser* key) {
    AcquireSRWLockShared(&users_lock);
    AccountUser* p = users;
    while (p && p != key)
        p = p->next;
    if (p)
        InterlockedIncrement(&p->refs);
    ReleaseSRWLockShared(&users_lock);
    return p;
}

struct Pin {
    explicit Pin(AccountUser* key) : entry(acquire(key)) {}
    ~Pin() { release_user(entry); }
    XUserHandle get() const { return entry ? entry->native : nullptr; }
    AccountUser* entry;
};

static HRESULT duplicate(AccountUser* user, AccountUser** out) {
    Pin pin(user);
    if (!pin.entry)
        return E_INVALIDARG;
    XUserHandle copy;
    HRESULT hr = XUserDuplicateHandle(pin.get(), &copy);
    return FAILED(hr) ? hr : adopt(copy, out);
}

static HRESULT find_user(u64 id, bool local, AccountUser** out) {
    XUserHandle found;
    HRESULT hr = local ? XUserFindUserByLocalId({id}, &found) : XUserFindUserById(id, &found);
    return FAILED(hr) ? hr : adopt(found, out);
}

static HRESULT get_id(AccountUser* key, bool local, u64* out) {
    Pin pin(key);
    if (!pin.entry)
        return E_INVALIDARG;
    if (!local)
        return XUserGetId(pin.get(), out);
    XUserLocalId id;
    HRESULT hr = XUserGetLocalId(pin.get(), &id);
    if (SUCCEEDED(hr))
        *out = id.value;
    return hr;
}
static XTaskQueueRegistrationToken registration;
static AccountChange user_changed;

static void CALLBACK changed(void*, XUserLocalId id, XUserChangeEvent event) {
    user_changed(id.value, (u32)event);
}

struct AccountOperation {
    XAsyncBlock async;
    AccountCall call;
    AccountCompletion complete;
    void* context;
    usize bytes;
    AccountUser* owner;
    XUserHandle added;
};

static void CALLBACK completed(XAsyncBlock* block) {
    auto* op = (AccountOperation*)block->context;
    HRESULT hr = XAsyncGetStatus(block, false);
    if (SUCCEEDED(hr)) {
        switch (op->call) {
        case AccountCall::Add:
        case AccountCall::AddById:
            if (!op->added)
                hr = op->call == AccountCall::Add ? XUserAddResult(block, &op->added)
                                                  : XUserAddByIdWithUiResult(block, &op->added);
            if (SUCCEEDED(hr))
                op->bytes = sizeof(AccountUser*);
            break;
        case AccountCall::SignOut: hr = XUserSignOutResult(block); break;
        case AccountCall::Token: hr = XUserGetTokenAndSignatureResultSize(block, &op->bytes); break;
        case AccountCall::TokenWide: hr = XUserGetTokenAndSignatureUtf16ResultSize(block, &op->bytes); break;
        case AccountCall::Picture: hr = XUserGetGamerPictureResultSize(block, &op->bytes); break;
        case AccountCall::Security:
            hr = XNetworkingQuerySecurityInformationForUrlAsyncResultSize(block, &op->bytes);
            break;
        case AccountCall::SecurityWide:
            hr = XNetworkingQuerySecurityInformationForUrlUtf16AsyncResultSize(block, &op->bytes);
            break;
        case AccountCall::ResolvePrivilege: hr = XUserResolvePrivilegeWithUiResult(block); break;
        case AccountCall::ResolveIssue: hr = XUserResolveIssueWithUiResult(block); break;
        case AccountCall::ResolveIssueWide: hr = XUserResolveIssueWithUiUtf16Result(block); break;
        }
    }
    op->complete(op->context, hr, op->bytes); // may release op
}

static HRESULT start(const AccountRequest& r, AccountCompletion complete, void* context, AccountOperation** out) {
    auto* op = (AccountOperation*)calloc(1, sizeof(AccountOperation));
    if (!op)
        return E_OUTOFMEMORY;
    op->async.context = op;
    op->async.callback = completed;
    op->call = r.call;
    op->complete = complete;
    op->context = context;
    *out = op; // completion can run before the asynchronous call returns
    if (r.user && !(op->owner = acquire(r.user)))
        return E_INVALIDARG;
    XUserHandle user = op->owner ? op->owner->native : nullptr;
    auto options = (XUserGetTokenAndSignatureOptions)r.options;
    switch (r.call) {
    case AccountCall::Add:
        // A linked launch already added the requested user. Never silently replace it with
        // a different Windows default, even if the linked account has since signed out.
        if (linked_user && r.options == (u32)XUserAddOptions::AddDefaultUserSilently) {
            return XAsyncRun(&op->async, [](XAsyncBlock* block) -> HRESULT {
                auto* pending = (AccountOperation*)block->context;
                HRESULT status = XUserFindUserById(linked_user, &pending->added);
                return status == E_GAMEUSER_USER_NOT_FOUND ? E_GAMEUSER_NO_DEFAULT_USER : status;
            });
        }
        return XUserAddAsync((XUserAddOptions)r.options, &op->async);
    case AccountCall::AddById:
        return XUserAddByIdWithUiAsync(r.xuid, &op->async);
    case AccountCall::SignOut:
        return XUserSignOutAsync(user, &op->async);
    case AccountCall::Token:
        return XUserGetTokenAndSignatureAsync(user, options, (const char*)r.method, (const char*)r.url,
            r.header_count, (const XUserGetTokenAndSignatureHttpHeader*)r.headers, r.body_size, r.body, &op->async);
    case AccountCall::TokenWide:
        return XUserGetTokenAndSignatureUtf16Async(user, options, (const wchar_t*)r.method, (const wchar_t*)r.url,
            r.header_count, (const XUserGetTokenAndSignatureUtf16HttpHeader*)r.headers, r.body_size, r.body, &op->async);
    case AccountCall::Picture:
        return XUserGetGamerPictureAsync(user, (XUserGamerPictureSize)r.options, &op->async);
    case AccountCall::Security:
        return XNetworkingQuerySecurityInformationForUrlAsync((const char*)r.url, &op->async);
    case AccountCall::SecurityWide:
        return XNetworkingQuerySecurityInformationForUrlUtf16Async((const wchar_t*)r.url, &op->async);
    case AccountCall::ResolvePrivilege:
        return XUserResolvePrivilegeWithUiAsync(user, (XUserPrivilegeOptions)r.options,
                                                (XUserPrivilege)r.privilege, &op->async);
    case AccountCall::ResolveIssue:
        return XUserResolveIssueWithUiAsync(user, (const char*)r.url, &op->async);
    case AccountCall::ResolveIssueWide:
        return XUserResolveIssueWithUiUtf16Async(user, (const wchar_t*)r.url, &op->async);
    }
    return E_INVALIDARG;
}

// Retrieve directly into the caller's buffer: token and signature pointers refer into it.
static HRESULT result(AccountOperation* op, usize size, void* buffer, void** payload) {
    HRESULT hr;
    switch (op->call) {
    case AccountCall::Add:
    case AccountCall::AddById: {
        XUserHandle added = op->added;
        op->added = nullptr;
        op->bytes = 0;
        return adopt(added, (AccountUser**)buffer, true);
    }
    case AccountCall::Token: {
        XUserGetTokenAndSignatureData* data;
        hr = XUserGetTokenAndSignatureResult(&op->async, size, buffer, &data, nullptr);
        if (SUCCEEDED(hr) && payload)
            *payload = data;
        break;
    }
    case AccountCall::TokenWide: {
        XUserGetTokenAndSignatureUtf16Data* data;
        hr = XUserGetTokenAndSignatureUtf16Result(&op->async, size, buffer, &data, nullptr);
        if (SUCCEEDED(hr) && payload)
            *payload = data;
        break;
    }
    case AccountCall::Security:
    case AccountCall::SecurityWide: {
        XNetworkingSecurityInformation* info;
        hr = op->call == AccountCall::Security
            ? XNetworkingQuerySecurityInformationForUrlAsyncResult(&op->async, size, nullptr, (u8*)buffer, &info)
            : XNetworkingQuerySecurityInformationForUrlUtf16AsyncResult(&op->async, size, nullptr, (u8*)buffer, &info);
        if (SUCCEEDED(hr) && payload)
            *payload = info;
        break;
    }
    case AccountCall::Picture:
        hr = XUserGetGamerPictureResult(&op->async, size, buffer, nullptr);
        break;
    default: return E_INVALIDARG;
    }
    if (SUCCEEDED(hr))
        op->bytes = 0;
    return hr;
}

static void release(AccountOperation* op) {
    // Guest cancellation can win publication even after the host has produced a payload.
    if (op->added)
        XUserCloseHandle(op->added);
    else if (op->bytes) {
        usize bytes = op->bytes;
        if (void* discard = malloc(bytes)) {
            result(op, bytes, discard, nullptr);
            SecureZeroMemory(discard, bytes);
            free(discard);
        }
    }
    release_user(op->owner);
    free(op);
}

static void shutdown_account() {
    if (registration.token)
        XUserUnregisterForChangeEvent(registration, true);
    if (launch_user)
        XUserCloseHandle(launch_user);
    launch_user = nullptr;
    XGameRuntimeUninitialize();
}

extern "C" __declspec(dllexport) HRESULT sludge_account_sign_in(u32 expected, HostAccount* account,
                                                               usize size, AccountChange change, u64 selected) {
    if (!expected || !account || size != sizeof(HostAccount) || !change)
        return E_INVALIDARG;
    account->stage = SignInStage::Initialize;
    HRESULT hr = XGameRuntimeInitialize();
    if (FAILED(hr))
        return hr;
    u32 actual = 0;
    // This lookup reads local host configuration, not service authorization. Never initialize
    // the Windows runtime with the guest's configuration, even when the IDs match.
    account->stage = SignInStage::HostTitle;
    hr = XGameGetXboxTitleId(&actual);
    if (SUCCEEDED(hr) && actual != expected) {
        account->stage = SignInStage::TitleMismatch;
        hr = E_ACCESSDENIED;
    }
    if (FAILED(hr)) {
        XGameRuntimeUninitialize();
        return hr;
    }
    account->stage = SignInStage::User;
    XAsyncBlock add = {};
    hr = selected ? XUserAddByIdWithUiAsync(selected, &add) : XUserAddAsync(XUserAddOptions::None, &add);
    if (SUCCEEDED(hr))
        hr = XAsyncGetStatus(&add, true);
    if (SUCCEEDED(hr))
        hr = selected ? XUserAddByIdWithUiResult(&add, &launch_user) : XUserAddResult(&add, &launch_user);
    u64 id = 0;
    XUserLocalId local_id = {};
    if (SUCCEEDED(hr))
        hr = XUserGetId(launch_user, &id);
    if (SUCCEEDED(hr) && (!id || (selected && selected != id))) {
        account->stage = SignInStage::UserMismatch;
        hr = E_ACCESSDENIED;
    }
    if (SUCCEEDED(hr))
        hr = XUserGetLocalId(launch_user, &local_id);
    if (SUCCEEDED(hr)) {
        account->stage = SignInStage::Events;
        user_changed = change;
        hr = XUserRegisterForChangeEvent(nullptr, nullptr, changed, &registration);
    }
    if (FAILED(hr)) {
        shutdown_account();
        return hr;
    }
    linked_user = selected;
    *account = {
        id,
        [](AccountUser* key, u32* out) {
            Pin pin(key);
            return pin.entry ? XUserGetState(pin.get(), (XUserState*)out) : E_INVALIDARG;
        },
        [](AccountUser* key, u32* out) {
            Pin pin(key);
            return pin.entry ? XUserGetAgeGroup(pin.get(), (XUserAgeGroup*)out) : E_INVALIDARG;
        },
        [](AccountUser* key, bool* out) {
            Pin pin(key);
            return pin.entry ? XUserGetIsGuest(pin.get(), out) : E_INVALIDARG;
        },
        [](AccountUser* key, u32 part, usize cap, char* buf, usize* used) {
            Pin pin(key);
            return pin.entry ? XUserGetGamertag(pin.get(), (XUserGamertagComponent)part, cap, buf, used)
                             : E_INVALIDARG;
        },
        [](AccountUser* key, u32 flags, u32 privilege, bool* has, u32* reason) {
            Pin pin(key);
            if (key && !pin.entry)
                return E_INVALIDARG;
            return XUserCheckPrivilege(pin.get(), (XUserPrivilegeOptions)flags, (XUserPrivilege)privilege,
                                       has, (XUserPrivilegeDenyReason*)reason);
        },
        start, result, [](AccountOperation* op) { XAsyncCancel(&op->async); }, release, shutdown_account,
        [](AccountUser* key) { return Pin(key).get() != nullptr; },
        duplicate, close_user,
        [](AccountUser* a, AccountUser* b) {
            Pin left(a), right(b);
            return XUserCompare(left.get(), right.get());
        },
        XUserGetMaxUsers, find_user, get_id,
        [](AccountUser* key) {
            Pin pin(key);
            return pin.entry && XUserIsStoreUser(pin.get());
        },
        XUserIsSignOutPresent, local_id.value,
        [](void** out) { return XUserGetSignOutDeferral((XUserSignOutDeferralHandle*)out); },
        [](void* handle) { XUserCloseSignOutDeferralHandle((XUserSignOutDeferralHandle)handle); },
        [](void* request, const void* info) {
            return XNetworkingVerifyServerCertificate(request, (const XNetworkingSecurityInformation*)info);
        },
        SignInStage::User, XSystemGetXboxLiveSandboxId,
    };
    return S_OK;
}
