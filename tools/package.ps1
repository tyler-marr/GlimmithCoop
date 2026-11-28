# Builds an install zip for another player: UE4SS + the GlimmithCoopNative mod, ready to extract
# into "<game>\Geri\Binaries\Win64". Debug consoles are switched off in the packaged settings.
#   package.ps1 [-Version 0.5]
param(
    [string]$Version = "0.5-steam-test",
    [string]$GameDir = "C:\Program Files (x86)\Steam\steamapps\common\The Artisan of Glimmith"
)
$ErrorActionPreference = "Stop"
$root = Split-Path $PSScriptRoot
$win64 = Join-Path $GameDir "Geri\Binaries\Win64"
$dll = Join-Path $root "cpp\build\GlimmithCoopNative\Game__Shipping__Win64\GlimmithCoopNative.dll"
if (-not (Test-Path $dll)) { throw "build the mod first ($dll missing)" }

$stage = Join-Path $root "dist\stage"
if (Test-Path $stage) { Remove-Item $stage -Recurse -Force }
New-Item -ItemType Directory -Force $stage | Out-Null

# Installer: Install.cmd / Uninstall.cmd at the top, the script in installer\, payload in mod\
$inst = Join-Path $PSScriptRoot "installer"
Copy-Item (Join-Path $inst "Install.cmd"), (Join-Path $inst "Uninstall.cmd") $stage
New-Item -ItemType Directory -Force (Join-Path $stage "installer") | Out-Null
Copy-Item (Join-Path $inst "install.ps1") (Join-Path $stage "installer")
$payload = Join-Path $stage "mod"
New-Item -ItemType Directory -Force $payload | Out-Null

# UE4SS core (from the installed copy), without logs, dumps or our dev mods
Copy-Item (Join-Path $win64 "dwmapi.dll") $payload
$u = Join-Path $payload "ue4ss"
New-Item -ItemType Directory -Force $u | Out-Null
foreach ($f in "UE4SS.dll", "UE4SS-settings.ini", "LICENSE") { Copy-Item (Join-Path $win64 "ue4ss\$f") $u }
Copy-Item (Join-Path $win64 "ue4ss\UE4SS_SDK_Backends") $u -Recurse
New-Item -ItemType Directory -Force (Join-Path $u "Mods") | Out-Null
Get-ChildItem (Join-Path $win64 "ue4ss\Mods") | Where-Object { $_.Name -notin @("GlimmithCoop", "GlimmithCoopNative") } |
    ForEach-Object { Copy-Item $_.FullName (Join-Path $u "Mods") -Recurse }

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
GlimmithCoop $Version - co-op mod for The Artisan of Glimmith (TEST BUILD)

Install
  1. Quit the game if it's running.
  2. Extract this whole zip anywhere (for example your Downloads folder).
  3. Double-click Install.cmd. It finds the game through Steam, backs up your saves, and copies
     the mod into place. If Windows shows "Windows protected your PC", choose More info > Run anyway.
  4. Start the game from Steam as usual.

  Manual install instead: copy everything inside the "mod" folder (dwmapi.dll and the ue4ss
  folder) into the game's Geri\Binaries\Win64 folder, next to Geri-Win64-Shipping.exe.

Uninstall
  Double-click Uninstall.cmd, or delete dwmapi.dll and the ue4ss folder from Geri\Binaries\Win64.

Joining a co-op session (this test build)
  - Accept your friend's Steam invite (Shift+Tab overlay or the Steam chat link).
    The game joins automatically; if the game is closed, Steam starts it first.

Notes
  - This build only works with the exact game version it was made for. If the game updates,
    the mod switches its co-op features off instead of crashing.
  - Install.cmd copies your saves to %LOCALAPPDATA%\Geri\Saved\SaveGames-backup-<date> first.
"@ | Set-Content (Join-Path $stage "README.txt") -Encoding utf8

$zip = Join-Path $root "dist\GlimmithCoop-$Version.zip"
if (Test-Path $zip) { Remove-Item $zip }
Compress-Archive -Path (Join-Path $stage "*") -DestinationPath $zip
Remove-Item $stage -Recurse -Force

# Self-installing exe: the zip embedded in a small console program (tools\installer\Setup.cs).
$csc = Join-Path $env:WINDIR "Microsoft.NET\Framework64\v4.0.30319\csc.exe"
$exe = Join-Path $root "dist\GlimmithCoop-$Version-Setup.exe"
$ver = ($Version -replace '[^0-9.].*$', '').TrimEnd('.'); if (($ver -split '\.').Count -lt 2) { $ver += ".0" }
$asm = Join-Path $env:TEMP "gcoop-setup-version.cs"
"[assembly: System.Reflection.AssemblyVersion(`"$ver`")] [assembly: System.Reflection.AssemblyInformationalVersion(`"$Version`")]" | Set-Content $asm
& $csc /nologo /target:exe /platform:anycpu /optimize "/out:$exe" "/resource:$zip,payload.zip" `
    /r:System.IO.Compression.dll /r:System.IO.Compression.FileSystem.dll (Join-Path $inst "Setup.cs") $asm
if ($LASTEXITCODE -ne 0) { throw "csc failed" }
Get-Item $zip, $exe | Select-Object FullName, @{n = "MB"; e = { [math]::Round($_.Length / 1MB, 1) } }
