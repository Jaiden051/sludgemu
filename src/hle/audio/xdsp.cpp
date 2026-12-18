// chad.dll: the audio hardware's DSP (convolution reverb and FFTs on blocks of samples).
//
// Titles activate streams on a client and submit one block per command; a status block per stream,
// which titles poll, tells which commands are done. Commands are processed in order on a worker
// thread, as the hardware does, so a long impulse response never stalls the submitting thread.
//
// Data formats, as far as the documentation pins them down:
// - Frequency-domain data is complex pairs (real, imaginary). A block of N real samples transforms
//   into N floats: bins 0..N/2-1, with bin 0 holding DC (real part) and Nyquist (imaginary part).
//   Forward transforms are unscaled, inverse transforms divide by N. Polar format stores
//   (magnitude, phase) instead.
// - Convolution is uniformly partitioned overlap-save: the impulse response is a series of
//   partitions, each the transform of one block of response zero-padded to two blocks, packed as
//   above; stereo responses keep one series per channel. A series can end in a block of hardware
//   settings instead of a partition, marked by a NaN in its first float.

#include <windows.h>
#include <malloc.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#if defined(__AVX2__)
#include <immintrin.h>
#endif

#include "common/log.h"
#include "hle/hle.h"

#pragma pack(push, 1)
struct DspActivation {
    u32 type; // DSP_CONVOLUTION, DSP_FORWARD_FFT, DSP_INVERSE_FFT
    u32 options;
    u32 block_frames;
    u32 channels;
    u32 impulse_response_floats;
    f32* impulse_response;
};
struct DspCommand {
    f32 begin_scale;
    f32 end_scale;
    f32* input;
    f32* output;
    f32* multiplier;
};
struct DspStatus {
    u32 last_submitted;
    u32 last_processed;
    u32 first_failed; // 0: none
    HRESULT result;
};
#pragma pack(pop)
static_assert(sizeof(DspActivation) == 28 && sizeof(DspCommand) == 32 && sizeof(DspStatus) == 16,
              "XDsp layouts");

enum DspType : u32 { DSP_CONVOLUTION = 1, DSP_FORWARD_FFT = 2, DSP_INVERSE_FFT = 3 };

#define OPTION_DEINTERLEAVED   0x2u
#define OPTION_POLAR           0x4u
#define OPTION_STEREO_RESPONSE 0x8u

#define XDSP_E_QUEUE_FULL                  MAKE_HRESULT(SEVERITY_ERROR, 0xAC8, 0x10A0)
#define XDSP_E_PENDING_RESULTS             MAKE_HRESULT(SEVERITY_ERROR, 0xAC8, 0x10A1)
#define XDSP_E_NO_DEVICE_RESOURCES         MAKE_HRESULT(SEVERITY_ERROR, 0xAC8, 0x10A2)
#define XDSP_E_NOT_ALL_HANDLES_DEACTIVATED MAKE_HRESULT(SEVERITY_ERROR, 0xAC8, 0x10A4)

#define MAX_BLOCK    2048u
#define RESPONSE_SETTINGS_MARKER 0xFFFFACE1u
#define QUEUE_LENGTH 64u // commands in flight per stream

// --- FFT -----------------------------------------------------------------------------------------

struct Complex {
    f32 re, im;
};

// Precomputed twiddle and bit-reversal tables (initialized once in start_worker before the DSP
// thread starts). Indexed by half-stage offset: tw[half + k] = exp(sign * pi * i * k / half) for
// half in {1, 2, 4, ..., MAX_BLOCK}; bitrev[m + i] for m in {2, 4, ..., MAX_BLOCK}.
static Complex g_tw_fwd[2 * MAX_BLOCK];
static Complex g_tw_inv[2 * MAX_BLOCK];
static u16 g_bitrev[2 * MAX_BLOCK];

static void init_fft_tables() {
    const f64 pi = 3.14159265358979323846;
    for (u32 half = 1; half <= MAX_BLOCK; half <<= 1) {
        f64 step = pi / (f64)half;
        for (u32 k = 0; k < half; k++) {
            f64 ang = step * (f64)k;
            f32 c = (f32)cos(ang), s = (f32)sin(ang);
            g_tw_fwd[half + k] = {c, -s};
            g_tw_inv[half + k] = {c, s};
        }
    }
    for (u32 m = 2; m <= MAX_BLOCK; m <<= 1) {
        u16* rev = g_bitrev + m;
        rev[0] = 0;
        u32 half = m >> 1;
        for (u32 i = 1; i < m; i++)
            rev[i] = (u16)((rev[i >> 1] >> 1) | ((i & 1) ? half : 0));
    }
}

