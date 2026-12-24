// XAudio2_9.dll: XMA2 source voices and the console's passes for Windows' XAudio2.
//
// The console's XAudio2 plays XMA2 data on the audio hardware; Windows' version is the same API
// without that format. Titles get a wrapper around the host engine whose XMA2 voices are host voices
// for 16-bit samples: each buffer is decoded (xma.cpp) when it is submitted. Voices for samples the
// title mixes itself get the console engine's shorter passes. Everything else is the host's own.

#include <windows.h>
#include <stdlib.h>
#include <string.h>
#include <x3daudio.h>
#include <xapofx.h>
#include <xaudio2.h>
#include <xaudio2fx.h>

#include "common/log.h"
#include "core/title.h"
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

// A title's voice: a host voice doing the work, but for what the voices below change.
struct HostVoice : IXAudio2SourceVoice {
    IXAudio2SourceVoice* host = nullptr;
    IXAudio2VoiceCallback* callback = nullptr; // the title's, may be null for XMA2 voices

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

// An XMA2 voice: the host voice, and its callback to free the samples of buffers that have played.
struct XmaVoice final : HostVoice, IXAudio2VoiceCallback {
    // A submitted buffer, the host's context for it.
    struct Buffer {
        s16* samples; // nullptr: free
        void* context;
    };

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
};

// A voice for samples the title mixes itself (no pitch, no rate conversion). The console's engine plays
// 256 samples a pass and titles submit their next buffer from the callbacks of the last one, so they need a
// pass's time between buffers; Windows' engine plays 480 at once and starts several buffers in one pass.
// A thread of ours runs the console's passes and hands their samples to the host a few ahead. All voices play
// in the same passes, whatever their engine, as titles mix for several at once.
// shortcut: other voices' callbacks still come at the host's passes, extend this if a title times by them.
struct MixVoice final : HostVoice {
    static constexpr u32 PASS_FRAMES = 256;
    static constexpr u32 PASSES_AHEAD = 4; // two passes of the host
    static constexpr u32 PASSES_MAX = 8;   // for engines whose devices play slower than the others'

    struct Buffer {
        XAUDIO2_BUFFER desc;
        u32 position; // frames from the start of its data
        u32 end;
        bool started;
        bool flushed;
    };

    u32 frame_bytes = 0;
    u8* passes = nullptr; // one more than the host has queued
    u32 next_pass = 0;
    IXAudio2* engine = nullptr; // the host's, which its voices go with
    MixVoice* next = nullptr;

    SRWLOCK lock = SRWLOCK_INIT; // everything below; never held in callbacks
    Buffer buffers[XAUDIO2_MAX_QUEUED_BUFFERS] = {};
    u32 first = 0;
    u32 count = 0;
    u64 samples_played = 0;
    volatile bool playing = false; // no callbacks for buffers before the title starts the voice

    Buffer& queued(u32 i) { return buffers[(first + i) % ARRAY_COUNT(buffers)]; }

    static inline SRWLOCK voices_lock = SRWLOCK_INIT; // held during passes
    static inline MixVoice* voices = nullptr;

    bool init() {
        passes = (u8*)calloc(PASSES_MAX + 1, PASS_FRAMES * frame_bytes);
        if (!passes)
            return false;
        AcquireSRWLockExclusive(&voices_lock);
        static HANDLE thread;
        if (!thread)
            thread = CreateThread(nullptr, 0, run, nullptr, 0, nullptr);
        if (thread) {
            next = voices;
            voices = this;
        }
        ReleaseSRWLockExclusive(&voices_lock);
        return thread != nullptr;
    }

    void STDMETHODCALLTYPE DestroyVoice() override {
        AcquireSRWLockExclusive(&voices_lock); // no callbacks from here on
        for (MixVoice** v = &voices; *v; v = &(*v)->next) {
            if (*v == this) {
                *v = next;
                break;
            }
        }
        ReleaseSRWLockExclusive(&voices_lock);
        if (host)
            host->DestroyVoice();
        free(passes);
        delete this;
    }

    // The voices of an engine about to go: the host destroys theirs.
    static void drop_all_of(IXAudio2* engine) {
        AcquireSRWLockExclusive(&voices_lock);
        for (MixVoice** v = &voices; *v;) {
            MixVoice* voice = *v;
            if (voice->engine != engine) {
                v = &voice->next;
                continue;
            }
            *v = voice->next;
            free(voice->passes);
            delete voice;
        }
        ReleaseSRWLockExclusive(&voices_lock);
    }

    // --- passes ---

