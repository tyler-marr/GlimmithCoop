# Test 10 driver: following the host into a locked puzzle. Assumes the game is on the map.
param([string]$OutDir = $env:TEMP, [string]$Puzzle = "AGeri/Puzzles/Zone2/7-1SPR/0503.puz")
$tools = Split-Path $PSScriptRoot
$g = "$tools\gcoop.ps1"
function Bridge([string[]]$cmd) { (& $g @cmd -Raw) | ConvertFrom-Json }
function Unlocked { $addr = ((Bridge @("puzzles", ($Puzzle -split '/')[-1])).puzzles[0] -split ' @ ')[1]; (Bridge @("peek", $addr, "0x4F8", "1")).bytes }
"before: unlocked=$(Unlocked)"
Bridge @("net", "leave") | Out-Null
# The ENTER line needs the puzzle's empty board (t10-0503.snap, taken with board-snap).
$script = "$env:TEMP\t10-run.txt"
(Get-Content "$PSScriptRoot\t10-locked.txt") -replace "SNAPSHOT", (Get-Content "$PSScriptRoot\t10-0503.snap" -Raw).Trim() | Set-Content $script
$job = Start-Job { param($t, $s) powershell -ExecutionPolicy Bypass -File "$t\fakepeer.ps1" -Mode host -Port 27740 -Script $s -Name Host } -ArgumentList $tools, $script
Start-Sleep -Milliseconds 1200
Bridge @("net", "join-dev", "27740") | Out-Null
Start-Sleep -Seconds 6
$st = Bridge @("state")
"in puzzle: $($st.in_puzzle) ; unlocked=$(Unlocked) ; follow=$((Bridge @('net','status')).session.follow)"
powershell -ExecutionPolicy Bypass -File "$tools\gameshot.ps1" "$OutDir\t10-in.png" | Out-Null
Wait-Job $job -Timeout 40 | Out-Null
Receive-Job $job | Select-Object -Last 1
Start-Sleep -Seconds 2
"after exit: in puzzle=$((Bridge @('state')).in_puzzle) ; unlocked=$(Unlocked) ; record solved? $((Bridge @('record', ($Puzzle -split '/')[-1])) | ConvertTo-Json -Compress -Depth 1)".Substring(0, [Math]::Min(300, 9999))
"notices: $((Bridge @('notice')).notices -join ' | ')"
"net note: $((Bridge @('net','status')).note)"
Bridge @("net", "leave") | Out-Null
