import { useEffect, useState } from "react";
import { motion } from "motion/react";
import {
  File,
  FolderOpen,
  Info,
  LoaderCircle,
  MoreHorizontal,
  Play,
  RefreshCw,
  Settings as SettingsIcon,
  Trash2,
  Trophy,
} from "lucide-react";
import type { TitleEntry } from "@/lib/types";
import { checkTitle, revealTitle } from "@/lib/api";
import type { TitleStatus } from "@/lib/api";
import { Button } from "@/components/ui/button";
import {
  Dialog,
  DialogContent,
  DialogDescription,
  DialogTitle,
} from "@/components/ui/dialog";
import { ArtworkImage } from "@/components/ArtworkImage";
import { AchievementsDialog } from "@/components/Achievements";

function errorText(e: unknown): string {
  return e instanceof Error ? e.message : String(e);
}

interface GameDialogProps {
  title: TitleEntry | null;
  launching: boolean;
  onClose: () => void;
  onPlay: (title: TitleEntry) => void;
  onGear: (title: TitleEntry) => void;
  onManage: (title: TitleEntry) => void;
}

export function GameDialog({ title, launching, onClose, onPlay, onGear, onManage }: GameDialogProps) {
  const [achievementsFor, setAchievementsFor] = useState<string | null>(null);

  useEffect(() => {
    if (!title) setAchievementsFor(null);
  }, [title]);

  return (
    <Dialog open={title !== null} onOpenChange={(open) => !open && onClose()}>
      <DialogContent className="max-h-[calc(100dvh-48px)] max-w-[680px] gap-0 overflow-y-auto p-0">
        {title ? (
          <>
            <motion.div
              initial={{ opacity: 0.55, scale: 0.995 }}
              animate={{ opacity: 1, scale: 1 }}
              transition={{ duration: 0.2, ease: "easeOut" }}
              className="mx-auto aspect-video bg-secondary [width:min(100%,calc((100dvh-330px)*16/9))]">
              <ArtworkImage id={title.id} name={title.displayName} className="h-full w-full" />
            </motion.div>
            <div className="px-5 pb-5 pt-4">
              <DialogTitle className="truncate text-xl font-semibold">{title.displayName}</DialogTitle>
              {title.publisher ? (
                <p className="mt-0.5 truncate text-sm text-muted-foreground">{title.publisher}</p>
              ) : null}
              <div className="mt-4 flex items-center gap-2">
                <Button size="lg" className="flex-1" disabled={launching} onClick={() => onPlay(title)}>
                  {launching ? <LoaderCircle className="animate-spin" /> : <Play />}
                  {launching ? "Launching…" : "Play"}
                </Button>
                <Button
                  size="lg"
                  variant="secondary"
                  className="px-3"
                  aria-label="Achievements"
                  title="Achievements"
                  onClick={() => setAchievementsFor(title.id)}
                >
                  <Trophy />
                  Achievements
                </Button>
                <Button
                  size="lg"
                  variant="secondary"
                  className="size-10 p-0 transition-transform hover:scale-105 active:scale-95"
                  aria-label="Game settings"
                  title="Game settings"
                  onClick={() => onGear(title)}
                >
                  <SettingsIcon />
                </Button>
                <Button
                  size="lg"
                  variant="ghost"
                  className="size-10 p-0 transition-transform hover:scale-105 active:scale-95"
                  aria-label="Manage game"
                  title="Manage game"
                  onClick={() => onManage(title)}
                >
                  <MoreHorizontal />
                </Button>
              </div>
            </div>
          </>
        ) : null}
      </DialogContent>
      <AchievementsDialog
        title={title && achievementsFor === title.id ? title : null}
        onClose={() => setAchievementsFor(null)}
      />
    </Dialog>
  );
}

