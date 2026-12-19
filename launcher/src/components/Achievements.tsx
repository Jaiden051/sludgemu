import { useEffect, useState } from "react";
import type { ReactNode } from "react";
import {
  AlertTriangle,
  Award,
  Check,
  LoaderCircle,
  Lock,
  RefreshCw,
  Trophy,
  WifiOff,
} from "lucide-react";
import type { TitleEntry } from "@/lib/types";
import { getAchievements } from "@/lib/api";
import type { AchievementItem, AchievementList } from "@/lib/api";
import { cn } from "@/lib/utils";
import { Button } from "@/components/ui/button";
import {
  Dialog,
  DialogContent,
  DialogDescription,
  DialogTitle,
} from "@/components/ui/dialog";

type Source = AchievementList["source"];
type StatusFilter = "all" | "unlocked" | "locked";
type MedalFilter = "all" | AchievementItem["medal"];

const MEDALS: Exclude<MedalFilter, "all">[] = ["Platinum", "Gold", "Silver", "Bronze", "Unranked"];

const MEDAL_TONE: Record<Exclude<MedalFilter, "all">, string> = {
  Platinum: "text-[#9fe8d8]",
  Gold: "text-[#e8c766]",
  Silver: "text-[#c8d2dc]",
  Bronze: "text-[#d59259]",
  Unranked: "text-muted-foreground",
};

const SOURCE_META: Record<Source, { label: string; hint: string; className: string }> = {
  manual: {
    label: "Local catalog",
    hint: "Names, scores and rarity come from this game's local achievement catalog.",
    className: "border-border bg-secondary text-muted-foreground",
  },
  cache: {
    label: "OpenXBL cache",
    hint: "Names, scores and rarity come from a saved OpenXBL catalog. Progress stays local.",
    className: "border-primary/30 bg-primary/10 text-primary",
  },
  offline: {
    label: "Offline",
    hint: "No OpenXBL catalog is saved for this game. Add an API key in Settings, then refresh.",
    className: "border-border bg-secondary text-muted-foreground",
  },
  failed: {
    label: "Lookup failed",
    hint: "Could not load a complete catalog. Check your OpenXBL key and optional XUID in Settings, then refresh.",
    className: "border-destructive/40 bg-destructive/10 text-destructive",
  },
};

const unlockDate = new Intl.DateTimeFormat(undefined, { year: "numeric", month: "short", day: "numeric" });

function FilterPill({
  active,
  onClick,
  children,
}: {
  active: boolean;
  onClick: () => void;
  children: ReactNode;
}) {
  return (
    <button
      type="button"
      aria-pressed={active}
      onClick={onClick}
      className={cn(
        "rounded-full border px-2.5 py-0.5 text-[11px] transition-colors",
        active
          ? "border-primary/40 bg-primary/10 text-primary"
          : "border-border text-muted-foreground hover:bg-accent/60 hover:text-foreground"
      )}
    >
      {children}
    </button>
  );
}

function achievementIconSrc(icon: string | undefined): string | null {
  if (!icon) return null;
  return icon.startsWith("data:image/jpeg;base64,") || icon.startsWith("data:image/png;base64,")
    ? icon
    : null;
}

function AchievementImage({
  item,
  unlocked,
}: {
  item: AchievementItem;
  unlocked: boolean;
}) {
  const src = achievementIconSrc(item.icon);
  const [failedSrc, setFailedSrc] = useState<string | null>(null);

  if (src && failedSrc !== src) {
    return (
      <span className="block aspect-[16/10] w-24 shrink-0 overflow-hidden rounded-lg border border-border/70 bg-secondary sm:w-28">
        <img
          src={src}
          alt=""
          draggable={false}
          decoding="async"
          className="h-full w-full object-cover"
          onError={() => setFailedSrc(src)}
        />
      </span>
    );
  }

  return (
    <Award
      className={cn(
        "mt-0.5 size-7 shrink-0",
        unlocked ? MEDAL_TONE[item.medal] : "text-muted-foreground/50"
      )}
      aria-hidden="true"
    />
  );
}

