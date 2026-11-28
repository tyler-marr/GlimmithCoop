# Round-trip test for action capture + remote apply on the open puzzle.
#   1. record board S0
#   2. perform the given gestures as simulated LOCAL input -> board S1, actions captured
#   3. undo (as local) until the board equals S0
#   4. apply the captured gesture actions as REMOTE -> board must equal S1, outbox must stay empty
#   5. undo back to S0 so the puzzle is left as it was
# Each gesture is a bridge command string, e.g. "drag 3.05 12.0 6.95 12.0 16 2 0".
param(
    [Parameter(Mandatory)] [string[]]$Gestures
)
$ErrorActionPreference = "Stop"
# `powershell -File` delivers "a","b" as the single string "a,b": split on commas/semicolons
# that start a new command word.
$Gestures = @($Gestures | ForEach-Object { $_ -split '\s*[,;]\s*(?=[a-z])' } | Where-Object { $_ })
$g = Join-Path $PSScriptRoot "gcoop.ps1"
function Bridge([string]$line) {
    $parts = [System.Collections.ArrayList]@()
    foreach ($m in [regex]::Matches($line, '"[^"]*"|\S+')) { [void]$parts.Add($m.Value.Trim('"')) }
    (& $g @parts -Raw) | ConvertFrom-Json
}
function Board { $s = Bridge "state"; "$($s.edges_h -join ',')|$($s.edges_v -join ',')|$($s.cells -join ',')" }
function UndoTo([string]$target) {
    $n = 0
    while ((Board) -ne $target -and $n -lt 60) { Bridge "call PuzzleUIWidget BP_Undo" | Out-Null; Start-Sleep -Milliseconds 150; $n++ }
    return ((Board) -eq $target), $n
}

if (-not (Bridge "state").in_puzzle) { throw "not in a puzzle" }
Bridge "outbox" | Out-Null
$s0 = Board

Bridge "simlocal on" | Out-Null
foreach ($cmd in $Gestures) {
    $r = Bridge $cmd
    "  local: $cmd -> $($r | ConvertTo-Json -Compress)"
    if (-not $r.ok) { Bridge "simlocal off" | Out-Null; throw "gesture failed: $cmd -> $($r.error)" }
}
Bridge "simlocal off" | Out-Null
Start-Sleep -Milliseconds 300
$s1 = Board
# Flatten explicitly: PowerShell 5 can hand back the JSON array as one nested item.
$captured = @((Bridge "outbox").actions | ForEach-Object { $_ } | Where-Object { $_ -is [string] })
"captured $($captured.Count) action(s); board changed: $($s1 -ne $s0)"
$captured | ForEach-Object { "  " + $(if ($_.Length -gt 100) { $_.Substring(0, 100) + "..." } else { $_ }) }

$ok, $n = UndoTo $s0
"undo to S0: $ok after $n undo(s)"
Bridge "outbox" | Out-Null   # discard the captured local UNDOs

foreach ($act in $captured) { if ($act -like "G *") { $r = Bridge "apply `"$act`""; if (-not $r.ok) { throw "apply failed: $($r.error)" } } }
Start-Sleep -Milliseconds 300
$s2 = Board
$echo = @((Bridge "outbox").actions).Count
$pass = ($s2 -eq $s1) -and ($echo -eq 0) -and ($s1 -ne $s0)
"remote apply reproduced S1: $($s2 -eq $s1); echoed actions: $echo"

$ok2, $n2 = UndoTo $s0
Bridge "outbox" | Out-Null
"cleanup to S0: $ok2 after $n2 undo(s)"
if ($pass) { "PASS" } else { "FAIL" }
