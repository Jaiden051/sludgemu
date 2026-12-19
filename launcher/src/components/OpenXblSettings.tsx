import { useEffect, useState } from "react";
import { Check, LoaderCircle, Trash2 } from "lucide-react";
import { getOpenXblStatus, removeOpenXbl, saveOpenXbl } from "@/lib/api";
import { Button } from "@/components/ui/button";
import { Input } from "@/components/ui/input";
import { UserRow } from "@/components/ProfileEditor";

function errorText(e: unknown): string {
  return e instanceof Error ? e.message : String(e);
}

const XUID_PATTERN = /^\d+$/;

export function OpenXblSettings() {
  const [loading, setLoading] = useState(true);
  const [saved, setSaved] = useState(false);
  const [storedXuid, setStoredXuid] = useState("");
  const [key, setKey] = useState("");
  const [xuid, setXuid] = useState("");
  const [saving, setSaving] = useState(false);
  const [removing, setRemoving] = useState(false);
  const [error, setError] = useState<string | null>(null);
  const [success, setSuccess] = useState<string | null>(null);

  useEffect(() => {
    let cancelled = false;
    getOpenXblStatus()
      .then((status) => {
        if (cancelled) return;
        setSaved(status.saved);
        setStoredXuid(status.xuid ?? "");
        setXuid(status.xuid ?? "");
      })
      .catch((e) => {
        if (!cancelled) setError(errorText(e));
      })
      .finally(() => {
        if (!cancelled) setLoading(false);
      });
    return () => {
      cancelled = true;
    };
  }, []);

  const busy = loading || saving || removing;
  const xuidValid = xuid === "" || XUID_PATTERN.test(xuid);
  const keyChanged = key.trim().length > 0;
  const xuidChanged = saved && xuid !== storedXuid;
  const canSave = !busy && xuidValid && (keyChanged || xuidChanged);

  const handleSave = () => {
    if (!canSave) return;
    const nextKey = key.trim();
    const nextXuid = xuid.trim();
    setSaving(true);
    setError(null);
    setSuccess(null);
    saveOpenXbl(nextKey, nextXuid)
      .then(() => {
        setSaved(true);
        setStoredXuid(nextXuid);
        setXuid(nextXuid);
        setKey("");
        setSuccess(nextKey ? "Key saved." : "XUID updated.");
      })
      .catch((e) => setError(errorText(e)))
      .finally(() => setSaving(false));
  };

  const handleRemove = () => {
    if (busy || !saved) return;
    setRemoving(true);
    setError(null);
    setSuccess(null);
    removeOpenXbl()
      .then(() => {
        setSaved(false);
        setStoredXuid("");
        setXuid("");
        setKey("");
        setSuccess("Key removed.");
      })
      .catch((e) => setError(errorText(e)))
      .finally(() => setRemoving(false));
  };

  return (
    <section className="mt-3 rounded-md border border-border bg-card/40">
      <div className="flex items-start justify-between gap-3 px-4 pt-3">
        <div className="min-w-0">
          <h3 className="text-[11px] font-medium uppercase tracking-wider text-muted-foreground">
            Xbox achievements
          </h3>
          <p className="mt-0.5 text-[11px] leading-relaxed text-muted-foreground">
            Fetch names, Gamerscore and rarity from OpenXBL. Progress stays local.
            Your key is saved in Windows Credential Manager.
          </p>
        </div>
        <span className="shrink-0 text-[11px] text-muted-foreground">
          {loading ? "Checking…" : saved ? "Key saved" : "No key saved"}
        </span>
      </div>
      <div className="mt-1">
        <UserRow
          label="OpenXBL API key"
          description={
            saved
              ? "A key is already saved. Enter a new one to replace it."
              : "Paste the key from your OpenXBL account."
          }
        >
          <Input
            type="password"
            value={key}
            onChange={(e) => {
              setKey(e.target.value);
              setError(null);
              setSuccess(null);
            }}
            placeholder={saved ? "Replace saved key" : "API key"}
            aria-label="OpenXBL API key"
            autoComplete="off"
            autoCorrect="off"
            spellCheck={false}
            disabled={busy}
          />
        </UserRow>
        <UserRow
          label="XUID (optional)"
          description="Only needed if OpenXBL requires a player lookup for this game."
        >
          <Input
            value={xuid}
            onChange={(e) => {
              setXuid(e.target.value.trim());
              setError(null);
              setSuccess(null);
            }}
            placeholder="Numeric XUID"
            aria-label="XUID"
            inputMode="numeric"
            pattern="[0-9]*"
            autoComplete="off"
            spellCheck={false}
            disabled={busy}
          />
        </UserRow>
      </div>
      <div className="flex flex-wrap items-center gap-2 border-t border-border px-4 py-3">
        <Button size="sm" disabled={!canSave} onClick={handleSave}>
          {saving ? <LoaderCircle className="animate-spin" /> : <Check />}
          Save key
        </Button>
        <Button variant="ghost" size="sm" disabled={busy || !saved} onClick={handleRemove}>
          {removing ? <LoaderCircle className="animate-spin" /> : <Trash2 />}
          Remove key
        </Button>
        {!xuidValid ? (
          <span role="alert" className="text-[11px] text-destructive">
            XUID must be numeric.
          </span>
        ) : error ? (
          <span role="alert" className="text-[11px] text-destructive">
            {error}
          </span>
        ) : success ? (
          <span role="status" className="text-[11px] text-muted-foreground">
            {success}
          </span>
        ) : null}
      </div>
    </section>
  );
}
