import { useCallback, useEffect, useRef, useState } from "react";
import { CircleUserRound, Gamepad2, LoaderCircle, LogIn, LogOut, RefreshCw, ShieldCheck } from "lucide-react";
import { accountAction, cancelAccount } from "@/lib/api";
import type { AccountAction, AccountProfile } from "@/lib/api";
import type { TitleEntry } from "@/lib/types";
import { Button } from "@/components/ui/button";
import { Select, SelectContent, SelectItem, SelectTrigger, SelectValue } from "@/components/ui/select";

// Keep the request alive across tab changes. Only verified profile data reaches the webview.
interface AccountState {
  profile: AccountProfile | null;
  busy: AccountAction | null;
  error: string;
  offline: boolean;
  setOffline: (offline: boolean) => void;
  run: (action: AccountAction) => Promise<void>;
  cancel: () => Promise<void>;
}

export function useAccount(): AccountState {
  const [profile, setProfile] = useState<AccountProfile | null>(null);
  const [busy, setBusy] = useState<AccountAction | null>("restore");
  const [offline, setOffline] = useState(false);
  const [error, setError] = useState("");
  const pending = useRef(false);
  const run = useCallback(async (action: AccountAction) => {
    if (pending.current) return;
    pending.current = true;
    setBusy(action);
    setError("");
    try {
      const next = await accountAction(action);
      // A declined switch leaves the existing account and its protected grant intact.
      if (!next.error || next.name || action === "restore") setProfile(next);
      if (next.ready && (action === "signin" || action === "xbox")) setOffline(false);
      setError(next.error);
    } catch (e) {
      if (action === "restore") setProfile(null);
      setError(String(e));
    } finally {
      pending.current = false;
      setBusy(null);
    }
  }, []);
  useEffect(() => {
    void run("restore");
  }, [run]);
  useEffect(() => {
    if (!profile?.name || busy || error) return;
    const timer = window.setTimeout(() => void run("restore"), 45 * 60 * 1000);
    return () => window.clearTimeout(timer);
  }, [profile, busy, error, run]);
  return { profile, busy, error, offline, setOffline, run, cancel: () => cancelAccount().catch((e) => setError(String(e))) };
}

interface Props {
  account: AccountState;
  titles: TitleEntry[];
  launching: boolean;
  onNativeLaunch: (id: string) => void;
}

export function AccountsPage({ account, titles, launching, onNativeLaunch }: Props) {
  const { profile, busy, error, run, cancel } = account;
  const [selected, setSelected] = useState("");
  const interactive = busy === "signin" || busy === "xbox";
  const disabled = !!busy || launching;
  return (
    <div className="min-h-0 flex-1 overflow-y-auto">
      <div className="mx-auto w-full max-w-[820px] space-y-4 px-6 py-6">
        <header>
          <h1 className="text-xl font-semibold tracking-tight">Accounts</h1>
          <p className="mt-1 text-sm text-muted-foreground">Sign in to the launcher, or keep playing offline.</p>
        </header>
        <section className="divide-y divide-border rounded-xl border border-border bg-card">
          <div className="flex flex-wrap items-center gap-3 p-5">
            <CircleUserRound className="size-9 shrink-0 text-primary" />
            <div className="min-w-0 flex-1">
              <h2 className="truncate text-sm font-medium">{profile?.name || "Microsoft account"}</h2>
              <p className="text-xs text-muted-foreground">{profile?.name ? "Signed in to SludgeMu" : busy === "restore" ? "Checking saved session…" : "Not signed in"}</p>
            </div>
            <Button size="sm" disabled={disabled} onClick={() => void run("signin")}>
              <LogIn />{profile?.name ? "Switch account" : "Sign in with Microsoft"}
            </Button>
            {profile?.name || error ? (
              <Button size="sm" variant="secondary" disabled={disabled} onClick={() => void run("signout")}>
                <LogOut />{profile?.name ? "Sign out" : "Clear saved session"}
              </Button>
            ) : null}
          </div>
          <div className="flex items-center gap-3 p-5">
            {profile?.picture ? <img className="size-9 rounded-full" src={profile.picture} alt="Gamerpic" /> : <Gamepad2 className="size-9 text-muted-foreground" />}
            <div className="min-w-0 flex-1">
              <h2 className="truncate text-sm font-medium">{profile?.tag || "Xbox profile"}</h2>
              <p className="mt-1 text-xs text-muted-foreground">{profile?.xuid ? `XUID: ${profile.xuid}` : "Optional. Approve access separately using the same account."}</p>
            </div>
            {profile?.name ? <Button size="sm" variant="secondary" disabled={disabled} onClick={() => void run(profile.tag ? "restore" : "xbox")}>
              {profile.tag ? <><RefreshCw />Refresh profile</> : "Connect Xbox"}
            </Button> : null}
          </div>
          {profile?.name || error ? (
            <div className="space-y-2 p-5">
              <label className="flex items-center gap-2 text-sm font-medium">
                <input type="checkbox" checked={account.offline} disabled={launching}
                  onChange={(e) => account.setOffline(e.target.checked)} />
                Use my offline saves for this launch
              </label>
              <p className="text-xs leading-relaxed text-muted-foreground">
                {account.offline ? "Play will use the original offline player." :
                  !profile?.ready ? "Refresh your account or choose offline saves before playing." :
                  profile.xuid ? "Play uses this Xbox profile, its own saves and the assigned controller. Online services require separate game authorization." :
                  "Play uses separate local saves for this Microsoft account. Connect Xbox to share your gamertag and use Xbox profile saves."}
              </p>
            </div>
          ) : null}
          {busy || error ? (
            <div role="status" className="flex items-center gap-3 px-5 py-3 text-xs">
              {busy ? <LoaderCircle className="size-4 animate-spin text-primary" /> : null}
              <span className="flex-1">{error || (interactive ? "Complete sign-in in your browser, then return here." : busy === "signout" ? "Removing this session…" : "Checking account…")}</span>
              {interactive ? <Button size="sm" variant="outline" onClick={() => void cancel()}>Cancel</Button> : null}
              {error && !busy ? <Button size="sm" variant="outline" onClick={() => void run("restore")}>Check session</Button> : null}
            </div>
          ) : null}
        </section>
        <p className="flex items-start gap-2 text-xs leading-relaxed text-muted-foreground">
          <ShieldCheck className="size-4 shrink-0" />Windows protects your session on this PC. Signing out clears it here, not in your browser.
        </p>
        <section className="space-y-3 rounded-xl border border-border p-5">
          <h2 className="text-sm font-medium">Native GDK sign-in (optional)</h2>
          <p className="text-xs leading-relaxed text-muted-foreground">
            Only for trusted games with an authorized Windows GDK host identity. {profile?.xuid
              ? "Windows must authenticate the same Xbox user shown above. Profile access alone cannot sign game requests."
              : "Windows will ask you to select an Xbox account."}
          </p>
          {titles.length ? <div className="flex items-center gap-3">
            <Select value={selected} onValueChange={setSelected}>
              <SelectTrigger aria-label="Trusted game" className="min-w-0 flex-1 text-xs"><SelectValue placeholder="Choose a trusted game" /></SelectTrigger>
              <SelectContent>{titles.map((title) => <SelectItem key={title.id} value={title.id}>{title.displayName}</SelectItem>)}</SelectContent>
            </Select>
            <Button size="sm" variant="secondary" disabled={disabled || !selected} onClick={() => onNativeLaunch(selected)}>Launch with Xbox sign-in</Button>
          </div> : <p className="text-xs text-muted-foreground">Add a game to your library to use this option.</p>}
        </section>
      </div>
    </div>
  );
}
