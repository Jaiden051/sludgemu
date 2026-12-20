use serde::{Deserialize, Serialize};
use std::process::{ChildStdin, Command, Stdio};
use std::sync::Mutex;

// The webview can request a fixed action, never an executable, authority, scope or URL.
#[derive(Clone, Copy, Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum Action {
    Restore,
    Signin,
    Signout,
    Xbox,
}

#[derive(Deserialize, Serialize)]
#[serde(deny_unknown_fields)]
pub struct Profile {
    name: String,
    tag: String,
    // XUIDs do not in general fit in a JS number.
    xuid: String,
    picture: String,
    error: String,
}

static ACTIVE: Mutex<Option<ChildStdin>> = Mutex::new(None);

#[tauri::command]
pub fn cancel_account() -> Result<(), String> {
    use std::io::Write;
    if let Some(stdin) = ACTIVE.lock().map_err(|_| "Account manager unavailable")?.as_mut() {
        stdin.write_all(b"\n").map_err(|_| "The account request has ended.")?;
    }
    Ok(())
}

fn decode(bytes: &[u8], exit: Option<i32>) -> Result<Profile, String> {
    let invalid = "Account helper failed. Check the .NET 10 Desktop Runtime installation.";
    let profile: Profile = serde_json::from_slice(bytes).map_err(|_| invalid)?;
    if exit != Some(if profile.error.is_empty() { 0 } else { 1 })
        || (profile.name.is_empty() && !profile.xuid.is_empty())
        || profile.tag.is_empty() != profile.xuid.is_empty()
        || (!profile.xuid.is_empty() && profile.xuid.parse::<u64>().unwrap_or(0) == 0)
        || (!profile.picture.is_empty() && (profile.tag.is_empty()
            || !(profile.picture.starts_with("data:image/png;base64,")
                || profile.picture.starts_with("data:image/jpeg;base64,"))))
    {
        return Err(invalid.into());
    }
    Ok(profile)
}

fn run(action: Action) -> Result<Profile, String> {
    let arg = match action {
        Action::Restore => "restore",
        Action::Signin => "signin",
        Action::Signout => "signout",
        Action::Xbox => "xbox",
    };
    let helper = std::env::current_exe()
        .map_err(|_| "Cannot locate the launcher.")?
        .with_file_name("account")
        .join("SludgeMu.Account.exe");
    let mut command = Command::new(&helper);
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        command.creation_flags(0x08000000); // CREATE_NO_WINDOW
    }
    let mut active = ACTIVE.lock().map_err(|_| "Account manager unavailable")?;
    if active.is_some() {
        return Err("Another account request is in progress.".into());
    }
    let mut child = command
        .arg(arg)
        .current_dir(helper.parent().unwrap())
        .stdin(Stdio::piped())
        .stdout(Stdio::piped())
        .stderr(Stdio::null())
        .spawn()
        .map_err(|_| "Account helper unavailable. Install the launcher with its account folder.")?;
    *active = child.stdin.take();
    drop(active);
    let result = child.wait_with_output();
    ACTIVE.lock().map_err(|_| "Account manager unavailable")?.take();
    let output = result.map_err(|_| "Cannot read account status.")?;
    decode(&output.stdout, output.status.code())
}

#[tauri::command]
pub async fn account_action(action: Action) -> Result<Profile, String> {
    tauri::async_runtime::spawn_blocking(move || run(action))
        .await
        .map_err(|_| "Account manager unavailable.")?
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn reject_invalid_or_unexpected_helper_output() {
        for bytes in [
            r#"{"name":"a","tag":"","xuid":"","picture":"","error":"","token":"unexpected"}"#,
            r#"{"name":"","tag":"a","xuid":"2","picture":"","error":""}"#,
            r#"{"name":"a","tag":"b","xuid":"0","picture":"","error":""}"#,
            r#"{"name":"a","tag":"b","xuid":"1","picture":"https://invalid.example","error":""}"#,
        ] {
            assert!(decode(bytes.as_bytes(), Some(0)).is_err());
        }
        let denied = br#"{"name":"a","tag":"","xuid":"","picture":"","error":"Xbox denied"}"#;
        assert!(decode(denied, Some(0)).is_err());
        assert_eq!(decode(denied, Some(1)).unwrap().name, "a");
    }
}