    static DWORD WINAPI run(void*) {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        HANDLE timer =
            CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        LARGE_INTEGER frequency, now, wait;
        QueryPerformanceFrequency(&frequency);
        QueryPerformanceCounter(&now);
        // Evenly spaced, so the title has a whole pass to mix in, and slightly faster than they play
        // (5.33 ms): the hosts' queues hold one back when they are full.
        const s64 interval = frequency.QuadPart * 52 / 10000;
        for (s64 due = now.QuadPart;; due += interval) {
            QueryPerformanceCounter(&now);
            wait.QuadPart = due > now.QuadPart ? (now.QuadPart - due) * 10000000 / frequency.QuadPart : 0;
            if (SetWaitableTimer(timer, &wait, 0, nullptr, nullptr, FALSE))
                WaitForSingleObject(timer, INFINITE);
            else
                Sleep(5);
            AcquireSRWLockExclusive(&voices_lock);
            // Stopped host voices keep their queues, so passes stop with them.
            u32 least = PASSES_MAX;
            for (MixVoice* v = voices; v; v = v->next) {
                v->end_flushed();
                if (!v->playing)
                    continue;
                u32 ahead = v->passes_ahead();
                least = ahead < least ? ahead : least;
            }
            for (MixVoice* v = voices; v && least < PASSES_AHEAD; v = v->next) {
                if (v->playing && v->passes_ahead() < PASSES_MAX)
                    v->pass();
            }
            ReleaseSRWLockExclusive(&voices_lock);
        }
    }

    u32 passes_ahead() {
        XAUDIO2_VOICE_STATE state;
        host->GetState(&state, XAUDIO2_VOICE_NOSAMPLESPLAYED);
        return state.BuffersQueued;
    }

    void pass() {
        u8* out = passes + (usize)next_pass * PASS_FRAMES * frame_bytes;
        next_pass = (next_pass + 1) % (PASSES_MAX + 1);
        callback->OnVoiceProcessingPassStart(missing_bytes());
        u32 done = 0;
        while (done < PASS_FRAMES) {
            AcquireSRWLockExclusive(&lock);
            if (!count) {
                ReleaseSRWLockExclusive(&lock);
                break;
            }
            Buffer& b = queued(0);
            void* context = b.desc.pContext;
            if (!b.started && !b.flushed) {
                b.started = true;
                ReleaseSRWLockExclusive(&lock);
                callback->OnBufferStart(context);
                continue;
            }
            bool loops = b.desc.LoopCount != 0;
            u32 end = loops ? b.desc.LoopBegin + b.desc.LoopLength : b.end;
            u32 frames = b.flushed || b.position >= end ? 0 : end - b.position;
            if (frames > PASS_FRAMES - done)
                frames = PASS_FRAMES - done;
            memcpy(out + (usize)done * frame_bytes, b.desc.pAudioData + (usize)b.position * frame_bytes,
                   (usize)frames * frame_bytes);
            b.position += frames;
            done += frames;
            samples_played += frames;
            bool ended = b.flushed || b.position >= end;
            if (ended && loops && !b.flushed) {
                b.position = b.desc.LoopBegin;
                if (b.desc.LoopCount != XAUDIO2_LOOP_INFINITE)
                    b.desc.LoopCount--;
                ReleaseSRWLockExclusive(&lock);
                callback->OnLoopEnd(context);
                continue;
            }
            if (ended)
                end_first(); // releases the lock
            else
                ReleaseSRWLockExclusive(&lock);
        }
        memset(out + (usize)done * frame_bytes, 0, (usize)(PASS_FRAMES - done) * frame_bytes);
        XAUDIO2_BUFFER buffer = {};
        buffer.AudioBytes = PASS_FRAMES * frame_bytes;
        buffer.pAudioData = out;
        host->SubmitSourceBuffer(&buffer);
        callback->OnVoiceProcessingPassEnd();
    }

    // What the title would have to submit now for the pass to be full.
    u32 missing_bytes() {
        AcquireSRWLockShared(&lock);
        u32 frames = 0;
        for (u32 i = 0; i < count && frames < PASS_FRAMES; i++)
            frames += queued(i).desc.LoopCount ? PASS_FRAMES : queued(i).end - queued(i).position;
        ReleaseSRWLockShared(&lock);
        return frames < PASS_FRAMES ? (PASS_FRAMES - frames) * frame_bytes : 0;
    }

    // Takes the first buffer off the queue and tells the title. Called with the lock held, releases it.
    void end_first() {
        void* context = queued(0).desc.pContext;
        bool stream_end = (queued(0).desc.Flags & XAUDIO2_END_OF_STREAM) != 0;
        first = (first + 1) % ARRAY_COUNT(buffers);
        count--;
        if (stream_end)
            samples_played = 0;
        ReleaseSRWLockExclusive(&lock);
        callback->OnBufferEnd(context);
        if (stream_end)
            callback->OnStreamEnd();
    }

