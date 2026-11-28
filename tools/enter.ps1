# Opens a puzzle through the test bridge, retrying until the game reports it is in the puzzle.
#   enter.ps1 0763
param([Parameter(Mandatory)] [string]$Puzzle, [int]$Attempts = 5)
$g = Join-Path $PSScriptRoot "gcoop.ps1"
for ($i = 1; $i -le $Attempts; $i++) {
    $s = (& $g state -Raw) | ConvertFrom-Json
    if ($s.in_puzzle -and $s.puzzle -like "*$Puzzle*") { "in puzzle $($s.puzzle) (attempt $i)"; exit 0 }
    & $g enter $Puzzle -Raw | Out-Null
    Start-Sleep -Seconds 4
}
$s = (& $g state -Raw) | ConvertFrom-Json
if ($s.in_puzzle) { "in puzzle $($s.puzzle)"; exit 0 }
"failed to enter $Puzzle"; exit 1
