# Prints the start/end RVA of the function containing each given RVA, using the PE's .pdata table.
# Usage: funcbounds.ps1 -Exe <path> -Rva 0xde0769,0xde0151
param(
    [Parameter(Mandatory)] [string]$Exe,
    [Parameter(Mandatory)] [string[]]$Rva
)
$bytes = [IO.File]::ReadAllBytes($Exe)
function U16($o) { [BitConverter]::ToUInt16($bytes, $o) }
function U32($o) { [BitConverter]::ToUInt32($bytes, $o) }

$pe = U32 0x3C
$numSections = U16 ($pe + 6)
$optSize = U16 ($pe + 20)
$opt = $pe + 24
# PE32+: data directories start at opt+112; exception directory is index 3
$excRva = U32 ($opt + 112 + 3 * 8)
$excSize = U32 ($opt + 112 + 3 * 8 + 4)
$secTable = $opt + $optSize
$sections = for ($i = 0; $i -lt $numSections; $i++) {
    $s = $secTable + 40 * $i
    [pscustomobject]@{ VA = (U32 ($s + 12)); VSize = (U32 ($s + 8)); Raw = (U32 ($s + 20)) }
}
function RvaToOff($r) {
    foreach ($s in $sections) { if ($r -ge $s.VA -and $r -lt $s.VA + $s.VSize) { return $r - $s.VA + $s.Raw } }
    throw "RVA $r not in any section"
}
$base = RvaToOff $excRva
$count = [int]($excSize / 12)
# Accept "a,b,c" as one argument too (powershell -File passes arrays as a single string).
$Rva = $Rva | ForEach-Object { $_ -split '[,\s]+' } | Where-Object { $_ }
foreach ($r in $Rva) {
    $target = [Convert]::ToUInt32(($r -replace '^0x', ''), 16)
    $lo = 0; $hi = $count - 1; $hit = $null
    while ($lo -le $hi) {
        $mid = [int](($lo + $hi) / 2)
        $b = U32 ($base + 12 * $mid); $e = U32 ($base + 12 * $mid + 4)
        if ($target -lt $b) { $hi = $mid - 1 } elseif ($target -ge $e) { $lo = $mid + 1 } else { $hit = @($b, $e); break }
    }
    if ($hit) { "{0}: func 0x{1:x} - 0x{2:x} (size {3})" -f $r, $hit[0], $hit[1], ($hit[1] - $hit[0]) }
    else { "{0}: no .pdata entry (leaf function or chained)" -f $r }
}
