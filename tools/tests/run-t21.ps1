# Test 21 driver: the "Check for updates" button on the settings screen, in the main menu and the
# pause menu, and no automatic check. Run with the game closed; leaves it running on SaveFile1.
# Pictures: %TEMP%\t21-main.png, t21-pause.png, t21-current.png, t21-new.png
$tools = Split-Path $PSScriptRoot
$g = "$tools\gcoop.ps1"
function Bridge([string[]]$cmd) { (& $g @cmd -Raw) | ConvertFrom-Json }
function WaitFor([scriptblock]$c, [int]$sec) { $n = 0; while ($n -lt $sec * 2) { try { if (& $c) { return $true } } catch {}; Start-Sleep -Milliseconds 500; $n++ }; $false }
function Shot($n) { powershell -ExecutionPolicy Bypass -File "$tools\gameshot.ps1" "$env:TEMP\t21-$n.png" | Out-Null }
function Label { ((Bridge @("menu", "list")).buttons | Where-Object { $_ -match '^settings' }) }
$script:ok = $true
function Check($what, $good, $got) { if (-not $good) { $script:ok = $false }; "$(if ($good) {'ok  '} else {'FAIL'}) $what : $got" }
$feed = Start-Job {
    $l = New-Object Net.HttpListener; $l.Prefixes.Add("http://127.0.0.1:27799/"); $l.Start()
    $c = $l.GetContext(); $b = [Text.Encoding]::UTF8.GetBytes('{"tag_name":"v9.9.9","assets":[{"digest":"sha256:00","browser_download_url":"http://127.0.0.1:27799/none.zip"}]}')
    $c.Response.OutputStream.Write($b, 0, $b.Length); $c.Response.Close(); Start-Sleep 1; $l.Stop()
}
if ($env:GCOOP_TEST) { & "$tools\sandbox.ps1" $env:GCOOP_TEST } else { & "$tools\run-game.ps1" -NoLoad | Select-Object -Last 1 }
WaitFor { (Bridge @("find", "MainMenu")).count -gt 0 } 60 | Out-Null
Start-Sleep -Seconds 2
Bridge @("call", "MainMenu", "BndEvt__WBP_MainMenu_SettingsButton_K2Node_ComponentBoundEvent_13_OnClicked__DelegateSignature") | Out-Null
Start-Sleep -Seconds 2
Check "main menu has the button" ((Label) -match 'buttons=1 text=Check for updates') (Label)
Shot "main"
Bridge @("call", "MainMenu", "BndEvt__WBP_MainMenu_PlayButton_K2Node_ComponentBoundEvent_4_OnButtonClickedEvent__DelegateSignature") | Out-Null
Start-Sleep -Seconds 2
Bridge @("call", "MainMenu", "BndEvt__WBP_MainMenu_Button_80_K2Node_ComponentBoundEvent_0_OnButtonClickedEvent__DelegateSignature") | Out-Null
WaitFor { (Bridge @("puzzles")).total -gt 0 } 60 | Out-Null
Start-Sleep -Seconds 5
$u = Bridge @("update")
Check "no automatic check" ($u.state -eq "idle") $u.state
Bridge @("menu", "show") | Out-Null
Start-Sleep -Milliseconds 700
Bridge @("call", "WBP_EscapeMenu_C", "BndEvt__EscapeMenu_Settings_K2Node_ComponentBoundEvent_1_OnClicked__DelegateSignature") | Out-Null
Start-Sleep -Seconds 1
Check "pause menu has the button" ((Label) -match 'buttons=[1-9]\d* text=Check for updates') (Label)
Shot "pause"
Bridge @("menu", "click", "check") | Out-Null
WaitFor { (Bridge @("update")).state -match 'uptodate|available|failed' } 20 | Out-Null
Start-Sleep -Milliseconds 700
Check "a click checks GitHub" ((Bridge @("update")).state -match 'uptodate|available') (Label)
Shot "current"
Bridge @("update", "check", "http://127.0.0.1:27799/x") | Out-Null
WaitFor { (Bridge @("update")).latest -eq "9.9.9" } 10 | Out-Null
Start-Sleep -Milliseconds 700
Check "a new version is offered" ((Label) -match 'text=Update to 9\.9\.9') (Label)
Shot "new"
Bridge @("update", "check", "http://127.0.0.1:27798/x") | Out-Null
WaitFor { (Bridge @("update")).state -eq "failed" } 15 | Out-Null
Start-Sleep -Milliseconds 700
Check "no connection: says so, can retry" ((Label) -match 'Check for updates' -and ((Bridge @("notice")).notices -join ' ') -match "Couldn't check") (Label)
Bridge @("menu", "hide") | Out-Null
Stop-Job $feed
if ($script:ok) { "PASS" } else { "FAIL" }
