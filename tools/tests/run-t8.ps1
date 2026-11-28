# Test 8 (map cursors): game hosts on the overworld map; the mouse is parked mid-window so the
# game reports an "M x y z" cursor; a fake guest then sends its own map cursor a little to the
# side of that point and the driver screenshots it. Usage: run-t8.ps1 <out.png>
param([Parameter(Mandatory)] [string]$Out)
$tools = Split-Path $PSScriptRoot
$g = "$tools\gcoop.ps1"
$tmp = Join-Path $env:TEMP "gcoop-t8"; New-Item -ItemType Directory -Force $tmp | Out-Null
Add-Type @'
using System; using System.Runtime.InteropServices;
public class GMouse { [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y); }
'@
& $g exit -Raw | Out-Null
& $g net leave -Raw | Out-Null
& $g net host-dev 27720 -Raw | Out-Null
powershell -ExecutionPolicy Bypass -File "$tools\shot.ps1" "$tmp\front.png" | Out-Null # brings the game to the front
[GMouse]::SetCursorPos(1280, 720) | Out-Null

# Phase 1: learn the host's map cursor position.
"expect ^CURS 0 \d+ M 5000`nwait 300" | Set-Content "$tmp\p1.txt"
$log = powershell -ExecutionPolicy Bypass -File "$tools\fakepeer.ps1" -Mode client -Port 27720 -Script "$tmp\p1.txt" -Name Guest
$m = $log | Select-String '<< CURS 0 \d+ M (\S+) (\S+) (\S+)' | Select-Object -Last 1
if (-not $m) { $log | Select-Object -Last 8; throw "no host map cursor" }
$x = [double]$m.Matches[0].Groups[1].Value; $y = [double]$m.Matches[0].Groups[2].Value; $z = [double]$m.Matches[0].Groups[3].Value
"host cursor at $x $y $z"

# Phase 2: guest cursor 300 units to the side, held while the screenshot is taken.
$line = "send CUR 1 M {0:F1} {1:F1} {2:F1}" -f ($x + 300), ($y + 300), $z
(1..6 | ForEach-Object { "$line`nwait 1000" }) -join "`n" | Set-Content "$tmp\p2.txt"
$job = Start-Job { param($t, $s) powershell -ExecutionPolicy Bypass -File "$t\fakepeer.ps1" -Mode client -Port 27720 -Script $s -Name Guest } -ArgumentList $tools, "$tmp\p2.txt"
Start-Sleep -Milliseconds 2500
powershell -ExecutionPolicy Bypass -File "$tools\shot.ps1" $Out
& $g overlay-debug -Raw
Wait-Job $job -Timeout 30 | Out-Null
Receive-Job $job | Select-Object -Last 1
