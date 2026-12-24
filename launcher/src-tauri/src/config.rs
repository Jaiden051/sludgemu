use serde::{Deserialize, Serialize};
use std::collections::{BTreeMap, BTreeSet};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::Mutex;
use std::time::{SystemTime, UNIX_EPOCH};

/// Native buffer sizes in src/main.cpp (watch_write[128], trace_exec[256]).
pub const WATCH_WRITE_MAX: usize = 127;
pub const TRACE_EXEC_MAX: usize = 255;
pub const TITLE_ARGS_MAX: usize = 1024;
pub const SECONDS_MAX: u32 = 86_400;

/// The bindings the native window accepts (k_hotkeys in
/// src/platform/window.cpp). F1 is GameInput's menu button, F9 captures
/// frame dumps and F10 opens the system menu, so they are not offered.
pub const HOTKEY_KEYS: [&str; 9] = ["Insert", "Home", "F2", "F3", "F4", "F5", "F6", "F7", "F8"];
pub const DEFAULT_OVERLAY_KEY: &str = "Insert";
pub const DEFAULT_SETTINGS_KEY: &str = "Home";

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct Hotkeys {
    pub overlay: String,
    pub settings: String,
}

impl Default for Hotkeys {
    fn default() -> Self {
        Hotkeys {
            overlay: DEFAULT_OVERLAY_KEY.to_string(),
            settings: DEFAULT_SETTINGS_KEY.to_string(),
        }
    }
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase", default)]
pub struct Profile {
    pub local_players: u8,
    pub lan_port: u16,
    pub model: String,
    pub upscaler: String,
    pub log_level: String,
    pub kbm: bool,
    pub console: bool,
    pub gpu_debug: bool,
    pub gpu_dred: bool,
    pub gpu_serialize: bool,
    pub gpu_warp: bool,
    pub frame_stats: bool,
    pub no_warm_pipelines: bool,
    pub overlay: String,
    pub shader_cache: String,
    pub shader_backend: String,
    pub dxil_validate: bool,
    pub frame_dump: bool,
    pub frame_dump_at: u32,
    pub break_on_stub: bool,
    pub profile: bool,
    pub dump_threads_after: u32,
    pub watch_write: String,
    pub trace_exec: String,
    pub title_args: String,
}

impl Default for Profile {
    fn default() -> Self {
        Profile {
            local_players: 1,
            lan_port: 0,
            model: "auto".to_string(),
            // No --upscaler argument: the native runtime prefers DLSS Quality
            // where the GPU supports it and falls back to FidelityFX.
            upscaler: "auto".to_string(),
            log_level: "info".to_string(),
            kbm: false,
            console: false,
            gpu_debug: false,
            gpu_dred: false,
            gpu_serialize: false,
            gpu_warp: false,
            frame_stats: false,
            no_warm_pipelines: false,
            overlay: "inherit".to_string(),
            shader_cache: "inherit".to_string(),
            shader_backend: "inherit".to_string(),
            dxil_validate: false,
            frame_dump: false,
            frame_dump_at: 0,
            break_on_stub: false,
            profile: false,
            dump_threads_after: 0,
            watch_write: String::new(),
            trace_exec: String::new(),
            title_args: String::new(),
        }
    }
}

fn one_of(value: &str, allowed: &[&str], what: &str) -> Result<(), String> {
    if allowed.contains(&value) {
        Ok(())
    } else {
        Err(format!("Unknown {} setting: {}", what, value))
    }
}

fn has_control_except_tab(s: &str) -> bool {
    s.chars().any(|c| c.is_control() && c != '\t')
}

/// Mirrors validateProfile in src/lib/args.ts; enforced again at launch so a
/// hand-edited config cannot smuggle values past the frontend checks.
pub fn validate_profile(p: &Profile) -> Result<(), String> {
    if !(1..=4).contains(&p.local_players) {
        return Err("Choose one to four local players.".to_string());
    }
    if p.lan_port != 0 && p.lan_port < 1024 {
        return Err("Preferred UDP port must be automatic or 1024–65535.".to_string());
    }
    one_of(&p.model, &["auto", "series-x", "series-s"], "console model")?;
    one_of(&p.upscaler, &["auto", "fsr", "dlss"], "upscaler")?;
    one_of(
        &p.log_level,
        &["trace", "debug", "info", "warn", "error"],
        "log level",
    )?;
    one_of(&p.overlay, &["inherit", "on", "off"], "overlay")?;
    one_of(&p.shader_cache, &["inherit", "on", "off"], "shader cache")?;
    one_of(
        &p.shader_backend,
        &["inherit", "dxil", "hlsl"],
        "shader backend",
    )?;
    if p.frame_dump_at > SECONDS_MAX {
        return Err("Frame dump-at is out of range.".to_string());
    }
    if p.dump_threads_after > SECONDS_MAX {
        return Err("Dump-threads interval is out of range.".to_string());
    }
    if p.watch_write.chars().count() > WATCH_WRITE_MAX {
        return Err("Watch-write exceeds the native 127-character limit.".to_string());
    }
    if p.trace_exec.chars().count() > TRACE_EXEC_MAX {
        return Err("Trace-exec exceeds the native 255-character limit.".to_string());
    }
    if p.title_args.chars().count() > TITLE_ARGS_MAX {
        return Err("Title arguments exceed the 1024-character limit.".to_string());
    }
    if has_control_except_tab(&p.watch_write) {
        return Err("Watch-write contains control characters.".to_string());
    }
    if has_control_except_tab(&p.trace_exec) {
        return Err("Trace-exec contains control characters.".to_string());
    }
    if has_control_except_tab(&p.title_args) {
        return Err("Title arguments contain control characters.".to_string());
    }
    Ok(())
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct TitleEntry {
    pub id: String,
    pub path_label: String,
    pub kind: String,
    pub display_name: String,
    pub title_id: String,
    pub store_id: String,
    pub publisher: String,
    pub description: String,
    pub version: String,
    pub exe_name: String,
    pub added_at: u64,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct LauncherState {
    pub titles: Vec<TitleEntry>,
    pub defaults: Profile,
    pub profiles: BTreeMap<String, Profile>,
    pub hotkeys: Hotkeys,
    pub offline_saves: bool,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct ConfigFile {
    pub version: u32,
    pub defaults: Profile,
    pub titles: Vec<TitleEntry>,
    pub profiles: BTreeMap<String, Profile>,
    #[serde(default)]
    pub hotkeys: Hotkeys,
    /// Play with the original offline player even when a launcher profile is signed in.
    #[serde(default)]
    pub offline_saves: bool,
}

impl Default for ConfigFile {
    fn default() -> Self {
        ConfigFile {
            version: 1,
            defaults: Profile::default(),
            titles: Vec::new(),
            profiles: BTreeMap::new(),
            hotkeys: Hotkeys::default(),
            offline_saves: false,
        }
    }
}

/// Both shortcuts open independent windows, so they must be distinct; the
/// native side falls back to the default pair for anything else.
pub fn validate_hotkeys(hotkeys: &Hotkeys) -> Result<(), String> {
    one_of(&hotkeys.overlay, &HOTKEY_KEYS, "overlay shortcut")?;
    one_of(&hotkeys.settings, &HOTKEY_KEYS, "settings shortcut")?;
    if hotkeys.overlay == hotkeys.settings {
        return Err(format!(
            "{} is used for both shortcuts. Choose a different key.",
            hotkeys.overlay
        ));
    }
    Ok(())
}

static CONFIG_LOCK: Mutex<()> = Mutex::new(());
static ID_COUNTER: AtomicU64 = AtomicU64::new(0);

pub fn config_path(app: &tauri::AppHandle) -> Result<PathBuf, String> {
    use tauri::Manager;
    let dir = app
        .path()
        .app_data_dir()
        .map_err(|e| format!("Cannot locate the app data directory: {}", e))?;
    Ok(dir.join("launcher.json"))
}

fn load_config(path: &Path) -> Result<ConfigFile, String> {
    if !path.exists() {
        return Ok(ConfigFile::default());
    }
    let text = std::fs::read_to_string(path)
        .map_err(|e| format!("Cannot read launcher config {}: {}", path.display(), e))?;
    let cfg: ConfigFile = serde_json::from_str(&text)
        .map_err(|e| format!("Launcher config {} is corrupt: {}", path.display(), e))?;
    if cfg.version != 1 {
        return Err(format!(
            "Unsupported launcher config version {}.",
            cfg.version
        ));
    }
    Ok(cfg)
}

fn save_config(path: &Path, cfg: &ConfigFile) -> Result<(), String> {
    let parent = path
        .parent()
        .ok_or_else(|| "Launcher config path has no parent directory.".to_string())?;
    std::fs::create_dir_all(parent)
        .map_err(|e| format!("Cannot create {}: {}", parent.display(), e))?;
    let mut tmp_name = path.file_name().unwrap_or_default().to_os_string();
    tmp_name.push(".tmp");
    let tmp = parent.join(tmp_name);
    let text = serde_json::to_string_pretty(cfg)
        .map_err(|e| format!("Cannot serialize launcher config: {}", e))?;
    std::fs::write(&tmp, text).map_err(|e| format!("Cannot write {}: {}", tmp.display(), e))?;
    if let Err(e) = std::fs::rename(&tmp, path) {
        let _ = std::fs::remove_file(path);
        std::fs::rename(&tmp, path)
            .map_err(|e2| format!("Cannot replace launcher config ({}; retry: {})", e, e2))?;
    }
    Ok(())
}

/// Runs f against the stored config and persists changes atomically.
/// The config file always lives at a Rust-derived path under app data;
/// no path from the frontend is ever accepted for it.
pub fn with_config<R>(
    app: &tauri::AppHandle,
    persist: bool,
    f: impl FnOnce(&mut ConfigFile) -> Result<R, String>,
) -> Result<R, String> {
    let path = config_path(app)?;
    let _guard = CONFIG_LOCK
        .lock()
        .map_err(|_| "Launcher config lock is poisoned.".to_string())?;
    let mut cfg = load_config(&path)?;
    let result = f(&mut cfg)?;
    if persist {
        save_config(&path, &cfg)?;
    }
    Ok(result)
}

pub fn load_state(app: &tauri::AppHandle) -> Result<LauncherState, String> {
    with_config(app, false, |cfg| {
        Ok(LauncherState {
            titles: cfg.titles.clone(),
            defaults: cfg.defaults.clone(),
            profiles: cfg.profiles.clone(),
            hotkeys: cfg.hotkeys.clone(),
            offline_saves: cfg.offline_saves,
        })
    })
}

/// Ids are the only handle the frontend ever holds: 32 lowercase hex
/// characters, no separators, so traversal input cannot form a valid id.
pub fn validate_id(id: &str) -> Result<(), String> {
    if id.len() == 32
        && id
            .chars()
            .all(|c| c.is_ascii_hexdigit() && !c.is_ascii_uppercase())
    {
        Ok(())
    } else {
        Err("Invalid title id.".to_string())
    }
}

pub fn find_title<'a>(cfg: &'a ConfigFile, id: &str) -> Result<&'a TitleEntry, String> {
    validate_id(id)?;
    cfg.titles
        .iter()
        .find(|t| t.id == id)
        .ok_or_else(|| "Unknown title id.".to_string())
}

fn mix64(mut x: u64) -> u64 {
    x ^= x >> 30;
    x = x.wrapping_mul(0xbf58_476d_1ce4_e5b9);
    x ^= x >> 27;
    x = x.wrapping_mul(0x94d0_49bb_1331_11eb);
    x ^= x >> 31;
    x
}

pub fn generate_id(seed_path: &Path, existing: &BTreeSet<String>) -> String {
    use std::collections::hash_map::DefaultHasher;
    use std::hash::{Hash, Hasher};
    let mut hasher = DefaultHasher::new();
    seed_path.hash(&mut hasher);
    let path_hash = hasher.finish();
    loop {
        let count = ID_COUNTER.fetch_add(1, Ordering::Relaxed);
        let nanos = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map(|d| d.as_nanos() as u64)
            .unwrap_or(0);
        let a = mix64(path_hash ^ mix64(nanos ^ ((std::process::id() as u64) << 32) ^ count));
        let b = mix64(a ^ count.wrapping_mul(0x9e37_79b9_7f4a_7c15));
        let id = format!("{:016x}{:016x}", a, b);
        if !existing.contains(&id) {
            return id;
        }
    }
}

pub fn now_unix() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_secs())
        .unwrap_or(0)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn default_profile_validates() {
        validate_profile(&Profile::default()).unwrap();
    }

