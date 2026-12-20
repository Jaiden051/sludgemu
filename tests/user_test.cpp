// XUser for a session with no Xbox network identity (hle/xgameruntime/user): the local user is found
// by its id, the handle an async add hands out can be closed, and the account-only calls report their
// failure through the operation's queue rather than inventing a token or an entitlement. Everything
// goes through the runtime's ABI tables, on a manual task queue, so what runs is the production code.

#include "hle/xgameruntime/async.h"
#include "hle/xgameruntime/user.h"
#include "runtime_test.h"
#include "test.h"

extern const RuntimeApi g_runtime_api_XUser;

#define E_GAMEUSER_USER_NOT_FOUND     ((HRESULT)0x89245104L)
#define E_GAMEUSER_FAILED_TO_RESOLVE  ((HRESULT)0x89245107L)
#define E_GAMEUSER_FAILED_TO_GET_TOKEN ((HRESULT)0x89245111L)

#define UNKNOWN_XUID 0x0009000000000002ull

typedef HRESULT(WINAPI* FnAsyncStatus)(RuntimeSelf, XAsyncBlock*, bool);
typedef void(WINAPI* FnAsyncCancel)(RuntimeSelf, XAsyncBlock*);
typedef HRESULT(WINAPI* FnAsyncResultSize)(RuntimeSelf, XAsyncBlock*, usize*);
typedef void(WINAPI* FnCloseHandle)(RuntimeSelf, void*);
typedef HRESULT(WINAPI* FnGetId)(RuntimeSelf, void*, u64*);
typedef HRESULT(WINAPI* FnFindUserById)(RuntimeSelf, u64, void**);
typedef HRESULT(WINAPI* FnCheckPrivilege)(RuntimeSelf, void*, u32, u32, bool*, u32*);
typedef HRESULT(WINAPI* FnResolvePrivilege)(RuntimeSelf, void*, u32, u32, XAsyncBlock*);
typedef HRESULT(WINAPI* FnResolveResult)(RuntimeSelf, XAsyncBlock*);
typedef HRESULT(WINAPI* FnAddById)(RuntimeSelf, u64, XAsyncBlock*);
typedef HRESULT(WINAPI* FnAddByIdResult)(RuntimeSelf, XAsyncBlock*, void**);

template <typename Char> struct TokenHeader {
    const Char* name;
    const Char* value;
};

template <typename Char>
using FnTokenAsync = HRESULT(WINAPI*)(RuntimeSelf, void*, u32, const Char*, const Char*, usize,
                                      const TokenHeader<Char>*, usize, const void*, XAsyncBlock*);
template <typename Char>
using FnTokenResult = HRESULT(WINAPI*)(RuntimeSelf, XAsyncBlock*, usize, void*, void**, usize*);

template <typename Fn> static Fn xuser(u16 slot) {
    return runtime_method<Fn>(g_runtime_api_XUser, slot);
}

static void run_port(TaskQueue* queue, TaskPortId port) {
    CHECK(xtask_queue<FnQueueDispatch>(16)(nullptr, queue, port, 0));
}

static int g_completions;
static void CALLBACK on_complete(XAsyncBlock*) {
    g_completions++;
}

// The id the local user reports, and a handle to it that can be closed again.
static void test_find_user() {
    FnFindUserById find = xuser<FnFindUserById>(12);
    FnGetId get_id = xuser<FnGetId>(11);
    FnCloseHandle close = xuser<FnCloseHandle>(4);

    void* user = nullptr;
    CHECK(find(nullptr, LOCAL_USER_XUID, &user) == S_OK);
    CHECK(user != nullptr);
    u64 id = 0;
    CHECK(get_id(nullptr, user, &id) == S_OK);
    CHECK(id == LOCAL_USER_XUID);
    close(nullptr, user);

    // Another account is not signed in here: no handle is handed out for it.
    void* untouched = (void*)1;
    CHECK(find(nullptr, UNKNOWN_XUID, &untouched) == E_GAMEUSER_USER_NOT_FOUND);
    CHECK(untouched == (void*)1);
    CHECK(find(nullptr, LOCAL_USER_XUID, nullptr) == E_INVALIDARG);
}

