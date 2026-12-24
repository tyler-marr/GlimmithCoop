# Test 17 driver: DLC puzzles (shaded cells, cross connections). Assumes the game is on the DLC map.
# For each puzzle: a fake host pulls the game into it (works for locked ones), then every kind of
# move is done as the local player and replayed as a remote one; the boards must be equal, undo must
# lead back to the start, and the puzzle's own shading / connections must never change.
#   run-t17.ps1 [-Puzzles DLC1/Hard/A2345,...] [-KeepOpen]   (KeepOpen: leave the last one open)
param([string]$Puzzles = "DLC1/Hard/A2345,DLC1/Cross/A2020,DLC1/Mixed/A2347", [switch]$KeepOpen, [int]$Port = 27780)
$tools = Split-Path $PSScriptRoot
$g = "$tools\gcoop.ps1"
function Bridge([string[]]$cmd) { (& $g @cmd -Raw) | ConvertFrom-Json }
function Snap { $s = Bridge @("state"); "$($s.edges_h -join ',')|$($s.edges_v -join ',')|$($s.cells -join ',')" }
function Int32At([string]$hex, [int]$i) { [BitConverter]::ToInt32([byte[]](0..3 | ForEach-Object { [Convert]::ToByte($hex.Substring(($i + $_) * 2, 2), 16) }), 0) }
function Array8([int]$off) {   # TArray<uint8> in the grid, as hex
    $h = (Bridge @("peek", "grid", "$off", "12")).bytes
    $n = Int32At $h 8
    if ($n -le 0) { return "" }
    $p = -join (7..0 | ForEach-Object { $h.Substring($_ * 2, 2) })
    (Bridge @("peek", "0x$p", "0", "$n")).bytes
}
function Fixed { "$(Array8 0x70)|$(Array8 0x88)|$(Array8 0xA0)" }   # cells in the shape | shaded | connections
$bad = 0
foreach ($name in $Puzzles -split ',') {
    Bridge @("net", "leave") | Out-Null
    $path = ((Bridge @("puzzles", $name)).puzzles | Select-Object -First 1) -replace ' @ .*$', ''
    if (-not $path) { "$name : not on this map -> FAIL"; $bad++; continue }
    $script = "$env:TEMP\t17.txt"
    @("epoch 1", "send ENTER 1 0 $path AAAA", "wait 6000") | Set-Content $script
    $job = Start-Job { param($t, $s, $p) powershell -ExecutionPolicy Bypass -File "$t\fakepeer.ps1" -Mode host -Port $p -Script $s -Name Host } -ArgumentList $tools, $script, $Port
    Start-Sleep -Milliseconds 1200
    Bridge @("net", "join-dev", "$Port") | Out-Null
    $s = $null
    foreach ($i in 1..25) { Start-Sleep -Milliseconds 300; $s = Bridge @("state"); if ($s.in_puzzle -and $s.puzzle -eq $path) { break } }
    Bridge @("net", "leave") | Out-Null
    Wait-Job $job -Timeout 10 | Out-Null; Remove-Job $job -Force
    $Port++
    if (-not ($s.in_puzzle -and $s.puzzle -eq $path)) { "$name : did not open -> FAIL"; $bad++; continue }
    Start-Sleep -Milliseconds 800
    $h = (Bridge @("peek", "grid", "0x40", "24")).bytes
    $w = Int32At $h 0; $ht = Int32At $h 4
    $fixed0 = Fixed; $b0 = Snap
    Bridge @("grid-snap", "save", "t17") | Out-Null
    # Strokes that start in a hole do nothing, so use the fullest row and column of the puzzle shape.
    $mask = Array8 0x70
    $in = { param($x, $y) $mask.Substring(($y * $w + $x) * 2, 2) -ne "00" }
    $rows = 0..($ht - 1) | ForEach-Object { $y = $_; [pscustomobject]@{ i = $y; c = @(0..($w - 1) | Where-Object { & $in $_ $y }) } } | Sort-Object { -$_.c.Count }
    $cols = 0..($w - 1) | ForEach-Object { $x = $_; [pscustomobject]@{ i = $x; c = @(0..($ht - 1) | Where-Object { & $in $x $_ }) } } | Sort-Object { -$_.c.Count }
    $r = @($rows)[0]; $c = @($cols)[0]
    $my = "$($r.i + 0.5)"; $x0 = "$($r.c[0] + 0.5)"; $x1 = "$($r.c[-1] + 0.5)"
    $mx = "$($c.i + 0.5)"; $y0 = "$($c.c[0] + 0.5)"; $y1 = "$($c.c[-1] + 0.5)"; $cy = "$($c.c[0] + 0.5)"
    # a line along the left side of the column whose left neighbour is in the shape too
    $lx = 1..($w - 1) | Sort-Object { $q = $_; -@(0..($ht - 1) | Where-Object { (& $in $q $_) -and (& $in ($q - 1) $_) }).Count } | Select-Object -First 1
    $ly = @(0..($ht - 1) | Where-Object { (& $in $lx $_) -and (& $in ($lx - 1) $_) })
    $edge = "$($lx + 0.03)"; $ly0 = "$($ly[0] + 0.5)"; $ly1 = "$($ly[-1] + 0.5)"
    $moves = @(
        @("paint across", @("drag", $x0, $my, $x1, $my, "24", "0", "5", "1")),
        @("merge down", @("drag", $mx, $y0, $mx, $y1, "24", "1", "0", "1")),
        @("border line", @("drag", $edge, $ly0, $edge, $ly1, "24", "2", "0", "1")),
        @("right-drag", @("drag", $x0, $my, $x1, $my, "24", "0", "0", "0")),
        @("edge tap", @("tap", "$lx", $ly0, "0", "0", "1")),
        @("outline", @("inputaction", "tertiary", $mx, $cy)),
        @("flood", @("inputaction", "flood", $mx, $cy)))
    # all in a row, so later moves act on what earlier ones left
    $start = $b0; $line = @(); $changedAny = 0
    Bridge @("grid-snap", "save", "t17s") | Out-Null
    foreach ($m in $moves) {
        Bridge @("outbox") | Out-Null
        Bridge @("simlocal", "on") | Out-Null
        Bridge $m[1] | Out-Null
        Bridge @("simlocal", "off") | Out-Null
        $local = Snap
        $cap = @((Bridge @("outbox")).actions | ForEach-Object { $_ } | Where-Object { $_ -is [string] })
        Bridge @("grid-snap", "load", "t17s") | Out-Null
        foreach ($c in $cap) { Bridge (@("apply") + ($c -split ' ')) | Out-Null }
        $remote = Snap
        $changed = $local -ne $start
        if ($changed) { $changedAny++ }
        $ok = $local -eq $remote -and $cap.Count -ge 1
        if (-not $ok) { $bad++ }
        $line += "$($m[0]): $(if ($ok) { 'ok' } else { 'FAIL' })$(if (-not $changed) { ' (no change)' })"
        $start = $remote
        Bridge @("grid-snap", "save", "t17s") | Out-Null
    }
    $fixedOk = (Fixed) -eq $fixed0
    # undo / redo of a real stroke, from the clean board
    Bridge @("grid-snap", "load", "t17") | Out-Null
    Bridge @("apply", "G", "0", "5", "1", "$x0,$my", "$x1,$my") | Out-Null
    $after = Snap
    Bridge @("apply", "UNDO") | Out-Null; $undone = (Snap) -eq $b0
    Bridge @("apply", "REDO") | Out-Null; $redone = (Snap) -eq $after
    Bridge @("grid-snap", "load", "t17") | Out-Null
    Bridge @("outbox") | Out-Null
    if (-not ($fixedOk -and $after -ne $b0 -and $undone -and $redone -and $changedAny -ge 4)) { $bad++ }
    "$name (${w}x$ht, shaded $(Int32At $h 16), connections $(Int32At $h 20)): $($line -join '; ')"
    "    puzzle definition untouched=$fixedOk undo=$undone redo=$redone board restored=$((Snap) -eq $b0)"
    if (-not ($KeepOpen -and $name -eq ($Puzzles -split ',')[-1])) { Bridge @("exit") | Out-Null; Start-Sleep -Milliseconds 2500 }
}
if ($bad) { "FAILED: $bad" } else { "ALL PASS" }
