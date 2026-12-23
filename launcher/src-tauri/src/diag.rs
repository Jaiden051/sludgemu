use crate::config::config_path;
use crate::launch::sludgemu_exe;
use serde::Serialize;
use std::io::{Read, Seek, SeekFrom};
use std::path::PathBuf;
use std::process::Command;
use std::time::UNIX_EPOCH;

const LOG_TAIL_BYTES: i64 = 32 * 1024;

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct DiagnosticsOut {
    pub sludgemu_found: bool,
    pub sludgemu_path_label: String,
    pub log_path_label: String,
    pub log_exists: bool,
    pub log_size: u64,
    pub log_modified_unix: u64,
    pub log_tail: String,
    pub crash_dump_exists: bool,
    pub crash_dump_size: u64,
    pub config_path_label: String,
}

fn exe_dir_label() -> (PathBuf, PathBuf) {
    let exe = std::env::current_exe().unwrap_or_else(|_| PathBuf::from("sludgemu.exe"));
    let dir = exe
        .parent()
        .map(|p| p.to_path_buf())
        .unwrap_or_else(|| PathBuf::from("."));
    (dir.join("sludgemu.exe"), dir)
}

fn read_tail(path: &PathBuf, size: u64) -> String {
    let Ok(mut file) = std::fs::File::open(path) else {
        return String::new();
    };
    let start = if size > LOG_TAIL_BYTES as u64 {
        match file.seek(SeekFrom::End(-LOG_TAIL_BYTES)) {
            Ok(_) => {}
            Err(_) => return String::new(),
        }
        LOG_TAIL_BYTES as usize
    } else {
        size as usize
    };
    let mut buf = vec![0u8; start];
    if file.read_exact(&mut buf).is_err() {
        return String::new();
    }
    String::from_utf8_lossy(&buf).to_string()
}

pub fn diagnostics(app: &tauri::AppHandle) -> Result<DiagnosticsOut, String> {
    let (exe_path, dir) = exe_dir_label();
    let sludgemu_found = sludgemu_exe().is_ok();
    let log_path = dir.join("sludgemu.log");
    let log_meta = std::fs::metadata(&log_path).ok();
    let (log_exists, log_size, log_modified_unix) = match &log_meta {
        Some(m) => (
            true,
            m.len(),
            m.modified()
                .ok()
                .and_then(|t| t.duration_since(UNIX_EPOCH).ok())
                .map(|d| d.as_secs())
                .unwrap_or(0),
        ),
        None => (false, 0, 0),
    };
    let crash_path = dir.join("sludgemu_crash.dmp");
    let crash_meta = std::fs::metadata(&crash_path).ok();
    Ok(DiagnosticsOut {
        sludgemu_found,
        sludgemu_path_label: exe_path.display().to_string(),
        log_path_label: log_path.display().to_string(),
        log_exists,
        log_size,
        log_modified_unix,
        log_tail: if log_exists {
            read_tail(&log_path, log_size)
        } else {
            String::new()
        },
        crash_dump_exists: crash_meta.is_some(),
        crash_dump_size: crash_meta.map(|m| m.len()).unwrap_or(0),
        config_path_label: config_path(app)
            .map(|p| p.display().to_string())
            .unwrap_or_default(),
    })
}

/// Opens the folder the native runtime writes sludgemu.log into. The path
/// is derived server-side from the launcher location; Explorer receives
/// exactly that directory and nothing from the frontend.
pub fn open_log_folder() -> Result<(), String> {
    let (_, dir) = exe_dir_label();
    if !dir.is_dir() {
        return Err("Launcher folder does not exist.".to_string());
    }
    Command::new("explorer.exe")
        .arg(&dir)
        .spawn()
        .map_err(|e| format!("Cannot open the log folder: {}", e))?;
    Ok(())
}

/// Opens the app data folder holding launcher.json. Path is derived
/// server-side from the app handle; nothing comes from the frontend.
pub fn open_app_data_folder(app: &tauri::AppHandle) -> Result<(), String> {
    use tauri::Manager;
    let dir = app
        .path()
        .app_data_dir()
        .map_err(|e| format!("Cannot locate the app data directory: {}", e))?;
    if !dir.is_dir() {
        return Err("App data folder does not exist yet.".to_string());
    }
    Command::new("explorer.exe")
        .arg(&dir)
        .spawn()
        .map_err(|e| format!("Cannot open the app data folder: {}", e))?;
    Ok(())
}

/// explorer /select,<exe path>: the path comes from the stored title
/// entry looked up by id, never from the frontend.
pub fn reveal_exe(target: &std::path::Path) -> Result<(), String> {
    if !target.exists() {
        return Err("Title media is missing.".to_string());
    }
    // Explorer wants the quotes around the path alone. arg() would put them
    // around the switch too when the path has spaces, and Explorer then opens
    // the Documents folder.
    use std::os::windows::process::CommandExt;
    Command::new("explorer.exe")
        .raw_arg(format!("/select,\"{}\"", target.display()))
        .spawn()
        .map_err(|e| format!("Cannot reveal the title in Explorer: {}", e))?;
    Ok(())
}
