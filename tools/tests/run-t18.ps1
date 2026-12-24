# Test 18 driver: does the guest's PICTURE match the board the host sends? (Other tests compare the
# board data only, which was right even when the screen showed an old board.)
# The board is drawn locally and photographed; then a fake host sends it on joining, then a blank
# board, then the drawn one again. Each photo must look like the matching local one.
# The puzzle ends with the board it started with. -Clear restarts it first (loses that puzzle's board on the
# loaded save!), for when the strokes are already there.
#   run-t18.ps1 [-Clear] [-Puzzle DLC1/Mixed/A2347] [-Stroke "0.5 5.5 3.5 5.5"]   (the game's map must have the puzzle)
param([string]$Puzzle = "DLC1/Mixed/A2347", [string]$Stroke = "0.5 5.5 3.5 5.5", [string]$OutDir = $env:TEMP, [int]$Port = 27790, [switch]$Clear)
$tools = Split-Path $PSScriptRoot
$g = "$tools\gcoop.ps1"
Add-Type -AssemblyName System.Drawing
function Bridge([string[]]$cmd) { (& $g @cmd -Raw) | ConvertFrom-Json }
function Shot([string]$name) { powershell -ExecutionPolicy Bypass -File "$tools\gameshot.ps1" "$OutDir\t18-$name.png" | Out-Null }
function Pixels([string]$name) {   # the board area without the strip where notices appear, scaled down to 64x64
    $src = [Drawing.Image]::FromFile("$OutDir\t18-$name.png")
    $dst = New-Object Drawing.Bitmap 64, 64
    $gr = [Drawing.Graphics]::FromImage($dst); $gr.InterpolationMode = "HighQualityBicubic"
    $area = New-Object Drawing.Rectangle ([int]($src.Width * 0.27)), ([int]($src.Height * 0.13)), ([int]($src.Width * 0.46)), ([int]($src.Height * 0.79))
    $gr.DrawImage($src, (New-Object Drawing.Rectangle 0, 0, 64, 64), $area, "Pixel"); $gr.Dispose(); $src.Dispose()
    $p = foreach ($y in 0..63) { foreach ($x in 0..63) { $c = $dst.GetPixel($x, $y); [int]$c.R; [int]$c.G; [int]$c.B } }
    $dst.Dispose(); , $p
}
function Changed($a, $b) { $n = 0; for ($i = 0; $i -lt $a.Count; $i += 3) { if ([math]::Abs($a[$i] - $b[$i]) + [math]::Abs($a[$i + 1] - $b[$i + 1]) + [math]::Abs($a[$i + 2] - $b[$i + 2]) -gt 90) { $n++ } }; $n }   # of 4096
Bridge @("net", "leave") | Out-Null
if (-not (Bridge @("state")).in_puzzle) { & "$tools\enter.ps1" $Puzzle | Out-Null; Start-Sleep 1 }
if ($Clear) { Bridge @("call", "PuzzleUIWidget", "BP_Restart") | Out-Null; Start-Sleep 1 }
$path = (Bridge @("state")).puzzle
$blank = (Bridge @("board-snap")).snapshot
Shot "blank"
Bridge (@("drag") + ($Stroke -split ' ') + @("24", "0", "1", "1")) | Out-Null
Bridge (@("drag") + ($Stroke -split ' ')[1, 0, 3, 2] + @("24", "0", "7", "1")) | Out-Null
Start-Sleep 1
$drawn = (Bridge @("board-snap")).snapshot
Shot "drawn"
if (-not $drawn -or $drawn -eq $blank) { "nothing was drawn -> FAIL"; exit 1 }
Bridge @("apply", "UNDO") | Out-Null; Bridge @("apply", "UNDO") | Out-Null
Bridge @("exit") | Out-Null; Start-Sleep 3
$script = "$env:TEMP\t18.txt"
@("epoch 1", "send ENTER 1 0 $path $drawn", "wait 9000", "send ENTER 2 0 $path $blank", "wait 5000", "send ENTER 3 0 $path $drawn", "wait 5000", "send ENTER 4 0 $path $blank", "wait 6000") | Set-Content $script
$job = Start-Job { param($t, $s, $p) powershell -ExecutionPolicy Bypass -File "$t\fakepeer.ps1" -Mode host -Port $p -Script $s -Name Host } -ArgumentList $tools, $script, $Port
Start-Sleep -Milliseconds 1200
Bridge @("net", "join-dev", "$Port") | Out-Null
$sw = [Diagnostics.Stopwatch]::StartNew(); $bad = 0
$want = @{ drawn = (Pixels "drawn"); blank = (Pixels "blank") }
$between = Changed $want.drawn $want.blank
"local pictures: drawn vs blank differ in $between of 4096 points"
foreach ($step in @("join", "drawn", $drawn, 7500), @("correct", "blank", $blank, 12500), @("again", "drawn", $drawn, 17500), @("back", "blank", $blank, 22500)) {
    Start-Sleep -Milliseconds ([math]::Max(0, $step[3] - $sw.ElapsedMilliseconds))
    $data = (Bridge @("board-snap")).snapshot -eq $step[2]
    Shot $step[0]
    $d = Changed (Pixels $step[0]) $want[$step[1]]
    $ok = $data -and $between -gt 40 -and $d -lt $between / 4
    if (-not $ok) { $bad++ }
    "$($step[0]): board data equal=$data, picture differs from '$($step[1])' in $d points -> $(if ($ok) { 'PASS' } else { 'FAIL' })"
}
Bridge @("net", "leave") | Out-Null
Wait-Job $job -Timeout 15 | Out-Null; Remove-Job $job -Force
if ($bad) { "FAILED: $bad" } else { "ALL PASS" }