// Adding by id follows the invite: the local id yields a handle; any other id fails asynchronously.
static void test_add_by_id(TaskQueue* queue) {
    FnAddById start = xuser<FnAddById>(37);
    FnAddByIdResult result = xuser<FnAddByIdResult>(38);
    FnCloseHandle close = xuser<FnCloseHandle>(4);
    FnAsyncStatus status = xtask_queue<FnAsyncStatus>(3);

    XAsyncBlock block = {};
    block.queue = queue;

    CHECK(start(nullptr, LOCAL_USER_XUID, &block) == S_OK);
    CHECK(status(nullptr, &block, false) == E_PENDING);
    run_port(queue, TASK_PORT_WORK);
    CHECK(status(nullptr, &block, false) == S_OK);
    void* user = nullptr;
    CHECK(result(nullptr, &block, &user) == S_OK);
    CHECK(user != nullptr);
    close(nullptr, user);

    // Reusing the block for an unknown id: the operation starts, then reports the user is missing.
    CHECK(start(nullptr, UNKNOWN_XUID, &block) == S_OK);
    CHECK(status(nullptr, &block, false) == E_PENDING);
    run_port(queue, TASK_PORT_WORK);
    CHECK(status(nullptr, &block, false) == E_GAMEUSER_USER_NOT_FOUND);
    user = (void*)1;
    CHECK(result(nullptr, &block, &user) == E_GAMEUSER_USER_NOT_FOUND);
    CHECK(!user);
    CHECK(result(nullptr, &block, nullptr) == E_INVALIDARG);
}

// Privileges belong to the network account: none can be granted, and the UI that would ask cannot
// resolve one either.
static void test_privileges(TaskQueue* queue) {
    FnFindUserById find = xuser<FnFindUserById>(12);
    FnCheckPrivilege check = xuser<FnCheckPrivilege>(20);
    FnResolvePrivilege resolve = xuser<FnResolvePrivilege>(21);
    FnResolveResult resolve_result = xuser<FnResolveResult>(22);
    FnCloseHandle close = xuser<FnCloseHandle>(4);
    FnAsyncStatus status = xtask_queue<FnAsyncStatus>(3);

    void* user = nullptr;
    CHECK(find(nullptr, LOCAL_USER_XUID, &user) == S_OK);

    bool has = true;
    u32 reason = 0;
    CHECK(check(nullptr, user, 0, 254, &has, &reason) == HRESULT_FROM_WIN32(ERROR_NETWORK_UNREACHABLE));
    CHECK(!has);
    CHECK(reason == 0xffffffffu); // Unknown: no identity, so no decision either way
    CHECK(check(nullptr, nullptr, 0, 254, &has, &reason) == E_INVALIDARG); // needs a user or AllUsers

    XAsyncBlock block = {};
    block.queue = queue;
    CHECK(resolve(nullptr, user, 0, 254, &block) == S_OK);
    CHECK(status(nullptr, &block, false) == E_PENDING);
    run_port(queue, TASK_PORT_WORK);
    CHECK(status(nullptr, &block, false) == E_GAMEUSER_FAILED_TO_RESOLVE);
    CHECK(resolve_result(nullptr, &block) == E_GAMEUSER_FAILED_TO_RESOLVE);
    close(nullptr, user);
}

// A token request is validated before it starts, then fails through its queue: there is no network
// credential behind the local profile.
template <typename Char>
static void test_token(u16 async_slot, u16 size_slot, u16 result_slot, TaskQueue* queue,
                       const Char* method_name, const Char* url) {
    FnTokenAsync<Char> start = xuser<FnTokenAsync<Char>>(async_slot);
    FnAsyncResultSize result_size = xuser<FnAsyncResultSize>(size_slot);
    FnTokenResult<Char> get_result = xuser<FnTokenResult<Char>>(result_slot);
    FnAsyncStatus status = xtask_queue<FnAsyncStatus>(3);
    FnAsyncCancel cancel = xtask_queue<FnAsyncCancel>(5);

    FnFindUserById find = xuser<FnFindUserById>(12);
    FnCloseHandle close = xuser<FnCloseHandle>(4);
    void* user = nullptr;
    CHECK(find(nullptr, LOCAL_USER_XUID, &user) == S_OK);

    TokenHeader<Char> header = {method_name, url};
    XAsyncBlock block = {};
    block.queue = queue;
    block.callback = on_complete;

    using Picture = HRESULT(WINAPI*)(RuntimeSelf, void*, u32, XAsyncBlock*);
    using Resolve = HRESULT(WINAPI*)(RuntimeSelf, void*, const Char*, XAsyncBlock*);
    CHECK(xuser<Picture>(16)(nullptr, user, 4, &block) == E_INVALIDARG);
    CHECK(xuser<Picture>(16)(nullptr, user, 0, &block) == HRESULT_FROM_WIN32(ERROR_NOT_FOUND));
    CHECK(xuser<Resolve>(sizeof(Char) == 1 ? 29 : 31)(nullptr, user, url, &block) ==
          HRESULT_FROM_WIN32(ERROR_NETWORK_UNREACHABLE));

    // Requests that can't be described are refused before the operation starts.
    CHECK(start(nullptr, user, 0, method_name, url, 1, nullptr, 0, nullptr, &block) == E_INVALIDARG);
    CHECK(start(nullptr, user, 0, method_name, url, 0, nullptr, 1, nullptr, &block) == E_INVALIDARG);

    g_completions = 0;
    CHECK(start(nullptr, user, 0, method_name, url, 1, &header, 0, nullptr, &block) == S_OK);
    CHECK(status(nullptr, &block, false) == E_PENDING);
    run_port(queue, TASK_PORT_WORK);
    CHECK(status(nullptr, &block, false) == E_GAMEUSER_FAILED_TO_GET_TOKEN);

    usize size = 123;
    CHECK(result_size(nullptr, &block, &size) == E_GAMEUSER_FAILED_TO_GET_TOKEN);
    CHECK(size == 0);
    u8 buffer[128];
    void* data = (void*)1;
    usize used = 123;
    CHECK(get_result(nullptr, &block, sizeof(buffer), buffer, &data, &used) ==
          E_GAMEUSER_FAILED_TO_GET_TOKEN);
    CHECK(!data);
    CHECK(used == 0);
    CHECK(g_completions == 0); // the completion waits on its port
    run_port(queue, TASK_PORT_COMPLETION);
    CHECK(g_completions == 1);

    // Canceled before its work runs, then the same block serves the next request.
    g_completions = 0;
    CHECK(start(nullptr, user, 0, method_name, url, 0, nullptr, 0, nullptr, &block) == S_OK);
    CHECK(status(nullptr, &block, false) == E_PENDING);
    cancel(nullptr, &block);
    CHECK(status(nullptr, &block, false) == E_ABORT);
    run_port(queue, TASK_PORT_WORK); // the queued work still runs and finds the operation complete
    CHECK(g_completions == 0);
    run_port(queue, TASK_PORT_COMPLETION);
    CHECK(g_completions == 1);

    CHECK(start(nullptr, user, 0, method_name, url, 0, nullptr, 0, nullptr, &block) == S_OK);
    run_port(queue, TASK_PORT_WORK);
    CHECK(status(nullptr, &block, false) == E_GAMEUSER_FAILED_TO_GET_TOKEN);
    run_port(queue, TASK_PORT_COMPLETION);
    CHECK(g_completions == 2);
    close(nullptr, user);
}

