# Builds and runs the session simulation (tools\tests\session_sim.cpp). Doesn't need the game.
$ErrorActionPreference = "Stop"
$root = Split-Path $PSScriptRoot
$vs = & "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -latest -property installationPath
$out = Join-Path $env:TEMP "gcoop-sim"
New-Item -ItemType Directory -Force $out | Out-Null
$src = "$root\cpp\GlimmithCoopNative"
cmd /c "`"$vs\VC\Auxiliary\Build\vcvars64.bat`" >nul && cl /nologo /w /std:c++20 /O2 /EHsc /DNOMINMAX /I`"$src`" /Fo`"$out\\`" /Fe`"$out\sim.exe`" `"$root\tools\tests\session_sim.cpp`" `"$src\session.cpp`""
if ($LASTEXITCODE) { exit 1 }
& "$out\sim.exe" @args
exit $LASTEXITCODE