// In-place iterative radix-2 complex FFT of m values (power of two in [2, MAX_BLOCK]).
// sign -1: forward (tw = g_tw_fwd), sign +1: inverse (tw = g_tw_inv).
static void fft_complex(Complex* x, u32 m, const Complex* tw, int sign) {
    const u16* rev = g_bitrev + m;
    for (u32 i = 0; i < m; i++) {
        u32 j = rev[i];
        if (i < j) {
            Complex t = x[i];
            x[i] = x[j];
            x[j] = t;
        }
    }
    // Stage len == 2: twiddle is 1.
#if defined(__AVX2__)
    if (m >= 4) {
        const __m256 sign2 = _mm256_setr_ps(0.0f, 0.0f, -0.0f, -0.0f, 0.0f, 0.0f, -0.0f, -0.0f);
        for (u32 i = 0; i < m; i += 4) {
            __m256d v = _mm256_loadu_pd((const f64*)(x + i));
            __m256 a = _mm256_castpd_ps(_mm256_movedup_pd(v));
            __m256 b = _mm256_castpd_ps(_mm256_permute_pd(v, 0xF));
            _mm256_storeu_ps((f32*)(x + i), _mm256_add_ps(a, _mm256_xor_ps(b, sign2)));
        }
    } else
#endif
    {
        for (u32 i = 0; i < m; i += 2) {
            Complex a = x[i], b = x[i + 1];
            x[i] = {a.re + b.re, a.im + b.im};
            x[i + 1] = {a.re - b.re, a.im - b.im};
        }
    }
    // Stage len == 4: twiddles are 1 and (0, sign).
    if (m >= 4) {
#if defined(__AVX2__)
        const __m128 rot_sign =
            (sign > 0) ? _mm_setr_ps(0.0f, 0.0f, -0.0f, 0.0f) : _mm_setr_ps(0.0f, 0.0f, 0.0f, -0.0f);
        for (u32 i = 0; i < m; i += 4) {
            __m128 a = _mm_loadu_ps((const f32*)(x + i));
            __m128 b = _mm_loadu_ps((const f32*)(x + i + 2));
            __m128 t = _mm_xor_ps(_mm_permute_ps(b, _MM_SHUFFLE(2, 3, 1, 0)), rot_sign);
            _mm_storeu_ps((f32*)(x + i), _mm_add_ps(a, t));
            _mm_storeu_ps((f32*)(x + i + 2), _mm_sub_ps(a, t));
        }
#else
        f32 s = (f32)sign;
        for (u32 i = 0; i < m; i += 4) {
            Complex a0 = x[i], b0 = x[i + 2];
            Complex a1 = x[i + 1], b1 = x[i + 3];
            Complex t1 = {-s * b1.im, s * b1.re};
            x[i] = {a0.re + b0.re, a0.im + b0.im};
            x[i + 2] = {a0.re - b0.re, a0.im - b0.im};
            x[i + 1] = {a1.re + t1.re, a1.im + t1.im};
            x[i + 3] = {a1.re - t1.re, a1.im - t1.im};
        }
#endif
    }
    // Stages len >= 8: half is a multiple of 4, sequential inner loop over k.
    for (u32 len = 8; len <= m; len <<= 1) {
        u32 half = len >> 1;
        const Complex* wbase = tw + half;
        for (u32 i = 0; i < m; i += len) {
            Complex* xa = x + i;
            Complex* xb = xa + half;
#if defined(__AVX2__)
            for (u32 k = 0; k < half; k += 4) {
                __m256 a = _mm256_loadu_ps((const f32*)(xa + k));
                __m256 b = _mm256_loadu_ps((const f32*)(xb + k));
                __m256 w = _mm256_loadu_ps((const f32*)(wbase + k));
                __m256 wre = _mm256_moveldup_ps(w);
                __m256 wim = _mm256_movehdup_ps(w);
                __m256 bsw = _mm256_permute_ps(b, 0xB1);
                __m256 t = _mm256_fmaddsub_ps(b, wre, _mm256_mul_ps(bsw, wim));
                _mm256_storeu_ps((f32*)(xa + k), _mm256_add_ps(a, t));
                _mm256_storeu_ps((f32*)(xb + k), _mm256_sub_ps(a, t));
            }
#else
            for (u32 k = 0; k < half; k++) {
                Complex a = xa[k], b = xb[k], w = wbase[k];
                Complex t = {b.re * w.re - b.im * w.im, b.re * w.im + b.im * w.re};
                xa[k] = {a.re + t.re, a.im + t.im};
                xb[k] = {a.re - t.re, a.im - t.im};
            }
#endif
        }
    }
}

#if defined(__AVX2__)
// Reverses the order of 4 complex pairs [c0, c1, c2, c3] -> [c3, c2, c1, c0].
static inline __m256 reverse_4_complex(__m256 v) {
    __m256 swapped = _mm256_permute2f128_ps(v, v, 0x01);
    return _mm256_permute_ps(swapped, _MM_SHUFFLE(1, 0, 3, 2));
}
#endif

