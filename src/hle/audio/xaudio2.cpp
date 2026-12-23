// XAudio2_9.dll: XMA2 source voices for Windows' XAudio2.
//
// The console's XAudio2 plays XMA2 data on the audio hardware; Windows' version is the same API
// without that format. Titles get a wrapper around the host engine whose XMA2 voices are host voices
// for 16-bit samples: each buffer is decoded (xma.cpp) when it is submitted. Everything else, voices
// of other formats included, is the host's own.

#include <windows.h>
#include <x3daudio.h>
#include <xapofx.h>
#include <xaudio2.h>
#include <xaudio2fx.h>

#include "common/log.h"
#include "hle/audio/apu.h"
#include "hle/audio/xma_decoder.h"
#include "hle/hle.h"

#define FORMAT_XMA2     0x166
#define MAX_BLOCK_BYTES (4095 * 2048) // what the hardware's packet counts can hold

// Missing from the headers.
extern "C" __declspec(dllimport) HRESULT WINAPI CreateAudioReverbV2_8(IUnknown** out);

#pragma pack(push, 1)
struct Xma2Format {
    WAVEFORMATEX wfx;
    u16 streams; // one per two channels
    u32 channel_mask;
    u32 samples_encoded;
    u32 block_bytes;
    u32 play_begin;
    u32 play_length;
    u32 loop_begin;
    u32 loop_length;
    u8 loop_count;
    u8 encoder_version;
    u16 block_count;
};
#pragma pack(pop)
static_assert(sizeof(Xma2Format) == sizeof(WAVEFORMATEX) + 34, "XMA2 format layout");

namespace {

// An XMA2 voice: the host voice, and its callback to free the samples of buffers that have played.
struct XmaVoice final : IXAudio2SourceVoice, IXAudio2VoiceCallback {
    // A submitted buffer, the host's context for it.
    struct Buffer {
        s16* samples; // nullptr: free
        void* context;
    };

    IXAudio2SourceVoice* host = nullptr;
    IXAudio2VoiceCallback* callback = nullptr; // the title's, may be null
    u32 channels = 0;
    u32 rate_index = 0;
    u32 block_bytes = 0;

    SRWLOCK submit_lock = SRWLOCK_INIT; // everything below, but for buffers being freed
    bool restart = true;                // the next buffer starts a new stream
    XmaDecoder* streams = nullptr;      // one per two channels
    Buffer buffers[XAUDIO2_MAX_QUEUED_BUFFERS] = {};
    u32 next_buffer = 0;

    // --- what XMA changes ---

    HRESULT STDMETHODCALLTYPE SubmitSourceBuffer(const XAUDIO2_BUFFER* buffer,
                                                 const XAUDIO2_BUFFER_WMA*) override {
        if (!buffer || !buffer->pAudioData)
            return XAUDIO2_E_INVALID_CALL;
        u32 frames = xma_buffer_frames(buffer->pAudioData, buffer->AudioBytes, block_bytes);
        u64 bytes = (u64)frames * XMA_FRAME_SAMPLES * channels * sizeof(s16);
        if (!frames || bytes > XAUDIO2_MAX_BUFFER_BYTES) {
            LOG_W("xaudio2", "XMA2 buffer of %u bytes: %u frames, refused", buffer->AudioBytes, frames);
            return XAUDIO2_E_INVALID_CALL;
        }
        s16* samples = (s16*)VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!samples)
            return E_OUTOFMEMORY;

