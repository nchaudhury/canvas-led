# Canvas LED: research notes and plan

## What SignalRGB does (from its docs and open plugin repo)
- **Effects** are HTML pages drawn into a small canvas, about 320x200 in the docs example.
- **Devices** are rectangles on that canvas. Each one has an integer LED grid (`Size()`, `LedPositions()`) and a scale, and the user can move, resize and rotate it.
- **Sampling:** every frame a device plugin calls `device.color(x, y)` once per LED. This looks like a point sample of the canvas at the LED's transformed position.
- **Hardware:** per-device JS plugins write raw HID feature or output reports. RAM uses SMBus. ARGB channels have user-chosen LED counts.
- **Frame rate:** 30 ms by default (about 33 FPS).
- **Where the bloat comes from:** a Chromium/Qt shell that runs HTML effects, plus a plugin VM, cloud, store, game integrations and so on.

## What Canvas LED does instead
| Concern | SignalRGB | Canvas LED |
|---|---|---|
| UI | Embedded browser engine | Plain Win32 + GDI, software renderer into one DIB |
| Effects | HTML canvas pages | Analytic `color = f(u, v, t)` functions, evaluated only at LED positions |
| Hardware | Own JS plugin per device | The **OpenRGB SDK server** (TCP 6742). Open source, and supports Razer, Corsair, Gigabyte Fusion 2 and ARGB controllers |
| Size | Hundreds of MB | One exe of about 110 KB, on Windows' own C runtime |

**Why analytic effects:** device output never rasterizes a canvas. Each frame is one function call per LED, a few hundred evaluations, so CPU use is near zero when the window is minimized. The on-screen preview rasterizes the same function at quarter resolution, and only while the window is visible.

## OpenRGB wire protocol used (v4, little-endian, 16-byte `ORGB` header)
1. Connect, then send `40 REQUEST_PROTOCOL_VERSION`. Use min(4, server version).
2. `50 SET_CLIENT_NAME`, then `0 REQUEST_CONTROLLER_COUNT`.
3. `1 REQUEST_CONTROLLER_DATA` for each controller: parse the zones (name, type, count, matrix map) and the LED/color counts.
4. `1100 SETCUSTOMMODE`, plus `1101 UPDATEMODE` with the parsed "Direct" mode. OpenRGB 0.9 does not apply SETCUSTOMMODE by itself.
   - Razer's ARGB controller (1532:0F1F) is first put in software mode with one HID report sent straight to it. OpenRGB 1.1 leaves it in hardware mode after a power cycle, where channels can stay dark or frozen ([OpenRGB #6044](https://gitlab.com/CalcProgrammer1/OpenRGB/-/work_items/6044)).
5. Each frame: one `1050 UPDATELEDS` packet for each controller whose colors changed, all in a single `WSASend()`. Once a second every controller gets one, changed or not (keepalive).
   - RAM and GPU (and anything else on I2C) get about 30 fps: each of their frames is many slow bus transfers, which cost OpenRGB most of its CPU time and hold up fan and sensor tools on the same bus.
6. `1000 RESIZEZONE` sets the LED count of an ARGB strip from the app. `100 DEVICE_LIST_UPDATED`, which the server sends unasked, also for what it finds while it still scans, triggers a re-enumeration. Other unsolicited packets are dropped.

## The bundled OpenRGB
The standalone exe installs its OpenRGB as a Windows service on first run (one admin prompt). The service starts with Windows, so later sign-ins need no prompt, and it keeps its settings in `Program Files`, where only admins can write.

## Model
- The canvas is 320 x 200 units, the same as SignalRGB, so layouts import 1:1.
- **Each OpenRGB zone is one canvas item**, so ARGB headers and motherboard zones move independently, as they do in SignalRGB. A zone can be split into **components** (fans, strips) that are chained on one ARGB channel. Each component has its own LED shape and placement and is stored as `shape` lines in the config.
- **LED grid per zone type:**
  - Linear zone: an n x 1 grid.
  - Matrix zone: the OpenRGB matrix map.
  - Single zone: 1 x 1.
- An item has a position, separate X and Y scales and a rotation in 90° steps.
- A device follows the effect, or shows its own static color (an `own` line in the config), which the effect's brightness does not touch.
- The layout is saved to `canvas-led.cfg` next to the exe, keyed by `device|location|zone`. A name the user gives a device is a `name` line; the key keeps the name OpenRGB reports, so renaming never loses a placement. Writes go to a temp file and are then renamed into place.