// Real samples -> packed spectrum (n floats) via an N/2-point complex FFT.
// `scratch` holds at least n/2 complex values.
static void real_forward(const f32* in, u32 n, f32* out, Complex* scratch) {
    u32 m = n >> 1;
    memcpy(scratch, in, n * sizeof(f32));
    fft_complex(scratch, m, g_tw_fwd, -1);

    out[0] = scratch[0].re + scratch[0].im;
    out[1] = scratch[0].re - scratch[0].im;
    u32 mh = m >> 1;
    out[m] = scratch[mh].re;
    out[m + 1] = -scratch[mh].im;

    const Complex* tw = g_tw_fwd + m;
    u32 k = 1;
#if defined(__AVX2__)
    const __m256 half = _mm256_set1_ps(0.5f);
    const __m256 conj_mask = _mm256_setr_ps(0.0f, -0.0f, 0.0f, -0.0f, 0.0f, -0.0f, 0.0f, -0.0f);
    for (; k + 4 <= mh; k += 4) {
        __m256 a = _mm256_loadu_ps((const f32*)(scratch + k));
        __m256 b_raw = _mm256_loadu_ps((const f32*)(scratch + m - k - 3));
        __m256 b = _mm256_xor_ps(reverse_4_complex(b_raw), conj_mask);
        __m256 e = _mm256_mul_ps(half, _mm256_add_ps(a, b));
        __m256 d = _mm256_mul_ps(half, _mm256_sub_ps(a, b));
        __m256 o = _mm256_xor_ps(_mm256_permute_ps(d, 0xB1), conj_mask);
        __m256 w = _mm256_loadu_ps((const f32*)(tw + k));
        __m256 wre = _mm256_moveldup_ps(w);
        __m256 wim = _mm256_movehdup_ps(w);
        __m256 osw = _mm256_permute_ps(o, 0xB1);
        __m256 t = _mm256_fmaddsub_ps(o, wre, _mm256_mul_ps(osw, wim));
        _mm256_storeu_ps(out + 2 * k, _mm256_add_ps(e, t));
        __m256 hi = _mm256_xor_ps(_mm256_sub_ps(e, t), conj_mask);
        _mm256_storeu_ps(out + 2 * (m - k - 3), reverse_4_complex(hi));
    }
#endif
    for (; k < mh; k++) {
        Complex a = scratch[k];
        Complex b = {scratch[m - k].re, -scratch[m - k].im};
        Complex e = {0.5f * (a.re + b.re), 0.5f * (a.im + b.im)};
        Complex o = {0.5f * (a.im - b.im), -0.5f * (a.re - b.re)};
        Complex w = tw[k];
        Complex t = {o.re * w.re - o.im * w.im, o.re * w.im + o.im * w.re};
        out[2 * k] = e.re + t.re;
        out[2 * k + 1] = e.im + t.im;
        out[2 * (m - k)] = e.re - t.re;
        out[2 * (m - k) + 1] = t.im - e.im;
    }
}

// Packed spectrum (n floats) -> real samples, divided by n, via an N/2-point complex IFFT.
// `scratch` holds at least n/2 complex values.
static void real_inverse(const f32* in, u32 n, f32* out, Complex* scratch) {
    u32 m = n >> 1;
    u32 mh = m >> 1;
    scratch[0] = {in[0] + in[1], in[0] - in[1]};
    scratch[mh] = {2.0f * in[m], -2.0f * in[m + 1]};

    const Complex* tw = g_tw_inv + m;
    u32 k = 1;
#if defined(__AVX2__)
    const __m256 conj_mask = _mm256_setr_ps(0.0f, -0.0f, 0.0f, -0.0f, 0.0f, -0.0f, 0.0f, -0.0f);
    for (; k + 4 <= mh; k += 4) {
        __m256 p = _mm256_loadu_ps(in + 2 * k);
        __m256 q_raw = _mm256_loadu_ps(in + 2 * (m - k - 3));
        __m256 q = _mm256_xor_ps(reverse_4_complex(q_raw), conj_mask);
        __m256 e = _mm256_add_ps(p, q);
        __m256 d = _mm256_sub_ps(p, q);
        __m256 w = _mm256_loadu_ps((const f32*)(tw + k));
        __m256 wre = _mm256_moveldup_ps(w);
        __m256 wim = _mm256_movehdup_ps(w);
        __m256 dsw = _mm256_permute_ps(d, 0xB1);
        __m256 o = _mm256_fmaddsub_ps(d, wre, _mm256_mul_ps(dsw, wim));
        __m256 osw = _mm256_permute_ps(o, 0xB1);
        _mm256_storeu_ps((f32*)(scratch + k), _mm256_addsub_ps(e, osw));
        __m256 hi = _mm256_add_ps(_mm256_xor_ps(e, conj_mask), osw);
        _mm256_storeu_ps((f32*)(scratch + m - k - 3), reverse_4_complex(hi));
    }
#endif
    for (; k < mh; k++) {
        Complex p = {in[2 * k], in[2 * k + 1]};
        Complex q = {in[2 * (m - k)], -in[2 * (m - k) + 1]};
        Complex e = {p.re + q.re, p.im + q.im};
        Complex d = {p.re - q.re, p.im - q.im};
        Complex w = tw[k];
        Complex o = {d.re * w.re - d.im * w.im, d.re * w.im + d.im * w.re};
        scratch[k] = {e.re - o.im, e.im + o.re};
        scratch[m - k] = {e.re + o.im, -e.im + o.re};
    }

    fft_complex(scratch, m, g_tw_inv, 1);

    f32 scale = 1.0f / (f32)n;
    const f32* src = (const f32*)scratch;
#if defined(__AVX2__)
    if (n >= 8) {
        __m256 vscale = _mm256_set1_ps(scale);
        for (u32 i = 0; i < n; i += 8)
            _mm256_storeu_ps(out + i, _mm256_mul_ps(_mm256_loadu_ps(src + i), vscale));
        return;
    }
#endif
    for (u32 i = 0; i < n; i++)
        out[i] = src[i] * scale;
}

