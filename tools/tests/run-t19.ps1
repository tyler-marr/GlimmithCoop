# Test 19 driver: join from the main menu, then load the save (what an invite that starts the game
# does). Run with the game closed; it starts the game and leaves it running on SaveFile1.
$tools = Split-Path $PSScriptRoot
$g = "$tools\gcoop.ps1"
function Bridge([string[]]$cmd) { (& $g @cmd -Raw) | ConvertFrom-Json }
function WaitFor([scriptblock]$c, [int]$sec) { $n = 0; while ($n -lt $sec * 2) { try { if (& $c) { return $true } } catch {}; Start-Sleep -Milliseconds 500; $n++ }; $false }
if ($env:GCOOP_TEST) { & "$tools\sandbox.ps1" $env:GCOOP_TEST } else { & "$tools\run-game.ps1" -NoLoad }
if (-not (WaitFor { (Bridge @("find", "MainMenu")).count -gt 0 } 60)) { throw "no main menu" }
$script = "$env:TEMP\t19-run.txt"
(Get-Content "$PSScriptRoot\t19-menu-join.txt") -replace "SNAPSHOT", (Get-Content "$PSScriptRoot\t10-0503.snap" -Raw).Trim() | Set-Content $script
$job = Start-Job { param($t, $s) powershell -ExecutionPolicy Bypass -File "$t\fakepeer.ps1" -Mode host -Port 27741 -Script $s -Name Host } -ArgumentList $tools, $script
Start-Sleep -Milliseconds 1200
Bridge @("net", "join-dev", "27741") | Out-Null
Start-Sleep -Seconds 3
"in the menu: $((Bridge @('notice')).notices -join ' | ')"
Bridge @("call", "MainMenu", "BndEvt__WBP_MainMenu_PlayButton_K2Node_ComponentBoundEvent_4_OnButtonClickedEvent__DelegateSignature") | Out-Null
Start-Sleep -Seconds 2
Bridge @("call", "MainMenu", "BndEvt__WBP_MainMenu_Button_80_K2Node_ComponentBoundEvent_0_OnButtonClickedEvent__DelegateSignature") | Out-Null
$followed = WaitFor { (Bridge @("net", "status")).session.follow -eq "synced" } 45
$overlay = (Bridge @("overlay-debug")).map_overlay
powershell -ExecutionPolicy Bypass -File "$tools\gameshot.ps1" "$env:TEMP\t19-in.png" | Out-Null
Wait-Job $job -Timeout 40 | Out-Null
$peer = Receive-Job $job | Select-Object -Last 1
"followed after loading: $followed ; map overlay: $overlay ; $peer"
if ($followed -and $overlay -and $overlay -ne "0x0" -and $peer -match "SCRIPT PASS") { "PASS" } else { "FAIL" }
Bridge @("net", "leave") | Out-Null
