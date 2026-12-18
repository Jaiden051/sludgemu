#pragma once

#include "gpu/user_settings.h"

// AMD FidelityFX upscaler HLE (amd_fidelityfx_loader_xbox.dll): the title's FSR quality preference.

// The render ratio and render size FSR answers with. An explicit mode answers those two queries for
// itself, so a title that asks FSR for its render size renders at the preferred ratio. Startup-only:
// call before the title runs (the value is read without synchronization). Automatic keeps the title's
// own choice. No effect while DLSS is enabled: it owns the title's sizes then.
void ffx_set_quality_mode(UpscaleMode mode);
// Whether the title asked FSR for a render ratio or size and got an answer (for UI status).
bool ffx_quality_queried();
