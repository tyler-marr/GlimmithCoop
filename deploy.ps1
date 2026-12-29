# Copies the mods into the game's UE4SS Mods folder.
#   GlimmithCoop        - Lua side (mod\GlimmithCoop)
#   GlimmithCoopNative  - C++ side (built DLL -> dlls\main.dll), if it has been built
# Usage: powershell -ExecutionPolicy Bypass -File deploy.ps1 [-GameDir "<path to The Artisan of Glimmith>"]
param(
    [string]$GameDir = "C:\Program Files (x86)\Steam\steamapps\common\The Artisan of Glimmith"
)
$ErrorActionPreference = "Stop"
$mods = Join-Path $GameDir "Geri\Binaries\Win64\ue4ss\Mods"
if (-not (Test-Path $mods)) { throw "UE4SS Mods folder not found at $mods - is UE4SS installed?" }

if (Get-Process "Geri-Win64-Shipping" -ErrorAction SilentlyContinue) {
    throw "The game is running. Quit it first (the C++ DLL is locked while it runs)."
}

# Lua mod
$src = Join-Path $PSScriptRoot "mod\GlimmithCoop"
$dst = Join-Path $mods "GlimmithCoop"
New-Item -ItemType Directory -Force $dst | Out-Null
Copy-Item "$src\*" $dst -Recurse -Force
Write-Host "Deployed Lua mod to $dst"

# C++ mod
$dll = Join-Path $PSScriptRoot "cpp\build\GlimmithCoopNative\Game__Shipping__Win64\GlimmithCoopNative.dll"
if (Test-Path $dll) {
    $ndst = Join-Path $mods "GlimmithCoopNative"
    New-Item -ItemType Directory -Force (Join-Path $ndst "dlls") | Out-Null
    Copy-Item $dll (Join-Path $ndst "dlls\main.dll") -Force
    New-Item -ItemType File -Force (Join-Path $ndst "enabled.txt") | Out-Null
    # Developer installs only: lets tools\gcoop.ps1 and gc.js control the game.
    New-Item -ItemType File -Force (Join-Path $ndst "test-bridge.txt") | Out-Null
    Write-Host "Deployed C++ mod to $ndst"
} else {
    Write-Host "C++ mod not built yet (no $dll), skipped"
}