        AcquireSRWLockExclusive(&submit_lock);
        // The host queues no more buffers than there are entries. Reuse starts with the oldest, so a
        // context from GetState stays valid long after its buffer ended.
        Buffer* entry = nullptr;
        for (u32 i = 0; i < ARRAY_COUNT(buffers) && !entry; i++) {
            Buffer* b = &buffers[next_buffer++ % ARRAY_COUNT(buffers)];
            if (!ReadPointerAcquire((void**)&b->samples))
                entry = b;
        }
        HRESULT hr = XAUDIO2_E_INVALID_CALL;
        if (entry) {
            if (restart) {
                for (u32 s = 0; s * 2 < channels; s++)
                    xma_decoder_reset(&streams[s], channels - s * 2 >= 2 ? 2 : 1, rate_index);
            }
            restart = (buffer->Flags & XAUDIO2_END_OF_STREAM) != 0;
            xma_decode_buffer(streams, channels, buffer->pAudioData, buffer->AudioBytes, block_bytes, frames,
                              samples);
            entry->samples = samples;
            entry->context = buffer->pContext;
            XAUDIO2_BUFFER decoded = *buffer;
            decoded.AudioBytes = (u32)bytes;
            decoded.pAudioData = (const BYTE*)samples;
            decoded.pContext = entry;
            hr = host->SubmitSourceBuffer(&decoded);
            if (FAILED(hr))
                entry->samples = nullptr;
        }
        ReleaseSRWLockExclusive(&submit_lock);
        if (FAILED(hr))
            VirtualFree(samples, 0, MEM_RELEASE);
        return hr;
    }

    HRESULT STDMETHODCALLTYPE FlushSourceBuffers() override {
        restart_stream();
        return host->FlushSourceBuffers();
    }
    HRESULT STDMETHODCALLTYPE Discontinuity() override {
        restart_stream();
        return host->Discontinuity();
    }
    void restart_stream() {
        AcquireSRWLockExclusive(&submit_lock);
        restart = true;
        ReleaseSRWLockExclusive(&submit_lock);
    }

    void STDMETHODCALLTYPE GetState(XAUDIO2_VOICE_STATE* state, UINT32 flags) override {
        host->GetState(state, flags);
        state->pCurrentBufferContext = title_context(state->pCurrentBufferContext);
    }

    void STDMETHODCALLTYPE DestroyVoice() override {
        host->DestroyVoice(); // no callbacks from here on, queued buffers included
        for (Buffer& b : buffers) {
            if (b.samples)
                VirtualFree(b.samples, 0, MEM_RELEASE);
        }
        delete[] streams;
        delete this;
    }

    static void* title_context(void* buffer) { return buffer ? ((Buffer*)buffer)->context : nullptr; }

    // --- callbacks ---

    void STDMETHODCALLTYPE OnBufferEnd(void* buffer) override {
        Buffer* b = (Buffer*)buffer;
        void* context = b->context;
        VirtualFree(b->samples, 0, MEM_RELEASE);
        WritePointerRelease((void**)&b->samples, nullptr); // free before the title submits its next one
        if (callback)
            callback->OnBufferEnd(context);
    }
    void STDMETHODCALLTYPE OnVoiceProcessingPassStart(UINT32 bytes) override {
        if (callback)
            callback->OnVoiceProcessingPassStart(bytes);
    }
    void STDMETHODCALLTYPE OnVoiceProcessingPassEnd() override {
        if (callback)
            callback->OnVoiceProcessingPassEnd();
    }
    void STDMETHODCALLTYPE OnStreamEnd() override {
        if (callback)
            callback->OnStreamEnd();
    }
    void STDMETHODCALLTYPE OnBufferStart(void* buffer) override {
        if (callback)
            callback->OnBufferStart(title_context(buffer));
    }
    void STDMETHODCALLTYPE OnLoopEnd(void* buffer) override {
        if (callback)
            callback->OnLoopEnd(title_context(buffer));
    }
    void STDMETHODCALLTYPE OnVoiceError(void* buffer, HRESULT error) override {
        if (callback)
            callback->OnVoiceError(title_context(buffer), error);
    }

    // --- passed on ---

