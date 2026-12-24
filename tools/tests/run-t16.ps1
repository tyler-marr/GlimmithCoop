# Test 16 driver: self-heal. The game is a guest; the fake host reports a DESYNC, the game must ask
# for the host's board (SYNC) and load the fresh copy it gets back.
param([string]$Puzzle = "0763", [double]$Dy = 0)
$tools = Split-Path $PSScriptRoot
$g = "$tools\gcoop.ps1"
function Bridge([string[]]$cmd) { (& $g @cmd -Raw) | ConvertFrom-Json }
function Snap { $s = Bridge @("state"); "$($s.edges_h -join ',')|$($s.edges_v -join ',')|$($s.cells -join ',')" }
Bridge @("net", "leave") | Out-Null
if (-not (Bridge @("state")).in_puzzle) { Bridge @("enter", $Puzzle) | Out-Null; Start-Sleep 3 }
Bridge @("grid-snap", "save", "t16") | Out-Null
$path = (Bridge @("state")).puzzle
$snap0 = (Bridge @("board-snap")).snapshot
$b0 = Snap
$row = "{0:0.000}" -f (12.5 + $Dy)
# the host's "real" board: the same puzzle with a stroke on it
Bridge @("apply", "G", "0", "6", "1", "6.500,$row", "7.500,$row", "8.500,$row") | Out-Null
$snap1 = (Bridge @("board-snap")).snapshot
$b1 = Snap
Bridge @("grid-snap", "load", "t16") | Out-Null
$script = "$env:TEMP\t16.txt"
@("epoch 1", "send ENTER 1 0 $path $snap0", "wait 1500", "send DESYNC 1 0 0123456789abcdef", "expect ^SYNC$ 3000", "send ENTER 1 0 $path $snap1", "wait 1500") | Set-Content $script
$job = Start-Job { param($t, $s) powershell -ExecutionPolicy Bypass -File "$t\fakepeer.ps1" -Mode host -Port 27770 -Script $s -Name Host } -ArgumentList $tools, $script
Start-Sleep -Milliseconds 1000
Bridge @("net", "join-dev", "27770") | Out-Null
Start-Sleep -Milliseconds 1200
$before = Snap
Wait-Job $job -Timeout 20 | Out-Null
$verdict = Receive-Job $job | Select-Object -Last 1
$after = Snap
$st = (Bridge @("net", "status")).session
"synced first: $($before -eq $b0) ; fake host: $verdict ; resyncs=$($st.resyncs) ; board is the host's after resync: $($after -eq $b1)"
Bridge @("net", "leave") | Out-Null
Bridge @("grid-snap", "load", "t16") | Out-Null
if ($before -eq $b0 -and $verdict -match "PASS" -and $after -eq $b1 -and $st.resyncs -eq 1) { "PASS" } else { "FAIL" }
