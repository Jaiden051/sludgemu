#pragma once

#include <windows.h>

#include "common/types.h"

// Makes the title's top-level window behave like a native desktop game window: normal resizable
// frame, sensible initial size, F11 / Alt+Enter borderless fullscreen, closing the window exits.
//
// The title keeps rendering at its own (console) resolution: its messages (WM_SIZE) and
// GetClientRect report the size it asked for, while the host window is fitted to the work area
// and the presenter scales to the real client area. Resizing never reaches the title's swapchain
// logic.

void window_init(const wchar_t* display_name);

HWND window_main();
// The real (host) client size in pixels: the presenter scales its output to this.
void window_client_size(u32* width, u32* height);
// Whether fullscreen is requested (the startup setting, the overlay menu or F11). True also before
// the title's top-level window exists, so a startup request is observable from the first frame.
bool window_is_fullscreen();
// Requests borderless fullscreen on or off. Thread-safe: main calls it at startup (before the
// window exists, applied once the title shows its window) and the overlay's present thread calls
// it from the menu; the window thread performs the window changes.
void window_set_fullscreen(bool fullscreen);
// Refresh rate in Hz of the monitor the window is on (the primary one before there is a window).
u32 window_refresh_rate();
void window_toggle_fullscreen();
void window_ensure_visible();
// F12 presses not taken yet (graphics debugger captures): true once per press.
bool window_take_capture_request();
// The presenter consumes one toggle per key press (no auto-repeat).
bool window_take_overlay_toggle();
bool window_take_overlay_panel_toggle();

// Canonical names of the active bindings, including defaults for invalid pairs.
const char* window_overlay_key_name();
const char* window_settings_key_name();