export function TechDialog({
  title,
  onClose,
  onError,
}: {
  title: TitleEntry | null;
  onClose: () => void;
  onError: (message: string) => void;
}) {
  const [status, setStatus] = useState<TitleStatus | null>(null);

  useEffect(() => {
    setStatus(null);
    if (!title) return;
    checkTitle(title.id)
      .then(setStatus)
      .catch((e) => onError(errorText(e)));
  }, [title, onError]);

  const row = (label: string, value: string) =>
    value ? (
      <div className="flex justify-between gap-3">
        <dt className="shrink-0 text-muted-foreground">{label}</dt>
        <dd className="break-all text-right font-mono text-[11px] text-foreground/85">{value}</dd>
      </div>
    ) : null;

  const recheck = () => {
    if (!title) return;
    checkTitle(title.id)
      .then(setStatus)
      .catch((e) => onError(errorText(e)));
  };

  return (
    <Dialog open={title !== null} onOpenChange={(open) => !open && onClose()}>
      <DialogContent>
        <DialogTitle>Technical information</DialogTitle>
        <DialogDescription>{title ? title.displayName : ""}</DialogDescription>
        {title ? (
          <dl className="space-y-1.5 text-xs">
            <div className="flex justify-between gap-3">
              <dt className="text-muted-foreground">Status</dt>
              <dd className="flex items-center gap-1.5 text-foreground">
                {status === null ? (
                  "Checking…"
                ) : status.exists && status.exeExists ? (
                  <span className="text-primary">Ready</span>
                ) : (
                  <span className="text-destructive">Media missing</span>
                )}
                <button
                  type="button"
                  className="rounded p-0.5 text-muted-foreground hover:text-foreground"
                  aria-label="Recheck title media"
                  title="Recheck title media"
                  onClick={recheck}
                >
                  <RefreshCw className="size-3" />
                </button>
              </dd>
            </div>
            {row("Title ID", title.titleId)}
            {row("Store ID", title.storeId)}
            {row("Version", title.version)}
            {row("Publisher", title.publisher)}
            {row("Executable", title.exeName)}
            {row("Package", title.pathLabel)}
          </dl>
        ) : null}
        {title ? (
          <div className="flex justify-end">
            <Button
              variant="secondary"
              size="sm"
              onClick={() => revealTitle(title.id).catch((e) => onError(errorText(e)))}
            >
              <FolderOpen />
              Reveal in Explorer
            </Button>
          </div>
        ) : null}
      </DialogContent>
    </Dialog>
  );
}

export function ManageDialog({
  title,
  onClose,
  onTechnical,
  onRemove,
}: {
  title: TitleEntry | null;
  onClose: () => void;
  onTechnical: (title: TitleEntry) => void;
  onRemove: (title: TitleEntry) => void;
}) {
  return (
    <Dialog open={title !== null} onOpenChange={(open) => !open && onClose()}>
      <DialogContent>
        <DialogTitle>Manage game</DialogTitle>
        <DialogDescription>{title ? title.displayName : ""}</DialogDescription>
        {title ? (
          <div className="grid gap-1">
            <Button variant="ghost" className="justify-start" onClick={() => onTechnical(title)}>
              <Info />
              Technical information
            </Button>
            <Button
              variant="ghost"
              className="justify-start text-destructive hover:text-destructive"
              onClick={() => onRemove(title)}
            >
              <Trash2 />
              Remove from library
            </Button>
          </div>
        ) : null}
      </DialogContent>
    </Dialog>
  );
}

export function AddGameDialog({
  open,
  busy,
  onClose,
  onPick,
}: {
  open: boolean;
  busy: boolean;
  onClose: () => void;
  onPick: (kind: "exe" | "folder") => void;
}) {
  return (
    <Dialog open={open} onOpenChange={(next) => !next && onClose()}>
      <DialogContent>
        <DialogTitle>Add a game</DialogTitle>
        <DialogDescription>
          Choose a game executable, or its package folder (Xbox Series or Xbox One).
          Nothing in the game folder is modified.
        </DialogDescription>
        <div className="grid gap-2">
          <Button
            variant="outline"
            className="h-auto justify-start px-3 py-3"
            disabled={busy}
            onClick={() => onPick("exe")}
          >
            <File />
            <span className="text-left">
              <span className="block">Choose executable…</span>
              <span className="block text-[11px] font-normal text-muted-foreground">A single .exe file</span>
            </span>
          </Button>
          <Button
            variant="outline"
            className="h-auto justify-start px-3 py-3"
            disabled={busy}
            onClick={() => onPick("folder")}
          >
            <FolderOpen />
            <span className="text-left">
              <span className="block">Choose package folder…</span>
              <span className="block text-[11px] font-normal text-muted-foreground">
                A folder containing MicrosoftGame.Config or AppxManifest.xml
              </span>
            </span>
          </Button>
        </div>
      </DialogContent>
    </Dialog>
  );
}
