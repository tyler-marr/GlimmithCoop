# GlimmithCoop installer: finds The Artisan of Glimmith through Steam and copies the mod into
# Geri\Binaries\Win64. Run through Install.cmd (double-click).
# Test switches: -DetectOnly prints where the game was found; -GameDir overrides detection.
param([switch]$Uninstall, [switch]$NoPause, [switch]$DetectOnly, [string]$GameDir)
$ErrorActionPreference = "Stop"
$AppId = "4160210"
# Zip layout: Install.cmd, installer\install.ps1 (this file), mod\dwmapi.dll, mod\ue4ss\...
$payload = Join-Path (Split-Path $PSScriptRoot) "mod"

function Say([string]$text, [string]$color = "Gray") { Write-Host $text -ForegroundColor $color }
function Finish([int]$code) {
    Write-Host ""
    if (-not $NoPause) { Read-Host "Press Enter to close" | Out-Null }
    exit $code
}

function Get-SteamRoot {
    foreach ($key in "HKCU:\Software\Valve\Steam", "HKLM:\SOFTWARE\WOW6432Node\Valve\Steam", "HKLM:\SOFTWARE\Valve\Steam") {
        try {
            $p = Get-ItemProperty $key -ErrorAction Stop
            foreach ($name in "SteamPath", "InstallPath") {
                if ($p.$name -and (Test-Path $p.$name)) { return ($p.$name -replace '/', '\') }
            }
        } catch {}
    }
    return $null
}

function Find-GameDir {
    $steam = Get-SteamRoot
    if (-not $steam) { return $null }
    # Plain string paths: Join-Path throws for drives that no longer exist (stale library entries).
    $libraries = @([IO.Path]::Combine($steam, "steamapps"))
    $vdf = [IO.Path]::Combine($steam, "steamapps", "libraryfolders.vdf")
    if ([IO.File]::Exists($vdf)) {
        foreach ($m in [regex]::Matches([IO.File]::ReadAllText($vdf), '"path"\s+"([^"]+)"')) {
            $libraries += [IO.Path]::Combine(($m.Groups[1].Value -replace '\\\\', '\'), "steamapps")
        }
    }
    foreach ($lib in ($libraries | Select-Object -Unique)) {
        try {
            $manifest = [IO.Path]::Combine($lib, "appmanifest_$AppId.acf")
            if (-not [IO.File]::Exists($manifest)) { continue }
            $m = [regex]::Match([IO.File]::ReadAllText($manifest), '"installdir"\s+"([^"]+)"')
            if (-not $m.Success) { continue }
            $dir = [IO.Path]::Combine($lib, "common", $m.Groups[1].Value)
            if ([IO.File]::Exists([IO.Path]::Combine($dir, "Geri\Binaries\Win64\Geri-Win64-Shipping.exe"))) { return $dir }
        } catch { continue }
    }
    return $null
}

function Ask-GameDir {
    Say "Couldn't find the game through Steam. Choose the game's folder (the one containing Geri.exe)." "Yellow"
    Add-Type -AssemblyName System.Windows.Forms
    $dlg = New-Object System.Windows.Forms.FolderBrowserDialog
    $dlg.Description = "Select 'The Artisan of Glimmith' folder (it contains Geri.exe)"
    if ($dlg.ShowDialog() -ne [System.Windows.Forms.DialogResult]::OK) { return $null }
    $dir = $dlg.SelectedPath
    if (Test-Path (Join-Path $dir "Geri\Binaries\Win64\Geri-Win64-Shipping.exe")) { return $dir }
    if (Test-Path (Join-Path $dir "Geri-Win64-Shipping.exe")) { return (Split-Path (Split-Path (Split-Path $dir))) }
    Say "That folder doesn't contain the game (no Geri\Binaries\Win64\Geri-Win64-Shipping.exe)." "Red"
    return $null
}

Write-Host ""
Say ("GlimmithCoop " + $(if ($Uninstall) { "uninstaller" } else { "installer" })) "Cyan"
Say "----------------------------------------"

if (Get-Process "Geri-Win64-Shipping" -ErrorAction SilentlyContinue) {
    Say "The game is running. Quit The Artisan of Glimmith, then run this again." "Red"
    Finish 1
}

$game = if ($GameDir) { $GameDir } else { Find-GameDir }
if ($DetectOnly) { Say "Detected: $game"; Finish $(if ($game) { 0 } else { 1 }) }
if ($game) { Say "Found the game: $game" } else { $game = Ask-GameDir }
if (-not $game) { Say "Nothing was changed." "Yellow"; Finish 1 }
$win64 = Join-Path $game "Geri\Binaries\Win64"

if ($Uninstall) {
    $removed = $false
    foreach ($item in (Join-Path $win64 "dwmapi.dll"), (Join-Path $win64 "ue4ss")) {
        if (Test-Path $item) { Remove-Item $item -Recurse -Force; Say "Removed $item"; $removed = $true }
    }
    if ($removed) { Say "GlimmithCoop is uninstalled. The game is back to normal." "Green" }
    else { Say "GlimmithCoop wasn't installed there. Nothing to remove." "Yellow" }
    Finish 0
}

if (-not (Test-Path (Join-Path $payload "dwmapi.dll"))) {
    Say "The 'mod' folder is missing next to this installer. Extract the whole zip first, then run Install.cmd from the extracted folder." "Red"
    Finish 1
}

# Back up saves (copy, never move).
$saves = Join-Path $env:LOCALAPPDATA "Geri\Saved\SaveGames"
if (Test-Path $saves) {
    $backup = Join-Path $env:LOCALAPPDATA ("Geri\Saved\SaveGames-backup-" + (Get-Date -Format "yyyy-MM-dd_HHmmss"))
    Copy-Item $saves $backup -Recurse
    Say "Backed up your saves to: $backup"
}

# Copy the mod. UE4SS settings and other mods the player may have are overwritten only for files
# we ship; anything else in ue4ss\Mods is left alone.
Copy-Item (Join-Path $payload "dwmapi.dll") $win64 -Force
Copy-Item (Join-Path $payload "ue4ss") $win64 -Recurse -Force
if (-not (Test-Path (Join-Path $win64 "ue4ss\Mods\GlimmithCoopNative\dlls\main.dll"))) {
    Say "Copying failed: the mod files aren't in place. Try running Install.cmd as administrator." "Red"
    Finish 1
}
Say "Installed into: $win64" "Green"
Say ""
Say "Start the game from Steam as usual. To play together, accept the host's Steam invite."
Finish 0
