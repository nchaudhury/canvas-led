# Canvas LED: lightweight RGB lighting for Windows

A small, fast, free RGB lighting app for Windows, built on OpenRGB. Place your fans, strips and devices on a canvas, pick an effect, and every LED takes the color under it. A lightweight alternative to SignalRGB and iCUE.

![Canvas LED on Windows: fans, LED strips, RAM and a keyboard on a canvas, lit by the rainbow Wave effect](https://raw.githubusercontent.com/wiki/nchaudhury/canvas-led/images/main-window.png)

## Get started

1. Close SignalRGB, iCUE, Synapse and other RGB apps. [They fight over the same devices](https://github.com/nchaudhury/canvas-led/wiki/Hardware-and-OpenRGB#one-app-at-a-time).
2. Download `canvas-led.exe` from [Releases](https://github.com/nchaudhury/canvas-led/releases) into a folder of its own and run it. If you have no OpenRGB, it sets one up and asks for admin once.
3. Drag each device to where it sits in your PC and pick an effect. Everything saves itself.

Already have OpenRGB? `canvas-led-lite.exe` is the same app without it, at about 110 KB instead of 15 MB.

## Why Canvas LED

- **Tiny.** One exe in plain C. No installer, framework or browser engine.
- **Light.** About 6% of one CPU core with the window open, under 1% in the tray, and about 20 MB of RAM.
- **Works with a lot of hardware.** [OpenRGB](https://openrgb.org) drives the devices: Razer, Corsair, Gigabyte, ARGB strips and fans, RAM and more.
- **Focused.** 11 effects with four presets each. No accounts, store or game integrations.

## Learn more

| I want to… | Wiki page |
|---|---|
| Install, update or remove it | [Installation and Setup](https://github.com/nchaudhury/canvas-led/wiki/Installation-and-Setup) |
| Move, resize, rename, hide or color devices | [Using the Canvas](https://github.com/nchaudhury/canvas-led/wiki/Using-the-Canvas) |
| Tune an effect | [Effects](https://github.com/nchaudhury/canvas-led/wiki/Effects) |
| Check my hardware | [Hardware and OpenRGB](https://github.com/nchaudhury/canvas-led/wiki/Hardware-and-OpenRGB) |
| Bring my SignalRGB layout | [Importing from SignalRGB](https://github.com/nchaudhury/canvas-led/wiki/Importing-from-SignalRGB) |
| Fix a problem | [Troubleshooting](https://github.com/nchaudhury/canvas-led/wiki/Troubleshooting) |
| Know how it works | [How It Works](https://github.com/nchaudhury/canvas-led/wiki/How-It-Works), [design notes](https://github.com/nchaudhury/canvas-led/blob/main/docs/PLAN.md) |

## Build

```
winget install zig.zig
./build.ps1           # about 110 KB, uses an OpenRGB you installed
./build.ps1 -Bundle   # about 15 MB, with OpenRGB inside
```

Tests and releases: [Building from Source](https://github.com/nchaudhury/canvas-led/wiki/Building-from-Source).

## License

MIT. The standalone exe also carries OpenRGB and other software under [their own licenses](https://github.com/nchaudhury/canvas-led/blob/main/THIRD-PARTY.md).
