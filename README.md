<p align="center">
  <img src="logo.png" width="128" alt="Feather logo" />
</p>

<h1 align="center">Feather</h1>

<p align="center">
  <strong>A Pixel-exact GPU rendering and performance optimization mod for Geometry Dash.</strong>
</p>

## Overview

**Feather** is a performance and rendering mod for Geometry Dash **2.2091+** (Geode **6.0.0+**). It offloads heavy level rendering, culling, particle batching, and bulk object transforms onto the GPU while also optimizing CPU bottlenecks, startup/level loading, and save closing, keeping **pixel-exact visuals on Exact** and **bit-exact stock physics**.

## Benchmarks

Measured uncapped at 1440p on Windows 64-bit (**NVIDIA GeForce GTX 1660 Ti**, GD 2.2091, Geode 6.2.0, full-level auto runs with live audio and particles). **Feather Exact** stays pixel-exact (**0 differing RGB pixels**) vs Stock GD.

|Level|Objects|Stock FPS|**Feather Exact**|**Feather Perf**|**Feather Potato**|Bismuth *(v1.1.1-alpha)*|
|-|-:|-:|-:|-:|-:|-:|
|**Peaceful** *(Bad Bit, 72%-82%)*\*|273k|0.9|**634.3** *(721x)*|**658.5** *(748x)*|**1,480.9** *(1,683x)*|325.7|
|**WHAT**|593k|197.2|**1,503.4** *(7.6x)*|**1,625.2** *(8.2x)*|**2,740.2** *(13.9x)*|470.3|
|**Blackfire Backfire** *(2.2 Shaders)*|196k|405.9|**966.6** *(2.4x)*|**1,272.4** *(3.1x)*|**1,830.0** *(4.5x)*|536.7|
|**Emerald Realm**|457k|472.6|**960.7** *(2.0x)*|**1,036.6** *(2.2x)*|**2,089.2** *(4.4x)*|353.3|
|**Heliopolis**\*|166k|499.7|**918.1** *(1.8x)*|**979.6** *(2.0x)*|**2,063.1** *(4.1x)*|486.3|

*\*Peaceful full-level averages: Stock **1,112.8 FPS**, Feather Exact <b>1,975.3 FPS</b>, Perf <b>2,019.9 FPS</b>, Potato <b>2,821.6 FPS</b>, Bismuth <b>778.4 FPS</b>. On large saves (\~200 MB), Feather also cuts game startup from <b>4.83 s -> 4.05 s</b> and game closing from <b>7.79 s -> 1.54 s</b> (5.0x faster).*

*\*This was on the older version of Heliopolis with more objects than the current one as I could not find an auto version for the newest one but the fps multiplier should be around the same.*

## Features

