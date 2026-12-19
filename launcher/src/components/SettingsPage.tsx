import { useEffect, useState } from "react";
import { Activity, Check, ChevronDown, FolderOpen, LoaderCircle } from "lucide-react";
import type { Hotkeys, Profile } from "@/lib/types";
import { validateHotkeys, validateProfile } from "@/lib/args";
import { clearArtworkCache, openAppDataFolder } from "@/lib/api";
import { Button } from "@/components/ui/button";
import { ProfileEditor } from "@/components/ProfileEditor";
import { HotkeySettings } from "@/components/HotkeySettings";
import { OpenXblSettings } from "@/components/OpenXblSettings";

function errorText(e: unknown): string {
  return e instanceof Error ? e.message : String(e);
}

function sameProfile(a: Profile, b: Profile): boolean {
  return JSON.stringify(a) === JSON.stringify(b);
}

interface SettingsPageProps {
  defaults: Profile;
  hotkeys: Hotkeys;
  onSave: (draft: Profile, shortcuts: Hotkeys) => void;
  onDirtyChange: (dirty: boolean) => void;
  onError: (message: string) => void;
  onGoDiagnostics: () => void;
}

export function SettingsPage({
  defaults,
  hotkeys,
  onSave,
  onDirtyChange,
  onError,
  onGoDiagnostics,
}: SettingsPageProps) {
  const [draft, setDraft] = useState<Profile>(() => ({ ...defaults }));
  const [devOpen, setDevOpen] = useState(false);
  const [clearing, setClearing] = useState(false);
  const [cacheMsg, setCacheMsg] = useState<string | null>(null);
  const [shortcuts, setShortcuts] = useState(hotkeys);
  const dirty = !sameProfile(draft, defaults) ||
    shortcuts.overlay !== hotkeys.overlay || shortcuts.settings !== hotkeys.settings;
  const validationError = validateHotkeys(shortcuts) ?? validateProfile(draft);

  useEffect(() => {
    onDirtyChange(dirty);
    return () => onDirtyChange(false);
  }, [dirty, onDirtyChange]);

  const handleClearCache = () => {
    setClearing(true);
    setCacheMsg(null);
    clearArtworkCache()
      .then((count) => setCacheMsg("Cleared " + count + (count === 1 ? " cached file." : " cached files.")))
      .catch((e) => onError(errorText(e)))
      .finally(() => setClearing(false));
  };

  return (
    <div className="min-h-0 flex-1 overflow-y-auto">
      <div className="mx-auto w-full max-w-[880px] px-4 py-3">
        <div className="flex items-start justify-between gap-3">
          <div>
            <h2 className="text-base font-medium text-foreground">Settings</h2>
            <p className="mt-0.5 max-w-lg text-[11px] leading-relaxed text-muted-foreground">
              Defaults for games that do not have their own settings. Saving updates those
              games immediately; customized games keep their overrides.
            </p>
          </div>
          <Button size="sm" disabled={!dirty || validationError !== null} onClick={() => onSave(draft, shortcuts)}>
            <Check />
            Save settings
          </Button>
        </div>
        {validationError ? (
          <p className="mt-2 text-[11px] text-destructive">{validationError}</p>
        ) : null}

        <OpenXblSettings />

        <HotkeySettings hotkeys={shortcuts} onChange={setShortcuts} />

        <div className="mt-3 rounded-md border border-border bg-card/40">
          <ProfileEditor value={draft} onChange={setDraft} variant="user" />
          <div className="border-t border-border px-4 py-2.5">
            <button
              type="button"
              onClick={() => setDevOpen(!devOpen)}
              aria-expanded={devOpen}
              className="flex w-full items-center gap-1.5 text-left text-[12px] font-medium text-foreground"
            >
              <ChevronDown className={devOpen ? "size-3.5 rotate-180" : "size-3.5"} />
              Developer controls
              <span className="ml-auto text-[11px] font-normal text-muted-foreground">
                logging, diagnostics, and tools
              </span>
            </button>
            {devOpen ? (
              <div>
                <div className="-mx-4 mt-1 border-t border-border">
                  <ProfileEditor value={draft} onChange={setDraft} variant="developer" />
                </div>
                <div className="flex flex-wrap items-center gap-2 border-t border-border py-3">
                  <Button variant="secondary" size="sm" onClick={onGoDiagnostics}>
                    <Activity />
                    Open diagnostics
                  </Button>
                  <Button variant="ghost" size="sm" disabled={clearing} onClick={handleClearCache}>
                    {clearing ? <LoaderCircle className="animate-spin" /> : null}
                    Clear cached artwork
                  </Button>
                  <Button
                    variant="ghost"
                    size="sm"
                    onClick={() => openAppDataFolder().catch((e) => onError(errorText(e)))}
                  >
                    <FolderOpen />
                    Open app data folder
                  </Button>
                  {cacheMsg ? <span className="text-[11px] text-muted-foreground">{cacheMsg}</span> : null}
                </div>
              </div>
            ) : null}
          </div>
        </div>
      </div>
    </div>
  );
}
