# Round-trip test for drawings + undo/redo capture on the open puzzle (visual comparison).
$ErrorActionPreference = "Stop"
$g = Join-Path $PSScriptRoot "gcoop.ps1"
$diff = Join-Path $PSScriptRoot "imgdiff.ps1"
$shots = Join-Path $env:LOCALAPPDATA "Geri\Saved\Screenshots\WindowsNoEditor"
function Bridge { param([Parameter(ValueFromRemainingArguments)] [string[]]$a) (& $g @a -Raw) | ConvertFrom-Json }
function Shot([string]$name) {
    $before = @(Get-ChildItem $shots -Filter *.png -ErrorAction SilentlyContinue).Count
    Bridge console "shot showui" | Out-Null   # drawings are on the UI layer
    $deadline = (Get-Date).AddSeconds(10)
    while (@(Get-ChildItem $shots -Filter *.png).Count -le $before -and (Get-Date) -lt $deadline) { Start-Sleep -Milliseconds 200 }
    Start-Sleep -Milliseconds 500
    $f = Get-ChildItem $shots -Filter *.png | Sort-Object LastWriteTime -Descending | Select-Object -First 1
    "  shot $name -> $($f.Name)" | Write-Host
    return $f.FullName
}
function Undo([int]$n) { for ($i = 0; $i -lt $n; $i++) { Bridge call PuzzleUIWidget BP_Undo | Out-Null; Start-Sleep -Milliseconds 150 } }

if (-not (Bridge state).in_puzzle) { throw "not in a puzzle" }
Bridge outbox | Out-Null
$s0 = Shot "S0"

Bridge simlocal on | Out-Null
Bridge drag 2.5 11.5 8.5 11.3 24 3 0 1 | Out-Null        # stroke A
Bridge drag 3.0 10.2 5.5 14.6 24 3 0 1 | Out-Null        # stroke B
Bridge drag 4.0 10.5 4.2 12.5 16 3 0 0 | Out-Null        # erase across A
Bridge simlocal off | Out-Null
Bridge call PuzzleUIWidget BP_Undo | Out-Null             # local undo (erase)
Bridge call PuzzleUIWidget BP_Redo | Out-Null             # local redo (erase again)
Start-Sleep -Milliseconds 300
$s1 = Shot "S1"
$captured = @((Bridge outbox).actions | ForEach-Object { $_ } | Where-Object { $_ -is [string] })
"captured $($captured.Count) action(s): " + (($captured | ForEach-Object { ($_ -split ' ')[0..3] -join ' ' }) -join ' | ')

Undo 3
Bridge outbox | Out-Null
$s0b = Shot "S0 again"
"S0 vs S0-after-undo: " + (& powershell -ExecutionPolicy Bypass -File $diff $s0 $s0b)

foreach ($act in $captured) { $r = Bridge apply $act; if (-not $r.ok) { throw "apply failed: $act -> $($r.error)" } }
Start-Sleep -Milliseconds 300
$s2 = Shot "S2 (remote apply)"
"S1 (local) vs S2 (remote): " + (& powershell -ExecutionPolicy Bypass -File $diff $s1 $s2)
"S0 vs S1 (sanity, should differ): " + (& powershell -ExecutionPolicy Bypass -File $diff $s0 $s1)
"echoed actions after remote apply: " + @((Bridge outbox).actions | ForEach-Object { $_ } | Where-Object { $_ -is [string] }).Count

Undo 3
Bridge outbox | Out-Null
$s3 = Shot "cleanup"
"S0 vs cleanup: " + (& powershell -ExecutionPolicy Bypass -File $diff $s0 $s3)
