# Test 15 driver: two people drawing at once. The game holds a drag (button down) while the
# other player's crossing stroke arrives; afterwards the game's board must equal both strokes
# applied one after the other in the host's order (which is what every other player gets).
#   run-t15.ps1 [-Defer on|off]   (off = the 0.9.4 behaviour, expected to FAIL)
param([string]$Defer = "on", [string]$Puzzle = "0763", [double]$Dy = 0)   # -Dy shifts the strokes to fit smaller boards
$tools = Split-Path $PSScriptRoot
$g = "$tools\gcoop.ps1"
function Bridge([string[]]$cmd) { (& $g @cmd -Raw) | ConvertFrom-Json }
function Snap { $s = Bridge @("state"); "$($s.edges_h -join ',')|$($s.edges_v -join ',')|$($s.cells -join ',')" }
function Orders($log) { @($log | ForEach-Object { if ($_ -match '(<<|>>) ORDER \d+ \d+ \d+ \d+ (G .*)$') { $Matches[2] } }) }
$row = "{0:0.0}" -f (12.5 + $Dy)
$other = "G 0 6 1 " + ((11.5, 12.0, 12.5, 13.0, 13.5 | ForEach-Object { "8.500,{0:0.000}" -f ($_ + $Dy) }) -join " ")   # vertical, colour 6
function HoldStroke {   # horizontal, colour 5, crossing the other stroke at 8.5,12.5; the other one arrives mid-hold
    Bridge @("simlocal", "on") | Out-Null
    Bridge @("hold", "6.5", $row, "0", "5", "1") | Out-Null
    Bridge @("hold", "move", "7.5", $row) | Out-Null
    Start-Sleep -Milliseconds 2500
    foreach ($x in "8.0", "8.5", "9.0", "9.5") { Bridge @("hold", "move", $x, $row) | Out-Null }
    Bridge @("hold", "release") | Out-Null
    Bridge @("simlocal", "off") | Out-Null
}
function Check([string]$label, $log, [string]$start) {
    $got = Snap
    $ord = Orders $log
    Bridge @("grid-snap", "load", "t15") | Out-Null
    foreach ($o in $ord) { Bridge (@("apply") + ($o -split ' ')) | Out-Null }
    $want = Snap
    $ok = $ord.Count -eq 2 -and $got -eq $want -and $got -ne $start
    Write-Host ("{0}: ordered {1} strokes; board matches the host's order: {2} -> {3}" -f $label, $ord.Count, ($got -eq $want), $(if ($ok) { "PASS" } else { "FAIL" }))
    Bridge @("grid-snap", "load", "t15") | Out-Null
    return $ok
}
Bridge @("net", "leave") | Out-Null
if (-not (Bridge @("state")).in_puzzle) { Bridge @("enter", $Puzzle) | Out-Null; Start-Sleep 3 }
Bridge @("grid-snap", "save", "t15") | Out-Null
$start = Snap
$pass = 0

# A) the game hosts; the fake guest submits its stroke while the game's button is held
Bridge @("net", "host-dev", "27760") | Out-Null
Bridge @("defer", $Defer) | Out-Null
$script = "$env:TEMP\t15a.txt"
@("expect ^ENTER \d+ 0 \S+ 5000", "wait 800", "submit $other", "wait 4000") | Set-Content $script
$job = Start-Job { param($t, $s) powershell -ExecutionPolicy Bypass -File "$t\fakepeer.ps1" -Mode client -Port 27760 -Script $s -Name Guest } -ArgumentList $tools, $script
Start-Sleep -Milliseconds 1200
HoldStroke
Wait-Job $job -Timeout 20 | Out-Null
$log = Receive-Job $job
$st = (Bridge @("net", "status")).session
if (Check "A game hosts" $log $start) { $pass++ }
Bridge @("net", "leave") | Out-Null

# B) the game is the guest; the fake host orders its own stroke while the game's button is held
$snap = (Bridge @("board-snap")).snapshot
$path = (Bridge @("state")).puzzle
$script = "$env:TEMP\t15b.txt"
@("epoch 1", "send ENTER 1 0 $path $snap", "wait 1800", "order $other", "wait 4000") | Set-Content $script
$job = Start-Job { param($t, $s) powershell -ExecutionPolicy Bypass -File "$t\fakepeer.ps1" -Mode host -Port 27761 -Script $s -Name Host } -ArgumentList $tools, $script
Start-Sleep -Milliseconds 1000
Bridge @("net", "join-dev", "27761") | Out-Null
Bridge @("defer", $Defer) | Out-Null
Start-Sleep -Milliseconds 1200
HoldStroke
Wait-Job $job -Timeout 20 | Out-Null
$log = Receive-Job $job
$st = (Bridge @("net", "status")).session
"  guest stats: rollbacks=$($st.rollbacks) desyncs=$($st.desyncs)"
if (Check "B game is guest" $log $start) { $pass++ }
Bridge @("net", "leave") | Out-Null
if ($pass -eq 2) { "ALL PASS" } else { "FAILED: $(2 - $pass)" }
