// Windows.Networking.Connectivity.NetworkInformation: the host's, but for titles that run an earlier
// console's software. Their network code sends and gets raw packets by a driver of the console's. There's
// none here, so they are offline.

#include "hle/winrt/winrt.h"

#include <windows.networking.connectivity.h>

#include "core/title.h"

using namespace ABI::Windows::Foundation;
using namespace ABI::Windows::Foundation::Collections;
using namespace ABI::Windows::Networking;
using namespace ABI::Windows::Networking::Connectivity;

struct NetworkStatics : WinRtObject<INetworkInformationStatics> {
    NetworkStatics() : WinRtObject(RuntimeClass_Windows_Networking_Connectivity_NetworkInformation) {}
    HRESULT STDMETHODCALLTYPE GetConnectionProfiles(IVectorView<ConnectionProfile*>**) override {
        return WINRT_NOT_IMPLEMENTED();
    }
    HRESULT STDMETHODCALLTYPE GetInternetConnectionProfile(IConnectionProfile** profile) override {
        *profile = nullptr;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetLanIdentifiers(IVectorView<LanIdentifier*>**) override {
        return WINRT_NOT_IMPLEMENTED();
    }
    HRESULT STDMETHODCALLTYPE GetHostNames(IVectorView<HostName*>**) override {
        return WINRT_NOT_IMPLEMENTED();
    }
    HRESULT STDMETHODCALLTYPE GetProxyConfigurationAsync(IUriRuntimeClass*,
                                                         IAsyncOperation<ProxyConfiguration*>**) override {
        return WINRT_NOT_IMPLEMENTED();
    }
    HRESULT STDMETHODCALLTYPE GetSortedEndpointPairs(IIterable<EndpointPair*>*, HostNameSortOptions,
                                                     IVectorView<EndpointPair*>**) override {
        return WINRT_NOT_IMPLEMENTED();
    }
    HRESULT STDMETHODCALLTYPE add_NetworkStatusChanged(INetworkStatusChangedEventHandler*,
                                                       EventRegistrationToken* token) override {
        token->value = 1; // it never changes
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE remove_NetworkStatusChanged(EventRegistrationToken) override { return S_OK; }
};

static IInspectable* network_statics(REFIID iid) {
    static NetworkStatics s_statics;
    if (g_title.fission)
        return iid == __uuidof(INetworkInformationStatics) ? &s_statics : nullptr;
    IInspectable* host = nullptr;
    RoGetActivationFactory(Microsoft::WRL::Wrappers::HStringReference(
                               RuntimeClass_Windows_Networking_Connectivity_NetworkInformation)
                               .Get(),
                           iid, (void**)&host);
    return host;
}

const WinRtClass g_network_classes[] = {
    {RuntimeClass_Windows_Networking_Connectivity_NetworkInformation, network_statics, nullptr},
};
const u32 g_network_class_count = ARRAY_COUNT(g_network_classes);
