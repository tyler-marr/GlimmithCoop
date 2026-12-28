# Test 9 driver: version handshake. Assumes the game is running on the map (run-game.ps1).
# Each case checks the protocol lines (fakepeer), the game's session state and its on-screen
# notices; screenshots go to <OutDir>\t9<case>.png.
param([string]$OutDir = $env:TEMP)
$tools = Split-Path $PSScriptRoot
$g = "$tools\gcoop.ps1"
function Bridge([string[]]$cmd) { (& $g @cmd -Raw) | ConvertFrom-Json }
function Peer([string]$mode, [int]$port, [string]$script, [string[]]$extra) {
    Start-Job { param($t, $m, $p, $s, $x) powershell -ExecutionPolicy Bypass -File "$t\fakepeer.ps1" -Mode $m -Port $p -Script "$t\tests\$s" -Name Guest @x } -ArgumentList $tools, $mode, $port, $script, $extra
}
function Finish($job, [string]$case) {
    Wait-Job $job -Timeout 30 | Out-Null
    $out = Receive-Job $job
    $verdict = $out | Select-Object -Last 1
    $n = (Bridge @("notice")).notices -join " | "
    $st = Bridge @("net", "status")
    "[$case] $verdict ; active=$($st.session.active) ; notices: $n"
    if ($verdict -notmatch "PASS") { $out | ForEach-Object { "    $_" } }
}
$results = @()

# a) old guest refused
Bridge @("net", "leave") | Out-Null
Bridge @("net", "host-dev", "27731") | Out-Null
$j = Peer client 27731 "t9a-old-guest.txt" @("-Protocol", "2")
Start-Sleep -Milliseconds 1500
powershell -ExecutionPolicy Bypass -File "$tools\gameshot.ps1" "$OutDir\t9a.png" | Out-Null
$results += Finish $j "a old guest"

# b) same-version guest
Bridge @("net", "leave") | Out-Null
Bridge @("net", "host-dev", "27732") | Out-Null
$j = Peer client 27732 "t9b-same-guest.txt" @()
$results += Finish $j "b same guest"
Bridge @("net", "leave") | Out-Null

# c) the game joins an old host
$j = Peer host 27733 "t9c-old-host.txt" @("-NoWelcome")
Start-Sleep -Milliseconds 1200
Bridge @("net", "join-dev", "27733") | Out-Null
Start-Sleep -Milliseconds 2500
powershell -ExecutionPolicy Bypass -File "$tools\gameshot.ps1" "$OutDir\t9c.png" | Out-Null
$results += Finish $j "c old host"

# d) the game joins a host with another version string (same protocol)
$j = Peer host 27734 "t9d-newer-host.txt" @("-Version", "0.9.11")
Start-Sleep -Milliseconds 1200
Bridge @("net", "join-dev", "27734") | Out-Null
Start-Sleep -Milliseconds 1500
powershell -ExecutionPolicy Bypass -File "$tools\gameshot.ps1" "$OutDir\t9d.png" | Out-Null
$results += Finish $j "d newer host"
Bridge @("net", "leave") | Out-Null
$results