// DC and Nyquist are real, so they stay as they are.
static void to_polar(f32* spectrum, u32 n) {
    for (u32 k = 1; k < n / 2; k++) {
        f32 re = spectrum[2 * k], im = spectrum[2 * k + 1];
        spectrum[2 * k] = sqrtf(re * re + im * im);
        spectrum[2 * k + 1] = atan2f(im, re);
    }
}

static void from_polar(f32* spectrum, u32 n) {
    for (u32 k = 1; k < n / 2; k++) {
        f32 mag = spectrum[2 * k], phase = spectrum[2 * k + 1];
        spectrum[2 * k] = mag * cosf(phase);
        spectrum[2 * k + 1] = mag * sinf(phase);
    }
}

static bool floats_any_nonzero(const f32* p, u32 n) {
    u32 i = 0;
#if defined(__AVX2__)
    const __m256 sign = _mm256_set1_ps(-0.0f);
    __m256 acc = _mm256_setzero_ps();
    for (; i + 8 <= n; i += 8)
        acc = _mm256_or_ps(acc, _mm256_andnot_ps(sign, _mm256_loadu_ps(p + i)));
    if (!_mm256_testz_si256(_mm256_castps_si256(acc), _mm256_castps_si256(acc)))
        return true;
#endif
    for (; i < n; i++) {
        if (p[i] != 0.0f)
            return true;
    }
    return false;
}

#if defined(__AVX2__)
// Cache-line SoAoS-8 internal spectrum layout: each 16-float (64-byte) block holds 8 complex bins
// as [re_p[0..7], im_p[0..7]] using single-cycle in-lane shuffles (bin 0 stays at [0]=DC, [8]=Nyq).
// Both spectra and responses share the same permutation, so complex MAC needs zero shuffles.
static void pack_soaos8(const f32* src, f32* dst, u32 window) {
    for (u32 j = 0; j < window; j += 16) {
        __m256 v0 = _mm256_loadu_ps(src + j);
        __m256 v1 = _mm256_loadu_ps(src + j + 8);
        _mm256_store_ps(dst + j, _mm256_shuffle_ps(v0, v1, _MM_SHUFFLE(2, 0, 2, 0)));
        _mm256_store_ps(dst + j + 8, _mm256_shuffle_ps(v0, v1, _MM_SHUFFLE(3, 1, 3, 1)));
    }
}

static void unpack_soaos8(const f32* src, f32* dst, u32 window) {
    for (u32 j = 0; j < window; j += 16) {
        __m256 re_p = _mm256_load_ps(src + j);
        __m256 im_p = _mm256_load_ps(src + j + 8);
        _mm256_storeu_ps(dst + j, _mm256_unpacklo_ps(re_p, im_p));
        _mm256_storeu_ps(dst + j + 8, _mm256_unpackhi_ps(re_p, im_p));
    }
}

static inline void cmac_soaos8_step(__m256& vre, __m256& vim, const f32* a, const f32* b) {
    __m256 ar = _mm256_load_ps(a);
    __m256 ai = _mm256_load_ps(a + 8);
    __m256 br = _mm256_load_ps(b);
    __m256 bi = _mm256_load_ps(b + 8);
    vre = _mm256_fmadd_ps(ar, br, vre);
    vre = _mm256_fnmadd_ps(ai, bi, vre);
    vim = _mm256_fmadd_ps(ar, bi, vim);
    vim = _mm256_fmadd_ps(ai, br, vim);
}

// Accumulates 4 SoAoS-8 packed-spectrum products into acc in a single pass (n >= 16, multiple of 16).
static void cmac_soaos8_4(f32* acc, bool zero_init, const f32* a0, const f32* b0, const f32* a1,
                          const f32* b1, const f32* a2, const f32* b2, const f32* a3, const f32* b3, u32 n) {
    f32 dc = (zero_init ? 0.0f : acc[0]) + a0[0] * b0[0] + a1[0] * b1[0] + a2[0] * b2[0] + a3[0] * b3[0];
    f32 nyq = (zero_init ? 0.0f : acc[8]) + a0[8] * b0[8] + a1[8] * b1[8] + a2[8] * b2[8] + a3[8] * b3[8];
    for (u32 j = 0; j < n; j += 16) {
        __m256 vre = zero_init ? _mm256_setzero_ps() : _mm256_load_ps(acc + j);
        __m256 vim = zero_init ? _mm256_setzero_ps() : _mm256_load_ps(acc + j + 8);
        cmac_soaos8_step(vre, vim, a0 + j, b0 + j);
        cmac_soaos8_step(vre, vim, a1 + j, b1 + j);
        cmac_soaos8_step(vre, vim, a2 + j, b2 + j);
        cmac_soaos8_step(vre, vim, a3 + j, b3 + j);
        _mm256_store_ps(acc + j, vre);
        _mm256_store_ps(acc + j + 8, vim);
    }
    acc[0] = dc;
    acc[8] = nyq;
}