function AchievementCard({ item }: { item: AchievementItem }) {
  const unlocked = item.unlocked > 0;
  const { medal, progress, rarity } = item;

  return (
    <li
      className={cn(
        "flex gap-3 rounded-md border p-3",
        unlocked ? "border-border bg-card/50" : "border-border/70 bg-card/25"
      )}
    >
      <AchievementImage item={item} unlocked={unlocked} />
      <div className="min-w-0 flex-1">
        <div className="flex items-start gap-2">
          <p className="min-w-0 flex-1 text-[13px] font-medium text-foreground">{item.name}</p>
          <span className="shrink-0 text-[11px] font-medium tabular-nums text-muted-foreground">
            {item.score}G
          </span>
        </div>
        {item.description ? (
          <p className="mt-0.5 text-[11px] leading-relaxed text-muted-foreground">{item.description}</p>
        ) : null}
        {!unlocked && progress > 0 ? (
          <div className="mt-1.5">
            <div className="h-1 overflow-hidden rounded-full bg-secondary">
              <div className="h-full rounded-full bg-primary" style={{ width: `${progress}%` }} />
            </div>
            <p className="mt-1 text-[10px] text-muted-foreground">{progress}% complete</p>
          </div>
        ) : null}
        <div className="mt-1.5 flex flex-wrap items-center gap-x-2 gap-y-1 text-[10px] text-muted-foreground">
          <span className="inline-flex items-center gap-1">
            {unlocked ? <Check className="size-3 text-primary" /> : <Lock className="size-3" />}
            {unlocked ? `Unlocked ${unlockDate.format(item.unlocked * 1000)}` : "Locked"}
          </span>
          <span className={cn("inline-flex items-center gap-1", MEDAL_TONE[medal])}>
            <Award className="size-3" aria-hidden="true" />
            {medal}
          </span>
          {item.rare ? (
            <span className="rounded-full border border-primary/40 bg-primary/10 px-1.5 py-px font-medium text-primary">
              Rare
            </span>
          ) : null}
          {rarity >= 0 ? (
            <span className="tabular-nums">
              {rarity.toFixed(2)}% of players
            </span>
          ) : null}
        </div>
      </div>
    </li>
  );
}

/**
 * Nested Radix dialog over the game surfaces. The native backend owns catalog
 * lookup and secret masking, so cards render exactly what it returns; this
 * view only summarizes, filters and labels the source of the data.
 */
