import { useEffect, useState } from "react";
import { getCurrentWindow } from "@tauri-apps/api/window";
import { Copy, Minus, Square, X } from "lucide-react";
import { Button } from "@/components/ui/button";

/** Slim frameless titlebar: drag region plus window controls only.
 *  Brand lives in the rail (see App). */
export function Titlebar() {
  const [maximized, setMaximized] = useState(false);

  useEffect(() => {
    const win = getCurrentWindow();
    let unlisten: (() => void) | undefined;
    let cancelled = false;
    win
      .isMaximized()
      .then((value) => {
        if (!cancelled) setMaximized(value);
      })
      .catch(() => undefined);
    win
      .onResized(() => {
        win
          .isMaximized()
          .then((value) => {
            if (!cancelled) setMaximized(value);
          })
          .catch(() => undefined);
      })
      .then((fn) => {
        if (cancelled) fn();
        else unlisten = fn;
      })
      .catch(() => undefined);
    return () => {
      cancelled = true;
      if (unlisten) unlisten();
    };
  }, []);

  const win = getCurrentWindow();
  return (
    <header
      data-tauri-drag-region
      className="flex h-10 shrink-0 select-none items-center border-b border-border/60 bg-[#0f1c1e]/35 px-2"
    >
      <div className="flex-1" data-tauri-drag-region />
      <div className="flex items-center gap-1">
        <Button
          variant="ghost"
          size="icon"
          className="h-7 w-9"
          aria-label="Minimize"
          title="Minimize"
          onMouseDown={(e) => e.stopPropagation()}
          onClick={() => void win.minimize().catch(() => undefined)}
        >
          <Minus className="size-4" />
        </Button>
        <Button
          variant="ghost"
          size="icon"
          className="h-7 w-9"
          aria-label={maximized ? "Restore" : "Maximize"}
          title={maximized ? "Restore" : "Maximize"}
          onMouseDown={(e) => e.stopPropagation()}
          onClick={() => void win.toggleMaximize().catch(() => undefined)}
        >
          {maximized ? <Copy className="size-3.5" /> : <Square className="size-3.5" />}
        </Button>
        <Button
          variant="ghost"
          size="icon"
          className="h-7 w-9 hover:bg-destructive/20 hover:text-destructive"
          aria-label="Close"
          title="Close"
          onMouseDown={(e) => e.stopPropagation()}
          onClick={() => void win.close().catch(() => undefined)}
        >
          <X className="size-4" />
        </Button>
      </div>
    </header>
  );
}
