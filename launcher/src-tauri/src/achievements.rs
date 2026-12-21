use std::process::Command;

pub fn configure(command: &mut Command) {
    if let Some((authorization, xuid)) = crate::account::xbox_authorization() {
        command.env("SLUDGE_XBL_AUTHORIZATION", authorization);
        command.env("SLUDGE_XBL_XUID", xuid);
    }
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
    configure(&mut command);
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