static void cmac_soaos8_1(f32* acc, bool zero_init, const f32* a, const f32* b, u32 n) {
    f32 dc = (zero_init ? 0.0f : acc[0]) + a[0] * b[0];
    f32 nyq = (zero_init ? 0.0f : acc[8]) + a[8] * b[8];
    for (u32 j = 0; j < n; j += 16) {
        __m256 vre = zero_init ? _mm256_setzero_ps() : _mm256_load_ps(acc + j);
        __m256 vim = zero_init ? _mm256_setzero_ps() : _mm256_load_ps(acc + j + 8);
        cmac_soaos8_step(vre, vim, a + j, b + j);
        _mm256_store_ps(acc + j, vre);
        _mm256_store_ps(acc + j + 8, vim);
    }
    acc[0] = dc;
    acc[8] = nyq;
}
#endif

// acc += a * b over interleaved packed spectra of n floats (DC and Nyquist multiply as reals).
static void multiply_accumulate(f32* acc, bool zero_init, const f32* a, const f32* b, u32 n) {
    acc[0] = (zero_init ? 0.0f : acc[0]) + a[0] * b[0];
    acc[1] = (zero_init ? 0.0f : acc[1]) + a[1] * b[1];
    for (u32 k = 1; k < n / 2; k++) {
        f32 ar = a[2 * k], ai = a[2 * k + 1], br = b[2 * k], bi = b[2 * k + 1];
        f32 re = ar * br - ai * bi;
        f32 im = ar * bi + ai * br;
        if (zero_init) {
            acc[2 * k] = re;
            acc[2 * k + 1] = im;
        } else {
            acc[2 * k] += re;
            acc[2 * k + 1] += im;
        }
    }
}

// --- streams -------------------------------------------------------------------------------------

struct DspClient {
    u32 max_streams;
    volatile LONG active;
};

struct DspStream {
    DspClient* client;
    DspActivation params;
    DspStatus status; // the title polls it
    u32 sequence;
    DspCommand queue[QUEUE_LENGTH];
    u32 queued; // commands waiting, processed oldest first (under the DSP lock)
    u32 head;
    // Convolution state, per channel: the last two input blocks, and the spectra of past windows
    // (a frequency-domain delay line with one slot per response partition).
    u32 partitions;
    u32 part_stride; // floats per stored partition (padded by +16 under SoAoS-8 to avoid 4K aliasing)
    bool use_soaos8;
    u8 prev_block_nonzero[2];
    f32* history;  // channels * 2 * block
    f32* spectra;  // channels * partitions * part_stride (64-byte aligned)
    f32* response; // response channels * partitions * part_stride (64-byte aligned)
    u8* spec_nonzero; // channels * partitions
    u8* resp_nonzero; // response channels * partitions
    u32 newest;       // delay line slot of the latest window
    DspStream* next;
};

static struct {
    SRWLOCK lock;            // stream list and queues
    CONDITION_VARIABLE work; // commands queued
    DspStream* streams;
    HANDLE thread;
    INIT_ONCE once;
    bool sleeping;
} g_dsp = {SRWLOCK_INIT, CONDITION_VARIABLE_INIT, nullptr, nullptr, INIT_ONCE_STATIC_INIT, false};

// Channel `ch` of a block, interleaved or not.
static void read_channel(const DspStream* s, const f32* block, u32 ch, f32* out) {
    u32 n = s->params.block_frames, channels = s->params.channels;
    if (channels == 1 || (s->params.options & OPTION_DEINTERLEAVED))
        memcpy(out, block + (usize)ch * n, n * sizeof(f32));
    else
        for (u32 i = 0; i < n; i++)
            out[i] = block[i * channels + ch];
}

static void write_zero_channel(const DspStream* s, f32* block, u32 ch) {
    u32 n = s->params.block_frames, channels = s->params.channels;
    if (channels == 1 || (s->params.options & OPTION_DEINTERLEAVED)) {
        memset(block + (usize)ch * n, 0, n * sizeof(f32));
    } else {
        for (u32 i = 0; i < n; i++)
            block[i * channels + ch] = 0.0f;
    }
}

