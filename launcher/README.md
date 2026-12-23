# sludgemu launcher

A separate desktop launcher for sludgemu (`sludgemu-launcher.exe`, Tauri 2 +
React + TypeScript + Vite + Tailwind CSS v4). It is fully independent of the
native runtime: it starts `sludgemu.exe` as a child process.

## Run modes

- `sludgemu.exe` with **no arguments** opens this launcher and exits.
- **Play** starts `sludgemu.exe` with a title path. **Achievements** uses a
  separate metadata-only invocation without starting the game.

## Achievements

Connect your Xbox profile under **Accounts**. The launcher then fetches each
game's achievement names, Gamerscore, rarity and images from Xbox Live with
that sign-in. The Xbox Live token is passed only to the emulator, never to the
profile or launch preview.

Select a game and click **Achievements** beside Play to see local unlocks
and Gamerscore, even when the game isn't running. The launcher and overlay
share the same [offline catalog and progress](../docs/OVERLAY.md#local-achievements).

## Accounts

Open **Accounts → Sign in with Microsoft** and finish in the system browser.
**Switch account** replaces the saved session after a successful login.
**Sign out** removes this PC's saved session, not browser cookies or server
consent. The launcher restores the session on startup and refreshes it while
open. Refresh grants are protected for the current Windows user with DPAPI
under `%LOCALAPPDATA%\\sludgemu\\accounts`, not in `launcher.json`.
Only run trusted software: DPAPI does not isolate processes running as you.

**Connect Xbox** requests a separate grant. Select the same Microsoft account.
Gamertag, gamerpic and XUID depend on Xbox service authorization and availability.
**Play** passes the selected profile to the runtime through a private launch pipe,
not a token, browser cookie or refresh grant. With Microsoft alone you get a
separate local save folder but no Xbox ID. Connecting Xbox selects the Xbox
profile's save folder and makes its identity available to the guest. The
virtual controller follows that user. Neither grant authorizes title services.
Signing out or switching accounts notifies running sessions without changing
ownership of open saves. Launch again to use the new account.
To use the original local player, sign out or select **Use my offline saves
for this launch**. A failed restore does not silently select different saves.
For a trusted game, **Launch with Xbox sign-in** explicitly opts into the
[separate Windows GDK flow](../docs/USAGE.md#xbox-sign-in) for one launch.
With a connected Xbox profile this asks Windows to authenticate that same user.
Without one, Windows offers its own picker. Neither mode substitutes a launcher
token for a title credential.

The optional `account` folder is built by CMake with .NET SDK 10 or later
and needs the .NET 10 Desktop Runtime. For standalone launcher development,
publish `../account/SludgeMu.Account.csproj` beside the launcher in an `account`
subfolder. The registration is a public mobile/desktop client with personal
Microsoft accounts enabled and `http://localhost` as the redirect. It needs
delegated Microsoft Graph `User.Read` and `offline_access` consent, not a
client secret. Xbox uses `XboxLive.signin` and `XboxLive.offline_access` in a
separate request. Graph consent does not grant Xbox service access.

## What it does

- Artwork-first library: a responsive, virtualized landscape tile grid
  (16:9 artwork, publisher/version subtitles, hover/focus Play). With
  exactly one game and no search, the library instead features that game:
  title and publisher, wide artwork, then a compact Play button with
  game-settings (gear) and manage actions — no duplicate tile and no
  technical table. Clicking a tile opens a detail dialog (artwork, Play,
  gear, manage); the gear opens the per-game settings page, and the
  manage action leads to technical information and removal. Titles are
  executable or package-folder based, resolved from
  `MicrosoftGame.Config`, or from `AppxManifest.xml` for first-generation
  Xbox One packages, which have no config. An unpacked package that keeps
  the title in a subfolder is found from its outer folder. Title folders are read-only for the launcher:
  metadata is parsed in memory, artwork is copied to the app cache, and
  nothing is written into the package. Empty and search-empty states
  offer the same single **Add game** picker (executable or folder).
- Real Settings page for the global defaults, with plain-language rows
  and descriptions covering only console model, upscaling, shader
  preparation, shader cache, and the in-game overlay. Upscaling defaults
  to Automatic: the in-game preference applies, initially DLSS Quality
  where supported and FidelityFX otherwise. Explicit
  FSR and DLSS choices remain selectable and are emitted as
  `--upscaler=fsr` / `--upscaler=dlss`; saved profiles keep their value.
  A game **without**
  a saved per-game profile follows the global settings live (its settings
  page says so); saving an override creates a customized profile, and
  **Use global settings** removes that override and returns the game to
  the globals. Existing saved profiles are preserved untouched. Unsaved
  edits are never silently discarded: leaving a dirty page asks first,
  and Play auto-saves. Everything technical — log level and console,
  title arguments, shader backend, graphics diagnostics, probes, the
  exact Rust-computed launch preview, diagnostics, and cache/folder tools
  — lives in a segregated Developer disclosure in Settings and per game.
- Overlay startup activation is an environment setting only: per game you
  can choose Inherit / On / Off. On sets `SLUDGE_OVERLAY=1`, Off sets
  `SLUDGE_OVERLAY=0`, Inherit leaves the environment untouched. There is
  no overlay command-line flag.
- Settings → Shortcuts chooses the two in-game hotkeys: Performance
  overlay (default `Insert`) and Settings panel (default `Home`), from
  `Insert`, `Home` and `F2`–`F8`. `F1` (GameInput menu), `F9` (frame dump)
  and `F10` (system menu) are reserved and never offered. The same key for
  both is rejected in the UI and re-validated in Rust; the pair is saved
  in `launcher.json` under `hotkeys` and always passed on launch as
  `SLUDGE_OVERLAY_KEY` and `SLUDGE_SETTINGS_KEY`, appearing in the launch
  preview like the other environment overrides.
- Shader cache/backend and DXIL validation map to the existing
  `SLUDGE_SHADER_CACHE`, `SLUDGE_SHADER_BACKEND` and `SLUDGE_DXIL_VALIDATE`
  variables. The Xbox Live token for achievement lookups is supplied
  privately to the emulator and never appears in the launch preview.
- Diagnostics tab: whether `sludgemu.exe` sits beside the launcher,
  `sludgemu.log` size and tail, crash dump presence. Manual refresh only;
  no polling anywhere in the UI.
- Play re-validates the canonical title executable at launch time (the
  package config may have changed since import), spawns `sludgemu.exe`
  with the runtime folder as working directory, and the launcher closes
  on successful spawn. The game profile pane shows a Rust-computed
  launch preview (command line and environment), so the mapping between
  profile fields and native flags exists exactly once, in Rust.

## Security model

- The frontend holds title **ids** only. Rust commands never accept a path
  from JavaScript after import; the file/folder pickers run in Rust
  (`add_title_from_picker`) and return the stored entry.
- Paths are canonicalized (symlinks resolved) and the Windows verbatim
  prefix is stripped before the native 260 UTF-16 code-unit `MAX_PATH`
  limit is checked for both the title path and the executable path built
  from it.
- `MicrosoftGame.Config` and `AppxManifest.xml` are read-only input. The executable they list
  must be a plain file name, and the canonical executable must stay inside
  the package folder.
- Artwork candidates are fixed file names in the package root (plus
  root-level `*Logo*` images). Each candidate is canonicalized and must
  remain inside the package directory; symlinks escaping it are skipped.
  Cache files are named by title id only, under the app cache directory.
- Tauri capabilities grant only the custom titlebar window controls and
  resize events. There are no fs, shell, http, opener or dialog plugin
  permissions, and the content security policy allows only local assets
  plus `data:` images and the Tauri IPC endpoints
  (`ipc:` and `ipc.localhost`) that `invoke()` uses on Windows.

## Performance notes

- The library grid is virtualized by row (responsive columns, overscan);
  artwork
  loads lazily through an intersection observer, prefers the manifest
  ShellVisuals splash/wide artwork, and is cached per session (count- and
  byte-bounded) and on disk.
- Production bundle budget is enforced on every build by
  `scripts/check-bundle.mjs` (raw bytes): JS total 600 kB, largest JS
  chunk 450 kB, CSS 120 kB, fonts 700 kB. It also fails the build if the
  bundle references a remote URL. The measured build is roughly
  559 kB JS, 25 kB CSS and 510 kB of embedded Inter WOFF2 across the
  three weights; no CDN is used at runtime.
- Inter is bundled locally as WOFF2 instances (Regular, Medium,
  SemiBold) generated from the official Inter variable font with
  fonttools; OFL license in `src/assets/fonts/LICENSE.txt`. The
  package separately ships the whole runtime `assets/fonts` TTF set.

## Build and test

The normal build is the repository-root CMake build, which also builds
this launcher: the default build produces `sludgemu.exe` and
`sludgemu-launcher.exe` alongside each other and requires Node.js
(with npm) and an MSVC-target Rust toolchain (`cargo`/`rustc` for
`x86_64-pc-windows-msvc`). For a native-only build, pass
`-DSLUDGE_BUILD_LAUNCHER=OFF` at configure time (for example
`cmake --preset ninja-release -DSLUDGE_BUILD_LAUNCHER=OFF`).

To build and test the launcher on its own, from this directory:

    npm install
    npm run typecheck
    npm test
    npm run build

`npm run build` runs `tsc`, Vite and the bundle budget check.
Rust unit tests (launch argument/env builders, path guards, config
parsing, base64):

    cargo test --manifest-path src-tauri/Cargo.toml

## Packaging

`scripts/package.ps1` is standalone (it does not use CMake and does not build
the native runtime — build that first with CMake as above). Packaging is
optional, only needed to assemble a redistributable folder; the CMake build
output runs as-is. It installs
dependencies reproducibly with `npm ci` from the committed lockfile,
builds the launcher with `tauri build --no-bundle`, and assembles one
folder containing `sludgemu-launcher.exe`, `sludgemu.exe`, an explicit
allowlist of required runtime DLLs (`dstorage.dll`, `dstoragecore.dll`,
`dxcompiler.dll`, `dxil.dll`, `amd_fidelityfx_loader_dx12.dll`,
`amd_fidelityfx_upscaler_dx12.dll`, `D3D12/D3D12Core.dll`,
`D3D12/d3d12SDKLayers.dll` — any missing file fails the package; no
wildcard scans and no Streamline `sl*.dll` files are redistributed),
the whole runtime `assets/fonts` directory (Inter TTF files and their
`LICENSE.txt`, required), the whole runtime `assets/licenses` directory
(imgui/implot licenses, required), the repo `LICENSE`/`THIRD_PARTY.md`,
`THIRD_PARTY_LAUNCHER.md`, and a generated
`launcher-dependency-inventory.txt` built from the exact lockfiles.

    powershell -File scripts/package.ps1
    powershell -File scripts/package.ps1 -NativeDir C:\path\to\native\bin
    powershell -File scripts/package.ps1 -OverlayAssetsDir C:\path\to\overlay-bin -OutputDir build\my-package

With no parameters it auto-detects the native output in this order:
`build/vs2026/bin/RelWithDebInfo`, `build/ninja-release/bin`,
`build/vs2026/bin/Debug`, `build/ninja-debug/bin` (overlay assets take
precedence for fonts/licenses) and writes to a fresh
`build/launcher-package-<timestamp>` folder. The script never deletes
an output directory: an explicitly given destination must be absent or
empty, otherwise it refuses to run. It also never writes into the
source tree — the launcher UI embeds the bundled Inter WOFF2 instances
from `src/assets/fonts`, while the package ships the runtime TTF fonts
verbatim for the native overlay.

## Screenshots and automation

Visual checks use OS-level capture instead of WebView2 CDP: with ways
that resolve the window, `PrintWindow` with `PW_RENDERFULLCONTENT`
captures the WebView2 surface correctly, and UI Automation can drive
the interface (for example pressing Play in a scripted handoff). Note
that `WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS=--remote-debugging-port=...`
does NOT enable CDP here — verified against the packaged build, Wry
sets the browser arguments explicitly (visible in the
`msedgewebview2.exe` command line), which overrides the environment
variable. No debugging port is opened by the shipped launcher.

## Data locations

- Library, profiles, defaults and overlay/settings shortcuts:
  `launcher.json` in the Tauri app data directory for
  `dev.sludgemu.launcher` (written atomically by Rust).
- Artwork cache: the Tauri app cache directory, `artwork/` subfolder,
  files named by title id.

## Dependency pinning

Frontend dependencies are pinned exactly in `package.json` with a
committed `package-lock.json`; Rust direct dependencies are pinned
exactly in `src-tauri/Cargo.toml` with a committed `Cargo.lock`.
The components in `src/components/ui/` are copied verbatim from the
shadcn/ui registry (new-york style); see `THIRD_PARTY_LAUNCHER.md`.
App icons are the project-supplied `sludgemu16/32/64/128.png` files kept
in the shared `assets/icons/` directory at the repository root and
referenced by `tauri.conf.json`; the generated
`src-tauri/icons/icon.ico` embeds the supplied 16/32 PNGs, and the
titlebar logo imports the supplied 128 px PNG from `assets/icons/`.
