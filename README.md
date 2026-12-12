# Canvas LED

A small, fast RGB lighting app for Windows. You place your LED strips, fans and devices on a canvas, pick an effect, and every LED takes the color under it. 

- **One exe, nothing to install.** Plain C, Win32 and GDI, with no framework or installer, on the C runtime that is part of Windows 10 and 11. The app itself is ~110 KB. The standalone exe (~15 MB) also carries a trimmed OpenRGB and the PawnIO driver setup ([details](#standalone-exe)).
- **Light on resources.**
  - Visible: about 6% of one core at 50 fps with a full layout.
  - Covered by other windows: about 1% (LED output keeps running).
  - Minimized or in the tray: under 1% (LED output keeps running).
  - About 20 MB of RAM.
- **Smooth.** A high-resolution waitable timer paces frames evenly at a frame rate you set (10–144 fps).
- **Hardware via [OpenRGB](https://openrgb.org).** OpenRGB is open source and already supports Razer, Corsair, Gigabyte, ARGB controllers, RAM and more. Canvas LED talks to its SDK server on `127.0.0.1:6742`.

## Setup in one click
Double-click **`setup.cmd`** and accept the one UAC prompt (only the install and OpenRGB steps run as admin). It needs the exe next to it, named `canvas-led.exe`. It checks this PC and fixes only what is missing:

- installs OpenRGB and the PawnIO driver: the standalone exe unpacks its own (and adds an OpenRGB service), with the small one they come through winget,
- adds a firewall rule that blocks OpenRGB from the network, so its SDK server can no longer be used from other PCs,
- closes SignalRGB, iCUE, Synapse and other RGB apps that fight over the same devices,
- restarts OpenRGB as one elevated SDK server (the OpenRGB service, if there is one),
- imports your SignalRGB layout if you have one and no `canvas-led.cfg` yet (needs Python),
- starts Canvas LED.

`setup.cmd -Probe` only reports what it would fix and changes nothing.

### Undo it
In PowerShell as administrator, remove the firewall rule:

```
Remove-NetFirewallRule -Name CanvasLED-OpenRGB
```

If the standalone exe added the OpenRGB service (it then runs from `Program Files\Canvas LED`; leave the service of an OpenRGB you installed yourself alone), remove that too and then delete the folder `Program Files\Canvas LED`:

```
sc.exe stop OpenRGB
sc.exe delete OpenRGB
```

PawnIO, and an OpenRGB that came through winget, are in Windows' list of installed apps.

## Use
1. Or by hand: install OpenRGB (`winget install OpenRGB.OpenRGB`) and close SignalRGB, iCUE and Synapse, which fight over the same USB devices. Run **only one** OpenRGB, with its SDK server on. If nothing is listening, Canvas LED starts the OpenRGB service when one is installed and stopped, waits while it is starting, and otherwise starts `OpenRGB.exe --server` itself.
2. From [Releases](https://github.com/nchaudhury/canvas-led/releases), download `canvas-led-lite.exe` (~110 KB) if you have OpenRGB, or `canvas-led.exe` (~15 MB) if you do not: it brings its own. Or [build it](#build). Then run it (`latest` is rebuilt on every push to main; each release ships a `SHA256SUMS.txt`, and `gh attestation verify canvas-led.exe --repo nchaudhury/canvas-led` proves the exe was built here from this source). Each OpenRGB zone appears as an item on the canvas.
3. Controls:

| Action | How |
|---|---|
| Select | Click it, or its row in the device list, where Up / Down then step through the devices. Where devices overlap, click again to reach the one underneath |
| Select several | `Ctrl`+click them, on the canvas or in the device list, or drag a box around them from an empty spot. Move, resize and hide then work on all of them at once and keep their arrangement; `Esc` deselects |
| Edit a device | Click it: its properties open at the bottom of the panel. Drag a number sideways, use the mouse wheel over it, or click it and type (`Enter` keeps it, `Tab` goes to the next, `Esc` cancels). X and Y are its place on the 320×200 canvas, W and H its size. The ✕ or `Esc` closes them |
| Make room in the panel | Click the **Effects**, **Effect settings** or **Devices** header to fold it. The panel scrolls, and what you folded stays folded after a restart |
| Widen the panel | Drag the small grip on its left edge. The canvas shrinks to make room, and the width stays after a restart |
| Find the real device | Click it on the canvas: it blinks blue 5 times while every other LED is off |
| Move | Drag, or click it on the canvas and use the arrow keys (hold Shift for steps of 10) |
| Snap to grid | Switch on **Snap to grid** under the canvas: dragging a device or its corner then moves in steps of 2 units, and the dots mark every 10. The arrow keys and the X, Y, W and H numbers still reach every unit. It stays on after a restart |
| Resize | Drag the selected item's bottom-right corner (width and height separately), or mouse wheel over an item |
| Hide | `H`, or switch off **Visible** in its properties. A hidden device leaves the canvas and its LEDs turn off; select it in the device list and switch it back on |
| Give a device its own static color | Select it and click the **Color** box in its properties, then pick one, or switch off **Follow effect**. Handy for LEDs that can only be on or off, which blink where an effect fades |
| Rotate | `R`, or pick the angle in its properties |
| Set ARGB strip length | `+` / `−`, also in its properties (stored in OpenRGB) |
| Pick an effect | Click a tile: Solid, Wave, Sweep, Breathe, Cycle, Comet, Ripple, Spin, Twinkle, Fire or Ocean Wave |
| Save a look for an effect | **Preset 1–4**, at the top of the effect settings. Each effect has its own four. All of its settings (not the frame rate, which is shared) save themselves into the selected preset as you change them, and the effect comes back with the preset you last used |
| Shape the effect | The sliders under Frame rate, such as the comet's **Size** and **Fade** ([all of them](#effects)) |
| Set the direction | **Direction**, 0–360° (0 is right, 90 is up), for Wave, Sweep, Comet, Fire and Ocean Wave. Drag it, or use the mouse wheel over it for 1° steps (hold Shift for 10°). Sweep can also run **One way**; Cycle, Ripple and Spin have **Reverse** |
| Move the center | **Center X** / **Center Y**, for Ripple and Spin |
| Freeze an effect | Drag **Speed** to 0: it stops where it is, also after a restart |
| Pick a color | Click a color swatch: drag in the square and hue bar, or click a preset |
| Undo | `Ctrl+Z` (placement and settings; strip length lives in OpenRGB and is not undone) |
| Save / load a layout | **Save** / **Load** above the canvas, or `Ctrl+S` / `Ctrl+O`. Save writes straight to the layout you have open; **Save as** (`Ctrl+Shift+S`) makes a new file |
| Start with Windows | Right-click the tray icon. Canvas LED then starts in the tray at sign-in |

What is on screen also saves itself to `canvas-led.cfg` next to the exe, along with which layout file is open. That is what comes back when you reopen the app or restart the PC. Opening the exe again while it is in the tray shows the running one.

**RAM and other SMBus devices** need OpenRGB running **as administrator** with the [PawnIO](https://pawnio.eu) driver installed. USB devices work without either.

To start OpenRGB as admin with Windows and without a UAC prompt, run the standalone exe with no OpenRGB installed: its first run adds an OpenRGB service (one UAC prompt). Or install the [OpenRGB MSI](https://openrgb.org), which adds one too. Canvas LED then waits for that service while it scans your devices (about 10 s), and starts it if it is stopped (one UAC prompt). With an OpenRGB in `Program Files\OpenRGB` but no service, Canvas LED launches it elevated itself, which costs one UAC prompt each time. It never starts a second copy beside the service.

If the status line adds "update OpenRGB (security)", your OpenRGB speaks an older SDK protocol (below 6) and predates the security fixes; update it.

## Effects
| Effect | Its own controls |
|---|---|
| Solid | |
| Wave | Length of one rainbow, Saturation, Direction, Two colors instead of the rainbow |
| Sweep | Blend (how soft the edge is), Direction, One way |
| Breathe | Minimum (how dim it gets), background color |
| Cycle | Saturation, Reverse |
| Comet | Size (the fully lit head), Fade (the tail), Direction, background color |
| Ripple | Spacing, Ring width, Center, Reverse |
| Spin | Saturation, Center, Reverse |
| Twinkle | Size, Density, background color |
| Fire | Width and Height of the flames, Direction |
| Ocean Wave | A comet whose pace surges and lingers: Size, Fade, Direction, background color |

## Import a SignalRGB layout
SignalRGB uses the same 320×200 canvas, so layouts carry over 1:1. That includes ARGB fan and strip components with their LED shapes and channel lengths. With OpenRGB running and Canvas LED closed:

```
python tools/import_signalrgb.py
```

## Build
```
winget install zig.zig
./build.ps1           # lean ~110 KB exe, released as canvas-led-lite.exe; uses an OpenRGB you installed
./build.ps1 -Bundle   # standalone ~15 MB exe, released as canvas-led.exe
```

### Standalone exe
`-Bundle` downloads pinned, checksummed OpenRGB 1.1 and PawnIO 2.2.0. It keeps only what `OpenRGB --server` loads (the GUI plugins, OpenGL and the DirectX shader compiler are dropped: 48.6 MB becomes 35 MB) and LZMS-compresses that into the exe (14.5 MB). On first run with no OpenRGB installed, Canvas LED asks once for admin. It then unpacks to `Program Files\Canvas LED\`, installs PawnIO if it is missing, and adds OpenRGB as a service that starts with Windows, so there is no prompt after that. An OpenRGB you installed yourself is still used first. Licenses: [THIRD-PARTY.md](THIRD-PARTY.md).

## Test without hardware
```
python tools/mock_openrgb.py 15     # fake OpenRGB server; asserts every packet the app sends
zig cc -target x86_64-windows-gnu tools/test_fx.c -o build/test_fx.exe -luser32 -lgdi32 -lws2_32 -lcomdlg32 -ladvapi32 -lshell32
build/test_fx.exe                   # effects, presets and how layout files store them (create build/ first)
./build.ps1 -Test; build/test_crt.exe   # the same tests, on the C runtime the exe has
python tools/check_exe.py canvas-led.exe   # every DLL it imports is one Windows only takes from System32
```

## How it works
Read [docs/PLAN.md](docs/PLAN.md) for the research notes and design.

**Effects** are pure functions `color = f(u, v, t)`. Every frame the app evaluates the effect once per LED, at that LED's canvas position, and sends one `UPDATELEDS` packet for each controller whose colors changed, all in a single `WSASend()`, plus a 1 s keepalive to every controller. RAM and GPU get about 30 fps, because their frames are many slow transfers on a bus that fan and sensor tools share.

**The on-screen preview** samples the same function and is skipped entirely while the window is minimized.

## License
MIT
