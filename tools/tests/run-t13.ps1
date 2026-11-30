# Test 13: middle-click outline and flood paint are captured and replay identically; a remote
# replay leaves the local cursor where it was. Assumes the game is on the map; leaves 0763 as it found it.
param([string]$Point = "8.5 12.5", [int]$Color = 3)
$tools = Split-Path $PSScriptRoot
$g = "$tools\gcoop.ps1"
function Bridge([string[]]$cmd) { (& $g @cmd -Raw) | ConvertFrom-Json }
# What the session's desync hash covers (borders and cell colours; region ids are local numbering).
function Snap { $s = Bridge @("state"); "$($s.edges_h -join ',')|$($s.edges_v -join ',')|$($s.cells -join ',')" }
$px, $py = $Point -split ' '
Bridge @("net", "leave") | Out-Null
if (-not (Bridge @("state")).in_puzzle) { Bridge @("enter", "0763") | Out-Null; Start-Sleep 3 }
Bridge @("grid-snap", "save", "t13") | Out-Null
$b0 = Snap
$fail = 0
foreach ($act in "tertiary", "outline", "flood")
{
    Bridge @("grid-snap", "load", "t13") | Out-Null
    Bridge @("outbox") | Out-Null
    Bridge @("inputaction", $act, $px, $py) | Out-Null
    $local = Snap
    $captured = @((Bridge @("outbox")).actions)
    Bridge @("grid-snap", "load", "t13") | Out-Null
    foreach ($c in $captured) { Bridge (@("apply") + ($c -split ' ')) | Out-Null }
    $remote = Snap
    $changed = $local -ne $b0
    $same = $local -eq $remote
    $ok = $changed -and $same -and $captured.Count -eq 1
    if (-not $ok) { $fail++ }
    "{0,-9} captured=[{1}] board changed={2} remote replay identical={3} -> {4}" -f $act, ($captured -join ' ; '), $changed, $same, $(if ($ok) { "PASS" } else { "FAIL" })
}
# auto colour (0 / -1) taps pick a random colour: the replay must use the one the player got
foreach ($mode in 0, 1) { foreach ($col in 0, -1) {
    Bridge @("grid-snap", "load", "t13") | Out-Null
    Bridge @("outbox") | Out-Null
    Bridge @("simlocal", "on") | Out-Null
    Bridge @("tap", $px, $py, "$mode", "$col", "1") | Out-Null
    Bridge @("simlocal", "off") | Out-Null
    $local = Snap
    $captured = @((Bridge @("outbox")).actions)
    $same = $true
    foreach ($try in 1..3) {
        Bridge @("grid-snap", "load", "t13") | Out-Null
        foreach ($c in $captured) { Bridge (@("apply") + ($c -split ' ')) | Out-Null }
        $same = $same -and ((Snap) -eq $local)
    }
    if (-not $same) { $fail++ }
    "tap mode $mode colour $col captured=[$($captured -join ' ; ')] 3 replays identical=$same -> $(if ($same) { 'PASS' } else { 'FAIL' })"
} }
# cursor: a remote gesture must not move the local cursor
Bridge @("grid-snap", "load", "t13") | Out-Null
Bridge @("cursor", "2.25", "3.75") | Out-Null
Bridge @("apply", "G", "2", "0", "1", "6.500,12.500", "7.500,12.500", "8.500,12.500") | Out-Null
$st = Bridge @("state")
$cx = [double]$st.cursor[0]; $cy = [double]$st.cursor[1]
$cok = [Math]::Abs($cx - 2.25) -lt 0.01 -and [Math]::Abs($cy - 3.75) -lt 0.01
if (-not $cok) { $fail++ }
"cursor after remote gesture: $cx,$cy (expected 2.25,3.75) -> $(if ($cok) { 'PASS' } else { 'FAIL' })"
# palette: a remote PALETTE sets the colour wheel exactly, then put it back
$pal0 = (Bridge @("palette")).palette
Bridge @("apply", "PALETTE", "1,2,5") | Out-Null
$pal1 = (Bridge @("palette")).palette
$pok = $pal1 -eq "1,2,5"
if (-not $pok) { $fail++ }
"palette after PALETTE 1,2,5: '$pal1' (was '$pal0') -> $(if ($pok) { 'PASS' } else { 'FAIL' })"
Bridge @("apply", "PALETTE", $(if ($pal0) { $pal0 } else { "-" })) | Out-Null
"palette restored: $((Bridge @('palette')).palette -eq $pal0)"
Bridge @("grid-snap", "load", "t13") | Out-Null
"board restored: $((Snap) -eq $b0)"
if ($fail) { "FAILED: $fail" } else { "ALL PASS" }