export function AchievementsDialog({
  title,
  onClose,
}: {
  title: TitleEntry | null;
  onClose: () => void;
}) {
  const titleId = title?.id ?? null;
  const [list, setList] = useState<AchievementList | null>(null);
  const [loading, setLoading] = useState(false);
  const [error, setError] = useState<string | null>(null);
  const [reload, setReload] = useState(0);
  const [status, setStatus] = useState<StatusFilter>("all");
  const [medal, setMedal] = useState<MedalFilter>("all");

  useEffect(() => {
    setStatus("all");
    setMedal("all");
    setError(null);
    setList(null);
    setLoading(false);
  }, [titleId]);

  useEffect(() => {
    if (!titleId) return;
    let cancelled = false;
    setLoading(true);
    setError(null);
    getAchievements(titleId)
      .then((result) => {
        if (!cancelled) setList(result);
      })
      .catch((e) => {
        if (!cancelled) {
          setError(e instanceof Error ? e.message : String(e));
          setList(null);
        }
      })
      .finally(() => {
        if (!cancelled) setLoading(false);
      });
    return () => {
      cancelled = true;
    };
  }, [titleId, reload]);

  const items = list?.items ?? [];
  const unlockedCount = items.reduce((count, item) => count + (item.unlocked > 0 ? 1 : 0), 0);
  const earnedScore = items.reduce((score, item) => score + (item.unlocked > 0 ? item.score : 0), 0);
  const totalScore = items.reduce((score, item) => score + item.score, 0);
  const completion = items.length > 0 ? Math.round((unlockedCount / items.length) * 100) : 0;
  const filtered = items.filter((item) => {
    if (status === "unlocked" && item.unlocked === 0) return false;
    if (status === "locked" && item.unlocked > 0) return false;
    return medal === "all" || item.medal === medal;
  });
  const meta = list ? SOURCE_META[list.source] : null;
  const refresh = () => setReload((count) => count + 1);

  return (
    <Dialog open={title !== null} onOpenChange={(open) => !open && onClose()}>
      <DialogContent className="flex max-h-[calc(100dvh-48px)] max-w-[720px] flex-col gap-0 overflow-hidden p-0">
        <div className="flex items-start gap-3 border-b border-border px-5 py-4 pr-12">
          <Trophy className="mt-0.5 size-5 shrink-0 text-primary" aria-hidden="true" />
          <div className="min-w-0 flex-1">
            <DialogTitle className="truncate text-base font-semibold">Achievements</DialogTitle>
            <DialogDescription className="truncate text-xs text-muted-foreground">
              {title?.displayName ?? ""}
            </DialogDescription>
          </div>
          <Button
            variant="ghost"
            size="sm"
            className="shrink-0"
            disabled={loading || !titleId}
            aria-label="Refresh achievements"
            title="Refresh achievements"
            onClick={refresh}
          >
            {loading ? <LoaderCircle className="animate-spin" /> : <RefreshCw />}
            Refresh
          </Button>
        </div>

        <div className="min-h-0 flex-1 overflow-y-auto px-5 py-4">
          {error ? (
            <div className="flex flex-col items-center gap-1.5 py-10 text-center">
              <AlertTriangle className="size-8 text-destructive" aria-hidden="true" />
              <p className="text-sm font-medium text-foreground">Could not load achievements</p>
              <p className="max-w-md break-words text-xs leading-relaxed text-muted-foreground">{error}</p>
            </div>
          ) : loading && !list ? (
            <div className="flex items-center justify-center gap-2 py-10 text-sm text-muted-foreground">
              <LoaderCircle className="size-4 animate-spin" />
              Loading achievements…
            </div>
          ) : list && items.length === 0 ? (
            <div className="flex flex-col items-center gap-1.5 py-10 text-center">
              {list.source === "offline" ? (
                <WifiOff className="size-8 text-muted-foreground" aria-hidden="true" />
              ) : (
                <Trophy className="size-8 text-muted-foreground" aria-hidden="true" />
              )}
              <p className="text-sm font-medium text-foreground">
                {list.source === "offline"
                  ? "No achievement catalog yet"
                  : list.source === "failed"
                    ? "Achievements unavailable"
                    : "No achievements"}
              </p>
              <p className="max-w-md text-xs leading-relaxed text-muted-foreground">{SOURCE_META[list.source].hint}</p>
            </div>
          ) : list ? (
            <>
              <div className="rounded-md border border-border bg-card/40 p-3">
                <div className="flex flex-wrap items-center justify-between gap-2">
                  <div className="min-w-0">
                    <p className="text-[13px] font-medium text-foreground">
                      {unlockedCount} of {items.length} unlocked
                    </p>
                    <p className="mt-0.5 text-[11px] text-muted-foreground">
                      {earnedScore} of {totalScore} Gamerscore earned · {completion}% complete
                    </p>
                  </div>
                  {meta ? (
                    <span
                      className={cn(
                        "shrink-0 rounded-full border px-2 py-0.5 text-[10px] font-medium",
                        meta.className
                      )}
                    >
                      {meta.label}
                    </span>
                  ) : null}
                </div>
                <div className="mt-2 h-1 overflow-hidden rounded-full bg-secondary">
                  <div
                    className="h-full rounded-full bg-primary transition-[width]"
                    style={{ width: `${completion}%` }}
                  />
                </div>
                {meta ? (
                  <p className="mt-2 text-[11px] leading-relaxed text-muted-foreground">{meta.hint}</p>
                ) : null}
              </div>

              <div className="mt-3 flex flex-wrap items-center gap-1.5" role="group" aria-label="Filter achievements">
                <FilterPill active={status === "all"} onClick={() => setStatus("all")}>
                  All {items.length}
                </FilterPill>
                <FilterPill active={status === "unlocked"} onClick={() => setStatus("unlocked")}>
                  Unlocked {unlockedCount}
                </FilterPill>
                <FilterPill active={status === "locked"} onClick={() => setStatus("locked")}>
                  Locked {items.length - unlockedCount}
                </FilterPill>
                <span className="mx-1 h-4 w-px bg-border" aria-hidden="true" />
                <FilterPill active={medal === "all"} onClick={() => setMedal("all")}>
                  All medals
                </FilterPill>
                {MEDALS.map((value) => (
                  <FilterPill key={value} active={medal === value} onClick={() => setMedal(value)}>
                    {value}
                  </FilterPill>
                ))}
              </div>

              {filtered.length === 0 ? (
                <div className="flex flex-col items-center gap-1 py-8 text-center">
                  <p className="text-sm font-medium text-foreground">No achievements match these filters.</p>
                  <Button
                    size="sm"
                    variant="ghost"
                    onClick={() => {
                      setStatus("all");
                      setMedal("all");
                    }}
                  >
                    Clear filters
                  </Button>
                </div>
              ) : (
                <ul className="mt-3 space-y-2 pb-1">
                  {filtered.map((item) => (
                    <AchievementCard key={item.id} item={item} />
                  ))}
                </ul>
              )}
            </>
          ) : null}
        </div>
      </DialogContent>
    </Dialog>
  );
}
