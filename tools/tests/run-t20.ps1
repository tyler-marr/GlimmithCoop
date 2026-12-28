# Test 20 driver: the host opens and closes a puzzle over and over while the game (client) loads a
# save, so an ENTER lands in every part of the load. 0.9.7 crashed here. Then the game must follow
# normally. Run with the game closed; it leaves the game running on SaveFile1.
# -Installed: test the mod that is installed instead of deploying the build.
param([switch]$Installed)
$tools = Split-Path $PSScriptRoot
$g = "$tools\gcoop.ps1"
function Bridge([string[]]$cmd) { (& $g @cmd -Raw) | ConvertFrom-Json }
function WaitFor([scriptblock]$c, [int]$sec) { $n = 0; while ($n -lt $sec * 2) { try { if (& $c) { return $true } } catch { if ("$_" -eq "x") { return $false } }; Start-Sleep -Milliseconds 500; $n++ }; $false }
if ($Installed) { Start-Process "steam://rungameid/4160210" } elseif ($env:GCOOP_TEST) { & "$tools\sandbox.ps1" $env:GCOOP_TEST } else { & "$tools\run-game.ps1" -NoLoad }
if (-not (WaitFor { (Bridge @("find", "MainMenu")).count -gt 0 } 80)) { throw "no main menu" }
"testing version $((Bridge @('ping')).version)"
$snap = (Get-Content "$PSScriptRoot\t10-0503.snap" -Raw).Trim()
$puzzle = "AGeri/Puzzles/Zone2/7-1SPR/0503.puz"
$lines = @("expect ^HELLO 4 8000", "wait 3500")
for ($e = 2; $e -lt 162; $e++) { $lines += "send ENTER $e 0 $puzzle $snap", "wait 60", "send EXIT $e", "wait 15" }
$lines += "wait 15000", "send ENTER 500 0 $puzzle $snap", "wait 9000", "send EXIT 500", "wait 3000"
$script = "$env:TEMP\t20-run.txt"
$lines | Set-Content $script
$job = Start-Job { param($t, $s) powershell -ExecutionPolicy Bypass -File "$t\fakepeer.ps1" -Mode host -Port 27743 -Script $s -Name Host } -ArgumentList $tools, $script
Start-Sleep -Milliseconds 1200
Bridge @("net", "join-dev", "27743") | Out-Null
Start-Sleep -Seconds 1
Bridge @("call", "MainMenu", "BndEvt__WBP_MainMenu_PlayButton_K2Node_ComponentBoundEvent_4_OnButtonClickedEvent__DelegateSignature") | Out-Null
Start-Sleep -Seconds 1
Bridge @("call", "MainMenu", "BndEvt__WBP_MainMenu_Button_80_K2Node_ComponentBoundEvent_0_OnButtonClickedEvent__DelegateSignature") | Out-Null
$gamePid = if ($env:GCOOP_TEST) { [int](Get-Content "$(Split-Path (Split-Path $tools))\GlimmithSandbox\$env:GCOOP_TEST.pid") } else { (Get-Process Geri-Win64-Shipping).Id }
$dead = { -not (Get-Process -Id $gamePid -ErrorAction SilentlyContinue) }
$followed = WaitFor { if (& $dead) { throw "x" }; $s = (Bridge @("net", "status")).session; $s.epoch -eq 500 -and $s.follow -eq "synced" } 60
if (& $dead) { "FAIL: the game crashed"; Stop-Job $job; return }
Wait-Job $job -Timeout 40 | Out-Null
$alive = -not (& $dead) -and (Bridge @("ping")).ok
"game still running: $alive ; followed after the storm: $followed ; $(Receive-Job $job | Select-Object -Last 1)"
if ($alive -and $followed) { "PASS" } else { "FAIL" }
if ($alive) { Bridge @("net", "leave") | Out-Null }