    #[test]
    fn offline_saves_choice_persists() {
        let dir = std::env::temp_dir().join(format!("sludgemu-launcher-test-{}", std::process::id()));
        let path = dir.join("launcher.json");
        std::fs::create_dir_all(&dir).unwrap();
        // A config written before the choice existed loads with it off.
        std::fs::write(&path, r#"{"version":1,"defaults":{},"titles":[],"profiles":{}}"#).unwrap();
        let mut cfg = load_config(&path).unwrap();
        assert!(!cfg.offline_saves);
        cfg.offline_saves = true;
        save_config(&path, &cfg).unwrap();
        assert!(load_config(&path).unwrap().offline_saves);
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn hotkeys_must_be_known_and_distinct() {
        validate_hotkeys(&Hotkeys::default()).unwrap();
        let mut h = Hotkeys::default();
        h.settings = "F2".to_string();
        validate_hotkeys(&h).unwrap();
        h.settings = "Insert".to_string();
        assert!(validate_hotkeys(&h).is_err());
        h.settings = "F1".to_string();
        assert!(validate_hotkeys(&h).is_err());
        h.settings = "F9".to_string();
        assert!(validate_hotkeys(&h).is_err());
        h.settings = "F10".to_string();
        assert!(validate_hotkeys(&h).is_err());
    }

    #[test]
    fn rejects_unknown_enums_and_control_chars() {
        let mut p = Profile::default();
        p.model = "series-z".to_string();
        assert!(validate_profile(&p).is_err());
        let mut p = Profile::default();
        p.overlay = "yes".to_string();
        assert!(validate_profile(&p).is_err());
        let mut p = Profile::default();
        p.watch_write = "bad\u{0007}".to_string();
        assert!(validate_profile(&p).is_err());
        let mut p = Profile::default();
        p.title_args = "a\tb".to_string();
        assert!(validate_profile(&p).is_ok());
    }

    #[test]
    fn id_validation_blocks_traversal() {
        assert!(validate_id(&"a".repeat(32)).is_ok());
        assert!(validate_id("../..").is_err());
        assert!(validate_id(&"A".repeat(32)).is_err());
        assert!(validate_id(&"g".repeat(32)).is_err());
        assert!(validate_id("").is_err());
    }

    #[test]
    fn generated_ids_are_unique_hex() {
        let mut seen = BTreeSet::new();
        for _ in 0..16 {
            let id = generate_id(Path::new(r"C:\games\x.exe"), &seen);
            assert_eq!(id.len(), 32);
            assert!(seen.insert(id));
        }
    }
}
