import { HOTKEY_KEYS, type Hotkeys } from "@/lib/types";
import { UserRow } from "@/components/ProfileEditor";
import { Select, SelectContent, SelectItem, SelectTrigger, SelectValue } from "@/components/ui/select";

interface HotkeySettingsProps {
  hotkeys: Hotkeys;
  onChange: (hotkeys: Hotkeys) => void;
}

const shortcuts = [
  ["overlay", "Performance overlay", "Show or hide the performance HUD without opening settings."],
  ["settings", "In-game settings", "Open or close settings without changing the HUD."],
] as const;

export function HotkeySettings({ hotkeys, onChange }: HotkeySettingsProps) {
  return (
    <section className="mt-3 rounded-md border border-border bg-card/40">
      <h3 className="px-4 pt-3 text-[11px] font-medium uppercase tracking-wider text-muted-foreground">
        Shortcuts for all games
      </h3>
      {shortcuts.map(([id, label, description]) => (
        <UserRow key={id} label={label} description={description}>
          <Select value={hotkeys[id]} onValueChange={(key) => onChange({ ...hotkeys, [id]: key })}>
            <SelectTrigger aria-label={`${label} shortcut`}>
              <SelectValue />
            </SelectTrigger>
            <SelectContent>
              {HOTKEY_KEYS.map((key) => <SelectItem key={key} value={key}>{key}</SelectItem>)}
            </SelectContent>
          </Select>
        </UserRow>
      ))}
    </section>
  );
}
