# One-click setup: probes this PC, installs or fixes what Canvas LED needs, then starts it.
#   setup.cmd          probe and fix (one UAC prompt), then start Canvas LED
#   setup.cmd -Probe   report only, change nothing; exit code 1 if anything needs fixing
#   -Fix               internal: the half that needs admin. The importer and Canvas LED itself run without it.
param([switch]$Probe, [switch]$Fix)
$ErrorActionPreference = 'Stop'
# the paths canvas-led.exe launches (launch_openrgb in src/main.c): your own OpenRGB, else the one a release exe unpacked
# GetFolderPath, not $env:ProgramFiles: anything running as you can set that variable, and this is started as admin
$pf = [Environment]::GetFolderPath('ProgramFiles')
function Find-OpenRGB { @("$pf\OpenRGB\OpenRGB.exe") + @(Get-ChildItem "$pf\Canvas LED\OpenRGB-*\OpenRGB.exe" -ErrorAction SilentlyContinue | Sort-Object { $_.Directory.Name -replace '^OpenRGB-' -as [version] } -Descending).FullName | Where-Object { $_ -and (Test-Path $_) } | Select-Object -First 1 }
$openrgb = Find-OpenRGB
$cfg = "$PSScriptRoot\canvas-led.cfg"
# apps that fight OpenRGB over the same USB/SMBus devices
$rivals = 'SignalRgb*', 'iCUE*', 'Razer Synapse*', 'RazerAppEngine', 'LightingService', 'MysticLight*', 'RGBFusion*'

$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole('Administrators')
function Line($ok, $text) { Write-Host ('  ' + $(if ($ok) { 'ok   ' } else { 'fix  ' }) + $text) -ForegroundColor $(if ($ok) { 'Green' } else { 'Yellow' }) }
function Done($code) { if (-not $Probe) { Read-Host "`nPress Enter to close" | Out-Null }; exit $code }
function Listening { $c = New-Object Net.Sockets.TcpClient; try { $c.Connect('127.0.0.1', 6742); $true } catch { $false } finally { $c.Close() } }

# ---- probe
$hasOpenRGB = [bool]$openrgb
$hasPawnIO = Test-Path HKLM:\SYSTEM\CurrentControlSet\Services\PawnIO   # kernel driver: not listed by Get-Service
$running = @(Get-Process -Name $rivals -ErrorAction SilentlyContinue)
$instances = @(Get-Process OpenRGB -ErrorAction SilentlyContinue).Count
$import = (Test-Path HKCU:\Software\WhirlwindFX\SignalRgb) -and -not (Test-Path $cfg)
$python = (Get-Command py, python -ErrorAction SilentlyContinue | Select-Object -First 1).Source

Write-Host "`nCanvas LED setup`n"
Line $hasOpenRGB 'OpenRGB installed (talks to your devices)'
# always wanted: RAM and many motherboards sit on SMBus, which OpenRGB cannot even see without it
$pawnVer = (Get-ItemProperty 'HKLM:\Software\Microsoft\Windows\CurrentVersion\Uninstall\*', 'HKLM:\Software\WOW6432Node\Microsoft\Windows\CurrentVersion\Uninstall\*' -ErrorAction SilentlyContinue | Where-Object { $_.PSChildName -like '*PawnIO*' -or $_.DisplayName -like 'PawnIO*' } | Select-Object -First 1).DisplayVersion
$pawnOld = $pawnVer -and ($pawnVer -as [version]) -and [version]$pawnVer -lt [version]'2.2.0'
Line $hasPawnIO ('PawnIO driver installed (RAM and other SMBus devices)' + $(if ($pawnVer) { ", version $pawnVer" }) + $(if ($pawnOld) { ': old. To update by hand, uninstall PawnIO, then run: winget install namazso.PawnIO' }))   # not counted in $needed: setup does not upgrade it
Line (-not $running) ('No rival RGB apps running' + $(if ($running) { ': ' + (($running.Name | Sort-Object -Unique) -join ', ') }))
Line ($instances -le 1) "One OpenRGB at most ($instances running)"
if ($import) { Line ([bool]$python) ('SignalRGB layout found, will be imported' + $(if (-not $python) { ' (needs Python: skipped)' })) }
$needed = -not ($hasOpenRGB -and $hasPawnIO) -or $running -or $instances -gt 1
if ($Probe) { exit [int][bool]$needed }

