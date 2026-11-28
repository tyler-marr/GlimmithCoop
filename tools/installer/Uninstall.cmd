@echo off
rem GlimmithCoop uninstaller: removes the mod from the game folder.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0installer\install.ps1" -Uninstall