    void end_flushed() {
        AcquireSRWLockExclusive(&lock);
        while (count && queued(0).flushed) {
            end_first();
            AcquireSRWLockExclusive(&lock);
        }
        ReleaseSRWLockExclusive(&lock);
    }

    // --- the title's queue ---

    HRESULT STDMETHODCALLTYPE SubmitSourceBuffer(const XAUDIO2_BUFFER* buffer,
                                                 const XAUDIO2_BUFFER_WMA*) override {
        if (!buffer || !buffer->pAudioData)
            return XAUDIO2_E_INVALID_CALL;
        Buffer b = {*buffer, buffer->PlayBegin};
        u32 frames = buffer->AudioBytes / frame_bytes;
        b.end = buffer->PlayLength ? buffer->PlayBegin + buffer->PlayLength : frames;
        if (buffer->LoopCount && !buffer->LoopLength)
            b.desc.LoopLength = b.end - buffer->LoopBegin;
        if (b.position >= b.end || b.end > frames ||
            (buffer->LoopCount &&
             (buffer->LoopBegin >= b.end || b.desc.LoopLength > b.end - buffer->LoopBegin)))
            return XAUDIO2_E_INVALID_CALL;
        AcquireSRWLockExclusive(&lock);
        bool room = count < ARRAY_COUNT(buffers);
        if (room)
            queued(count++) = b;
        ReleaseSRWLockExclusive(&lock);
        return room ? S_OK : XAUDIO2_E_INVALID_CALL;
    }

    // The buffer being played stays, unless the voice is stopped.
    HRESULT STDMETHODCALLTYPE FlushSourceBuffers() override {
        AcquireSRWLockExclusive(&lock);
        for (u32 i = 0; i < count; i++)
            queued(i).flushed = !(playing && queued(i).started);
        ReleaseSRWLockExclusive(&lock);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Discontinuity() override {
        AcquireSRWLockExclusive(&lock);
        if (count)
            queued(count - 1).desc.Flags |= XAUDIO2_END_OF_STREAM;
        ReleaseSRWLockExclusive(&lock);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE ExitLoop(UINT32) override {
        AcquireSRWLockExclusive(&lock);
        if (count)
            queued(0).desc.LoopCount = 0;
        ReleaseSRWLockExclusive(&lock);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Start(UINT32 flags, UINT32 set) override {
        playing = true;
        return host->Start(flags, set);
    }
    HRESULT STDMETHODCALLTYPE Stop(UINT32 flags, UINT32 set) override {
        playing = false;
        return host->Stop(flags, set);
    }
    void STDMETHODCALLTYPE GetState(XAUDIO2_VOICE_STATE* state, UINT32 flags) override {
        AcquireSRWLockShared(&lock);
        state->pCurrentBufferContext = count ? queued(0).desc.pContext : nullptr;
        state->BuffersQueued = count;
        state->SamplesPlayed = flags & XAUDIO2_VOICE_NOSAMPLESPLAYED ? 0 : samples_played;
        ReleaseSRWLockShared(&lock);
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
            MixVoice::drop_all_of(host);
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
        if (!out || !format)
            return XAUDIO2_E_INVALID_CALL;
        if (format->wFormatTag != FORMAT_XMA2) {
            const u32 fixed_rate = XAUDIO2_VOICE_NOPITCH | XAUDIO2_VOICE_NOSRC;
            if (!g_title.kernelx || !callback || (flags & fixed_rate) != fixed_rate ||
                format->wFormatTag == WAVE_FORMAT_ADPCM)
                return host->CreateSourceVoice(out, format, flags, max_ratio, callback, sends, effects);
            return create_mix_voice(out, format, flags, callback, sends, effects);
        }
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

    HRESULT create_mix_voice(IXAudio2SourceVoice** out, const WAVEFORMATEX* format, u32 flags,
                             IXAudio2VoiceCallback* callback, const XAUDIO2_VOICE_SENDS* sends,
                             const XAUDIO2_EFFECT_CHAIN* effects) {
        *out = nullptr;
        MixVoice* voice = new MixVoice;
        voice->callback = callback;
        voice->engine = host;
        voice->frame_bytes = format->nBlockAlign;
        HRESULT hr = host->CreateSourceVoice(&voice->host, format, flags, 1.0f, nullptr, sends, effects);
        if (SUCCEEDED(hr) && !voice->init())
            hr = E_OUTOFMEMORY;
        if (FAILED(hr)) {
            voice->DestroyVoice();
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
