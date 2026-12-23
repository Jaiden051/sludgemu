// The console's additions to Windows' list of audio devices (MMDevAPI.dll).

#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <wrl/client.h>

#include "common/log.h"
#include "hle/kernel/overrides.h"

using Microsoft::WRL::ComPtr;

// Channels of the HDMI and of the optical output, now and whenever they change.
MIDL_INTERFACE("8b557adc-555e-47a0-b223-43477e481dad")
XboxDeviceEnumerator : public IMMDeviceEnumerator {
    virtual HRESULT STDMETHODCALLTYPE GetOutputChannels(UINT32 * hdmi, UINT32 * optical) = 0;
    virtual HRESULT STDMETHODCALLTYPE RegisterOutputCallback(IUnknown * callback) = 0;
    virtual HRESULT STDMETHODCALLTYPE UnregisterOutputCallback(IUnknown * callback) = 0;
};

struct DeviceEnumerator final : XboxDeviceEnumerator {
    volatile LONG m_refs = 1;
    ComPtr<IMMDeviceEnumerator> m_host;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (iid != __uuidof(IUnknown) && iid != __uuidof(IMMDeviceEnumerator) &&
            iid != __uuidof(XboxDeviceEnumerator))
            return m_host->QueryInterface(iid, out);
        AddRef();
        *out = this;
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&m_refs); }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG refs = (ULONG)InterlockedDecrement(&m_refs);
        if (!refs)
            delete this;
        return refs;
    }
    HRESULT STDMETHODCALLTYPE EnumAudioEndpoints(EDataFlow flow, DWORD states,
                                                 IMMDeviceCollection** out) override {
        return m_host->EnumAudioEndpoints(flow, states, out);
    }
    HRESULT STDMETHODCALLTYPE GetDefaultAudioEndpoint(EDataFlow flow, ERole role, IMMDevice** out) override {
        return m_host->GetDefaultAudioEndpoint(flow, role, out);
    }
    HRESULT STDMETHODCALLTYPE GetDevice(LPCWSTR id, IMMDevice** out) override {
        return m_host->GetDevice(id, out);
    }
    HRESULT STDMETHODCALLTYPE RegisterEndpointNotificationCallback(IMMNotificationClient* client) override {
        return m_host->RegisterEndpointNotificationCallback(client);
    }
    HRESULT STDMETHODCALLTYPE UnregisterEndpointNotificationCallback(IMMNotificationClient* client) override {
        return m_host->UnregisterEndpointNotificationCallback(client);
    }

    // Both are the host's default output: sound goes there whichever one the title picks.
    HRESULT STDMETHODCALLTYPE GetOutputChannels(UINT32* hdmi, UINT32* optical) override {
        *hdmi = *optical = 2;
        ComPtr<IMMDevice> device;
        ComPtr<IAudioClient> client;
        WAVEFORMATEX* format = nullptr;
        if (SUCCEEDED(m_host->GetDefaultAudioEndpoint(eRender, eConsole, &device)) &&
            SUCCEEDED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &client)) &&
            SUCCEEDED(client->GetMixFormat(&format))) {
            *hdmi = *optical = format->nChannels;
            CoTaskMemFree(format);
        }
        LOG_I("audio", "output has %u channels", *hdmi);
        return S_OK;
    }
    // shortcut: changes aren't reported, add it when switching outputs while playing matters.
    HRESULT STDMETHODCALLTYPE RegisterOutputCallback(IUnknown*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE UnregisterOutputCallback(IUnknown*) override { return S_OK; }
};

static HRESULT WINAPI hk_CoCreateInstance(REFCLSID clsid, IUnknown* outer, DWORD context, REFIID iid,
                                          void** out) {
    if (clsid != __uuidof(MMDeviceEnumerator) || outer)
        return CoCreateInstance(clsid, outer, context, iid, out);
    *out = nullptr;
    ComPtr<IMMDeviceEnumerator> host;
    HRESULT hr = CoCreateInstance(clsid, nullptr, context, IID_PPV_ARGS(&host));
    if (FAILED(hr))
        return hr;
    DeviceEnumerator* devices = new DeviceEnumerator();
    devices->m_host = host;
    hr = devices->QueryInterface(iid, out);
    devices->Release();
    return hr;
}

// The console's cores for the audio threads. The host's scheduler places its own. Returns the mask before, 0
// only on failure.
static DWORD_PTR WINAPI SetWasapiThreadAffinityMask(DWORD_PTR mask) {
    static volatile long long s_mask;
    DWORD_PTR before = (DWORD_PTR)InterlockedExchange64(&s_mask, (long long)mask), system;
    if (!before)
        GetProcessAffinityMask(GetCurrentProcess(), &before, &system);
    return before;
}

const HleExport g_audio_overrides[] = {
    HLE_EXPORT(SetWasapiThreadAffinityMask),
    HLE_EXPORT_AS(hk_CoCreateInstance, "CoCreateInstance"),
};
const u32 g_audio_override_count = ARRAY_COUNT(g_audio_overrides);
