#pragma once

#include <d3d12.h>

#include "common/types.h"

// Shows console presents in the title's window.
//
// A console present hands over up to two planes: the scene and, on top of it, a HUD with
// premultiplied alpha, each placed in a normalized rectangle of the 16:9 display. The presenter
// draws them, scaled, into a flip-model swap chain on the window, letterboxed to keep the aspect
// ratio whatever the window's size.

struct PresentPlane {
    ID3D12Resource* texture; // desktop texture, in a layout shaders can read (common)
    D3D12_RECT source;       // texels to show; empty for the whole texture
    f32 dest[4];             // left, top, right, bottom, normalized to the display
    bool hdr;                // HDR10 (BT.2020 primaries, ST 2084) instead of SDR
};

#define PRESENT_MAX_PLANES 2

// Where SDR white goes in HDR output (BT.2408's reference white).
#define PRESENT_SDR_WHITE_NITS 203.0f

// Startup or presenter thread only (settings menu). Zero follows the client area;
// otherwise fit the current aspect into a 16:9 box of the requested height.
void presenter_set_output_height(u32 height);
void presenter_set_vsync(bool enabled);
bool presenter_tearing_supported();

// Whether the display the window is on shows HDR now, and then its luminance range in nits.
struct DisplayLuminance {
    f32 min, max, max_full_frame;
};
bool presenter_display_hdr(DisplayLuminance* out);

// Whether the display refreshes as frames arrive (variable refresh rate), as seen over the last presents.
bool presenter_display_vrr();

// Draws `count` planes (bottom first) on `queue` after its earlier work and presents. The swap chain
// is created on the first call's queue, which must be a direct queue. The drawing is a submission of the
// queue's slot `slot` (gpu/gpu.h), counted like the queue's other work: retire points taken after it cover
// it (the planes' textures stay alive while it reads them), and it waits for tile mapping changes as title
// work does. `number`: the submission number reserved for it (a present held back, gpu_queue_reserve),
// which every path signals, or 0 for the slot's next. Returns the value presenter_completed() reaches once
// the GPU is done with the present, 0 if nothing was drawn.
u64 presenter_present(ID3D12CommandQueue* queue, u32 slot, u64 number, const PresentPlane* planes, u32 count);

// How far the GPU has got through presents (see presenter_present); UINT64_MAX before the first.
u64 presenter_completed();
// Sets `event` once presenter_completed() reaches `value`, a value presenter_present returned.
void presenter_signal_completed(u64 value, HANDLE event);
// The swap chain's frame count. The overlay's backend ring is sized from this (its slot reuse
// safety rests on the presenter's per-frame fence gate, see gpu/overlay.cpp).
u32 presenter_frame_count();
// When the title last presented (shader_wait_now_us), 0 before its first present: waits that stall the title
// are bounded from it, under the watchdogs titles keep on frame progress.
u64 presenter_last_present_us();

// The presenter's root signature (part of its vertex shader), whose static samplers are registered with the
// layer's own (gpu/static_samplers.h) before any root signature is created.
const void* presenter_root_signature(usize* size);
