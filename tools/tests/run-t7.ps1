# Test 7 driver: game hosts in a puzzle, fake guest "Guest" drags a trail, screenshot mid-drag.
# Assumes the game is running (run-game.ps1). Usage: run-t7.ps1 <out.png> [puzzle]
param([Parameter(Mandatory)] [string]$Out, [string]$Puzzle = "0763")
$tools = Split-Path $PSScriptRoot
$g = "$tools\gcoop.ps1"
$s = & $g state -Raw | ConvertFrom-Json
if (-not $s.in_puzzle) { & $g enter $Puzzle -Raw | Out-Null; Start-Sleep 2 }
& $g net leave -Raw | Out-Null
& $g net host-dev 27720 -Raw | Out-Null
$job = Start-Job { param($t) powershell -ExecutionPolicy Bypass -File "$t\fakepeer.ps1" -Mode client -Port 27720 -Script "$t\tests\t7-cursors.txt" -Name Guest } -ArgumentList $tools
Start-Sleep -Milliseconds 2700
powershell -ExecutionPolicy Bypass -File "$tools\gameshot.ps1" $Out
& $g overlay-debug -Raw
Wait-Job $job -Timeout 30 | Out-Null
Receive-Job $job | Select-Object -Last 1
