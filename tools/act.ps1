# Runs one bridge command against the open puzzle and prints what it changed on the board.
#   act.ps1 tap 10.5 8.0
#   act.ps1 drag 3.5 3.5 6.5 3.5 -WaitMs 1200
# Output: changed edges (h/v x,y old->new), cells (x,y colour old->new), region changes count,
# and puzzle events fired.
[CmdletBinding(PositionalBinding = $false)]
param(
    [Parameter(ValueFromRemainingArguments = $true)] [string[]]$Command,
    [int]$WaitMs = 700
)
$g = Join-Path $PSScriptRoot "gcoop.ps1"
function State { (& $g state -Raw) | ConvertFrom-Json }
$before = State
if (-not $before.in_puzzle) { "not in a puzzle"; exit 1 }
$ev0 = ((& $g events -Raw) | ConvertFrom-Json).latest
$reply = & $g @Command -Raw
"cmd: $($Command -join ' ') -> $reply"
Start-Sleep -Milliseconds $WaitMs
$after = State

function DiffEdges($name, $a, $b, $stride) {
    for ($i = 0; $i -lt [Math]::Min($a.Count, $b.Count); $i++) {
        if ($a[$i] -ne $b[$i]) { "  edge $name x=$($i % $stride) y=$([Math]::Floor($i / $stride)) : $($a[$i]) -> $($b[$i])" }
    }
}
DiffEdges "h" $before.edges_h $after.edges_h $after.h_stride
DiffEdges "v" $before.edges_v $after.edges_v $after.v_stride
for ($i = 0; $i -lt [Math]::Min($before.cells.Count, $after.cells.Count); $i++) {
    if ($before.cells[$i] -ne $after.cells[$i]) {
        "  cell x=$($i % $after.cell_stride) y=$([Math]::Floor($i / $after.cell_stride)) : colour $($before.cells[$i]) -> $($after.cells[$i])"
    }
}
$rc = 0; for ($i = 0; $i -lt $before.regions.Count; $i++) { if ($before.regions[$i] -ne $after.regions[$i]) { $rc++ } }
"  regions changed: $rc cells; moves $($before.move_counter) -> $($after.move_counter); undo $($before.undo_count) -> $($after.undo_count); cursor $($after.cursor) mouse $($after.mouse_state)"
$ev = ((& $g events $ev0 -Raw) | ConvertFrom-Json).events
if ($ev) { "  events: $($ev -join ', ')" }
