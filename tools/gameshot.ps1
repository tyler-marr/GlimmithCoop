# Screenshot of the game's viewport taken by the game itself ("shot" console command), so the
# game window never has to come to the front (unlike shot.ps1, which captures the screen).
# Usage: gameshot.ps1 <out.png> [-UI:$false]
param([Parameter(Mandatory)] [string]$Out, [bool]$UI = $true)
$g = Join-Path $PSScriptRoot "gcoop.ps1"
$dir = if ($env:GCOOP_TEST) { "C:\Users\$env:USERNAME\Projects\GlimmithSandbox\user-$env:GCOOP_TEST\Saved\Screenshots" } else { Join-Path $env:LOCALAPPDATA "Geri\Saved\Screenshots" }
$before = Get-Date
$cmd = if ($UI) { "shot showui" } else { "shot" }
& $g console $cmd -Raw | Out-Null
$deadline = (Get-Date).AddSeconds(10)
do {
    Start-Sleep -Milliseconds 300
    $f = Get-ChildItem $dir -Recurse -Filter *.png -ErrorAction SilentlyContinue | Where-Object { $_.LastWriteTime -gt $before } | Sort-Object LastWriteTime | Select-Object -Last 1
} while (-not $f -and (Get-Date) -lt $deadline)
if (-not $f) { throw "the game wrote no screenshot" }
Start-Sleep -Milliseconds 300   # let the write finish
Move-Item $f.FullName $Out -Force
"saved $Out"
