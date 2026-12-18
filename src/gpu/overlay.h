#pragma once

#include <dxgi.h>
#include <windows.h>

#include "common/types.h"

// Native in-game overlay (Dear ImGui via the official D3D12 backend, ImPlot for the frametime
// graph), drawn by the presenter on top of the title's planes, inside the presenter's own
// command list, queue slot and fence.
//
// Two independent surfaces, one context:
// - the compact performance HUD (window_overlay_key_name, default Insert), and
// - the settings panel (window_settings_key_name, default Home).
// Each key toggles only its own surface: closing the HUD leaves the panel open and vice versa.
// While only the HUD is shown, no input is polled and no window messages are taken from the
// title; while only the panel is open, no telemetry is polled or recorded (a hidden HUD never
// counts presents nobody is looking at).
//
// Preferences are the shared gpu/user_settings.h record, read on first activation and written
// back by the panel (debounced until the control settles), so HUD layout, fullscreen and the
// launch-time options persist across titles and launches. Command-line flags still win for the
// session and are never persisted.
//
// Laziness: before the first activation (a hotkey or SLUDGE_OVERLAY=1) no ImGui context, font,
// heap, queue or device object exists and nothing is polled. Costly telemetry is polled on the
// present thread at most every OVERLAY_POLL_INTERVAL_US (see gpu/overlay_telemetry.h), only
// while the HUD is visible.

struct ID3D12CommandQueue;
struct ID3D12GraphicsCommandList;

// True while either surface is up.
bool overlay_active();
// The presenter reports only successful native presents, under its lock.
void overlay_presented(u64 now_us);

// Permanently disables the overlay. The presenter calls this at entry when a present arrives
// on any queue other than the swap chain's: the shared presenter fence can then be satisfied
// by that queue's Signal while this queue's work still runs, voiding the backend ring gate
// (see overlay.cpp). Latching before that present draws or signals keeps every recorded draw
// safe; the overlay simply never draws again.
void overlay_second_queue_seen();

// Consumes pending hotkey presses (platform/window.cpp) and the SLUDGE_OVERLAY=1 activation.
// Called once per presenter_present under the presenter lock. While nothing is visible this is
// the toggle-counter reads only: no timestamp or delta processing happens until the HUD is
// shown, and showing it clears any frametime history gathered before (see overlay.cpp).
void overlay_poll_toggles();

// Whether the settings panel is open and taking the mouse. The window procedure consults this
// (volatile reads, no lock) to route mouse messages into overlay_window_message instead of the
// title; when false every message goes to the title.
bool overlay_panel_open();

// Bounded mouse-event handoff, called from the window procedure on the window's own thread.
// This thread never touches ImGui (the present thread owns the context and drains the ring):
// translation needs no Win32 calls and takes no lock that frame building shares. Returns true
// when the message was an input message the panel consumed.
bool overlay_window_message(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

// Draws the overlay into `list` for this present (the presenter has already bound the frame's
// render target, viewport and scissor, and calls this after the title's planes, only for
// presents it will actually submit). `now_us` is the presenter's entry timestamp for this
// present; the frametime ring records successful draws only, never dropped presents. `queue`
// must be the queue the list executes on: draws arriving on any other queue are skipped (the
// backend's frame ring is single-queue by construction, see overlay.cpp). `hdr`: the target holds
// HDR10. Returns false (recording nothing) when skipped or unavailable.
bool overlay_draw(ID3D12GraphicsCommandList* list, ID3D12CommandQueue* queue, DXGI_FORMAT rtv_format,
                  bool hdr, u32 width, u32 height, u64 now_us);