* **GPU Rendering \& Particle Batching:** Moves object culling, transforms, 2.2 effects (Scale, Area, Enter, Follow, Pulse, Alpha, Shaders), and particle batching onto the GPU (OpenGL 4.3+ on Windows, Metal on iOS/macOS, OpenGL ES 3.1+ on Android) with automatic **Auto Mode** calibration.
* **Pixel-Exact Visuals \& Bit-Exact Physics:** Verified at **0 differing RGB pixels** in **Exact** mode across 2.1 and 2.2 levels. Player physics, hitboxes, triggers, and collisions remain untouched on stock GD.
* **Graphics Quality Presets \& Named Custom Profiles:** Choose **Exact** (default), **Perf** (near-stock visuals at half shader resolution with **Trim Transparent Corners**), **Potato** (maximum FPS), or **Custom** (tune shader/world scale, Nearest/Bilinear upscaling, CAS sharpness, FXAA, **Trim Transparent Corners**, opt-in **Half-Res Additive Glow**, glow/particle stripping, and detail culling). Create, rename, import, and export multiple named Custom profiles, assign them via per-level overrides (click any custom profile or filter in Level Override to edit it directly), and toggle quick options from the Pause Menu popup.
* **Built-in Frame Extrapolation:** Visual smoothing for camera, layers, players, wave trail, and moving/rotating/scaling objects (plus GPU colors and opacity fades on Windows) between 240 Hz ticks. Automatically yields if MegaHack's Frame Extrapolation is active.
* **Visual Filters \& Filter Studio:** 8 built-in real-time post-processing filters (*Diff Glitch, Rainbow Wash, Chromatic Wave, Neon Edge, Thermal, Game Boy, Inverted, Noir*) with Gameplay Only mode, plus **Filter Studio** to create, edit, and share custom filters.
* **Faster Startup, Loading \& Closing (Windows):** Accelerates save loading and exit saving using `libdeflate` while keeping save files 100% compatible with stock GD, plus multithreaded level setup and a one-time startup shader prewarm on GD's loading screen to eliminate cold-compile freezes on first level entry.
* **Experimental Features:** Includes **Editor Speedup** (faster editor load/save/panning), **Trigger Overrides** (disable or make individual triggers instant, with automatic Safe Mode), and **Between-Tick Dirty Redraw** (Windows, boosts high-FPS Exact rendering above \~350 FPS when Frame Extrapolation is off by only redrawing moving particles, trails, and active effects).
* **In-Game Updater \& Debug Tools:** Checks GitHub Releases in-game (since Feather is not on the Geode Index), plus **Copy Diagnostics**, **Mini Stats HUD**, **Renderer Mode**, **Overdraw Heatmap**, and **Live Pixel Diff** under Debug Options.

<p align="center">
  <img src="docs/visual-filters.png" alt="Feather Visual Filters" />
</p>

## Platforms \& Compatibility

|Platform|Status|Backend|Requirements|
|-|-|-|-|
|**Windows**|Stable|OpenGL 4.3+ Compute|GD 2.2091+, Geode 6.0.0+, OpenGL 4.3+ GPU|
|**iOS**|Beta|Metal Compute + GLES 2.0|GD 2.2091+, Geode 6.0.0+, iOS 14+ (iPhone 6s / A9+)|
|**macOS**|Experimental|Metal Compute + OpenGL 2.1|GD 2.2091+, Geode 6.0.0+, macOS 11+ (Apple Silicon \& Intel)|
|**Android**|Super Duper Experimental|OpenGL ES 3.1+ Compute|GD 2.2091+, Geode 6.0.0+, Android 6+ (falls back to CPU if unsupported)|

* **Tested Compatible Mods:** MegaHack, Click Between Frames (CBF), and Practice Checkpoint Permanence (PCP).
* **Incompatible Mods:** Bismuth (`iliashdz.bismuth`).
* **Hardware Testing Note:** Feather was primarily tested on NVIDIA Windows hardware (GTX 1660 Ti) and an iPhone 15 Pro. AMD, Intel, older iPhones, macOS, and Android GPUs use standard OpenGL / Metal / GLES paths with automatic CPU fallback, though driver quirks on untested hardware are possible. If anything looks wrong or fails to activate, please open an issue with **Copy Diagnostics**!

## Installation

Feather is distributed via **GitHub Releases** (not the Geode Index).

1. Download the `.geode` file for your platform from the [Releases](../../releases) page.
2. Open Geometry Dash, go to **Geode -> Settings -> Install from File** (or drop it into `geode/mods/`), and restart the game.
3. Open **Geode -> Feather -> Settings** to customize presets, filters, or experimental features.

> **iOS Note:** If you see a Feather error on the first launch after installing or updating on iOS, close and restart Geometry Dash one more time and it should load normally.

## Bug Reports \& Support

* Found a bug or broken level? Open an issue using the templates on [Issues](../../issues) and paste your **Copy Diagnostics** output (`Geode -> Feather -> Settings -> Support -> Copy Diagnostics`).
* Donations are optional and greatly appreciated: [Support Feather on Ko-fi](https://ko-fi.com/nebula17529).

## Acknowledgements

Feather is an original mod inspired by Bismuth, built with a focus on pixel-exact stock visual and physics parity.

## License

Licensed under the **GNU General Public License v3.0**. See [LICENSE](LICENSE) for details.
