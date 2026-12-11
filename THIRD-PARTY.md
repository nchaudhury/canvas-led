# Third-party software in the standalone canvas-led.exe

Release builds (`build.ps1 -Bundle`) carry these unmodified files, compressed, and unpack them to
`Program Files\Canvas LED\` on first run. Canvas LED itself is MIT (see LICENSE); these keep their own licenses.

| Component | Files | License | Source |
|---|---|---|---|
| OpenRGB 1.1 (commit 8e16de2) | OpenRGB.exe, libusb-1.0.dll, hidapi-hotplug.dll, PawnIOLib.dll, *.bin | GPL-2.0-or-later | https://github.com/CalcProgrammer1/OpenRGB/tree/release_1.1 |
| Qt 6 (shipped with OpenRGB) | Qt6Core.dll, Qt6Gui.dll, Qt6Widgets.dll | LGPL-3.0 | https://download.qt.io/official_releases/qt/ |
| PawnIO 2.2.0 setup | PawnIO_setup.exe | see the PawnIO project | https://github.com/namazso/PawnIO.Setup, driver source https://github.com/namazso/PawnIO |
| Microsoft Visual C++ runtime | msvcp140*.dll, vcruntime140*.dll | Microsoft redistributable | https://learn.microsoft.com/cpp/windows/latest-supported-vc-redist |

The GPL-2.0 text is at https://www.gnu.org/licenses/old-licenses/gpl-2.0.txt. Source for the exact OpenRGB build is at the link above;
on request we also provide it directly, for three years from each release.