    void STDMETHODCALLTYPE GetVoiceDetails(XAUDIO2_VOICE_DETAILS* details) override {
        host->GetVoiceDetails(details);
    }
    HRESULT STDMETHODCALLTYPE SetOutputVoices(const XAUDIO2_VOICE_SENDS* sends) override {
        return host->SetOutputVoices(sends);
    }
    HRESULT STDMETHODCALLTYPE SetEffectChain(const XAUDIO2_EFFECT_CHAIN* chain) override {
        return host->SetEffectChain(chain);
    }
    HRESULT STDMETHODCALLTYPE EnableEffect(UINT32 effect, UINT32 set) override {
        return host->EnableEffect(effect, set);
    }
    HRESULT STDMETHODCALLTYPE DisableEffect(UINT32 effect, UINT32 set) override {
        return host->DisableEffect(effect, set);
    }
    void STDMETHODCALLTYPE GetEffectState(UINT32 effect, BOOL* enabled) override {
        host->GetEffectState(effect, enabled);
    }
    HRESULT STDMETHODCALLTYPE SetEffectParameters(UINT32 effect, const void* parameters, UINT32 bytes,
                                                  UINT32 set) override {
        return host->SetEffectParameters(effect, parameters, bytes, set);
    }
    HRESULT STDMETHODCALLTYPE GetEffectParameters(UINT32 effect, void* parameters, UINT32 bytes) override {
        return host->GetEffectParameters(effect, parameters, bytes);
    }
    HRESULT STDMETHODCALLTYPE SetFilterParameters(const XAUDIO2_FILTER_PARAMETERS* parameters,
                                                  UINT32 set) override {
        return host->SetFilterParameters(parameters, set);
    }
    void STDMETHODCALLTYPE GetFilterParameters(XAUDIO2_FILTER_PARAMETERS* parameters) override {
        host->GetFilterParameters(parameters);
    }
    HRESULT STDMETHODCALLTYPE SetOutputFilterParameters(IXAudio2Voice* to,
                                                        const XAUDIO2_FILTER_PARAMETERS* parameters,
                                                        UINT32 set) override {
        return host->SetOutputFilterParameters(to, parameters, set);
    }
    void STDMETHODCALLTYPE GetOutputFilterParameters(IXAudio2Voice* to,
                                                     XAUDIO2_FILTER_PARAMETERS* parameters) override {
        host->GetOutputFilterParameters(to, parameters);
    }
    HRESULT STDMETHODCALLTYPE SetVolume(float volume, UINT32 set) override {
        return host->SetVolume(volume, set);
    }
    void STDMETHODCALLTYPE GetVolume(float* volume) override { host->GetVolume(volume); }
    HRESULT STDMETHODCALLTYPE SetChannelVolumes(UINT32 count, const float* volumes, UINT32 set) override {
        return host->SetChannelVolumes(count, volumes, set);
    }
    void STDMETHODCALLTYPE GetChannelVolumes(UINT32 count, float* volumes) override {
        host->GetChannelVolumes(count, volumes);
    }
    HRESULT STDMETHODCALLTYPE SetOutputMatrix(IXAudio2Voice* to, UINT32 sources, UINT32 destinations,
                                              const float* levels, UINT32 set) override {
        return host->SetOutputMatrix(to, sources, destinations, levels, set);
    }
    void STDMETHODCALLTYPE GetOutputMatrix(IXAudio2Voice* to, UINT32 sources, UINT32 destinations,
                                           float* levels) override {
        host->GetOutputMatrix(to, sources, destinations, levels);
    }
    HRESULT STDMETHODCALLTYPE Start(UINT32 flags, UINT32 set) override { return host->Start(flags, set); }
    HRESULT STDMETHODCALLTYPE Stop(UINT32 flags, UINT32 set) override { return host->Stop(flags, set); }
    HRESULT STDMETHODCALLTYPE ExitLoop(UINT32 set) override { return host->ExitLoop(set); }
    HRESULT STDMETHODCALLTYPE SetFrequencyRatio(float ratio, UINT32 set) override {
        return host->SetFrequencyRatio(ratio, set);
    }
    void STDMETHODCALLTYPE GetFrequencyRatio(float* ratio) override { host->GetFrequencyRatio(ratio); }
    HRESULT STDMETHODCALLTYPE SetSourceSampleRate(UINT32 rate) override {
        return host->SetSourceSampleRate(rate);
    }
};

