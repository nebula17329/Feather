# Feather

**Feather** is a GPU-accelerated rendering and performance optimization mod for Geometry Dash **2.2091+** (Geode **6.0.0+**). It offloads heavy level rendering, culling, particle batching, and bulk object transforms onto the GPU while optimizing CPU bottlenecks, loading, and save closing, keeping **pixel-exact visuals on Exact** and **bit-exact stock physics**.

---

Support Feather: [https://ko-fi.com/nebula17529](https://ko-fi.com/nebula17529)

---

## Highlights

* **Pixel-Exact Visual Parity & Bit-Exact Physics:** Verified at **0 differing RGB pixels** in **Exact** mode across 2.1 and 2.2 levels. Player physics, hitboxes, triggers, and collisions remain untouched on stock GD.
* **Graphics Quality Presets & Named Custom Profiles:** Choose **Exact** (default), **Perf** (half shader resolution + **Trim Transparent Corners**), **Potato**, or **Custom** (shader/world scale, Nearest/Bilinear upscaling, CAS sharpness, FXAA, **Trim Transparent Corners**, opt-in **Half-Res Additive Glow**, glow/particle stripping, and detail culling). Create, rename, import, and export named Custom profiles, assign and edit them directly from per-level overrides, or use the Pause Menu quick popup.
* **Built-in Frame Extrapolation:** Visual smoothing for camera, layers, players, wave trail, and moving/rotating/scaling objects (plus GPU colors and opacity fades on Windows) between 240 Hz ticks. Automatically yields to MegaHack if enabled.
* **Visual Filters & Filter Studio:** 8 built-in post-processing filters (*Diff Glitch, Rainbow Wash, Chromatic Wave, Neon Edge, Thermal, Game Boy, Inverted, Noir*) with Gameplay Only mode, plus **Filter Studio** to create and share custom filters.
* **Faster Startup, Loading & Closing (Windows):** Accelerates save loading and exit saving using `libdeflate` (100% compatible with stock GD saves), alongside multithreaded level setup and a one-time startup shader prewarm on GD's loading screen.
* **Experimental Tools:** Includes **Editor Speedup**, **Trigger Overrides** (with automatic Safe Mode), and **Between-Tick Dirty Redraw** (Windows, boosts high-FPS Exact rendering above ~350 FPS when Frame Extrapolation is off).
* **Cross-Platform & In-Game Updater:** Supports Windows (OpenGL 4.3+), iOS Beta (Metal), macOS Experimental (Metal Universal), and Android Super Duper Experimental (OpenGL ES 3.1+), with a built-in GitHub Releases update checker and **Copy Diagnostics** button under Support.

## Compatibility

* Tested with **MegaHack** (including Show Layout, Show Triggers, Show Hitboxes, and Frame Extrapolation), **Click Between Frames (CBF)**, and **Practice Checkpoint Permanence (PCP)**.
* Incompatible with **Bismuth** (`iliashdz.bismuth`).
* Primarily tested on NVIDIA Windows hardware and iPhone 15 Pro. AMD, Intel, older iPhones, macOS, and Android use standard OpenGL / Metal / GLES paths with automatic CPU fallback, though untested driver quirks are possible. Report any issues with **Copy Diagnostics**!
