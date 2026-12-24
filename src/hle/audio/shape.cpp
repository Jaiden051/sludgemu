// SHAPE flowgraphs: what the audio hardware does with sound after decoding it (see apu.h).
//
// A graph is a list of 64-bit commands over mono mix buffers of 128 samples. Sample rate converters (SRC)
// play XMA contexts into mix buffers, and DMA moves mix buffers to and from rings in APU memory.

#include <string.h>

#include "common/log.h"
#include "hle/audio/apu.h"

#define COMMAND_ALLOC_MIX_BUFFER 0x01
#define COMMAND_SRC              0x02
#define COMMAND_DMA              0x10
#define COMMAND_DISABLED         0x40

#define SRC_STOPPED      0
#define SRC_STOP_AT_END  2
#define SRC_ONE          (1u << 18)          // of the sampling increments
#define SRC_MAX_CONSUMED (8 * SHAPE_SAMPLES) // the increments' 21 bits stay below 8

struct SrcContext {
    u32 status;
    u32 increment : 21, : 1, command : 2, : 8;
    u32 sample_count;
    u32 sample_pointer;
    u32 increment_target : 21, : 11;
    u32 fraction; // reserved: ours, how far between two samples playback stands
    u32 reserved[2];
};
static_assert(sizeof(SrcContext) == 32, "SRC context layout");

struct DmaContext {
    u32 status;
    u32 read : 5, : 3, write : 5, : 3, full : 1, : 15;
    u32 address; // the low 9 bits aren't part of it
    u32 last_frame : 5, : 3, floats : 1, : 7, last_channel : 3, : 5, channel : 3, : 5;
};
static_assert(sizeof(DmaContext) == 16, "DMA context layout");

static struct {
    SrcContext* src;
    DmaContext* dma;
    u32 src_count;
    u32 dma_count;
    u32 xma_count;
} g_shape;

static f32 g_mix[8192][SHAPE_SAMPLES]; // by virtual number; pages are only there once used

void shape_set_contexts(void* src, u32 src_count, void* dma, u32 dma_count, u32 xma_count) {
    g_shape = {(SrcContext*)src, (DmaContext*)dma, src_count, dma_count, xma_count};
}

static u32 bits(u64 command, u32 shift, u32 count) {
    return (u32)(command >> shift) & ((1u << count) - 1);
}

// shortcut: interpolates between two samples, as XAudio2 does; the hardware filters over more of them, which
// matters for titles that pitch sounds here. Blocks to skip aren't skipped either: use XMA's own field.
static void run_src(u32 index, f32* left, f32* right) {
    if (index >= g_shape.src_count)
        return;
    SrcContext* c = &g_shape.src[index];
    if (c->command == SRC_STOPPED)
        return;
    if (index >= g_shape.xma_count) {
        LOG_W_ONCE("apu", "playing PCM contexts in flowgraphs isn't supported");
        return;
    }
    u32 at[SHAPE_SAMPLES], position = c->fraction % SRC_ONE;
    s32 increment = (s32)c->increment, change = (s32)c->increment_target - increment;
    for (s32 i = 0; i < SHAPE_SAMPLES; i++) {
        at[i] = position;
        position += (u32)(increment + change * (i + 1) / SHAPE_SAMPLES);
    }
    // The last sample may lie between the last one consumed and the one after it.
    s16 in[SRC_MAX_CONSUMED + 2][2] = {};
    u32 consumed = position / SRC_ONE;
    u32 channels, got = xma_take(index, consumed, in, &channels);
    // Missing samples play as silence, so that one voice short of input doesn't hold up the others.
    for (u32 i = 0; i < SHAPE_SAMPLES; i++) {
        const s16* s = in[at[i] / SRC_ONE];
        f32 t = (f32)(at[i] % SRC_ONE) / SRC_ONE;
        left[i] += (s[0] + (s[2] - s[0]) * t) / 32768.0f;
        if (channels == 2)
            right[i] += (s[1] + (s[3] - s[1]) * t) / 32768.0f;
    }
    c->increment = c->increment_target;
    c->fraction = position % SRC_ONE;
    c->sample_count += consumed;
    if (got < consumed && c->command == SRC_STOP_AT_END)
        c->command = SRC_STOPPED;
}

static void run_dma(u32 index, bool to_mix, f32* mix) {
    if (index >= g_shape.dma_count)
        return;
    DmaContext* c = &g_shape.dma[index];
    u32 frames = c->last_frame + 1u, channels = c->last_channel + 1u;
    u32 bytes = SHAPE_SAMPLES * sizeof(f32), frame = to_mix ? c->read : c->write;
    u32 address = (c->address & ~511u) + (frame % frames * channels + c->channel) * bytes;
    f32* data = (f32*)apu_ptr(address);
    if (!data || !apu_ptr(address + bytes - 1))
        return;
    if (!c->floats) {
        LOG_W_ONCE("apu", "flowgraph transfers of integer samples aren't supported");
        return;
    }
    if (to_mix) {
        if (c->read == c->write && !c->full)
            return; // nothing in the ring: silence
        for (u32 i = 0; i < SHAPE_SAMPLES; i++)
            mix[i] += data[i];
        c->read = (frame + 1) % frames;
        c->full = 0;
    } else {
        if (c->full) {
            LOG_W_ONCE("apu", "a flowgraph's output has no room, samples are lost");
            return;
        }
        memcpy(data, mix, bytes);
        c->write = (frame + 1) % frames;
        c->full = c->write == c->read;
    }
}

void shape_increment_dma(u32 index, u32 count, bool read) {
    if (index >= g_shape.dma_count || !count)
        return;
    DmaContext* c = &g_shape.dma[index];
    u32 frames = c->last_frame + 1u;
    if (read) {
        c->read = (c->read + count) % frames;
        c->full = 0;
    } else {
        c->write = (c->write + count) % frames;
        c->full = c->write == c->read;
    }
}

// shortcut: commands run in the order they are listed, inputs before what uses them; the hardware waits for a
// mix buffer's inputs wherever they are.
void shape_run_flowgraph(u32 flowgraph, u32 count) {
    const u64* commands = (const u64*)apu_ptr(flowgraph);
    if (!commands || !count || !apu_ptr(flowgraph + count * sizeof(u64) - 1))
        return;
    for (u32 i = 0; i < count; i++) {
        u64 c = commands[i];
        if (c & COMMAND_DISABLED)
            continue;
        switch (bits(c, 0, 5)) {
        case COMMAND_ALLOC_MIX_BUFFER:
            memset(g_mix[bits(c, 33, 13)], 0, sizeof(g_mix[0]));
            break;
        case COMMAND_SRC:
            run_src(bits(c, 13, 12), g_mix[bits(c, 25, 13)], g_mix[bits(c, 38, 13)]);
            break;
        case COMMAND_DMA:
            run_dma(bits(c, 27, 12), bits(c, 13, 1), g_mix[bits(c, 14, 13)]);
            break;
        default:
            LOG_W_ONCE("apu", "flowgraph command %u isn't supported", bits(c, 0, 5));
            break;
        }
    }
}