// Writes channel `ch` of an output block, with the command's gain ramp.
static void write_channel(const DspStream* s, f32* block, u32 ch, const f32* in, const DspCommand& c) {
    u32 n = s->params.block_frames, channels = s->params.channels;
    bool planar = channels == 1 || (s->params.options & OPTION_DEINTERLEAVED);
    bool ramp = c.begin_scale != 1.0f || c.end_scale != 1.0f;
    if (planar) {
        f32* dst = block + (usize)ch * n;
        if (!ramp) {
            memcpy(dst, in, n * sizeof(f32));
            return;
        }
        f32 step = (c.end_scale - c.begin_scale) / (f32)n;
        u32 i = 0;
#if defined(__AVX2__)
        if (n >= 8) {
            const __m256 vbegin = _mm256_set1_ps(c.begin_scale);
            const __m256 vstep = _mm256_set1_ps(step);
            const __m256 veight = _mm256_set1_ps(8.0f);
            __m256 vi = _mm256_setr_ps(0.0f, 1.0f, 2.0f, 3.0f, 4.0f, 5.0f, 6.0f, 7.0f);
            for (; i < n; i += 8) {
                __m256 vgain = _mm256_fmadd_ps(vi, vstep, vbegin);
                _mm256_storeu_ps(dst + i, _mm256_mul_ps(_mm256_loadu_ps(in + i), vgain));
                vi = _mm256_add_ps(vi, veight);
            }
            return;
        }
#endif
        for (; i < n; i++)
            dst[i] = in[i] * (c.begin_scale + (f32)i * step);
        return;
    }
    if (!ramp) {
        for (u32 i = 0; i < n; i++)
            block[i * channels + ch] = in[i];
    } else {
        f32 step = (c.end_scale - c.begin_scale) / (f32)n;
        for (u32 i = 0; i < n; i++)
            block[i * channels + ch] = in[i] * (c.begin_scale + (f32)i * step);
    }
}

// One convolution block for every channel: overlap-save with the partitioned response.
static void convolve(DspStream* s, const DspCommand& c, Complex* scratch) {
    u32 n = s->params.block_frames, window = 2 * n;
    u32 part_stride = s->part_stride;
    alignas(64) f32 acc[2 * MAX_BLOCK];
    alignas(64) f32 spec_tmp[2 * MAX_BLOCK];
    alignas(32) f32 time[2 * MAX_BLOCK];
    s->newest = (s->newest + 1) % s->partitions;
    bool stereo_response = (s->params.options & OPTION_STEREO_RESPONSE) && s->params.channels == 2;
    for (u32 ch = 0; ch < s->params.channels; ch++) {
        f32* history = s->history + (usize)ch * window;
        memmove(history, history + n, n * sizeof(f32));
        read_channel(s, c.input, ch, history + n);

        bool cur_nz = floats_any_nonzero(history + n, n);
        bool win_nz = (s->prev_block_nonzero[ch] != 0) || cur_nz;
        s->prev_block_nonzero[ch] = cur_nz ? 1u : 0u;

        f32* spectra = s->spectra + (usize)ch * s->partitions * part_stride;
        u8* spec_nz = s->spec_nonzero + (usize)ch * s->partitions;
        if (!win_nz) {
            spec_nz[s->newest] = 0;
        } else {
            f32* dst_slot = spectra + (usize)s->newest * part_stride;
#if defined(__AVX2__)
            if (s->use_soaos8) {
                real_forward(history, window, spec_tmp, scratch);
                pack_soaos8(spec_tmp, dst_slot, window);
            } else
#endif
            {
                real_forward(history, window, dst_slot, scratch);
            }
            spec_nz[s->newest] = 1;
        }

        const f32* response = s->response + (stereo_response ? (usize)ch * s->partitions * part_stride : 0);
        const u8* resp_nz = s->resp_nonzero + (stereo_response ? (usize)ch * s->partitions : 0);
        bool acc_init = false;
        u32 slot = s->newest;
#if defined(__AVX2__)
        if (s->use_soaos8) {
            const f32* sp[4];
            const f32* rp[4];
            u32 batch = 0;
            for (u32 p = 0; p < s->partitions; p++) {
                if (spec_nz[slot] && resp_nz[p]) {
                    sp[batch] = spectra + (usize)slot * part_stride;
                    rp[batch] = response + (usize)p * part_stride;
                    batch++;
                    if (batch == 4) {
                        cmac_soaos8_4(acc, !acc_init, sp[0], rp[0], sp[1], rp[1], sp[2], rp[2], sp[3], rp[3],
                                      window);
                        acc_init = true;
                        batch = 0;
                    }
                }
                slot = slot ? slot - 1 : s->partitions - 1;
            }
            for (u32 q = 0; q < batch; q++) {
                cmac_soaos8_1(acc, !acc_init, sp[q], rp[q], window);
                acc_init = true;
            }
            if (!acc_init) {
                write_zero_channel(s, c.output, ch);
                continue;
            }
            unpack_soaos8(acc, spec_tmp, window);
            real_inverse(spec_tmp, window, time, scratch);
            write_channel(s, c.output, ch, time + n, c); // the second half of the window is valid
            continue;
        }
#endif
        for (u32 p = 0; p < s->partitions; p++) {
            if (spec_nz[slot] && resp_nz[p]) {
                multiply_accumulate(acc, !acc_init, spectra + (usize)slot * part_stride,
                                    response + (usize)p * part_stride, window);
                acc_init = true;
            }
            slot = slot ? slot - 1 : s->partitions - 1;
        }
        if (!acc_init) {
            write_zero_channel(s, c.output, ch);
            continue;
        }
        real_inverse(acc, window, time, scratch);
        write_channel(s, c.output, ch, time + n, c); // the second half of the window is valid
    }
}

