#pragma once

#include <windows.h>

#include "hle/xgameruntime/runtime_api.h"

// Screen timeout deferrals (XDisplayAcquireTimeoutDeferral / XDisplayCloseTimeoutDeferralHandle).
// A deferral keeps the host display awake (PowerRequestDisplayRequired) while its handle is open
// and the title has focus; screen timeout is blocked only while at least one handle is open.
HRESULT WINAPI XDisplayAcquireTimeoutDeferral(RuntimeSelf, HANDLE* handle);
void WINAPI XDisplayCloseTimeoutDeferralHandle(RuntimeSelf, HANDLE handle);

// Called by the window when the title gains or loses focus (initially false). Deferrals are
// ignored while the title is not focused.
void display_timeout_set_active(bool active);