## Effects
Solid, Wave, Sweep, Breathe, Cycle, Comet, Ripple, Spin, Twinkle, Fire and Ocean Wave.

- Each effect has four presets, and comes back with the one last used. A preset holds speed (0 freezes the effect in place), brightness, two colors, rainbow, the direction in degrees, the center point, a switch (reverse, one way, two colors) and two more sliders, size and fade, whose meaning and range each effect sets in `FX_SIZE` and `FX_FADE`. The frame rate is shared.
- There is no save step: a change goes straight into the selected preset and is stored with the layout.
- Layouts from before presets set every preset of every effect, so they look the same after an upgrade.

## Performance rules
- Full repaints only on input. Animation ticks repaint just the canvas rectangle.
- Effect tiles are kept as pixels and redrawn only when a setting of that effect changes. Folded or scrolled-away cards draw nothing.
- Frames come from a high-resolution waitable timer on an absolute schedule, at the frame rate the user picks (10–144, default 60). Both the hardware output and the preview update every frame.
- No painting while minimized. While other windows cover the canvas (none of a 5x5 grid of points shows our window) the animation does not repaint either; a sliver that still shows refreshes a few times a second.
- The preview samples the effect every 4 px and interpolates. Effects that do not vary down the canvas compute one row and copy it.
- Name tags are rendered once into 8-bit masks and blended each frame, so animation frames run no GDI text.
- Built with `-O2`, for roughly half the drawing time of `-Os`. Code that does not run every frame is built small instead (`SMALL_BEGIN` / `SMALL_END` in `main.c`), which saves about 20 KB.
- The exe uses the C runtime that is part of Windows 10 and 11, through its API sets (`api-ms-win-crt-*`), instead of linking one in, which saves about 70 KB. `src/crt.c` adds the entry point and the few functions the API sets do not export. CI checks that every imported DLL is one Windows only takes from System32 (`tools/check_exe.py`), and that the lean exe stays under 120 KB.
- LEDs are computed and sent only by the frame clock, and drags repaint with it too, so a 1000 Hz mouse does not add work.
- The glow around LEDs is drawn four pixels at a time with SSE2.

## Panel
- Three cards that fold (Effects, Effect settings, Devices) scroll as one. Which are folded is a `closed` line in `canvas-led.cfg`, not in layout files. So are the `snap` line of the Snap to grid switch under the canvas and the `side` line of the panel's width, set by dragging its left edge.
- The bar under the canvas shows the mouse and key hints that apply to the current selection. Hints that do not fit are left out whole, last one first.
- The selection's properties sit below them in a card of their own, so opening one never moves the list under the pointer. X, Y, W and H act on the box around the selection, so they work on several devices too.
- `layout()` places everything, and runs before each full paint. Contents of a folded card go far off screen instead of being special-cased.

## Overlapping devices
- The canvas is painted in layers (shade, outlines, halos, LEDs, tags, selection), not device by device, so no device dims or hides another. The shade behind devices does not stack.
- The selected device's LEDs are drawn last with a dark rim, because LEDs at one spot always share a color.
- A name tag takes the first spot around its device that covers no other device or tag. With no free spot it shows on hover or selection only.
- A click picks the device with the nearest LED. Clicking the selected device again steps to the one underneath.
- Network I/O:
  - Connect and enumerate run on a short-lived thread.
  - The steady-state frame is a single non-allocating send.
- No heap allocation per frame.

## Out of scope (deliberately)
Game integrations, a plugin store, macros, cooling, monitoring, an HTML effect engine, and accounts.

## Testing
`tools/test_fx.c` includes `src/main.c` and checks the effects, their directions, the presets, how layout files store them, the panel, and which controllers each frame is sent to. `build.ps1 -Test` builds it on the same C runtime as the exe, and CI runs it with and without `-Ubsan`, which stops at undefined behavior.

`tools/mock_openrgb.py` is a fake OpenRGB server that serves keyboard, mouse, ARGB, motherboard and RAM controllers.

It asserts that every UPDATELEDS payload is well formed, that its color count matches the controller, and that it handles RESIZEZONE. It reports packets received and FPS, and fails if RAM gets more than 33 fps.
