# (Re)starts both test copies with the built mod, loads the DLC save, connects them (a hosts) and
# opens a puzzle. pair.ps1 [puzzle] [-Quit]
#   -Base: base game instead of the DLC; -GuestSlot SaveFile2: guest on an empty save
#   -MapOnly: load both maps but don't connect them or open a puzzle
param([string]$Puzzle = "A2465", [switch]$Quit, [switch]$Base, [string]$GuestSlot = "SaveFile1", [switch]$MapOnly)
Set-Location (Split-Path $PSScriptRoot)
foreach ($n in 'a','b') { & .\tools\sandbox.ps1 $n -Quit }
if ($Quit) { return }
$jobs = foreach ($n in 'a','b') { Start-Job -ArgumentList $n,$PWD.Path,(-not $Base),$(if ($n -eq "b") { $GuestSlot } else { "SaveFile1" }) { param($n,$r,$dlc,$slot) Set-Location $r; $env:GCOOP_TEST=$n
    & .\tools\sandbox.ps1 $n; & .\tools\run-game.ps1 -Attach -Dlc:$dlc -SaveSlot $slot -TimeoutSec 60 | Select-Object -Last 1
    & .\tools\gcoop.ps1 console '"t.MaxFPS 20"' -Raw | Out-Null; & .\tools\gcoop.ps1 console '"r.ScreenPercentage 25"' -Raw | Out-Null } }
$jobs | Wait-Job -Timeout 110 | Out-Null; $jobs | Receive-Job
if ($MapOnly) { return }
node tools/gc.js a net host-dev 27710 | Out-Null; Start-Sleep 1; node tools/gc.js b net join-dev 27710 | Out-Null; Start-Sleep 2
node tools/gc.js a enter $Puzzle | Out-Null
for ($i = 0; $i -lt 20; $i++) { Start-Sleep 1; if ((node tools/gc.js b net status) -match '"follow":"synced"') { "both in $Puzzle"; return } }
throw "the guest didn't follow into $Puzzle"