static void run_command(DspStream* s, const DspCommand& c, Complex* scratch) {
    u32 n = s->params.block_frames;
    if (!c.input || !c.output)
        return;
    switch (s->params.type) {
    case DSP_CONVOLUTION:
        if (s->partitions)
            convolve(s, c, scratch);
        else
            memset(c.output, 0, (usize)n * s->params.channels * sizeof(f32));
        break;
    case DSP_FORWARD_FFT: {
        f32 input[MAX_BLOCK];
        for (u32 i = 0; i < n; i++)
            input[i] = c.multiplier ? c.input[i] * c.multiplier[i] : c.input[i];
        real_forward(input, n, c.output, scratch);
        if (s->params.options & OPTION_POLAR)
            to_polar(c.output, n);
        break;
    }
    case DSP_INVERSE_FFT: {
        f32 spectrum[MAX_BLOCK];
        memcpy(spectrum, c.input, n * sizeof(f32));
        if (s->params.options & OPTION_POLAR)
            from_polar(spectrum, n);
        real_inverse(spectrum, n, c.output, scratch);
        break;
    }
    }
}

static DWORD WINAPI dsp_thread(void*) {
    Complex* scratch = (Complex*)_aligned_malloc(MAX_BLOCK * sizeof(Complex), 64);
    if (!scratch)
        FATAL("out of memory for the DSP worker");
    AcquireSRWLockExclusive(&g_dsp.lock);
    for (;;) {
        DspStream* s = g_dsp.streams;
        while (s && !s->queued)
            s = s->next;
        if (!s) {
            g_dsp.sleeping = true;
            SleepConditionVariableSRW(&g_dsp.work, &g_dsp.lock, INFINITE, 0);
            g_dsp.sleeping = false;
            continue;
        }
        DspCommand c = s->queue[s->head];
        ReleaseSRWLockExclusive(&g_dsp.lock);
        run_command(s, c, scratch);
        AcquireSRWLockExclusive(&g_dsp.lock);
        s->head = (s->head + 1) % QUEUE_LENGTH;
        s->queued--;
        MemoryBarrier(); // the output before the status that announces it
        s->status.last_processed++;
    }
}

static BOOL CALLBACK start_worker(PINIT_ONCE, void*, void**) {
    init_fft_tables();
    g_dsp.thread = CreateThread(nullptr, 0, dsp_thread, nullptr, 0, nullptr);
    if (g_dsp.thread)
        SetThreadPriority(g_dsp.thread, THREAD_PRIORITY_ABOVE_NORMAL);
    return g_dsp.thread != nullptr;
}

// --- exports -------------------------------------------------------------------------------------

static HRESULT WINAPI XDspConnectWithMaximumStreamLimit(f32* base_buffer, u32 base_buffer_length,
                                                        u32 aggregate_impulse_response_seconds,
                                                        u32 max_streams, u32 max_channels,
                                                        DspClient** handle) {
    if (!handle)
        return E_INVALIDARG;
    if (!InitOnceExecuteOnce(&g_dsp.once, start_worker, nullptr, nullptr))
        return E_OUTOFMEMORY;
    DspClient* c = (DspClient*)calloc(1, sizeof(DspClient));
    if (!c)
        return E_OUTOFMEMORY;
    c->max_streams = max_streams;
    *handle = c;
    LOG_I("apu", "XDspConnect(%u streams, %u channels, %u s of impulse responses, %u-byte buffer at %p)",
          max_streams, max_channels, aggregate_impulse_response_seconds, base_buffer_length, base_buffer);
    return S_OK;
}

static HRESULT WINAPI XDspDisconnect(DspClient* c) {
    if (!c)
        return E_INVALIDARG;
    if (c->active)
        return XDSP_E_NOT_ALL_HANDLES_DEACTIVATED;
    free(c);
    return S_OK;
}

