# Test 11 driver: late join. Assumes the game is on the map; leaves 0763 as it found it.
$tools = Split-Path $PSScriptRoot
$g = "$tools\gcoop.ps1"
function Bridge([string[]]$cmd) { (& $g @cmd -Raw) | ConvertFrom-Json }
Bridge @("net", "leave") | Out-Null
if (-not (Bridge @("state")).in_puzzle) { Bridge @("enter", "0763") | Out-Null; Start-Sleep 3 }
Bridge @("grid-snap", "save", "t11") | Out-Null
Bridge @("net", "host-dev", "27750") | Out-Null
Bridge @("simlocal", "on") | Out-Null
Bridge @("drag", "3.5", "12.5", "5.5", "12.5", "8") | Out-Null   # the host's move before anyone joins
Bridge @("simlocal", "off") | Out-Null
Start-Sleep -Milliseconds 500
"host seq before join: $((Bridge @('net','status')).session.seq)"
$out = powershell -ExecutionPolicy Bypass -File "$tools\fakepeer.ps1" -Mode client -Port 27750 -Script "$PSScriptRoot\t11-late-join.txt" -Name Guest
$out | Where-Object { $_ -match 'expect|PASS|FAIL' }
$st = (Bridge @("net", "status")).session
"host after: seq=$($st.seq) desyncs=$($st.desyncs) notices: $((Bridge @('notice')).notices -join ' | ')"
Bridge @("net", "leave") | Out-Null
# put the board back
Bridge @("grid-snap", "load", "t11") | Out-Null
