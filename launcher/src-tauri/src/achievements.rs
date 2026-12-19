use serde::{Deserialize, Serialize};
use std::process::Command;
use windows_sys::Win32::Foundation::ERROR_NOT_FOUND;
use windows_sys::Win32::Security::Credentials::*;

// The credential is a private blob. Only its presence and optional XUID cross back into WebView.
#[derive(Serialize, Deserialize)]
struct Account {
    key: String,
    xuid: String,
}

#[derive(Serialize)]
pub struct Status {
    saved: bool,
    xuid: String,
}

fn target() -> Vec<u16> {
    "SludgeMu/OpenXBL\0".encode_utf16().collect()
}

fn read(target: &[u16]) -> Result<Option<Account>, String> {
    let mut raw = std::ptr::null_mut();
    // CredRead allocates the record and blob together. Deserialize owned strings before CredFree.
    unsafe {
        if CredReadW(target.as_ptr(), CRED_TYPE_GENERIC, 0, &mut raw) == 0 {
            let err = std::io::Error::last_os_error();
            if err.raw_os_error() == Some(ERROR_NOT_FOUND as i32) {
                return Ok(None);
            }
            return Err(format!("Cannot read Windows Credential Manager: {err}"));
        }
        let result = if (*raw).CredentialBlobSize == 0 {
            None
        } else {
            let bytes = std::slice::from_raw_parts(
                (*raw).CredentialBlob,
                (*raw).CredentialBlobSize as usize,
            );
            serde_json::from_slice::<Account>(bytes).ok()
        };
        CredFree(raw.cast());
        result.map(Some).ok_or_else(|| {
            "Invalid saved OpenXBL credential. Remove it in Windows Credential Manager.".into()
        })
    }
}

fn save(mut target: Vec<u16>, key: String, xuid: String) -> Result<(), String> {
    let key = if key.is_empty() {
        read(&target)?.ok_or("Enter your OpenXBL API key.")?.key
    } else {
        key
    };
    if key.is_empty() || key.len() > 494 || !key.bytes().all(|c| c.is_ascii_graphic()) {
        return Err("Enter a valid OpenXBL API key without spaces.".into());
    }
    if !xuid.is_empty()
        && (!xuid.bytes().all(|c| c.is_ascii_digit()) || xuid.parse::<u64>().unwrap_or(0) == 0)
    {
        return Err("Enter a numeric Xbox user ID or leave it blank.".into());
    }
    let mut blob =
        serde_json::to_vec(&Account { key, xuid }).map_err(|_| "Cannot encode credential.")?;
    let record = CREDENTIALW {
        Type: CRED_TYPE_GENERIC,
        Persist: CRED_PERSIST_LOCAL_MACHINE,
        TargetName: target.as_mut_ptr(),
        CredentialBlob: blob.as_mut_ptr(),
        CredentialBlobSize: blob.len() as u32,
        ..Default::default()
    };
    // CredWrite copies both buffers before returning.
    if unsafe { CredWriteW(&record, 0) } == 0 {
        return Err(format!(
            "Cannot save OpenXBL key: {}",
            std::io::Error::last_os_error()
        ));
    }
    Ok(())
}

fn remove(target: &[u16]) -> Result<(), String> {
    if unsafe { CredDeleteW(target.as_ptr(), CRED_TYPE_GENERIC, 0) } == 0 {
        let err = std::io::Error::last_os_error();
        if err.raw_os_error() != Some(ERROR_NOT_FOUND as i32) {
            return Err(format!("Cannot remove OpenXBL key: {err}"));
        }
    }
    Ok(())
}

pub fn configure(command: &mut Command) -> Result<(), String> {
    if let Some(account) = read(&target())? {
        command.env("OPENXBL_API_KEY", account.key);
        command.env("OPENXBL_XUID", account.xuid);
    }
    Ok(())
}

#[tauri::command]
pub async fn get_openxbl_status() -> Result<Status, String> {
    tauri::async_runtime::spawn_blocking(|| {
        let account = read(&target())?;
        Ok(Status {
            saved: account.is_some(),
            xuid: account.map(|a| a.xuid).unwrap_or_default(),
        })
    })
    .await
    .map_err(|_| "Cannot read OpenXBL settings.")?
}

#[tauri::command]
pub async fn save_openxbl(key: String, xuid: String) -> Result<(), String> {
    tauri::async_runtime::spawn_blocking(move || save(target(), key, xuid))
        .await
        .map_err(|_| "Cannot save OpenXBL settings.")?
}

#[tauri::command]
pub async fn remove_openxbl() -> Result<(), String> {
    tauri::async_runtime::spawn_blocking(|| remove(&target()))
        .await
        .map_err(|_| "Cannot remove OpenXBL settings.")?
}

pub fn list(title_id: &str) -> Result<serde_json::Value, String> {
    if title_id.is_empty() || title_id.len() > 8 || !title_id.bytes().all(|b| b.is_ascii_hexdigit())
    {
        return Err("This game has no valid Xbox title ID.".into());
    }
    let exe = crate::launch::sludgemu_exe()?;
    let mut command = Command::new(&exe);
    if let Some(dir) = exe.parent() {
        command.current_dir(dir);
    }
    configure(&mut command)?;
    let result = command
        .args(["--launcher-achievements", title_id])
        .output()
        .map_err(|e| format!("Cannot start achievement lookup: {e}"))?;
    if !result.status.success() {
        return Err(
            "Cannot read this game's achievement data. Check its local catalog and progress files."
                .into(),
        );
    }
    serde_json::from_slice(&result.stdout).map_err(|_| {
        "Invalid achievement response. Update the launcher and emulator together.".into()
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn credential_round_trip_and_optional_xuid() {
        let id: Vec<u16> = format!("SludgeMu/Test-{}\0", std::process::id())
            .encode_utf16()
            .collect();
        assert!(read(&id).unwrap().is_none());
        assert!(save(id.clone(), "bad\nheader".into(), String::new()).is_err());
        save(id.clone(), "test-only".into(), "42".into()).unwrap();
        assert_eq!(read(&id).unwrap().unwrap().xuid, "42");
        save(id.clone(), String::new(), String::new()).unwrap();
        let account = read(&id).unwrap().unwrap();
        assert_eq!(account.key, "test-only");
        assert!(account.xuid.is_empty());
        remove(&id).unwrap();
        assert!(read(&id).unwrap().is_none());
    }
}
