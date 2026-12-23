// The console's additions to Windows' list of audio devices (MMDevAPI.dll).

#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <ksmedia.h>
#include <wrl/client.h>

#include "common/log.h"
#include "core/title.h"
#include "hle/kernel/overrides.h"

using Microsoft::WRL::ComPtr;

// The first system layer's IAudioClient2: from slot 17 on its methods are the console's own.
struct XboxAudioClient : public IAudioClient {
    virtual HRESULT STDMETHODCALLTYPE IsOffloadCapable(AUDIO_STREAM_CATEGORY category, BOOL* capable) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetClientProperties(const AudioClientProperties* properties) = 0;
    virtual HRESULT STDMETHODCALLTYPE ExcludeFromGameDVRCapture() = 0;
    virtual HRESULT STDMETHODCALLTYPE Unknown18() = 0;
    virtual HRESULT STDMETHODCALLTYPE RegisterXboxVolumeNotificationCallback(IUnknown* callback) = 0;
};

struct AudioClient final : XboxAudioClient {
    volatile LONG m_refs = 1;
    ComPtr<IAudioClient2> m_host;
    bool m_needs_event = false;
    HANDLE m_event = nullptr;

    ~AudioClient() {
        if (m_event)
            CloseHandle(m_event);
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (iid != __uuidof(IUnknown) && iid != __uuidof(IAudioClient) && iid != __uuidof(IAudioClient2))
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

    // The console mixes shared streams of any layout for whatever is connected; Windows only does when
    // asked to convert. It also wants to be told where more than two channels go: the console's order.
    HRESULT STDMETHODCALLTYPE Initialize(AUDCLNT_SHAREMODE mode, DWORD flags, REFERENCE_TIME duration,
                                         REFERENCE_TIME period, const WAVEFORMATEX* format,
                                         LPCGUID session) override {
        if (mode != AUDCLNT_SHAREMODE_SHARED || !format)
            return m_host->Initialize(mode, flags, duration, period, format, session);
        WAVEFORMATEXTENSIBLE layout = {};
        if (format->wFormatTag != WAVE_FORMAT_EXTENSIBLE &&
            (format->nChannels == 6 || format->nChannels == 8)) {
            layout.Format = *format;
            layout.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
            layout.Format.cbSize = sizeof(layout) - sizeof(WAVEFORMATEX);
            layout.Samples.wValidBitsPerSample = format->wBitsPerSample;
            layout.dwChannelMask =
                format->nChannels == 8 ? KSAUDIO_SPEAKER_7POINT1_SURROUND : KSAUDIO_SPEAKER_5POINT1;
            layout.SubFormat = format->wFormatTag == WAVE_FORMAT_IEEE_FLOAT ? KSDATAFORMAT_SUBTYPE_IEEE_FLOAT
                                                                            : KSDATAFORMAT_SUBTYPE_PCM;
            format = &layout.Format;
        }
        m_needs_event = flags & AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
        flags |= AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
        return m_host->Initialize(mode, flags, duration, period, format, session);
    }
    HRESULT STDMETHODCALLTYPE GetBufferSize(UINT32* frames) override { return m_host->GetBufferSize(frames); }
    HRESULT STDMETHODCALLTYPE GetStreamLatency(REFERENCE_TIME* latency) override {
        return m_host->GetStreamLatency(latency);
    }
    HRESULT STDMETHODCALLTYPE GetCurrentPadding(UINT32* frames) override {
        return m_host->GetCurrentPadding(frames);
    }
    HRESULT STDMETHODCALLTYPE IsFormatSupported(AUDCLNT_SHAREMODE mode, const WAVEFORMATEX* format,
                                                WAVEFORMATEX** closest) override {
        return m_host->IsFormatSupported(mode, format, closest);
    }
    HRESULT STDMETHODCALLTYPE GetMixFormat(WAVEFORMATEX** format) override {
        return m_host->GetMixFormat(format);
    }
    HRESULT STDMETHODCALLTYPE GetDevicePeriod(REFERENCE_TIME* normal, REFERENCE_TIME* minimum) override {
        return m_host->GetDevicePeriod(normal, minimum);
    }
    // The console starts an event-driven stream whose title never gave it an event, Windows refuses to.
    HRESULT STDMETHODCALLTYPE Start() override {
        if (m_needs_event) {
            m_event = CreateEventW(nullptr, false, false, nullptr);
            HRESULT hr = SetEventHandle(m_event);
            if (FAILED(hr))
                return hr;
        }
        return m_host->Start();
    }
    HRESULT STDMETHODCALLTYPE Stop() override { return m_host->Stop(); }
    HRESULT STDMETHODCALLTYPE Reset() override { return m_host->Reset(); }
    HRESULT STDMETHODCALLTYPE SetEventHandle(HANDLE event) override {
        HRESULT hr = m_host->SetEventHandle(event);
        if (SUCCEEDED(hr))
            m_needs_event = false;
        return hr;
    }
    HRESULT STDMETHODCALLTYPE GetService(REFIID iid, void** out) override {
        return m_host->GetService(iid, out);
    }
    HRESULT STDMETHODCALLTYPE IsOffloadCapable(AUDIO_STREAM_CATEGORY category, BOOL* capable) override {
        return m_host->IsOffloadCapable(category, capable);
    }
    HRESULT STDMETHODCALLTYPE SetClientProperties(const AudioClientProperties* properties) override {
        return m_host->SetClientProperties(properties);
    }
    // The console's own recordings don't exist here, and nor does its volume bar for games.
    HRESULT STDMETHODCALLTYPE ExcludeFromGameDVRCapture() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE Unknown18() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE RegisterXboxVolumeNotificationCallback(IUnknown*) override { return S_OK; }
};

struct Device final : IMMDevice {
    volatile LONG m_refs = 1;
    ComPtr<IMMDevice> m_host;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (iid != __uuidof(IUnknown) && iid != __uuidof(IMMDevice))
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
    HRESULT STDMETHODCALLTYPE Activate(REFIID iid, DWORD context, PROPVARIANT* params, void** out) override {
        if (iid != __uuidof(IAudioClient) && iid != __uuidof(IAudioClient2))
            return m_host->Activate(iid, context, params, out);
        *out = nullptr;
        ComPtr<IAudioClient2> host;
        HRESULT hr = m_host->Activate(__uuidof(IAudioClient2), context, params, &host);
        if (FAILED(hr))
            return hr;
        AudioClient* client = new AudioClient();
        client->m_host = host;
        *out = client;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OpenPropertyStore(DWORD access, IPropertyStore** out) override {
        return m_host->OpenPropertyStore(access, out);
    }
    HRESULT STDMETHODCALLTYPE GetId(LPWSTR* id) override { return m_host->GetId(id); }
    HRESULT STDMETHODCALLTYPE GetState(DWORD* state) override { return m_host->GetState(state); }
};

// Later system layers have Windows' own audio client.
// shortcut: devices from EnumAudioEndpoints stay the host's, wrap them when a title opens one.
static HRESULT title_device(HRESULT hr, IMMDevice** device) {
    if (FAILED(hr) || !g_title.kernelx)
        return hr;
    Device* wrapped = new Device();
    wrapped->m_host.Attach(*device);
    *device = wrapped;
    return hr;
}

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
        return title_device(m_host->GetDefaultAudioEndpoint(flow, role, out), out);
    }
    HRESULT STDMETHODCALLTYPE GetDevice(LPCWSTR id, IMMDevice** out) override {
        return title_device(m_host->GetDevice(id, out), out);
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