# ---- fix
trap { Write-Host "`n$_" -ForegroundColor Red; Done 1 }
if (-not $admin) {
  Write-Host "`nAccept the UAC prompt to continue..."
  $p = Start-Process "$([Environment]::SystemDirectory)\WindowsPowerShell\v1.0\powershell.exe" -Verb RunAs -PassThru -ArgumentList "-NoProfile -ExecutionPolicy Bypass -File `"$PSCommandPath`" -Fix"
  $null = $p.Handle; $p.WaitForExit(); if ($p.ExitCode) { throw 'Setup did not finish; see the administrator window.' }
} else {
  if (-not ($hasOpenRGB -and $hasPawnIO)) {
    # a release canvas-led.exe carries a trimmed OpenRGB and the PawnIO setup: unpack those (exit 2 = a lean build without them)
    Write-Host "`nUnpacking the bundled OpenRGB and PawnIO..."
    $p = Start-Process "$PSScriptRoot\canvas-led.exe" --install -PassThru; $null = $p.Handle; $p.WaitForExit(); $code = $p.ExitCode   # not -Wait: it would also wait for a PawnIO setup that hangs, which --install gives up on
    if ($code -eq 2) {
      if (-not (Get-Command winget -ErrorAction SilentlyContinue)) {
        Write-Host "`nwinget is missing. Install 'App Installer' from the Microsoft Store, then run setup again." -ForegroundColor Red
        Done 1
      }
      foreach ($p in @(@{ id = 'OpenRGB.OpenRGB'; ok = $hasOpenRGB }, @{ id = 'namazso.PawnIO'; ok = $hasPawnIO })) {
        if ($p.ok) { continue }
        Write-Host "`nInstalling $($p.id)..."
        winget install --id $p.id -e --silent --accept-package-agreements --accept-source-agreements
      }
    } elseif ($code) { throw "canvas-led.exe --install failed (exit $code)" }
  }
  $openrgb = Find-OpenRGB
  if (-not $openrgb) { throw 'OpenRGB did not install' }
  if (-not (Test-Path HKLM:\SYSTEM\CurrentControlSet\Services\PawnIO)) { throw 'PawnIO did not install' }

  # block OpenRGB from the network (inbound), for the exe the service runs if there is one; loopback is not affected. A failure only warns.
  try {
    $svcExe = (Get-CimInstance Win32_Service -Filter "Name='OpenRGB'" -ErrorAction SilentlyContinue).PathName -replace '^\s*"?([^"]*?\.exe).*$', '$1'
    $fwExe = if ($svcExe -and (Test-Path $svcExe)) { $svcExe } else { $openrgb }
    $fw = Get-NetFirewallRule -Name 'CanvasLED-OpenRGB' -ErrorAction SilentlyContinue
    if (-not $fw) { $null = New-NetFirewallRule -Name 'CanvasLED-OpenRGB' -DisplayName 'Canvas LED: block OpenRGB from the network' -Direction Inbound -Action Block -Profile Any -Program $fwExe }
    elseif (($fw | Get-NetFirewallApplicationFilter).Program -ne $fwExe) { $fw | Set-NetFirewallRule -Program $fwExe }
  } catch { Write-Host "`nCould not add the firewall rule for OpenRGB: $_" -ForegroundColor Yellow }

  # restart everything so exactly one elevated OpenRGB owns the devices and sees the new driver
  # with the OpenRGB service (its MSI or --install adds it), that service is the one copy: stop any other OpenRGB, restart the service
  $svc = Get-CimInstance Win32_Service -Filter "Name='OpenRGB'" -ErrorAction SilentlyContinue
  $keep = if ($svc) { [int]$svc.ProcessId } else { 0 }
  Get-Process -Name ($rivals + @('OpenRGB', 'canvas-led')) -ErrorAction SilentlyContinue | Where-Object { -not $keep -or $_.Id -ne $keep } | Stop-Process -Force
  Start-Sleep 1
  if ($svc) {
    Write-Host "`nRestarting the OpenRGB service..."
    $s = Get-Service OpenRGB
    for ($t = 0; $s.Status -eq 'StartPending' -and $t -lt 60; $t++) { Start-Sleep 1; $s.Refresh() }   # it cannot be stopped while it scans your devices (about 10 s)
    Restart-Service OpenRGB -Force
  }
  else { Write-Host "`nStarting OpenRGB as administrator..."; Start-Process $openrgb '--server --server-host 127.0.0.1 --noautoconnect' -WindowStyle Minimized }
  $t = 0; while (-not (Listening) -and $t++ -lt 30) { Start-Sleep 1 }
  if (-not (Listening)) { throw 'OpenRGB SDK server did not start on port 6742' }
}
if ($Fix) { exit 0 }

if ($import -and $python) {
  Write-Host 'Importing your SignalRGB layout...'
  & $python "$PSScriptRoot\tools\import_signalrgb.py" $cfg
}
Start-Process "$PSScriptRoot\canvas-led.exe"
Write-Host "`nDone. Canvas LED is running." -ForegroundColor Green
Write-Host 'Keep SignalRGB, iCUE and Synapse closed (or off at startup) while you use it.'
Done 0
