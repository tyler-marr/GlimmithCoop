# Dev loop helper: deploy the mods, launch the game through Steam, wait for the test bridge,
# load a save from the main menu, and wait until the map is ready.
#   run-game.ps1                 # deploy + launch + load SaveFile1
#   run-game.ps1 -Quit           # quit a running game through the bridge
#   run-game.ps1 -Dlc -SaveSlot SaveFile3   # the DLC campaign (it has its own three slots)
#   run-game.ps1 -NoLoad         # stop at the main menu
#   run-game.ps1 -Attach         # only load the save, in a game already at the main menu (sandbox.ps1)
param(
    [string]$SaveSlot = "SaveFile1",
    [switch]$NoLoad,
    [switch]$Quit,
    [switch]$Dlc,
    [switch]$Attach,
    [int]$TimeoutSec = 180
)
$ErrorActionPreference = "Stop"
$tools = $PSScriptRoot
$g = Join-Path $tools "gcoop.ps1"
function Bridge([string[]]$cmd) { (& $g @cmd -Raw) | ConvertFrom-Json }
function WaitFor([scriptblock]$cond, [string]$what) {
    $deadline = (Get-Date).AddSeconds($TimeoutSec)
    while ((Get-Date) -lt $deadline) {
        try { if (& $cond) { return } } catch {}
        Start-Sleep -Milliseconds 1500
    }
    throw "timed out waiting for $what"
}

if ($Quit) {
    if ($env:GCOOP_TEST) { throw "use sandbox.ps1 $env:GCOOP_TEST -Quit" }
    if (-not (Get-Process Geri-Win64-Shipping -ErrorAction SilentlyContinue)) { "game not running"; return }
    $pc = (Bridge @("find", "GeriPlayerController")).objects[0] -replace '^.* @ ', ''
    Bridge @("call", "/Script/Engine.Default__KismetSystemLibrary", "QuitGame", $pc, $pc, "0", "false") | Out-Null
    WaitFor { -not (Get-Process Geri-Win64-Shipping -ErrorAction SilentlyContinue) } "the game to exit"
    "game closed"
    return
}

if (-not $Attach) {
if (Get-Process Geri-Win64-Shipping -ErrorAction SilentlyContinue) { throw "game already running; use -Quit first" }
& powershell -ExecutionPolicy Bypass -File (Join-Path (Split-Path $tools) "deploy.ps1")
Start-Process "steam://rungameid/4160210"
}
WaitFor { (Bridge @("ping")).ok } "the test bridge"
"bridge up: $((Bridge @('ping')) | ConvertTo-Json -Compress)"
if ($NoLoad) { return }
WaitFor { (Bridge @("find", "MainMenu")).count -gt 0 } "the main menu"
# Press the menu buttons the way a player would: Play, then the save slot.
# (MainMenu.LoadGame alone only loads save data; it doesn't leave the menu.)
$slotButtons = @{
    1 = "BndEvt__WBP_MainMenu_Button_80_K2Node_ComponentBoundEvent_0_OnButtonClickedEvent__DelegateSignature"
    2 = "BndEvt__WBP_MainMenu_Slot2_K2Node_ComponentBoundEvent_1_OnButtonClickedEvent__DelegateSignature"
    3 = "BndEvt__WBP_MainMenu_Slot3_K2Node_ComponentBoundEvent_2_OnButtonClickedEvent__DelegateSignature"
}
$slot = [int]($SaveSlot -replace '\D', '')
if (-not $slotButtons.ContainsKey($slot)) { throw "unknown save slot $SaveSlot" }
$play = if ($Dlc) { "BndEvt__WBP_MainMenu_PlayDLCButton_K2Node_ComponentBoundEvent_21_OnClicked__DelegateSignature" }
        else { "BndEvt__WBP_MainMenu_PlayButton_K2Node_ComponentBoundEvent_4_OnButtonClickedEvent__DelegateSignature" }
Bridge @("call", "MainMenu", $play) | Out-Null
Start-Sleep -Seconds 2
Bridge @("call", "MainMenu", $slotButtons[$slot]) | Out-Null
# The menu scene has a map camera too, so wait for puzzle cubes instead.
WaitFor { (Bridge @("puzzles")).total -gt 0 } "the overworld"
Start-Sleep -Seconds 3
"overworld loaded ($SaveSlot)"