static HRESULT WINAPI XDspActivate(DspClient* c, const DspActivation* params, DspStatus** status,
                                   DspStream** handle) {
    if (!c || !params || !status || !handle || params->type < DSP_CONVOLUTION ||
        params->type > DSP_INVERSE_FFT || params->block_frames < 4 || params->block_frames > MAX_BLOCK ||
        (params->block_frames & (params->block_frames - 1)) || params->channels < 1 || params->channels > 2)
        return E_INVALIDARG;
    if ((u32)c->active >= c->max_streams)
        return XDSP_E_NO_DEVICE_RESOURCES;
    DspStream* s = (DspStream*)calloc(1, sizeof(DspStream));
    if (!s)
        return E_OUTOFMEMORY;
    s->client = c;
    s->params = *params;
    if (params->type == DSP_CONVOLUTION) {
        u32 window = 2 * params->block_frames;
        s->partitions = params->impulse_response ? params->impulse_response_floats / window : 0;
        const u32* words = (const u32*)params->impulse_response;
        if (s->partitions && words[(usize)(s->partitions - 1) * window] == RESPONSE_SETTINGS_MARKER)
            s->partitions--; // a settings block, not a partition
        if (s->partitions) {
            u32 responses = (params->options & OPTION_STEREO_RESPONSE) && params->channels == 2 ? 2 : 1;
#if defined(__AVX2__)
            s->use_soaos8 = window >= 16u;
#else
            s->use_soaos8 = false;
#endif
            s->part_stride = s->use_soaos8 ? (window + 16u) : window;
            usize stride_floats = (usize)s->partitions * s->part_stride;
            s->history = (f32*)calloc((usize)params->channels * window, sizeof(f32));
            s->spectra = (f32*)_aligned_malloc(params->channels * stride_floats * sizeof(f32), 64);
            s->response = (f32*)_aligned_malloc(responses * stride_floats * sizeof(f32), 64);
            s->spec_nonzero = (u8*)calloc((usize)params->channels * s->partitions, sizeof(u8));
            s->resp_nonzero = (u8*)calloc((usize)responses * s->partitions, sizeof(u8));
            if (!s->history || !s->spectra || !s->response || !s->spec_nonzero || !s->resp_nonzero) {
                free(s->history);
                _aligned_free(s->spectra);
                _aligned_free(s->response);
                free(s->spec_nonzero);
                free(s->resp_nonzero);
                free(s);
                return E_OUTOFMEMORY;
            }
            memset(s->spectra, 0, params->channels * stride_floats * sizeof(f32));
            memset(s->response, 0, responses * stride_floats * sizeof(f32));
            for (u32 r = 0; r < responses; r++) {
                const f32* src_resp = params->impulse_response + (usize)r * params->impulse_response_floats;
                f32* dst_resp = s->response + (usize)r * stride_floats;
                u8* rnz = s->resp_nonzero + (usize)r * s->partitions;
                for (u32 p = 0; p < s->partitions; p++) {
                    const f32* src_p = src_resp + (usize)p * window;
                    f32* dst_p = dst_resp + (usize)p * s->part_stride;
                    rnz[p] = floats_any_nonzero(src_p, window) ? 1u : 0u;
#if defined(__AVX2__)
                    if (s->use_soaos8)
                        pack_soaos8(src_p, dst_p, window);
                    else
#endif
                        memcpy(dst_p, src_p, window * sizeof(f32));
                }
            }
        }
        // The layout of converted impulse responses is inferred (see the top of the file); these
        // numbers show whether a title's responses fit it.
        LOG_I("apu",
              "XDsp convolution: %u-frame blocks, %u channels, %u response floats (%u partitions), "
              "options 0x%x",
              params->block_frames, params->channels, params->impulse_response_floats, s->partitions,
              params->options);
    }
    InterlockedIncrement(&c->active);
    AcquireSRWLockExclusive(&g_dsp.lock);
    s->next = g_dsp.streams;
    g_dsp.streams = s;
    ReleaseSRWLockExclusive(&g_dsp.lock);
    *status = &s->status;
    *handle = s;
    return S_OK;
}

static HRESULT WINAPI XDspDeactivate(DspStream* s) {
    if (!s)
        return E_INVALIDARG;
    AcquireSRWLockExclusive(&g_dsp.lock);
    if (s->queued) {
        ReleaseSRWLockExclusive(&g_dsp.lock);
        return XDSP_E_PENDING_RESULTS;
    }
    for (DspStream** p = &g_dsp.streams; *p; p = &(*p)->next) {
        if (*p == s) {
            *p = s->next;
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_dsp.lock);
    InterlockedDecrement(&s->client->active);
    free(s->history);
    _aligned_free(s->spectra);
    _aligned_free(s->response);
    free(s->spec_nonzero);
    free(s->resp_nonzero);
    free(s);
    return S_OK;
}

// Commands are numbered from 1 per stream. A stream is submitted to from one thread at a time.
static HRESULT WINAPI XDspSubmitCommand(DspStream* s, const DspCommand* command, u32* sequence) {
    if (!s || !command || !sequence)
        return E_INVALIDARG;
    AcquireSRWLockExclusive(&g_dsp.lock);
    if (s->queued == QUEUE_LENGTH) {
        ReleaseSRWLockExclusive(&g_dsp.lock);
        return XDSP_E_QUEUE_FULL;
    }
    s->queue[(s->head + s->queued) % QUEUE_LENGTH] = *command;
    s->queued++;
    *sequence = ++s->sequence;
    s->status.last_submitted = s->sequence;
    if (g_dsp.sleeping)
        WakeConditionVariable(&g_dsp.work);
    ReleaseSRWLockExclusive(&g_dsp.lock);
    return S_OK;
}

static const HleExport k_exports[] = {
    HLE_EXPORT(XDspActivate),      HLE_EXPORT(XDspConnectWithMaximumStreamLimit),
    HLE_EXPORT(XDspDeactivate),    HLE_EXPORT(XDspDisconnect),
    HLE_EXPORT(XDspSubmitCommand),
};

extern const HleModule g_hle_module_chad = {"chad.dll", k_exports, ARRAY_COUNT(k_exports)};
