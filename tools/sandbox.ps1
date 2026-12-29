# Runs a separate copy of the game for tests, beside a normal session: own folder, own saves
# (-UserDir), own bridge pipe, no mod Steam features, no window, no sound, low priority.
#   sandbox.ps1 a            # deploy the built mod to copy "a" and start it (to the main menu)
#   sandbox.ps1 a -Quit      # stop that copy (only the process this script started)
# Then use the other tools with $env:GCOOP_TEST = "a". Don't solve puzzles in a copy: the game
# itself may still reach Steam achievements.
param([Parameter(Mandatory)] [ValidatePattern('^[a-z]$')] [string]$Name, [switch]$Quit, [switch]$Window)
$ErrorActionPreference = "Stop"
$base = Join-Path (Split-Path (Split-Path $PSScriptRoot)) "GlimmithSandbox"
$dir = Join-Path $base $(if ($Name -eq "a") { "game" } else { "game-$Name" })
$user = Join-Path $base "user-$Name"
$pidFile = Join-Path $base "$Name.pid"
$exe = Join-Path $dir "Geri\Binaries\Win64\Geri-Win64-Shipping.exe"
function Running {
    if (-not (Test-Path $pidFile)) { return $null }
    Get-Process -Id ([int](Get-Content $pidFile)) -ErrorAction SilentlyContinue | Where-Object { $_.Path -eq $exe }
}
if ($Quit) {
    $p = Running
    if ($p) { Stop-Process -Id $p.Id -Force; if (-not $p.WaitForExit(40000)) { throw "copy $Name is still closing" }; "stopped copy $Name ($($p.Id))" } else { "copy $Name isn't running" }
    return
}
if (Running) { throw "copy $Name is already running" }
if (-not (Test-Path $exe)) { throw "no game copy in $dir" }
$bin = Split-Path $exe
Copy-Item "$PSScriptRoot\..\cpp\build\GlimmithCoopNative\Game__Shipping__Win64\GlimmithCoopNative.dll" "$bin\ue4ss\Mods\GlimmithCoopNative\dlls\main.dll" -Force
Set-Content "$bin\steam_appid.txt" "4160210" -NoNewline -Encoding ascii
New-Item -ItemType Directory -Force $user | Out-Null
$env:GCOOP_TEST = $Name; $env:SteamAppId = "4160210"; $env:SteamGameId = "4160210"
$a = @("Geri", "-UserDir=$user\", "-nosound", "-windowed", "-ResX=1280", "-ResY=720", "-ForceRes")
if (-not $Window) { $a += "-RenderOffScreen" }
$p = Start-Process $exe -ArgumentList $a -WorkingDirectory $bin -PassThru
Set-Content $pidFile $p.Id
try { $p.PriorityClass = "BelowNormal" } catch {}
for ($i = 0; $i -lt 40; $i++) {
    Start-Sleep -Milliseconds 1500
    if ($p.HasExited) { throw "the copy exited with code $($p.ExitCode)" }
    if ((& "$PSScriptRoot\gcoop.ps1" ping -Raw) -match '"ok":true') {
        # Small and plain, so a copy doesn't take the graphics card from a normal game beside it.
        foreach ($c in 'r.SetRes 1280x720w', 'r.ScreenPercentage 25', 't.MaxFPS 30', 'r.Streaming.PoolSize 200', 'sg.ShadowQuality 0', 'sg.EffectsQuality 0', 'sg.PostProcessQuality 0') {
            & "$PSScriptRoot\gcoop.ps1" console "`"$c`"" -Raw | Out-Null
        }
        "copy $Name up (pid $($p.Id))"; return
    }
}
throw "no answer from copy $Name (pid $($p.Id)) after 60 s"
