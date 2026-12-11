# Builds canvas-led.exe with Zig's bundled clang (winget install zig.zig). No other dependencies.
$ErrorActionPreference = 'Stop'
$zig = (Get-Command zig -ErrorAction SilentlyContinue).Source
if (-not $zig) { $zig = (Get-ChildItem "$env:LOCALAPPDATA\Microsoft\WinGet\Packages" -Recurse -Filter zig.exe | Select-Object -First 1).FullName }
& $zig cc -std=gnu17 -Os -s -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -target x86_64-windows-gnu "-Wl,--subsystem,windows" `
  "$PSScriptRoot\src\main.c" -o "$PSScriptRoot\canvas-led.exe" `
  -luser32 -lgdi32 -lws2_32 -lcomdlg32 -ladvapi32 -lshell32
if ($LASTEXITCODE) { exit $LASTEXITCODE }
"{0:N0} KB  canvas-led.exe" -f ((Get-Item "$PSScriptRoot\canvas-led.exe").Length / 1KB)