struct Engine final : IXAudio2 {
    IXAudio2* host;
    volatile long refs = 1;

    explicit Engine(IXAudio2* engine) : host(engine) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (out && (iid == __uuidof(IUnknown) || iid == __uuidof(IXAudio2))) {
            AddRef();
            *out = this;
            return S_OK;
        }
        return host->QueryInterface(iid, out);
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&refs); }
    ULONG STDMETHODCALLTYPE Release() override {
        long left = InterlockedDecrement(&refs);
        if (!left) {
            host->Release();
            delete this;
        }
        return (ULONG)left;
    }

    HRESULT STDMETHODCALLTYPE CreateSourceVoice(IXAudio2SourceVoice** out, const WAVEFORMATEX* format,
                                                UINT32 flags, float max_ratio,
                                                IXAudio2VoiceCallback* callback,
                                                const XAUDIO2_VOICE_SENDS* sends,
                                                const XAUDIO2_EFFECT_CHAIN* effects) override {
        if (!out || !format || format->wFormatTag != FORMAT_XMA2)
            return host->CreateSourceVoice(out, format, flags, max_ratio, callback, sends, effects);
        *out = nullptr;
        const Xma2Format* xma = (const Xma2Format*)format;
        u32 channels = format->nChannels, rate = format->nSamplesPerSec;
        if (format->cbSize < sizeof(Xma2Format) - sizeof(WAVEFORMATEX) || !channels ||
            channels > XAUDIO2_MAX_AUDIO_CHANNELS || xma->streams != (channels + 1) / 2 ||
            !xma->block_bytes || xma->block_bytes % 2048 || xma->block_bytes > MAX_BLOCK_BYTES) {
            LOG_W("xaudio2", "XMA2 voice refused: %u channels in %u streams, blocks of %u bytes", channels,
                  xma->streams, xma->block_bytes);
            return XAUDIO2_E_INVALID_CALL;
        }
        xma_decoder_init();
        XmaVoice* voice = new XmaVoice;
        voice->callback = callback;
        voice->channels = channels;
        voice->rate_index = rate <= 24000 ? 0 : rate <= 32000 ? 1 : rate <= 44100 ? 2 : 3;
        voice->block_bytes = xma->block_bytes;
        voice->streams = new XmaDecoder[xma->streams];

        WAVEFORMATEXTENSIBLE pcm = {};
        pcm.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
        pcm.Format.nChannels = (WORD)channels;
        pcm.Format.nSamplesPerSec = rate;
        pcm.Format.wBitsPerSample = 16;
        pcm.Format.nBlockAlign = (WORD)(channels * sizeof(s16));
        pcm.Format.nAvgBytesPerSec = rate * pcm.Format.nBlockAlign;
        pcm.Format.cbSize = sizeof(pcm) - sizeof(WAVEFORMATEX);
        pcm.Samples.wValidBitsPerSample = 16;
        pcm.dwChannelMask = xma->channel_mask;
        pcm.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
        HRESULT hr =
            host->CreateSourceVoice(&voice->host, &pcm.Format, flags, max_ratio, voice, sends, effects);
        if (FAILED(hr)) {
            delete[] voice->streams;
            delete voice;
            return hr;
        }
        *out = voice;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE RegisterForCallbacks(IXAudio2EngineCallback* callback) override {
        return host->RegisterForCallbacks(callback);
    }
    void STDMETHODCALLTYPE UnregisterForCallbacks(IXAudio2EngineCallback* callback) override {
        host->UnregisterForCallbacks(callback);
    }
    HRESULT STDMETHODCALLTYPE CreateSubmixVoice(IXAudio2SubmixVoice** out, UINT32 channels, UINT32 rate,
                                                UINT32 flags, UINT32 stage, const XAUDIO2_VOICE_SENDS* sends,
                                                const XAUDIO2_EFFECT_CHAIN* effects) override {
        return host->CreateSubmixVoice(out, channels, rate, flags, stage, sends, effects);
    }
    HRESULT STDMETHODCALLTYPE CreateMasteringVoice(IXAudio2MasteringVoice** out, UINT32 channels, UINT32 rate,
                                                   UINT32 flags, LPCWSTR device,
                                                   const XAUDIO2_EFFECT_CHAIN* effects,
                                                   AUDIO_STREAM_CATEGORY category) override {
        return host->CreateMasteringVoice(out, channels, rate, flags, device, effects, category);
    }
    HRESULT STDMETHODCALLTYPE StartEngine() override { return host->StartEngine(); }
    void STDMETHODCALLTYPE StopEngine() override { host->StopEngine(); }
    HRESULT STDMETHODCALLTYPE CommitChanges(UINT32 set) override { return host->CommitChanges(set); }
    void STDMETHODCALLTYPE GetPerformanceData(XAUDIO2_PERFORMANCE_DATA* data) override {
        host->GetPerformanceData(data);
    }
    void STDMETHODCALLTYPE SetDebugConfiguration(const XAUDIO2_DEBUG_CONFIGURATION* configuration,
                                                 void* reserved) override {
        host->SetDebugConfiguration(configuration, reserved);
    }
};

} // namespace

