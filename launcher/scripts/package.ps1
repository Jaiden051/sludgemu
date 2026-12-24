<#
.SYNOPSIS
  Standalone sludgemu package assembler. Independent of CMake: builds the
  Tauri launcher and lays out one self-contained folder with
  sludgemu-launcher.exe, sludgemu.exe, an explicit allowlist of required
  runtime DLLs, the whole runtime assets/fonts and assets/licenses
  directories, and dependency notices. Missing required files fail the
  package; nothing is guessed, scanned by pattern, or redistributed
  beyond the allowlist (in particular no Streamline sl*.dll files).

  Safety: this script NEVER deletes an output directory. The default
  destination is a fresh timestamped folder under build; an explicitly
  given destination must not exist or must be empty, otherwise the
  script refuses to run. It also never writes into the source tree.

.PARAMETER NativeDir
  Folder with sludgemu.exe and runtime DLLs. Auto-detected under build
  when omitted (vs2026 release first, then ninja-release).

.PARAMETER OverlayAssetsDir
  Optional root whose assets/fonts and assets/licenses take precedence
  over the native output copies.

.PARAMETER OutputDir
  Package destination. Defaults to a fresh build/launcher-package-<timestamp>.
#>
param(
    [string]$NativeDir = "",
    [string]$OverlayAssetsDir = "",
    [string]$OutputDir = ""
)

$ErrorActionPreference = "Stop"

$LauncherRoot = Split-Path -Parent $PSScriptRoot
$RepoRoot = Split-Path -Parent $LauncherRoot

function Find-NativeDir {
    $candidates = @(
        (Join-Path $RepoRoot "build\vs2026\bin\RelWithDebInfo"),
        (Join-Path $RepoRoot "build\ninja-release\bin"),
        (Join-Path $RepoRoot "build\vs2026\bin\Debug"),
        (Join-Path $RepoRoot "build\ninja-debug\bin")
    )
    foreach ($candidate in $candidates) {
        if (Test-Path (Join-Path $candidate "sludgemu.exe")) {
            return $candidate
        }
    }
    return ""
}

if ($NativeDir -eq "") {
    $NativeDir = Find-NativeDir
}
if ($NativeDir -eq "" -or -not (Test-Path (Join-Path $NativeDir "sludgemu.exe"))) {
    throw "sludgemu.exe not found. Build the native runtime first (for example cmake --preset ninja-release) or pass -NativeDir."
}
$NativeDir = (Resolve-Path $NativeDir).Path
Write-Host "Native runtime: $NativeDir"

# Whole-directory runtime assets, overlay first, then native output.
# Both are required: a package without the exact runtime fonts or the
# overlay licenses (imgui/implot) must fail here, not ship silently.
$FontSource = ""
$LicenseSource = ""
foreach ($root in @($OverlayAssetsDir, $NativeDir)) {
    if ($root -eq "") { continue }
    $fonts = Join-Path $root "assets\fonts"
    if ($FontSource -eq "" -and (Test-Path $fonts -PathType Container)) { $FontSource = $fonts }
    $licenses = Join-Path $root "assets\licenses"
    if ($LicenseSource -eq "" -and (Test-Path $licenses -PathType Container)) { $LicenseSource = $licenses }
}
if ($FontSource -eq "") {
    throw "Runtime assets/fonts not found under the overlay or native output. The package must ship the runtime fonts (Inter-Regular.ttf, Inter-SemiBold.ttf, LICENSE.txt)."
}
if ($LicenseSource -eq "") {
    throw "Runtime assets/licenses not found under the overlay or native output. The package must ship the whole runtime licenses directory (imgui-LICENSE.txt, implot-LICENSE.txt)."
}
Write-Host "Runtime fonts: $FontSource"
Write-Host "Runtime licenses: $LicenseSource"

