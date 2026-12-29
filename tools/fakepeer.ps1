# Fake co-op player for testing the session protocol against the real game over local TCP.
#
#   fakepeer.ps1 -Mode client -Port 27700 -Script <file>   # the game hosts (net host-dev)
#   fakepeer.ps1 -Mode host   -Port 27700 -Script <file>   # the game joins (net join-dev)
#
# Script lines (blank lines and # comments ignored):
#   wait <ms>              process incoming lines for <ms>
#   send <raw line>        send a raw protocol line
#   submit <action text>   client: SUBMIT with the next cseq
#   order <action text>    host: ORDER this fake host's own action (player 0)
#   epoch <n>              set the epoch used for ORDER/SUBMIT (host: send ENTER yourself via `send`)
#   hold                   host: queue incoming SUBMITs instead of ordering them
#   release                host: order all held SUBMITs now (in arrival order)
#   expect <regex> [ms]    wait until a received line matches (default 5000 ms), fail if not
#   quit
# Host mode orders incoming SUBMITs immediately unless holding. Output: one line per event.
param(
    [Parameter(Mandatory)] [ValidateSet("host", "client")] [string]$Mode,
    [int]$Port = 27700,
    [Parameter(Mandatory)] [string]$Script,
    [string]$Name = "fakepeer",
    [int]$Protocol = 4,
    [string]$Version = "0.9.11",
    [switch]$NoWelcome          # host: answer HELLO only through the script (e.g. send BYE ...)
)
$ErrorActionPreference = "Stop"
$start = Get-Date
function Log([string]$s) { "{0,7:N0}ms {1}" -f ((Get-Date) - $start).TotalMilliseconds, $s }

$stream = $null
if ($Mode -eq "host") {
    $listener = [System.Net.Sockets.TcpListener]::new([System.Net.IPAddress]::Loopback, $Port)
    $listener.Start()
    Log "listening on 127.0.0.1:$Port"
    $deadline = (Get-Date).AddSeconds(60)
    while (-not $listener.Pending()) { if ((Get-Date) -gt $deadline) { throw "no client connected" }; Start-Sleep -Milliseconds 50 }
    $client = $listener.AcceptTcpClient()
    Log "client connected"
} else {
    $client = [System.Net.Sockets.TcpClient]::new()
    $client.Connect("127.0.0.1", $Port)
    Log "connected to 127.0.0.1:$Port"
}
$client.NoDelay = $true
$stream = $client.GetStream()
$writer = [System.IO.StreamWriter]::new($stream, [Text.UTF8Encoding]::new($false))
$writer.AutoFlush = $true
$buffer = ""
$received = [System.Collections.Generic.List[string]]::new()
$state = @{ seq = 0; cseq = 0; epoch = 1; myId = -1; hold = $false; held = [System.Collections.Generic.List[object]]::new() }

function Send([string]$line) { $writer.Write("$line`n"); Log ">> $line" }

function OrderLine([int]$playerId, [int]$cseq, [string]$action) {
    # ($pid is a read-only automatic variable in PowerShell, hence $playerId)
    $state.seq++
    Send ("ORDER {0} {1} {2} {3} {4}" -f $state.epoch, $state.seq, $playerId, $cseq, $action)
}

function OnLine([string]$line) {
    Log "<< $line"
    $received.Add($line)
    $parts = $line -split ' ', 2
    if ($Mode -eq "host") {
        switch ($parts[0]) {
            "HELLO" {
                if ($NoWelcome) { break }
                Send ("WELCOME 1 $Name {0} {1} {2}" -f $state.epoch, $state.seq, $Version)
                Send "PLAYERS 0:$Name,1:game"
            }
            "SYNC" { Log "   (client asked for SYNC)" }
            "SUBMIT" {
                $f = $line -split ' ', 4   # SUBMIT epoch cseq action
                if ($state.hold) { $state.held.Add(@([int]$f[2], $f[3])); Log "   (held submit cseq $($f[2]))" }
                else { OrderLine 1 ([int]$f[2]) $f[3] }
            }
        }
    } else {
        switch ($parts[0]) {
            "WELCOME" { $f = $line -split ' '; $state.myId = [int]$f[1]; $state.epoch = [int]$f[3]; $state.seq = [int]$f[4] }
            "ENTER" { $f = $line -split ' '; $state.epoch = [int]$f[1]; $state.seq = [int]$f[2] }
            "ORDER" { $f = $line -split ' '; $state.seq = [int]$f[2] }
        }
    }
}

function Pump([int]$ms) {
    $until = (Get-Date).AddMilliseconds($ms)
    do {
        while ($stream.DataAvailable) {
            $bytes = New-Object byte[] 8192
            $n = $stream.Read($bytes, 0, $bytes.Length)
            if ($n -le 0) { break }
            $script:buffer += [Text.Encoding]::UTF8.GetString($bytes, 0, $n)
            while (($i = $script:buffer.IndexOf("`n")) -ge 0) {
                $line = $script:buffer.Substring(0, $i).TrimEnd("`r")
                $script:buffer = $script:buffer.Substring($i + 1)
                if ($line) { OnLine $line }
            }
        }
        Start-Sleep -Milliseconds 10
    } while ((Get-Date) -lt $until)
}

if ($Mode -eq "client") { if ($Protocol -ge 3) { Send "HELLO $Protocol $Name $Version" } else { Send "HELLO $Protocol $Name" }; Pump 500 }

$ok = $true
foreach ($raw in Get-Content $Script) {
    $line = $raw.Trim()
    if (-not $line -or $line.StartsWith("#")) { continue }
    $cmd, $arg = $line -split ' ', 2
    switch ($cmd) {
        "wait" { Pump ([int]$arg) }
        "send" { Send $arg }
        "submit" { $state.cseq++; Send ("SUBMIT {0} {1} {2}" -f $state.epoch, $state.cseq, $arg) }
        "order" { OrderLine 0 0 $arg }
        "epoch" { $state.epoch = [int]$arg; $state.seq = 0; Log "   epoch $arg" }
        "hold" { $state.hold = $true; Log "   holding submits" }
        "release" {
            $state.hold = $false
            foreach ($h in $state.held) { OrderLine 1 $h[0] $h[1] }
            $state.held.Clear()
        }
        "expect" {
            $rx, $t = $arg -split ' (?=\d+$)', 2
            $timeout = if ($t) { [int]$t } else { 5000 }
            $until = (Get-Date).AddMilliseconds($timeout)
            $found = $false
            while ((Get-Date) -lt $until -and -not $found) {
                $found = @($received | Where-Object { $_ -match $rx }).Count -gt 0
                if (-not $found) { Pump 50 }
            }
            if ($found) { Log "   expect OK: $rx" } else { Log "   EXPECT FAILED: $rx"; $ok = $false }
        }
        "quit" { break }
        default { Log "   unknown script command: $line" }
    }
}
Pump 300
$client.Close()
if ($listener) { $listener.Stop() }
if ($ok) { Log "SCRIPT PASS" } else { Log "SCRIPT FAIL" }