// Also the creation functions with a fourth argument: the version of the title's headers, or SHAPE
// contexts to share, which nothing here uses.
static HRESULT WINAPI create_engine(IXAudio2** out, u32 flags, XAUDIO2_PROCESSOR processor) {
    if (!out)
        return E_INVALIDARG;
    *out = nullptr;
    IXAudio2* host = nullptr;
    // Console flags and processor numbers name the console's engine options and cores: the host gets
    // only the flags it knows and picks its own processor.
    const u32 host_flags =
        XAUDIO2_STOP_ENGINE_WHEN_IDLE | XAUDIO2_1024_QUANTUM | XAUDIO2_NO_VIRTUAL_AUDIO_CLIENT;
    HRESULT hr = XAudio2Create(&host, flags & host_flags, XAUDIO2_DEFAULT_PROCESSOR);
    LOG_I("xaudio2", "XAudio2Create(flags 0x%x, processor 0x%x) -> 0x%08lx", flags, (u32)processor,
          (unsigned long)hr);
    if (SUCCEEDED(hr))
        *out = new Engine(host);
    return hr;
}

// Titles import by ordinal: the host DLL's numbers.
static const HleExport k_exports[] = {
    HLE_EXPORT_ORDINAL(create_engine, "XAudio2Create", 1),
    HLE_EXPORT_ORDINAL(CreateAudioReverb, "CreateAudioReverb", 2),
    HLE_EXPORT_ORDINAL(CreateAudioVolumeMeter, "CreateAudioVolumeMeter", 3),
    HLE_EXPORT_ORDINAL(CreateFX, "CreateFX", 4),
    HLE_EXPORT_ORDINAL(X3DAudioCalculate, "X3DAudioCalculate", 5),
    HLE_EXPORT_ORDINAL(X3DAudioInitialize, "X3DAudioInitialize", 6),
    HLE_EXPORT_ORDINAL(CreateAudioReverbV2_8, "CreateAudioReverbV2_8", 7),
    HLE_EXPORT_ORDINAL(create_engine, "XAudio2CreateV2_9", 8),
    HLE_EXPORT_ORDINAL(create_engine, "XAudio2CreateWithVersionInfo", 9),
    HLE_EXPORT_ORDINAL(create_engine, "XAudio2CreateWithSharedContexts", 10),
    HLE_EXPORT_AS(create_engine, "CreateXAudio2Object"), // the first Xbox One titles', by name
};

extern const HleModule g_hle_module_xaudio2 = {"xaudio2_9.dll", k_exports, ARRAY_COUNT(k_exports)};
