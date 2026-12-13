# Builds canvas-led.exe with Zig's bundled clang (winget install zig.zig). No other dependencies.
#   ./build.ps1           lean exe (~110 KB); uses an OpenRGB you installed yourself
#   ./build.ps1 -Bundle   standalone exe: also carries a trimmed OpenRGB and the PawnIO setup, unpacked on first run
#   ./build.ps1 -Test     build\test_crt.exe: tools\test_fx.c, linked against src\crt.c the same way as the app
#   ./build.ps1 -Test -Ubsan   the same test, stopping at any undefined behavior
param([switch]$Bundle, [switch]$Test, [switch]$Ubsan)
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'   # Invoke-WebRequest is many times slower with the progress bar
$zig = (Get-Command zig -ErrorAction SilentlyContinue).Source
if (-not $zig) { $zig = (Get-ChildItem "$env:LOCALAPPDATA\Microsoft\WinGet\Packages" -Recurse -Filter zig.exe | Select-Object -First 1).FullName }
$rcflags = @(); $ccflags = @()

if ($Bundle) {
  # Pinned downloads; bump all three hashes together. BUNDLE names the install folder, so a new version unpacks fresh.
  $name = 'OpenRGB-1.1'   # shortcut: a running service of an older bundle keeps running until a restart, replace it in --install with the next version bump
  $get = @(
    @{ url = 'https://github.com/CalcProgrammer1/OpenRGB/releases/download/release_1.1/OpenRGB_1.1_Windows_64_8e16de2.zip'; sha = '63291726C6FC84EB479EF2EE752E97E1187F6CE9C49FD27EEE40DED588A8172A'; file = 'openrgb.zip' }
    @{ url = 'https://github.com/namazso/PawnIO.Setup/releases/download/2.2.0/PawnIO_setup.exe'; sha = '1F519A22E47187F70A1379A48CA604981C4FCF694F4E65B734AAA74A9FBA3032'; file = 'PawnIO_setup.exe' }
  )
  $b = "$PSScriptRoot\build"
  New-Item -ItemType Directory -Force $b | Out-Null
  foreach ($g in $get) {
    $f = "$b\$($g.file)"
    if (-not (Test-Path $f) -or (Get-FileHash $f).Hash -ne $g.sha) { Invoke-WebRequest $g.url -OutFile $f }
    if ((Get-FileHash $f).Hash -ne $g.sha) { throw "checksum mismatch: $($g.url)" }
  }
  Remove-Item "$b\openrgb" -Recurse -Force -ErrorAction SilentlyContinue
  Expand-Archive "$b\openrgb.zip" "$b\openrgb"
  $o = "$b\openrgb\OpenRGB Windows 64-bit"
  # Only what `OpenRGB --server` loads: no GUI is created in server mode, so the Qt platform/style/image plugins,
  # OpenGL and the 13 MB DirectX shader compiler stay out. Gui/Widgets remain because OpenRGB.exe imports them.
  $files = @('Qt6Core.dll', 'Qt6Gui.dll', 'Qt6Widgets.dll', 'libusb-1.0.dll', 'hidapi-hotplug.dll', 'PawnIOLib.dll') +
    @(Get-ChildItem "$o\*.bin").Name | ForEach-Object { "$o\$_" }
  # MSVC runtime, app-local (Microsoft-redistributable): OpenRGB needs it and a clean PC may not have it
  $files += 'msvcp140.dll', 'msvcp140_1.dll', 'msvcp140_2.dll', 'msvcp140_codecvt_ids.dll', 'vcruntime140.dll', 'vcruntime140_1.dll' |
    ForEach-Object { "$env:SystemRoot\System32\$_" }
  $files += "$b\PawnIO_setup.exe", "$o\OpenRGB.exe"   # OpenRGB.exe last: it existing means the unpack finished

  # payload = per file: u16 name length, UTF-16 name, u32 size, bytes; the whole thing LZMS-compressed (cabinet.dll)
  $ms = New-Object IO.MemoryStream; $w = New-Object IO.BinaryWriter($ms)
  foreach ($f in $files) {
    $n = Split-Path $f -Leaf; $bytes = [IO.File]::ReadAllBytes($f)
    $w.Write([uint16]$n.Length); $w.Write([Text.Encoding]::Unicode.GetBytes($n)); $w.Write([uint32]$bytes.Length); $w.Write($bytes)
  }
  Add-Type -Namespace W -Name Lzms -MemberDefinition @'
[DllImport("cabinet.dll", SetLastError = true)] public static extern bool CreateCompressor(uint alg, IntPtr alloc, out IntPtr h);
[DllImport("cabinet.dll", SetLastError = true)] public static extern bool Compress(IntPtr h, byte[] src, UIntPtr n, byte[] dst, UIntPtr cap, out UIntPtr outn);
[DllImport("cabinet.dll")] public static extern bool CloseCompressor(IntPtr h);
'@
  $raw = $ms.ToArray(); $dst = New-Object byte[] ($raw.Length + 65536); $h = [IntPtr]::Zero; $n = [UIntPtr]::Zero
  if (-not [W.Lzms]::CreateCompressor(5, [IntPtr]::Zero, [ref]$h)) { throw 'CreateCompressor failed' }   # 5 = COMPRESS_ALGORITHM_LZMS
  if (-not [W.Lzms]::Compress($h, $raw, (New-Object UIntPtr ([uint64]$raw.Length)), $dst, (New-Object UIntPtr ([uint64]$dst.Length)), [ref]$n)) { throw 'Compress failed' }
  [void][W.Lzms]::CloseCompressor($h)
  $fs = [IO.File]::Create("$b\payload.lzms"); $fs.Write($dst, 0, [int]$n.ToUInt64()); $fs.Close()
  "{0:N1} MB bundle ({1:N1} MB unpacked)" -f ($n.ToUInt64() / 1MB), ($raw.Length / 1MB)
  $rcflags = @('/dBUNDLE'); $ccflags = @("-DBUNDLE=$name")
}

