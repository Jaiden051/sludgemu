import { invoke } from "@tauri-apps/api/core";
import type { Diagnostics, Hotkeys, LauncherState, Profile, TitleEntry } from "./types";

/**
 * IPC boundary to the Rust commands. Every command is keyed by title id;
 * the frontend never sends a path back to Rust (the picker commands in Rust
 * own path handling), so ids only cross this boundary after import.
 */
type Args = { [key: string]: unknown };

function call(cmd: string, args?: Args) {
  return invoke(cmd, args);
}

export interface TitleStatus {
  exists: boolean;
  exeExists: boolean;
}

export interface Artwork {
  mime: string;
  dataBase64: string;
}

export interface AchievementItem {
  id: string;
  name: string;
  description: string;
  score: number;
  progress: number;
  unlocked: number;
  rare: boolean;
  rarity: number;
  medal: "Platinum" | "Gold" | "Silver" | "Bronze" | "Unranked";
  /** Sanitized JPEG/PNG data URL; omitted for secret or missing icons. */
  icon?: string;
}

export interface AchievementList {
  source: "manual" | "cache" | "offline" | "failed";
  items: AchievementItem[];
}

export function getAchievements(id: string): Promise<AchievementList> {
  return call("get_achievements", { id }) as Promise<AchievementList>;
}

export function getOpenXblStatus(): Promise<{ saved: boolean; xuid: string }> {
  return call("get_openxbl_status") as Promise<{ saved: boolean; xuid: string }>;
}

export function saveOpenXbl(key: string, xuid: string): Promise<void> {
  return call("save_openxbl", { key, xuid }) as Promise<void>;
}

export function removeOpenXbl(): Promise<void> {
  return call("remove_openxbl") as Promise<void>;
}

export function getState(): Promise<LauncherState> {
  return call("get_state") as Promise<LauncherState>;
}

export function addTitleFromPicker(kind: "exe" | "folder"): Promise<TitleEntry | null> {
  return call("add_title_from_picker", { kind }) as Promise<TitleEntry | null>;
}

export function removeTitle(id: string): Promise<void> {
  return call("remove_title", { id }) as Promise<void>;
}

export function saveProfile(id: string, profile: Profile): Promise<void> {
  return call("save_profile", { id, profile }) as Promise<void>;
}

export function resetProfile(id: string): Promise<void> {
  return call("reset_profile", { id }) as Promise<void>;
}

export function clearArtworkCache(): Promise<number> {
  return call("clear_artwork_cache") as Promise<number>;
}

export function openAppDataFolder(): Promise<void> {
  return call("open_app_data_folder") as Promise<void>;
}

export function saveDefaults(profile: Profile, hotkeys: Hotkeys): Promise<void> {
  return call("save_defaults", { profile, hotkeys }) as Promise<void>;
}

export function saveOfflineSaves(offline: boolean): Promise<void> {
  return call("save_offline_saves", { offline }) as Promise<void>;
}

export interface LaunchPreview {
  exeLabel: string;
  titlePathLabel: string;
  args: string[];
  env: { [key: string]: string };
}

export function previewLaunch(id: string, profile: Profile): Promise<LaunchPreview> {
  return call("preview_launch", { id, profile }) as Promise<LaunchPreview>;
}

export type AccountMode = "profile" | "offline" | "native" | "linked";
export function launchTitle(id: string, mode: AccountMode): Promise<{ pid: number }> {
  return call("launch_title", { id, mode }) as Promise<{ pid: number }>;
}

export type AccountAction = "restore" | "signin" | "signout" | "xbox";
export interface AccountProfile {
  ready: boolean;
  name: string;
  tag: string;
  xuid: string;
  picture: string;
  error: string;
}

export function accountAction(action: AccountAction): Promise<AccountProfile> {
  return call("account_action", { action }) as Promise<AccountProfile>;
}

export function cancelAccount(): Promise<void> {
  return call("cancel_account") as Promise<void>;
}

export function getArtwork(id: string): Promise<Artwork | null> {
  return call("get_artwork", { id }) as Promise<Artwork | null>;
}

export function checkTitle(id: string): Promise<TitleStatus> {
  return call("check_title", { id }) as Promise<TitleStatus>;
}

export function getDiagnostics(): Promise<Diagnostics> {
  return call("get_diagnostics") as Promise<Diagnostics>;
}

export function openLogFolder(): Promise<void> {
  return call("open_log_folder") as Promise<void>;
}

export function revealTitle(id: string): Promise<void> {
  return call("reveal_title", { id }) as Promise<void>;
}
