# Compares the puzzle-board area of two screenshots (2560x1440 game captures).
# Prints the share of pixels whose colour differs by more than -Threshold (0-255 per channel sum/3).
#   imgdiff.ps1 a.png b.png
param(
    [Parameter(Mandatory)] [string]$A,
    [Parameter(Mandatory)] [string]$B,
    [int]$Threshold = 40,
    # Board area in 2560x1440 pixels (the square table under the grid).
    [int]$X0 = 700, [int]$Y0 = 130, [int]$X1 = 1880, [int]$Y1 = 1310,
    [int]$Step = 2
)
Add-Type -AssemblyName System.Drawing
$ia = [System.Drawing.Bitmap]::FromFile((Resolve-Path $A))
$ib = [System.Drawing.Bitmap]::FromFile((Resolve-Path $B))
try {
    if ($ia.Width -ne $ib.Width -or $ia.Height -ne $ib.Height) { throw "size mismatch" }
    $sx = $ia.Width / 2560.0; $sy = $ia.Height / 1440.0
    $diff = 0; $total = 0
    for ($y = [int]($Y0 * $sy); $y -lt [int]($Y1 * $sy); $y += $Step) {
        for ($x = [int]($X0 * $sx); $x -lt [int]($X1 * $sx); $x += $Step) {
            $p = $ia.GetPixel($x, $y); $q = $ib.GetPixel($x, $y)
            $d = ([Math]::Abs($p.R - $q.R) + [Math]::Abs($p.G - $q.G) + [Math]::Abs($p.B - $q.B)) / 3
            if ($d -gt $Threshold) { $diff++ }
            $total++
        }
    }
    "{0:N3}% of board pixels differ ({1} of {2})" -f (100.0 * $diff / $total), $diff, $total
} finally { $ia.Dispose(); $ib.Dispose() }