using Change = void CALLBACK(void*, u64, u32);
using Subscribe = HRESULT(WINAPI*)(RuntimeSelf, TaskQueue*, void*, Change*, u64*);
using Unsubscribe = bool(WINAPI*)(RuntimeSelf, u64, bool);

struct Listener {
    u64 token;
    u32 received;
};

static void CALLBACK on_change(void* context, u64 local_id, u32 event) {
    auto* listener = (Listener*)context;
    CHECK(local_id == 1);
    listener->received = event;
    CHECK(!xuser<Unsubscribe>(34)(nullptr, listener->token, false));
}

static void test_user_events(TaskQueue* queue) {
    Listener first = {}, removed = {};
    auto subscribe = xuser<Subscribe>(33);
    auto unsubscribe = xuser<Unsubscribe>(34);
    CHECK(subscribe(nullptr, queue, &first, on_change, &first.token) == S_OK);
    CHECK(subscribe(nullptr, queue, &removed, on_change, &removed.token) == S_OK);
    xuser_notify_change(3); // gamertag
    CHECK(!first.received && !removed.received);
    CHECK(unsubscribe(nullptr, removed.token, true));
    run_port(queue, TASK_PORT_COMPLETION);
    run_port(queue, TASK_PORT_COMPLETION);
    CHECK(first.received == 3 && !removed.received);
    CHECK(unsubscribe(nullptr, first.token, false));
    xuser_notify_change(2);
    CHECK(!xtask_queue<FnQueueDispatch>(16)(nullptr, queue, TASK_PORT_COMPLETION, 0));
}

static void test_offline_fallback() {
    // Invalid IDs must fail before loading a provider. No sign-in UI in automated tests.
    const wchar_t* missing = L"Z:\\<invalid>\\missing";
    CHECK(xuser_sign_in(missing, "") == E_INVALIDARG);
    CHECK(xuser_sign_in(missing, "0") == E_INVALIDARG);
    CHECK(xuser_sign_in(missing, "1234junk") == E_INVALIDARG);
    CHECK(xuser_sign_in(missing, "100000000") == E_INVALIDARG);
    HRESULT hr = xuser_sign_in(missing, "0x1234ABCD");
    CHECK(FAILED(hr) && hr != E_INVALIDARG);
    CHECK(xuser_session_id() == LOCAL_USER_XUID);
}

void test_user() {
    FnQueueCreate create = xtask_queue<FnQueueCreate>(12);
    FnQueueClose close_queue = xtask_queue<FnQueueClose>(17);

    TaskQueue* queue = nullptr;
    CHECK(create(nullptr, TASK_DISPATCH_MANUAL, TASK_DISPATCH_MANUAL, &queue) == S_OK);
    if (!queue)
        return;

    test_offline_fallback();
    test_user_events(queue);
    test_find_user();
    test_add_by_id(queue);
    test_privileges(queue);
    test_token<char>(23, 24, 25, queue, "GET", "https://example.invalid/");
    test_token<wchar_t>(26, 27, 28, queue, L"GET", L"https://example.invalid/");

    close_queue(nullptr, queue);
}
