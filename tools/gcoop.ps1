# Test-bridge client for GlimmithCoopNative.
# Sends one command to the running game over \\.\pipe\GlimmithCoopTest and prints the JSON reply.
# Examples:
#   gcoop.ps1 ping
#   gcoop.ps1 state
#   gcoop.ps1 place 0 10 8
#   gcoop.ps1 call PuzzleUIWidget BP_Undo
#   gcoop.ps1 help
[CmdletBinding(PositionalBinding = $false)]
param(
    [Parameter(ValueFromRemainingArguments = $true)] [string[]]$Command,
    [int]$TimeoutMs = 15000,
    [switch]$Raw
)
$ErrorActionPreference = "Stop"
if (-not $Command) { $Command = @("help") }
$line = ($Command -join " ")

$pipe = New-Object System.IO.Pipes.NamedPipeClientStream(".", $(if ($env:GCOOP_TEST) { "GlimmithCoopTest-$env:GCOOP_TEST" } else { "GlimmithCoopTest" }), [System.IO.Pipes.PipeDirection]::InOut)
try {
    $pipe.Connect([Math]::Min($TimeoutMs, 5000))
} catch {
    Write-Output '{"ok":false,"error":"cannot connect to the game (is it running with GlimmithCoopNative loaded?)"}'
    exit 2
}
try {
    $writer = New-Object System.IO.StreamWriter($pipe, [Text.UTF8Encoding]::new($false))
    $writer.AutoFlush = $true
    $writer.Write("$line`n")
    $reader = New-Object System.IO.StreamReader($pipe, [Text.Encoding]::UTF8)
    $task = $reader.ReadLineAsync()
    if (-not $task.Wait($TimeoutMs)) { Write-Output '{"ok":false,"error":"timed out"}'; exit 3 }
    $reply = $task.Result
} finally {
    $pipe.Dispose()
}
if ($Raw) { $reply } else {
    try { $reply | ConvertFrom-Json | ConvertTo-Json -Depth 6 -Compress:$false } catch { $reply }
}
