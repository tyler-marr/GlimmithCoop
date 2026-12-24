# Test 14 driver: remote cursors are drawn smoothly (interpolated between the 50 ms samples).
# Assumes the game is on the map or in a puzzle (run-game.ps1).
param([string]$Puzzle = "0763", [switch]$Shot)   # -Shot: in-game screenshot mid-drag (can stall a background game)
$tools = Split-Path $PSScriptRoot
$g = "$tools\gcoop.ps1"
$s = & $g state -Raw | ConvertFrom-Json
if (-not $s.in_puzzle) { & "$tools\enter.ps1" $Puzzle | Out-Null } # retries: right after closing a puzzle the first try is ignored
& $g net leave -Raw | Out-Null
& $g net host-dev 27750 -Raw | Out-Null
$job = Start-Job { param($t) powershell -ExecutionPolicy Bypass -File "$t\fakepeer.ps1" -Mode client -Port 27750 -Script "$t\tests\t14-smooth-cursor.txt" -Name Guest } -ArgumentList $tools
$xs = @(); $shot = $false
$end = (Get-Date).AddSeconds(8)
while ((Get-Date) -lt $end -and $job.State -eq "Running") {
    $d = (& $g overlay-debug -Raw | ConvertFrom-Json)
    if ($d.cursors -match 'drawn \(([-\d.]+),([-\d.]+)\) p1') { $xs += [double]$Matches[1] }
    if ($Shot -and -not $shot -and $xs.Count -gt 0 -and $xs[-1] -gt 5.5) { & $g console "shot showui" -Raw | Out-Null; $shot = $true }
}
Wait-Job $job -Timeout 20 | Out-Null
$verdict = Receive-Job $job | Select-Object -Last 1
$back = 0; for ($i = 1; $i -lt $xs.Count; $i++) { if ($xs[$i] -lt $xs[$i - 1] - 1e-4) { $back++ } }
$between = @($xs | Where-Object { $_ -gt 2.01 -and $_ -lt 9.49 -and ([math]::Abs($_ / 0.25 - [math]::Round($_ / 0.25)) -gt 0.04) }).Count
$distinct = @($xs | Sort-Object -Unique).Count
"samples read: $($xs.Count), distinct: $distinct, between sent points: $between, went backwards: $back"
"first/last drawn x: $($xs[0]) / $($xs[-1])"
$ok = $xs.Count -gt 10 -and $between -gt 3 -and $back -eq 0 -and [math]::Abs($xs[-1] - 9.5) -lt 0.01
"fakepeer: $verdict"
if ($ok) { "PASS" } else { "FAIL" }
& $g net leave -Raw | Out-Null
