#pragma once

enum class UpscaleMode : int { Automatic, Quality, Balanced, Performance, UltraPerformance };
inline constexpr unsigned output_heights[] = {0, 720, 900, 1080, 1440, 2160};

// Saved preferences, not the effective launch options: never persist command-line overrides.
struct UserSettings {
    float opacity = 0.92f, scale = 1.0f;
    bool graph = true, memory = true, streaming = true;
    bool fullscreen = false, dlss = true, no_warm_pipelines = false;
    unsigned output_height = 0;
    bool vsync = true;
    UpscaleMode dlss_mode = UpscaleMode::Quality, fsr_mode = UpscaleMode::Automatic;
    bool gpu_debug = false, gpu_dred = false, gpu_serialize = false, frame_stats = false;
    // Normalized [0,1] position of the HUD within its margins.
    float hud_x = 0.0f, hud_y = 0.0f;
};

UserSettings user_settings_load();
bool user_settings_save(const UserSettings& settings);
