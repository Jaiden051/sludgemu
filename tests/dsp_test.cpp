// Tests for the console audio DSP (XDsp) through the module's exports: transforms round-trip, and
// convolution with simple impulse responses behaves like the filters they describe.

#include <windows.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hle/hle.h"
#include "test.h"

extern const HleModule g_hle_module_chad;

namespace {

#pragma pack(push, 1)
struct DspActivation {
    u32 type, options, block_frames, channels, impulse_response_floats;
    f32* impulse_response;
};
struct DspCommand {
    f32 begin_scale, end_scale;
    f32 *input, *output, *multiplier;
};
struct DspStatus {
    u32 last_submitted, last_processed, first_failed;
    HRESULT result;
};
#pragma pack(pop)

typedef HRESULT(WINAPI* ConnectFn)(f32*, u32, u32, u32, u32, void**);
typedef HRESULT(WINAPI* DisconnectFn)(void*);
typedef HRESULT(WINAPI* ActivateFn)(void*, const DspActivation*, DspStatus**, void**);
typedef HRESULT(WINAPI* DeactivateFn)(void*);
typedef HRESULT(WINAPI* SubmitFn)(void*, const DspCommand*, u32*);

void* chad(const char* name) {
    for (u32 i = 0; i < g_hle_module_chad.export_count; i++)
        if (!strcmp(g_hle_module_chad.exports[i].name, name))
            return g_hle_module_chad.exports[i].fn;
    return nullptr;
}

ConnectFn dsp_connect;
DisconnectFn dsp_disconnect;
ActivateFn dsp_activate;
DeactivateFn dsp_deactivate;
SubmitFn dsp_submit;

// Submits one block and waits for the worker to finish it.
bool run_block(void* stream, DspStatus* status, f32* in, f32* out, f32 begin = 1.0f, f32 end = 1.0f) {
    DspCommand c = {begin, end, in, out, nullptr};
    u32 sequence = 0;
    if (FAILED(dsp_submit(stream, &c, &sequence)))
        return false;
    for (int i = 0; i < 2000 && *(volatile u32*)&status->last_processed < sequence; i++)
        Sleep(1);
    return status->last_processed >= sequence;
}

// Worst-error accumulator that fails on NaN: fmaxf would silently drop NaN errors.
void upd_worst(f32& worst, f32 err) {
    if (err != err || err > worst)
        worst = err;
}

const u32 kBlock = 512;

} // namespace

