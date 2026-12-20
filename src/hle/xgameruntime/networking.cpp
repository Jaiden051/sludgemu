// Endpoint policy and certificate verification belong to the authorized host title, not
// to the browser account. Never substitute the launcher's own service policy.
#include "hle/xgameruntime/async.h"
#include "hle/xgameruntime/user.h"

template <typename Char>
static HRESULT WINAPI query_security(RuntimeSelf, const Char* url, XAsyncBlock* block) {
    if (!url || !*url || !block)
        return E_INVALIDARG;
    if (!g_account.native_session())
        return HRESULT_FROM_WIN32(ERROR_NETWORK_UNREACHABLE);
    auto call = sizeof(Char) == 1 ? AccountCall::Security : AccountCall::SecurityWide;
    return async_begin_account(block, (void*)&query_security<Char>, {call, 0, 0, nullptr, url});
}

template <typename Char>
static HRESULT WINAPI security_result(RuntimeSelf, XAsyncBlock* block, usize size, usize* used,
                                      u8* buffer, void** info) {
    return async_account_result(block, (void*)&query_security<Char>, size, buffer, used, info);
}

static HRESULT WINAPI verify_certificate(RuntimeSelf, void* request, const void* info) {
    if (!request || !info)
        return E_INVALIDARG;
    if (!g_account.native_session())
        return HRESULT_FROM_WIN32(ERROR_NETWORK_UNREACHABLE);
    return g_account.native.verify_certificate(request, info);
}

static HRESULT WINAPI get_connectivity(RuntimeSelf, NetworkHint* hint) {
    if (!hint)
        return E_INVALIDARG;
    if (g_account.native_session())
        return g_account.native.connectivity(hint);
    *hint = offline_hint;
    return S_OK;
}

static HRESULT WINAPI watch_connectivity(RuntimeSelf, TaskQueue* queue, void* context,
                                         NetworkChanged* callback, u64* token) {
    return network_subscribe(queue, context, callback, token);
}

static bool WINAPI unwatch_connectivity(RuntimeSelf, u64 token, bool wait) {
    return network_unsubscribe(token, wait);
}

static const GUID k_XNetworking_provider = {
    0x37e56907, 0x2f10, 0x41e8, {0xb7, 0x2f, 0x36, 0xed, 0xb1, 0x85, 0x33, 0x1a}};
static const GUID k_XNetworking_iids[] = {
    k_XNetworking_provider, // base interface, through the connectivity methods
    {0xbf2346b2, 0x39af, 0x4658, {0xb5, 0xea, 0x44, 0x71, 0x3c, 0x7e, 0x83, 0xb3}},
};
static const RuntimeMethod k_XNetworking_methods[] = {
    {3, "XNetworkingQueryPreferredLocalUdpMultiplayerPort", nullptr},
    {4, "XNetworkingQueryPreferredLocalUdpMultiplayerPortAsync", nullptr},
    {5, "XNetworkingQueryPreferredLocalUdpMultiplayerPortAsyncResult", nullptr},
    {6, "XNetworkingRegisterPreferredLocalUdpMultiplayerPortChanged", nullptr},
    {7, "XNetworkingUnregisterPreferredLocalUdpMultiplayerPortChanged", nullptr},
    {8, "XNetworkingQuerySecurityInformationForUrlAsync", (void*)&query_security<char>},
    {9, "XNetworkingQuerySecurityInformationForUrlAsyncResultSize", (void*)&XAsyncGetResultSize},
    {10, "XNetworkingQuerySecurityInformationForUrlAsyncResult", (void*)&security_result<char>},
    {11, "XNetworkingQuerySecurityInformationForUrlUtf16Async", (void*)&query_security<wchar_t>},
    {12, "XNetworkingQuerySecurityInformationForUrlUtf16AsyncResultSize", (void*)&XAsyncGetResultSize},
    {13, "XNetworkingQuerySecurityInformationForUrlUtf16AsyncResult", (void*)&security_result<wchar_t>},
    {14, "XNetworkingVerifyServerCertificate", (void*)&verify_certificate},
    {15, "XNetworkingGetConnectivityHint", (void*)&get_connectivity},
    {16, "XNetworkingRegisterConnectivityHintChanged", (void*)&watch_connectivity},
    {17, "XNetworkingUnregisterConnectivityHintChanged", (void*)&unwatch_connectivity},
    {18, "XNetworkingQueryConfigurationSetting", nullptr},
    {19, "XNetworkingSetConfigurationSetting", nullptr},
    {20, "XNetworkingQueryStatistics", nullptr},
};
extern const RuntimeApi g_runtime_api_XNetworking =
    RUNTIME_API("XNetworking", &k_XNetworking_provider, k_XNetworking_iids, k_XNetworking_methods);
