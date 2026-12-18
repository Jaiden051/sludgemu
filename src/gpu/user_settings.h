#pragma once

// Saved preferences, not the effective launch options: never persist command-line overrides.
struct UserSettings {
    float opacity = 0.92f, scale = 1.0f;
    bool graph = true, memory = true, streaming = true;
    bool fullscreen = false, dlss = true, no_warm_pipelines = false;
    bool gpu_debug = false, gpu_dred = false, gpu_serialize = false, frame_stats = false;
};

UserSettings user_settings_load();
bool user_settings_save(const UserSettings& settings);
