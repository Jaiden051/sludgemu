// Only this optional DLL links the Windows Gaming Runtime. Its task queues and user handles
// stay on the host side of the boundary, separate from the console ABI in the executable.
#include "hle/xgameruntime/host_account.h"

#include <XGame.h>
#include <XGameRuntimeInit.h>
#include <XNetworking.h>
#include <stdlib.h>

static XUserHandle user;
static XUserLocalId local_id;
static XTaskQueueRegistrationToken registration;
static AccountChange user_changed;

static void CALLBACK changed(void*, XUserLocalId id, XUserChangeEvent event) {
    if (id.value == local_id.value)
        user_changed((u32)event);
}

struct AccountOperation {
    XAsyncBlock async;
    AccountCall call;
    AccountCompletion complete;
    void* context;
    usize bytes;
};

static void CALLBACK completed(XAsyncBlock* block) {
    auto* op = (AccountOperation*)block->context;
    HRESULT hr = XAsyncGetStatus(block, false);
    if (SUCCEEDED(hr)) {
        switch (op->call) {
        case AccountCall::Token: hr = XUserGetTokenAndSignatureResultSize(block, &op->bytes); break;
        case AccountCall::TokenWide: hr = XUserGetTokenAndSignatureUtf16ResultSize(block, &op->bytes); break;
        case AccountCall::Picture: hr = XUserGetGamerPictureResultSize(block, &op->bytes); break;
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
    auto options = (XUserGetTokenAndSignatureOptions)r.options;
    switch (r.call) {
    case AccountCall::Token:
        return XUserGetTokenAndSignatureAsync(user, options, (const char*)r.method, (const char*)r.url,
            r.header_count, (const XUserGetTokenAndSignatureHttpHeader*)r.headers, r.body_size, r.body, &op->async);
    case AccountCall::TokenWide:
        return XUserGetTokenAndSignatureUtf16Async(user, options, (const wchar_t*)r.method, (const wchar_t*)r.url,
            r.header_count, (const XUserGetTokenAndSignatureUtf16HttpHeader*)r.headers, r.body_size, r.body, &op->async);
    case AccountCall::Picture:
        return XUserGetGamerPictureAsync(user, (XUserGamerPictureSize)r.options, &op->async);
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
static HRESULT result(AccountOperation* op, usize size, void* buffer) {
    HRESULT hr;
    switch (op->call) {
    case AccountCall::Token: {
        XUserGetTokenAndSignatureData* data;
        hr = XUserGetTokenAndSignatureResult(&op->async, size, buffer, &data, nullptr);
        break;
    }
    case AccountCall::TokenWide: {
        XUserGetTokenAndSignatureUtf16Data* data;
        hr = XUserGetTokenAndSignatureUtf16Result(&op->async, size, buffer, &data, nullptr);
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
    if (op->bytes) {
        usize bytes = op->bytes;
        if (void* discard = malloc(bytes)) {
            result(op, bytes, discard);
            SecureZeroMemory(discard, bytes);
            free(discard);
        }
    }
    free(op);
}

static void shutdown_account() {
    if (registration.token)
        XUserUnregisterForChangeEvent(registration, true);
    if (user)
        XUserCloseHandle(user);
    user = nullptr;
    XGameRuntimeUninitialize();
}

extern "C" __declspec(dllexport) HRESULT sludge_account_sign_in(u32 expected, HostAccount* account,
                                                               usize size, AccountChange change) {
    if (!expected || !account || size != sizeof(HostAccount) || !change)
        return E_INVALIDARG;
    HRESULT hr = XGameRuntimeInitialize();
    if (FAILED(hr))
        return hr;
    u32 actual = 0;
    hr = XGameGetXboxTitleId(&actual);
    if (SUCCEEDED(hr) && actual != expected)
        hr = E_ACCESSDENIED;
    // Only the runtime can authenticate the host application. Never supply guest configuration
    // to the host runtime or ask the user to sign in under an unrelated application identity.
    XAsyncBlock add = {};
    if (SUCCEEDED(hr))
        hr = XUserAddAsync(XUserAddOptions::None, &add);
    if (SUCCEEDED(hr))
        hr = XAsyncGetStatus(&add, true);
    if (SUCCEEDED(hr))
        hr = XUserAddResult(&add, &user);
    u64 id = 0;
    if (SUCCEEDED(hr))
        hr = XUserGetId(user, &id);
    if (SUCCEEDED(hr))
        hr = XUserGetLocalId(user, &local_id);
    if (SUCCEEDED(hr)) {
        user_changed = change;
        hr = XUserRegisterForChangeEvent(nullptr, nullptr, changed, &registration);
    }
    if (FAILED(hr) || !id) {
        shutdown_account();
        return FAILED(hr) ? hr : E_ACCESSDENIED;
    }
    *account = {
        id,
        [](u32* out) { return XUserGetState(user, (XUserState*)out); },
        [](u32* out) { return XUserGetAgeGroup(user, (XUserAgeGroup*)out); },
        [](bool* out) { return XUserGetIsGuest(user, out); },
        [](u32 part, usize cap, char* buf, usize* used) {
            return XUserGetGamertag(user, (XUserGamertagComponent)part, cap, buf, used);
        },
        [](u32 flags, u32 privilege, bool* has, u32* reason) {
            return XUserCheckPrivilege(user, (XUserPrivilegeOptions)flags, (XUserPrivilege)privilege, has,
                                       (XUserPrivilegeDenyReason*)reason);
        },
        [](void* hint) {
            static_assert(sizeof(XNetworkingConnectivityHint) == 16);
            return XNetworkingGetConnectivityHint((XNetworkingConnectivityHint*)hint);
        },
        start, result, [](AccountOperation* op) { XAsyncCancel(&op->async); }, release, shutdown_account,
    };
    return S_OK;
}
