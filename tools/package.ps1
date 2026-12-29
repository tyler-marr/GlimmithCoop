# Builds the release zip: UE4SS + the GlimmithCoopNative mod, to extract by hand once. After that
# players update from inside the game (updater.hpp), which needs the files under "mod\" in the zip.
#   package.ps1 -Version 0.9.11 [-GameDir <game with UE4SS 4.0.0 installed>]
param(
    [Parameter(Mandatory)] [string]$Version,
    [string]$GameDir = "C:\Program Files (x86)\Steam\steamapps\common\The Artisan of Glimmith"
)
$ErrorActionPreference = "Stop"
$root = Split-Path $PSScriptRoot
$win64 = Join-Path $GameDir "Geri\Binaries\Win64"
$dll = Join-Path $root "cpp\build\GlimmithCoopNative\Game__Shipping__Win64\GlimmithCoopNative.dll"
if (-not (Test-Path $dll)) { throw "build the mod first ($dll missing)" }
if ([Text.Encoding]::ASCII.GetString([IO.File]::ReadAllBytes($dll)) -match '[A-Za-z]:\\Users\\') { throw "the DLL contains a path from this PC" }

$stage = Join-Path $root "dist\stage"
if (Test-Path $stage) { Remove-Item $stage -Recurse -Force }
$payload = Join-Path $stage "mod"
$u = Join-Path $payload "ue4ss"
New-Item -ItemType Directory -Force $u | Out-Null

# UE4SS core only: none of its console, cheat or sample mods, and no mods.txt (so a player's own
# list is never overwritten). Our mod is started by its enabled.txt.
Copy-Item (Join-Path $win64 "dwmapi.dll") $payload
foreach ($f in "UE4SS.dll", "UE4SS-settings.ini", "LICENSE") { Copy-Item (Join-Path $win64 "ue4ss\$f") $u }
Copy-Item (Join-Path $win64 "ue4ss\UE4SS_SDK_Backends") $u -Recurse

# Settings: no debug console windows for players
$ini = Join-Path $u "UE4SS-settings.ini"
$t = Get-Content $ini -Raw
$t = $t -replace '(?m)^(\s*ConsoleEnabled\s*=\s*)1', '${1}0' -replace '(?m)^(\s*GuiConsoleEnabled\s*=\s*)1', '${1}0' -replace '(?m)^(\s*GuiConsoleVisible\s*=\s*)1', '${1}0'
[IO.File]::WriteAllText($ini, $t)

# The co-op mod
$m = Join-Path $u "Mods\GlimmithCoopNative"
New-Item -ItemType Directory -Force (Join-Path $m "dlls") | Out-Null
Copy-Item $dll (Join-Path $m "dlls\main.dll")
New-Item -ItemType File -Force (Join-Path $m "enabled.txt") | Out-Null

@"
GlimmithCoop $Version - co-op mod for The Artisan of Glimmith
https://github.com/tyler-marr/GlimmithCoop

Install
  1. Quit the game.
  2. In Steam, right-click The Artisan of Glimmith > Manage > Browse local files.
     Open Geri, then Binaries, then Win64 (it contains Geri-Win64-Shipping.exe).
  3. Open this zip's "mod" folder and copy both things in it, dwmapi.dll and the ue4ss folder,
     into Win64.
  4. Start the game from Steam. Settings should now have a "Check for updates" button.

Play
  Host: Esc > Host co-op.   Join: Esc > Join (friend's name), or accept their Steam invite.

Update
  In the game: Settings > Check for updates.

Uninstall
  Quit the game and delete dwmapi.dll and the ue4ss folder from Win64.

This is a fan-made mod, not affiliated with the game's developers.
GlimmithCoop is under the MIT licence (LICENSE.txt). It includes UE4SS, also MIT
(mod\ue4ss\LICENSE).
"@ | Set-Content (Join-Path $stage "README.txt") -Encoding utf8

Copy-Item (Join-Path $root "LICENSE") (Join-Path $stage "LICENSE.txt")

# Zipped entry by entry: Compress-Archive writes backslashes, which only Windows tools accept.
$zip = Join-Path $root "dist\GlimmithCoop-$Version.zip"
if (Test-Path $zip) { Remove-Item $zip }
Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
$archive = [IO.Compression.ZipFile]::Open($zip, 'Create')
try {
    Get-ChildItem $stage -Recurse -File | ForEach-Object {
        $name = $_.FullName.Substring($stage.Length + 1).Replace('\', '/')
        [IO.Compression.ZipFileExtensions]::CreateEntryFromFile($archive, $_.FullName, $name, 'Optimal') | Out-Null
    }
} finally { $archive.Dispose() }
Remove-Item $stage -Recurse -Force
Get-Item $zip | Select-Object FullName, @{n = "MB"; e = { [math]::Round($_.Length / 1MB, 1) } }