# Explicit required runtime files. No wildcard scans: anything not
# listed here is not redistributed by this script.
$requiredDlls = @(
    "dstorage.dll",
    "dstoragecore.dll",
    "dxcompiler.dll",
    "dxil.dll",
    "amd_fidelityfx_loader_dx12.dll",
    "amd_fidelityfx_upscaler_dx12.dll",
    "sludgemu_tls_donor_0.dll",
    "sludgemu_tls_donor_1.dll",
    "sludgemu_tls_donor_2.dll",
    "sludgemu_tls_donor_3.dll",
    "sludgemu_tls_donor_4.dll",
    "sludgemu_tls_donor_5.dll",
    "sludgemu_tls_donor_6.dll",
    "sludgemu_tls_donor_7.dll",
    "sludgemu_tls_donor_8.dll"
)
$requiredAgility = @(
    "D3D12Core.dll",
    "d3d12SDKLayers.dll"
)
$missing = @()
foreach ($dll in $requiredDlls) {
    if (-not (Test-Path (Join-Path $NativeDir $dll) -PathType Leaf)) { $missing += $dll }
}
foreach ($dll in $requiredAgility) {
    if (-not (Test-Path (Join-Path $NativeDir ("D3D12\" + $dll)) -PathType Leaf)) { $missing += ("D3D12\" + $dll) }
}
if ($missing.Count -gt 0) {
    throw ("Required runtime DLLs missing from " + $NativeDir + ": " + ($missing -join ", "))
}

# Destination: fresh by default, never cleared, refused when nonempty.
if ($OutputDir -eq "") {
    $stamp = Get-Date -Format "yyyyMMdd-HHmmss"
    $OutputDir = Join-Path $RepoRoot ("build\launcher-package-" + $stamp)
}
$resolvedOut = [System.IO.Path]::GetFullPath($OutputDir)
$repoFull = [System.IO.Path]::GetFullPath($RepoRoot)
$dangerous = @($repoFull, [System.IO.Path]::GetPathRoot($repoFull), $HOME)
foreach ($bad in $dangerous) {
    if ($resolvedOut -eq $bad) {
        throw "Refusing unsafe OutputDir: $resolvedOut"
    }
}
if (Test-Path $resolvedOut) {
    $existing = @(Get-ChildItem -Force $resolvedOut)
    if ($existing.Count -gt 0) {
        throw "OutputDir is not empty, refusing to use it (nothing will be deleted): $resolvedOut"
    }
} else {
    New-Item -ItemType Directory -Force $resolvedOut | Out-Null
}

# Build the launcher reproducibly from the lockfile. npm ci installs
# exactly package-lock.json (and manages node_modules itself).
if (-not (Test-Path (Join-Path $LauncherRoot "package-lock.json"))) {
    throw "package-lock.json missing in $LauncherRoot; cannot do a locked npm ci install."
}
Push-Location $LauncherRoot
try {
    & npm ci --ignore-scripts
    if ($LASTEXITCODE -ne 0) { throw "npm ci failed" }
    & npx.cmd tauri build --no-bundle
    if ($LASTEXITCODE -ne 0) { throw "tauri build failed" }
}
finally {
    Pop-Location
}

$LauncherExe = Join-Path $LauncherRoot "src-tauri\target\release\sludgemu-launcher.exe"
if (-not (Test-Path $LauncherExe -PathType Leaf)) {
    throw "Launcher executable not produced at $LauncherExe"
}

Copy-Item $LauncherExe (Join-Path $resolvedOut "sludgemu-launcher.exe")
Copy-Item (Join-Path $NativeDir "sludgemu.exe") (Join-Path $resolvedOut "sludgemu.exe")
if (Test-Path (Join-Path $NativeDir "account\SludgeMu.Account.exe") -PathType Leaf) {
    $accountOut = Join-Path $resolvedOut "account"
    New-Item -ItemType Directory -Force $accountOut | Out-Null
    foreach ($extension in @("exe", "dll", "deps.json", "runtimeconfig.json")) {
        Copy-Item (Join-Path $NativeDir "account\SludgeMu.Account.$extension") $accountOut -ErrorAction Stop
    }
}
foreach ($dll in $requiredDlls) {
    Copy-Item (Join-Path $NativeDir $dll) $resolvedOut
}
New-Item -ItemType Directory -Force (Join-Path $resolvedOut "D3D12") | Out-Null
foreach ($dll in $requiredAgility) {
    Copy-Item (Join-Path $NativeDir ("D3D12\" + $dll)) (Join-Path $resolvedOut "D3D12")
}

# Runtime fonts (explicit allowlist above) and whole assets/licenses, verbatim.
# Runtime fonts are an explicit allowlist (Regular + SemiBold only):
# the native output may still hold stale files from older builds, and
# the package must ship exactly the fonts the runtime ships.
$requiredFonts = @("Inter-Regular.ttf", "Inter-SemiBold.ttf", "LICENSE.txt")
foreach ($font in $requiredFonts) {
    if (-not (Test-Path (Join-Path $FontSource $font) -PathType Leaf)) {
        throw ("Required runtime font missing: " + $font + " in " + $FontSource)
    }
}
$destFonts = Join-Path $resolvedOut "assets\fonts"
New-Item -ItemType Directory -Force $destFonts | Out-Null
foreach ($font in $requiredFonts) {
    Copy-Item (Join-Path $FontSource $font) $destFonts
}
$destLicenses = Join-Path $resolvedOut "assets\licenses"
New-Item -ItemType Directory -Force $destLicenses | Out-Null
Copy-Item -Path (Join-Path $LicenseSource "*") -Destination $destLicenses -Force
$interLicense = Join-Path $destFonts "LICENSE.txt"
if (Test-Path $interLicense -PathType Leaf) {
    Copy-Item $interLicense (Join-Path $destLicenses "Inter-LICENSE.txt") -Force
}

# Shipped dependency notices: the committed human-readable notice file
# plus a generated inventory from the exact lockfiles this build used.
Copy-Item (Join-Path $LauncherRoot "THIRD_PARTY_LAUNCHER.md") $destLicenses
Copy-Item (Join-Path $RepoRoot "LICENSE") (Join-Path $destLicenses "LICENSE-sludgemu.txt") -Force
Copy-Item (Join-Path $RepoRoot "THIRD_PARTY.md") $destLicenses
# Generated with Node (already required for npm ci): PowerShell 5.1
# ConvertFrom-Json cannot parse every lockfile shape.
& node (Join-Path $LauncherRoot "scripts\dependency-inventory.mjs") (Join-Path $destLicenses "launcher-dependency-inventory.txt") $LauncherRoot
if ($LASTEXITCODE -ne 0) { throw "dependency inventory generation failed" }

# License texts for direct dependencies, copied from the installed
# trees this build used (node_modules after npm ci; the local cargo
# registry for crates).
$npmDirect = @("react", "react-dom", "motion", "lucide-react", "class-variance-authority", "clsx", "tailwind-merge")
foreach ($pkg in $npmDirect) {
    $srcDir = Join-Path $LauncherRoot ("node_modules\" + $pkg)
    if (Test-Path $srcDir -PathType Container) {
        Get-ChildItem $srcDir -File | Where-Object { $_.Name -match '^(LICENSE|LICENCE|license|licence)' } | ForEach-Object {
            $destDir = Join-Path $destLicenses ("npm\" + $pkg)
            New-Item -ItemType Directory -Force $destDir | Out-Null
            Copy-Item $_.FullName $destDir
        }
    }
}
$npmScoped = @("@tauri-apps/api", "@radix-ui/react-slot", "@radix-ui/react-dialog", "@radix-ui/react-select", "@radix-ui/react-switch")
foreach ($pkg in $npmScoped) {
    $srcDir = Join-Path $LauncherRoot ("node_modules\" + $pkg)
    $flat = $pkg -replace "/", "-"
    if (Test-Path $srcDir -PathType Container) {
        Get-ChildItem $srcDir -File | Where-Object { $_.Name -match '^(LICENSE|LICENCE|license|licence)' } | ForEach-Object {
            $destDir = Join-Path $destLicenses ("npm\" + $flat)
            New-Item -ItemType Directory -Force $destDir | Out-Null
            Copy-Item $_.FullName $destDir
        }
    }
}
$cargoDirect = @("tauri", "tauri-build", "serde", "serde_json", "rfd", "base64")
$cargoTextLic = Get-Content (Join-Path $LauncherRoot "src-tauri\Cargo.lock") -Raw
foreach ($crate in $cargoDirect) {
    # The lockfile may contain several versions of one crate (e.g.
    # base64 0.21 and 0.23); copy license texts from the first locked
    # version actually present in the local cargo registry.
    $srcDir = $null
    foreach ($m in [regex]::Matches($cargoTextLic, '(?ms)\[\[package\]\]\s+name\s*=\s*"' + $crate + '"\s+version\s*=\s*"([^"]+)"')) {
        $ver = $m.Groups[1].Value
        $candidate = Get-ChildItem -Directory (Join-Path $HOME ".cargo\registry\src\*") -ErrorAction SilentlyContinue | ForEach-Object { Join-Path $_.FullName ($crate + "-" + $ver) } | Where-Object { Test-Path $_ -PathType Container } | Select-Object -First 1
        if ($candidate) { $srcDir = $candidate; break }
    }
    if ($srcDir) {
        Get-ChildItem $srcDir -File | Where-Object { $_.Name -match '^(LICENSE|LICENCE|license|licence)' } | ForEach-Object {
            $destDir = Join-Path $destLicenses ("crates\" + $crate)
            New-Item -ItemType Directory -Force $destDir | Out-Null
            Copy-Item $_.FullName $destDir
        }
    }
}

$total = (Get-ChildItem -Recurse -File $resolvedOut | Measure-Object Length -Sum).Sum
Write-Host ""
Write-Host "Package ready: $resolvedOut"
Get-ChildItem -Recurse -File $resolvedOut | ForEach-Object {
    Write-Host ("  " + $_.FullName.Substring($resolvedOut.Length + 1) + "  " + $_.Length)
}
Write-Host ("Total: " + [math]::Round($total / 1MB, 2) + " MiB")
