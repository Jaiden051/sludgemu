import { HOTKEY_KEYS } from "./types";
import type { Hotkeys, Profile } from "./types";

/**
 * The launch CLI/environment mapping lives only in Rust
 * (src-tauri/src/launch.rs); the UI previews it through the
 * preview_launch command. This module keeps just the shared limits and
 * the instant frontend validation mirror (Rust re-validates always).
 */
export const LIMITS = {
  watchWrite: 127,
  traceExec: 255,
  titleArgs: 1024,
  frameDumpAtMax: 86400,
  dumpThreadsAfterMax: 86400,
} as const;

export function validateProfile(p: Profile): string | null {
  if (!Number.isInteger(p.localPlayers) || p.localPlayers < 1 || p.localPlayers > 4)
    return "Choose one to four local players.";
  if (!Number.isInteger(p.lanPort) || (p.lanPort !== 0 && (p.lanPort < 1024 || p.lanPort > 65535)))
    return "Use an automatic UDP port or a number from 1024 to 65535.";
  if (!["auto", "series-x", "series-s"].includes(p.model)) return "Unknown console model.";
  if (!["auto", "fsr", "dlss"].includes(p.upscaler)) return "Unknown upscaler.";
  if (!["trace", "debug", "info", "warn", "error"].includes(p.logLevel)) return "Unknown log level.";
  if (!["inherit", "on", "off"].includes(p.overlay)) return "Unknown overlay setting.";
  if (!["inherit", "on", "off"].includes(p.shaderCache)) return "Unknown shader cache setting.";
  if (!["inherit", "dxil", "hlsl"].includes(p.shaderBackend)) return "Unknown shader backend.";
  if (!Number.isInteger(p.frameDumpAt) || !(p.frameDumpAt >= 0) || p.frameDumpAt > LIMITS.frameDumpAtMax)
    return "Frame dump-at must be a whole number of seconds between 0 and " + LIMITS.frameDumpAtMax + ".";
  if (!Number.isInteger(p.dumpThreadsAfter) || !(p.dumpThreadsAfter >= 0) || p.dumpThreadsAfter > LIMITS.dumpThreadsAfterMax)
    return "Dump-threads interval must be a whole number of seconds between 0 and " + LIMITS.dumpThreadsAfterMax + ".";
  if (p.watchWrite.length > LIMITS.watchWrite) return "Watch-write exceeds the native 127-character limit.";
  if (p.traceExec.length > LIMITS.traceExec) return "Trace-exec exceeds the native 255-character limit.";
  if (p.titleArgs.length > LIMITS.titleArgs) return "Title arguments exceed the 1024-character limit.";
  if (/[\u0000-\u001f\u007f]/.test(p.watchWrite)) return "Watch-write contains control characters.";
  if (/[\u0000-\u001f\u007f]/.test(p.traceExec)) return "Trace-exec contains control characters.";
  return null;
}

/**
 * Mirrors validate_hotkeys in src-tauri/src/config.rs. The two shortcuts are
 * independent windows and must differ; the native side restores the default
 * pair for invalid or conflicting values instead of failing a launch.
 */
export function validateHotkeys(hotkeys: Hotkeys): string | null {
  const keys: readonly string[] = HOTKEY_KEYS;
  if (!keys.includes(hotkeys.overlay)) return "Unknown overlay shortcut.";
  if (!keys.includes(hotkeys.settings)) return "Unknown settings shortcut.";
  if (hotkeys.overlay === hotkeys.settings)
    return hotkeys.overlay + " is used for both shortcuts. Choose a different key.";
  return null;
}
