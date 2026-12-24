# Test 12 driver: completion badges on the map. Assumes the game is on the map (run-game.ps1).
# The fake guest claims every puzzle matching -Filter (plus any -Extra stems) as solved.
param([string]$OutDir = $env:TEMP, [string]$Filter = "Zone1/", [string]$Extra = "")
$tools = Split-Path $PSScriptRoot
$g = "$tools\gcoop.ps1"
function Bridge([string[]]$cmd) { (& $g @cmd -Raw) | ConvertFrom-Json }
$stems = @((Bridge @("puzzles", $Filter)).puzzles | ForEach-Object { (($_ -split ' @ ')[0] -split '/')[-1] -replace '\.puz$', '' })
if ($Extra) { $stems += $Extra -split ',' }
$script = "$env:TEMP\t12-run.txt"
(Get-Content "$PSScriptRoot\t12-badges.txt") -replace "GUESTLIST", ($stems -join ',') | Set-Content $script
Bridge @("net", "leave") | Out-Null
Bridge @("net", "host-dev", "27760") | Out-Null
$job = Start-Job { param($t, $s) powershell -ExecutionPolicy Bypass -File "$t\fakepeer.ps1" -Mode client -Port 27760 -Script $s -Name Guest } -ArgumentList $tools, $script
Start-Sleep -Seconds 5
powershell -ExecutionPolicy Bypass -File "$tools\gameshot.ps1" "$OutDir\t12.png" | Out-Null
$d = Bridge @("overlay-debug")
"guest claims $($stems.Count) ; done=$($d.done) ; cube_spots=$($d.cube_spots) ; badges_drawn=$($d.badges_drawn) ; badge_us=$($d.badge_us)"
Wait-Job $job -Timeout 30 | Out-Null
Receive-Job $job | Where-Object { $_ -match 'expect|PASS|FAIL' }
Bridge @("net", "leave") | Out-Null