void test_xdsp() {
    dsp_connect = (ConnectFn)chad("XDspConnectWithMaximumStreamLimit");
    dsp_disconnect = (DisconnectFn)chad("XDspDisconnect");
    dsp_activate = (ActivateFn)chad("XDspActivate");
    dsp_deactivate = (DeactivateFn)chad("XDspDeactivate");
    dsp_submit = (SubmitFn)chad("XDspSubmitCommand");
    CHECK(dsp_connect && dsp_disconnect && dsp_activate && dsp_deactivate && dsp_submit);
    if (!dsp_connect || !dsp_disconnect || !dsp_activate || !dsp_deactivate || !dsp_submit)
        return;

    static f32 in[2 * kBlock], spectrum[2 * kBlock], out[2 * kBlock], response[4 * 2 * kBlock];
    void* client = nullptr;
    CHECK(SUCCEEDED(dsp_connect(in, sizeof(in), 4, 8, 2, &client)));

    // Forward then inverse transform gives the input back; a constant has only DC.
    DspActivation fwd = {2, 0, kBlock, 1, 0, nullptr};
    DspActivation inv = {3, 0, kBlock, 1, 0, nullptr};
    DspStatus *fs = nullptr, *is = nullptr;
    void *fstream = nullptr, *istream = nullptr;
    CHECK(SUCCEEDED(dsp_activate(client, &fwd, &fs, &fstream)));
    CHECK(SUCCEEDED(dsp_activate(client, &inv, &is, &istream)));
    for (u32 i = 0; i < kBlock; i++)
        in[i] = 1.0f;
    CHECK(run_block(fstream, fs, in, spectrum));
    CHECK(fabsf(spectrum[0] - (f32)kBlock) < 1e-2f && fabsf(spectrum[1]) < 1e-3f &&
          fabsf(spectrum[2]) < 1e-3f);
    for (u32 i = 0; i < kBlock; i++)
        in[i] = sinf((f32)i * 0.37f) + 0.25f * cosf((f32)i * 1.9f);
    CHECK(run_block(fstream, fs, in, spectrum));
    CHECK(run_block(istream, is, spectrum, out));
    f32 worst = 0.0f;
    for (u32 i = 0; i < kBlock; i++)
        upd_worst(worst, fabsf(out[i] - in[i]));
    CHECK(worst < 1e-4f);
    CHECK(SUCCEEDED(dsp_deactivate(fstream)) && SUCCEEDED(dsp_deactivate(istream)));

    // Convolution with a unit impulse passes blocks through, and an impulse two blocks later
    // (partition 2) adds the block from two blocks before. A unit impulse at the start of a
    // partition transforms to all ones: DC and Nyquist 1, every bin (1, 0).
    const u32 window = 2 * kBlock;
    memset(response, 0, sizeof(response));
    for (u32 k = 0; k < window; k += 2) {
        response[k] = 1.0f;              // partition 0: impulse at 0
        response[2 * window + k] = 1.0f; // partition 2: impulse two blocks later
    }
    response[1] = 1.0f;
    response[2 * window + 1] = 1.0f;
    DspActivation conv = {1, 0, kBlock, 1, 3 * window, response};
    DspStatus* cs = nullptr;
    void* cstream = nullptr;
    CHECK(SUCCEEDED(dsp_activate(client, &conv, &cs, &cstream)));
    f32 blocks[4][kBlock];
    for (u32 b = 0; b < 4; b++)
        for (u32 i = 0; i < kBlock; i++)
            blocks[b][i] = sinf((f32)(b * kBlock + i) * 0.05f);
    for (u32 b = 0; b < 4; b++) {
        memcpy(in, blocks[b], sizeof(blocks[b]));
        CHECK(run_block(cstream, cs, in, out));
        // out = this block + the block from two blocks ago
        worst = 0.0f;
        for (u32 i = 0; i < kBlock; i++) {
            f32 expect = blocks[b][i] + (b >= 2 ? blocks[b - 2][i] : 0.0f);
            upd_worst(worst, fabsf(out[i] - expect));
        }
        CHECK(worst < 1e-3f);
    }
    // The gain ramp scales the output from begin to end across the block.
    memcpy(in, blocks[0], sizeof(blocks[0]));
    CHECK(run_block(cstream, cs, in, out, 0.0f, 0.0f));
    CHECK(fabsf(out[100]) < 1e-6f);
    CHECK(SUCCEEDED(dsp_deactivate(cstream)));

    // Every power-of-two block size 4..2048 round-trips and matches direct DFT bins (DC, Nyquist,
    // midpoint m/2, and complex signs).
    const u32 sizes[] = {4, 8, 16, 32, 64, 128, 256, 512, 1024, 2048};
    f32* tin = (f32*)malloc(2048 * sizeof(f32));
    f32* tspec = (f32*)malloc(2048 * sizeof(f32));
    f32* tout = (f32*)malloc(2048 * sizeof(f32));
    CHECK(tin && tspec && tout);
    if (tin && tspec && tout) {
        for (u32 si = 0; si < ARRAY_COUNT(sizes); si++) {
            u32 n = sizes[si];
            DspActivation fa = {2, 0, n, 1, 0, nullptr};
            DspActivation ia = {3, 0, n, 1, 0, nullptr};
            DspStatus *s1 = nullptr, *s2 = nullptr;
            void *st1 = nullptr, *st2 = nullptr;
            CHECK(SUCCEEDED(dsp_activate(client, &fa, &s1, &st1)));
            CHECK(SUCCEEDED(dsp_activate(client, &ia, &s2, &st2)));
            for (u32 i = 0; i < n; i++)
                tin[i] =
                    sinf((f32)i * 0.41f + 0.3f) + 0.35f * cosf((f32)i * 1.73f) + ((i == 1) ? 0.5f : 0.0f);
            bool ran_fwd = run_block(st1, s1, tin, tspec);
            CHECK(ran_fwd);
            if (!ran_fwd)
                return; // leak buffers: a stalled worker may still reference them
            if (n <= 128) {
                f32 dft_worst = 0.0f;
                for (u32 k = 0; k <= n / 2; k++) {
                    f64 re = 0.0, im = 0.0;
                    f64 base = -2.0 * 3.14159265358979323846 * (f64)k / (f64)n;
                    for (u32 j = 0; j < n; j++) {
                        re += (f64)tin[j] * cos(base * (f64)j);
                        im += (f64)tin[j] * sin(base * (f64)j);
                    }
                    if (k == 0)
                        upd_worst(dft_worst, fabsf(tspec[0] - (f32)re));
                    else if (k == n / 2)
                        upd_worst(dft_worst, fabsf(tspec[1] - (f32)re));
                    else {
                        upd_worst(dft_worst, fabsf(tspec[2 * k] - (f32)re));
                        upd_worst(dft_worst, fabsf(tspec[2 * k + 1] - (f32)im));
                    }
                }
                CHECK(dft_worst < 1e-3f);
            }
            bool ran_inv = run_block(st2, s2, tspec, tout);
            CHECK(ran_inv);
            if (!ran_inv)
                return; // leak buffers: a stalled worker may still reference them
            f32 rt_worst = 0.0f;
            for (u32 i = 0; i < n; i++)
                upd_worst(rt_worst, fabsf(tout[i] - tin[i]));
            CHECK(rt_worst < 1e-4f);
            CHECK(SUCCEEDED(dsp_deactivate(st1)) && SUCCEEDED(dsp_deactivate(st2)));
        }

        // Polar format round-trip (OPTION_POLAR = 0x4).
        DspActivation pfa = {2, 0x4u, 256, 1, 0, nullptr};
        DspActivation pia = {3, 0x4u, 256, 1, 0, nullptr};
        DspStatus *ps1 = nullptr, *ps2 = nullptr;
        void *pst1 = nullptr, *pst2 = nullptr;
        CHECK(SUCCEEDED(dsp_activate(client, &pfa, &ps1, &pst1)));
        CHECK(SUCCEEDED(dsp_activate(client, &pia, &ps2, &pst2)));
        for (u32 i = 0; i < 256; i++)
            tin[i] = sinf((f32)i * 0.23f) - 0.4f * cosf((f32)i * 1.11f);
        bool ran_fwd = run_block(pst1, ps1, tin, tspec);
        CHECK(ran_fwd);
        if (!ran_fwd)
            return; // leak buffers: a stalled worker may still reference them
        bool ran_inv = run_block(pst2, ps2, tspec, tout);
        CHECK(ran_inv);
        if (!ran_inv)
            return; // leak buffers: a stalled worker may still reference them
        f32 polar_worst = 0.0f;
        for (u32 i = 0; i < 256; i++)
            upd_worst(polar_worst, fabsf(tout[i] - tin[i]));
        CHECK(polar_worst < 1e-4f);
        CHECK(SUCCEEDED(dsp_deactivate(pst1)) && SUCCEEDED(dsp_deactivate(pst2)));
    }
    free(tin);
    free(tspec);
    free(tout);

    // Stereo deinterleaved + OPTION_STEREO_RESPONSE (0x2 | 0x8): left gets unity at partition 0,
    // right gets 0.5x at partition 1.
    const u32 st_block = 256, st_win = 2 * st_block, st_parts = 2;
    f32* st_resp = (f32*)calloc(2 * st_parts * st_win, sizeof(f32));
    f32* st_in = (f32*)calloc(2 * st_block, sizeof(f32));
    f32* st_out = (f32*)calloc(2 * st_block, sizeof(f32));
    f32* st_prev_r = (f32*)calloc(st_block, sizeof(f32));
    CHECK(st_resp && st_in && st_out && st_prev_r);
    if (st_resp && st_in && st_out && st_prev_r) {
        // Channel 0, partition 0: unit impulse at 0 -> all 1s.
        for (u32 k = 0; k < st_win; k += 2)
            st_resp[k] = 1.0f;
        st_resp[1] = 1.0f;
        // Channel 1, partition 1: 0.5x impulse at 0 -> all 0.5s.
        f32* r_p1 = st_resp + (usize)st_parts * st_win + st_win;
        for (u32 k = 0; k < st_win; k += 2)
            r_p1[k] = 0.5f;
        r_p1[1] = 0.5f;
        DspActivation sconv = {1, 0x2u | 0x8u, st_block, 2, st_parts * st_win, st_resp};
        DspStatus* scs = nullptr;
        void* scstream = nullptr;
        CHECK(SUCCEEDED(dsp_activate(client, &sconv, &scs, &scstream)));
        for (u32 b = 0; b < 3; b++) {
            for (u32 i = 0; i < st_block; i++) {
                st_in[i] = sinf((f32)(b * st_block + i) * 0.09f);
                st_in[st_block + i] = cosf((f32)(b * st_block + i) * 0.13f);
            }
            bool ran = run_block(scstream, scs, st_in, st_out);
            CHECK(ran);
            if (!ran)
                return; // leak buffers: a stalled worker may still reference them
            f32 sw = 0.0f;
            for (u32 i = 0; i < st_block; i++) {
                upd_worst(sw, fabsf(st_out[i] - st_in[i]));
                f32 expect_r = b >= 1 ? 0.5f * st_prev_r[i] : 0.0f;
                upd_worst(sw, fabsf(st_out[st_block + i] - expect_r));
            }
            CHECK(sw < 1e-3f);
            memcpy(st_prev_r, st_in + st_block, st_block * sizeof(f32));
        }
        CHECK(SUCCEEDED(dsp_deactivate(scstream)));
    }
    free(st_resp);
    free(st_in);
    free(st_out);
    free(st_prev_r);

    // Delayed impulse response with non-zero imaginary spectrum bins across 5 partitions: impulse
    // at d0=13 (gain 1.0) in partition 0, d2=37 (gain -0.4) in partition 2, and d4=7 (gain 0.25)
    // in partition 4. Exercises both 4-partition accumulation and the scalar-count tail with full
    // real/imag complex MAC and slot wrap-around.
    const u32 c_block = 256, c_win = 2 * c_block, c_parts = 5, c_blocks = 6;
    const u32 d0 = 13, d2 = 37, d4 = 7;
    f32* c_resp = (f32*)calloc((usize)c_parts * c_win, sizeof(f32));
    f32* c_in = (f32*)calloc(c_block, sizeof(f32));
    f32* c_out = (f32*)calloc(c_block, sizeof(f32));
    f32* c_hist = (f32*)calloc((usize)c_blocks * c_block, sizeof(f32));
    CHECK(c_resp && c_in && c_out && c_hist);
    if (c_resp && c_in && c_out && c_hist) {
        auto fill_impulse = [&](f32* dst, u32 delay, f32 gain) {
            dst[0] = gain;
            dst[1] = (delay & 1) ? -gain : gain;
            for (u32 k = 1; k < c_win / 2; k++) {
                f64 ang = -2.0 * 3.14159265358979323846 * (f64)k * (f64)delay / (f64)c_win;
                dst[2 * k] = gain * (f32)cos(ang);
                dst[2 * k + 1] = gain * (f32)sin(ang);
            }
        };
        fill_impulse(c_resp, d0, 1.0f);
        fill_impulse(c_resp + 2 * c_win, d2, -0.4f);
        fill_impulse(c_resp + 4 * c_win, d4, 0.25f);
        DspActivation dconv = {1, 0, c_block, 1, c_parts * c_win, c_resp};
        DspStatus* dcs = nullptr;
        void* dcstream = nullptr;
        CHECK(SUCCEEDED(dsp_activate(client, &dconv, &dcs, &dcstream)));
        for (u32 b = 0; b < c_blocks; b++) {
            for (u32 i = 0; i < c_block; i++) {
                f32 v = sinf((f32)(b * c_block + i) * 0.17f) + 0.3f * cosf((f32)(b * c_block + i) * 0.71f);
                c_in[i] = v;
                c_hist[b * c_block + i] = v;
            }
            bool ran = run_block(dcstream, dcs, c_in, c_out);
            CHECK(ran);
            if (!ran)
                return; // leak buffers: a stalled worker may still reference them
            f32 dw = 0.0f;
            for (u32 i = 0; i < c_block; i++) {
                u32 t = b * c_block + i;
                f32 expect = 0.0f;
                if (t >= d0)
                    expect += c_hist[t - d0];
                if (t >= 2 * c_block + d2)
                    expect += -0.4f * c_hist[t - (2 * c_block + d2)];
                if (t >= 4 * c_block + d4)
                    expect += 0.25f * c_hist[t - (4 * c_block + d4)];
                upd_worst(dw, fabsf(c_out[i] - expect));
            }
            CHECK(dw < 1e-3f);
        }
        CHECK(SUCCEEDED(dsp_deactivate(dcstream)));
    }
    free(c_resp);
    free(c_in);
    free(c_out);
    free(c_hist);

    // Max-size convolution (2048-frame blocks, 4096 window): partition 0 passes the block through,
    // partition 1 adds -0.5 of the block from one block and 3 samples earlier.
    {
        const u32 m_block = 2048, m_win = 2 * m_block, m_delay = 3;
        f32* m_resp = (f32*)calloc((usize)2 * m_win, sizeof(f32));
        f32* m_in = (f32*)calloc(m_block, sizeof(f32));
        f32* m_out = (f32*)calloc(m_block, sizeof(f32));
        f32* m_prev = (f32*)calloc(m_block, sizeof(f32));
        CHECK(m_resp && m_in && m_out && m_prev);
        if (m_resp && m_in && m_out && m_prev) {
            m_resp[0] = 1.0f;
            m_resp[1] = 1.0f;
            for (u32 k = 1; k != m_win / 2; k++)
                m_resp[2 * k] = 1.0f;
            f32* rp1 = m_resp + m_win;
            rp1[0] = -0.5f;
            rp1[1] = (m_delay & 1) ? 0.5f : -0.5f;
            for (u32 k = 1; k != m_win / 2; k++) {
                f64 ang = -2.0 * 3.14159265358979323846 * (f64)k * (f64)m_delay / (f64)m_win;
                rp1[2 * k] = -0.5f * (f32)cos(ang);
                rp1[2 * k + 1] = -0.5f * (f32)sin(ang);
            }
            DspActivation mconv = {1, 0, m_block, 1, 2 * m_win, m_resp};
            DspStatus* mcs = nullptr;
            void* mcstream = nullptr;
            CHECK(SUCCEEDED(dsp_activate(client, &mconv, &mcs, &mcstream)));
            f32 m_worst = 0.0f;
            for (u32 b = 0; b != 2; b++) {
                for (u32 i = 0; i != m_block; i++)
                    m_in[i] = sinf((f32)(b * m_block + i) * 0.13f) +
                              0.4f * cosf((f32)(b * m_block + i) * 0.71f);
                bool ran = run_block(mcstream, mcs, m_in, m_out);
                CHECK(ran);
                if (!ran)
                    return; // leak buffers: a stalled worker may still reference them
                for (u32 i = 0; i != m_block; i++) {
                    f32 expect = m_in[i];
                    if (b != 0 && i >= m_delay)
                        expect -= 0.5f * m_prev[i - m_delay];
                    upd_worst(m_worst, fabsf(m_out[i] - expect));
                }
                memcpy(m_prev, m_in, m_block * sizeof(f32));
            }
            CHECK(1e-3f > m_worst);
            CHECK(SUCCEEDED(dsp_deactivate(mcstream)));
        }
        free(m_resp);
        free(m_in);
        free(m_out);
        free(m_prev);
    }

    // Small block size (4 frames, window = 8): exercises the non-SoAoS-8 scalar MAC fallback.
    {
        const u32 s_block = 4, s_win = 8, s_parts = 2;
        f32 s_resp[s_parts * s_win] = {};
        for (u32 k = 0; k < s_win; k += 2) {
            s_resp[k] = 1.0f;
            s_resp[s_win + k] = 0.5f;
        }
        s_resp[1] = 1.0f;
        s_resp[s_win + 1] = 0.5f;
        DspActivation sconv = {1, 0, s_block, 1, s_parts * s_win, s_resp};
        DspStatus* scs = nullptr;
        void* scstream = nullptr;
        CHECK(SUCCEEDED(dsp_activate(client, &sconv, &scs, &scstream)));
        f32 sin_b[3][s_block] = {
            {0.25f, -0.5f, 0.75f, -0.125f},
            {0.5f, 0.25f, -0.25f, 0.875f},
            {0.0f, 0.0f, 0.0f, 0.0f},
        };
        f32 sout[s_block] = {};
        for (u32 b = 0; b < 3; b++) {
            bool ran = run_block(scstream, scs, sin_b[b], sout);
            CHECK(ran);
            if (!ran)
                return;
            f32 sw = 0.0f;
            for (u32 i = 0; i < s_block; i++) {
                f32 expect = sin_b[b][i] + (b >= 1 ? 0.5f * sin_b[b - 1][i] : 0.0f);
                upd_worst(sw, fabsf(sout[i] - expect));
            }
            CHECK(sw < 1e-4f);
        }
        CHECK(SUCCEEDED(dsp_deactivate(scstream)));
    }

    // Sparse zero partitions + active -> silent -> full tail decay -> active resume:
    // Partitions 1, 2, 4, 5 are all zeros; partitions 0 (d=5, g=1.0), 3 (d=19, g=-0.5), and
    // 6 (d=11, g=0.25) are active. Verifies silence skipping does not truncate reverb tails
    // while non-zero delay slots remain, and produces exact zeros once drained.
    {
        const u32 z_block = 128, z_win = 2 * z_block, z_parts = 7, z_blocks = 12;
        f32* z_resp = (f32*)calloc((usize)z_parts * z_win, sizeof(f32));
        f32* z_in = (f32*)calloc(z_block, sizeof(f32));
        f32* z_out = (f32*)calloc(z_block, sizeof(f32));
        f32* z_hist = (f32*)calloc((usize)z_blocks * z_block, sizeof(f32));
        CHECK(z_resp && z_in && z_out && z_hist);
        if (z_resp && z_in && z_out && z_hist) {
            auto fill_imp = [&](f32* dst, u32 delay, f32 gain) {
                dst[0] = gain;
                dst[1] = (delay & 1) ? -gain : gain;
                for (u32 k = 1; k < z_win / 2; k++) {
                    f64 ang = -2.0 * 3.14159265358979323846 * (f64)k * (f64)delay / (f64)z_win;
                    dst[2 * k] = gain * (f32)cos(ang);
                    dst[2 * k + 1] = gain * (f32)sin(ang);
                }
            };
            fill_imp(z_resp + 0 * z_win, 5, 1.0f);
            fill_imp(z_resp + 3 * z_win, 19, -0.5f);
            fill_imp(z_resp + 6 * z_win, 11, 0.25f);
            DspActivation zconv = {1, 0, z_block, 1, z_parts * z_win, z_resp};
            DspStatus* zcs = nullptr;
            void* zcstream = nullptr;
            CHECK(SUCCEEDED(dsp_activate(client, &zconv, &zcs, &zcstream)));
            for (u32 b = 0; b < z_blocks; b++) {
                // Active on block 0 and block 10; exact silence on blocks 1..9 and 11.
                bool active = (b == 0 || b == 10);
                for (u32 i = 0; i < z_block; i++) {
                    f32 v =
                        active ? (sinf((f32)(b * z_block + i) * 0.21f) + 0.4f * cosf((f32)i * 0.63f)) : 0.0f;
                    z_in[i] = v;
                    z_hist[b * z_block + i] = v;
                }
                bool ran = run_block(zcstream, zcs, z_in, z_out);
                CHECK(ran);
                if (!ran)
                    return;
                f32 zw = 0.0f;
                for (u32 i = 0; i < z_block; i++) {
                    u32 t = b * z_block + i;
                    f32 expect = 0.0f;
                    if (t >= 5)
                        expect += z_hist[t - 5];
                    if (t >= 3 * z_block + 19)
                        expect += -0.5f * z_hist[t - (3 * z_block + 19)];
                    if (t >= 6 * z_block + 11)
                        expect += 0.25f * z_hist[t - (6 * z_block + 11)];
                    upd_worst(zw, fabsf(z_out[i] - expect));
                }
                CHECK(zw < 1e-3f);
                if (b == 8 || b == 9) {
                    // Delay line has fully drained: must be exact zeros.
                    for (u32 i = 0; i < z_block; i++)
                        CHECK(z_out[i] == 0.0f);
                }
            }
            CHECK(SUCCEEDED(dsp_deactivate(zcstream)));
        }
        free(z_resp);
        free(z_in);
        free(z_out);
        free(z_hist);
    }

    // Non-unit linear gain ramp on both mono (planar AVX2) and stereo interleaved outputs.
    {
        const u32 r_block = 128, r_win = 2 * r_block;
        f32* r_resp = (f32*)calloc(r_win, sizeof(f32));
        f32* r_in = (f32*)calloc(2 * r_block, sizeof(f32));
        f32* r_out = (f32*)calloc(2 * r_block, sizeof(f32));
        CHECK(r_resp && r_in && r_out);
        if (r_resp && r_in && r_out) {
            for (u32 k = 0; k < r_win; k += 2)
                r_resp[k] = 1.0f;
            r_resp[1] = 1.0f;
            for (u32 ch_count = 1; ch_count <= 2; ch_count++) {
                DspActivation rconv = {1, 0, r_block, ch_count, r_win, r_resp};
                DspStatus* rcs = nullptr;
                void* rcstream = nullptr;
                CHECK(SUCCEEDED(dsp_activate(client, &rconv, &rcs, &rcstream)));
                for (u32 i = 0; i < r_block * ch_count; i++)
                    r_in[i] = sinf((f32)i * 0.19f + 0.2f);
                bool ran = run_block(rcstream, rcs, r_in, r_out, 0.25f, 0.75f);
                CHECK(ran);
                if (!ran)
                    return;
                f32 rw = 0.0f;
                f32 step = (0.75f - 0.25f) / (f32)r_block;
                for (u32 i = 0; i < r_block; i++) {
                    f32 g = 0.25f + (f32)i * step;
                    for (u32 ch = 0; ch < ch_count; ch++) {
                        u32 idx = (ch_count == 1) ? i : (i * 2 + ch);
                        upd_worst(rw, fabsf(r_out[idx] - r_in[idx] * g));
                    }
                }
                CHECK(rw < 1e-3f);
                CHECK(SUCCEEDED(dsp_deactivate(rcstream)));
            }
        }
        free(r_resp);
        free(r_in);
        free(r_out);
    }

    // Offline benchmark: 1024-frame, 80-partition mono convolution (500 blocks, matching title IRs).
    const u32 bench_block = 1024, bench_win = 2 * bench_block, bench_parts = 80, bench_blocks = 500;
    f32* b_resp = (f32*)calloc((usize)bench_parts * bench_win, sizeof(f32));
    f32* b_in = (f32*)calloc(bench_block, sizeof(f32));
    f32* b_out = (f32*)calloc(bench_block, sizeof(f32));
    CHECK(b_resp && b_in && b_out);
    if (b_resp && b_in && b_out) {
        f64 gain_sum = 0.0;
        for (u32 p = 0; p < bench_parts; p++) {
            // Delta at the partition start with gain 1/(80+p): the same MAC/FFT work as any
            // spectrum, and a known steady state (below) once every slot holds the same window.
            f32 gain = 1.0f / (f32)(bench_parts + p);
            gain_sum += (f64)gain;
            f32* rp = b_resp + (usize)p * bench_win;
            rp[0] = gain;
            rp[1] = gain;
            for (u32 k = 1; k < bench_win / 2; k++) {
                rp[2 * k] = gain;
                rp[2 * k + 1] = 0.0f;
            }
        }
        for (u32 i = 0; i < bench_block; i++)
            b_in[i] = sinf((f32)i * 0.11f) + 0.3f * cosf((f32)i * 0.47f);
        DspActivation bconv = {1, 0, bench_block, 1, bench_parts * bench_win, b_resp};
        DspStatus* bcs = nullptr;
        void* bcstream = nullptr;
        CHECK(SUCCEEDED(dsp_activate(client, &bconv, &bcs, &bcstream)));
        bool ran = run_block(bcstream, bcs, b_in, b_out); // warm up worker
        CHECK(ran);
        if (!ran)
            return; // leak buffers: a stalled worker may still reference them
        LARGE_INTEGER freq = {}, t0 = {}, t1 = {};
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&t0);
        u32 last_seq = *(volatile u32*)&bcs->last_processed;
        // Bounded completion, as in run_block: fail fast after 2 s elapsed QPC while yielding via
        // SwitchToThread() so default 15.6 ms Sleep(1) granularity does not distort worker throughput.
        const LONGLONG max_wait_ticks = freq.QuadPart * 2;
        auto wait_outstanding = [&](u32 bound) {
            LARGE_INTEGER w0 = {}, wnow = {};
            QueryPerformanceCounter(&w0);
            for (;;) {
                if ((s32)bound - (s32)(last_seq - *(volatile u32*)&bcs->last_processed) > 0)
                    return true;
                QueryPerformanceCounter(&wnow);
                if (wnow.QuadPart - w0.QuadPart >= max_wait_ticks)
                    return false;
                SwitchToThread();
            }
        };
        bool submitted_all = true;
        for (u32 b = 0; b < bench_blocks; b++) {
            submitted_all = wait_outstanding(48);
            if (!submitted_all)
                break;
            DspCommand cmd = {1.0f, 1.0f, b_in, b_out, nullptr};
            if (FAILED(dsp_submit(bcstream, &cmd, &last_seq))) {
                submitted_all = false;
                break;
            }
        }
        // Drain even after a submit error: queued commands still reference b_in/b_out.
        bool drained = wait_outstanding(1);
        QueryPerformanceCounter(&t1);
        bool completed = submitted_all && drained;
        CHECK(completed);
        if (!drained)
            return; // leak bench buffers/stream: queued work may still reference them
        if (completed) {
            // Identical input blocks: after 80 partitions (20 groups of 4) and several slot wraps
            // (500 blocks), every slot holds the same window, so the delta-partition output is
            // gain_sum * input in every sample. (Identical windows cannot catch a wrong slot
            // permutation; the delayed-impulse test above covers slot order.)
            f32 bench_worst = 0.0f;
            for (u32 i = 0; i != bench_block; i++)
                upd_worst(bench_worst, fabsf(b_out[i] - (f32)(gain_sum * (f64)b_in[i])));
            CHECK(3e-3f > bench_worst);
            f64 total_ms = (f64)(t1.QuadPart - t0.QuadPart) * 1000.0 / (f64)freq.QuadPart;
            printf("xdsp bench (%u-frame, %u partitions, %u blocks): %.2f ms (%.3f ms/block)\n", bench_block,
                   bench_parts, bench_blocks, total_ms, total_ms / (f64)bench_blocks);
        }
        CHECK(SUCCEEDED(dsp_deactivate(bcstream)));
    }
    free(b_resp);
    free(b_in);
    free(b_out);

    CHECK(SUCCEEDED(dsp_disconnect(client)));
}