# The icon (tray + window), and with -Bundle the payload, are compiled from src\canvas-led.rc into a temp object and linked in.
$res = "$env:TEMP\canvas-led-icon.res"
& $zig rc @rcflags -fo $res "$PSScriptRoot\src\canvas-led.rc"
if ($LASTEXITCODE) { exit $LASTEXITCODE }
$main = 'src\main.c'; $exe = 'canvas-led.exe'; $link = $res, '-Wl,-e,start', '-Wl,--subsystem,windows'
if ($Test) { $main = 'tools\test_fx.c'; $exe = 'build\test_crt.exe'; $link = @('-Wl,-e,test_start'); $ccflags = @('-DOWN_CRT'); New-Item -ItemType Directory -Force "$PSScriptRoot\build" | Out-Null }
if ($Ubsan) { $ccflags += '-fsanitize=undefined', '-fsanitize-trap=undefined', '-U_FORTIFY_SOURCE' }   # neither may need a runtime library
# The C runtime is Windows' own plus src\crt.c. Two steps, because -nostdlib also takes away the header paths.
$objs = foreach ($c in $main, 'src\crt.c') {
  $obj = "$env:TEMP\canvas-led-$([IO.Path]::GetFileNameWithoutExtension($c)).o"
  & $zig cc -c -std=gnu17 -O2 -fno-stack-protector -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -target x86_64-windows-gnu @ccflags "$PSScriptRoot\$c" -o $obj
  if ($LASTEXITCODE) { exit $LASTEXITCODE }
  $obj
}
# By API set, never ucrtbase.dll by name: Windows would look for that in the exe's folder first.
$crt = 'stdio', 'string', 'math', 'heap', 'convert', 'runtime', 'private', 'utility' | ForEach-Object { "-lapi-ms-win-crt-$_-l1-1-0" }
& $zig cc -s -nostdlib -target x86_64-windows-gnu @objs @link -o "$PSScriptRoot\$exe" -luser32 -lgdi32 -lws2_32 -lcomdlg32 -ladvapi32 -lshell32 -lkernel32 @crt
if ($LASTEXITCODE) { exit $LASTEXITCODE }
"{0:N0} KB  $exe" -f ((Get-Item "$PSScriptRoot\$exe").Length / 1KB)
