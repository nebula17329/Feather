# v1.0.0

Full v1.0.0 release of **Feather** for Geometry Dash 2.2091+ with Geode 6.0.0+.

## Added

* **Cross-Platform Ports:**
  * **iOS (Beta):** Full Metal compute replay pipeline with GLES 2.0 draw submission, GLES 2.0 particle batching, RAM-aware Jetsam budgets for older 2 GB devices (iPhone 6s / A9+), Apple GPU AutoTuning, Visual Filters, Filter Studio, Potato presets, and Practice Checkpoint Permanence compatibility.
  * **macOS (Experimental):** Universal Apple Silicon (`arm64`) + Intel (`x86_64`) build sharing the Metal compute engine with macOS OpenGL 2.1 submission.
  * **Android (Super Duper Experimental):** Combined `arm64-v8a` + `armeabi-v7a` build with an OpenGL ES 3.1+ compute backend, dynamic entry-point loading, live compute smoke test, `/proc/meminfo` RAM budgeting, and automatic CPU fallback on unsupported drivers.
* **Graphics Quality Presets, Named Custom Profiles & Per-Level Overrides:** Replaced old toggles with **Exact**, **Perf** (half shader resolution + **Trim Transparent Corners**), **Potato**, and **Custom** (shader/world scale, Nearest/Bilinear upscaling, CAS sharpness, FXAA, **Trim Transparent Corners**, opt-in **Half-Res Additive Glow**, glow/particle stripping, and detail culling) in a scrollable **Advanced Graphics** popup. Supports multiple named Custom profiles with file Import/Export, clickable custom profiles and filters in Create/Online per-level overrides (with live refresh), and a Pause Menu quick popup.
* **Built-in Frame Extrapolation:** Visual-only extrapolation covering camera, layers, players, wave trail, and moving/rotating/scaling objects (plus GPU colors, rotations, and opacity fades on Windows), with automatic MegaHack yield detection.
* **Filter Studio & Visual Filter Updates:** Create, preview, edit, import, and export custom post-processing filters; renamed *Acid Rainbow* to *Rainbow Wash* and added **Gameplay Only** mode.
* **Experimental Tools:** Added **Editor Speedup**, **Trigger Overrides** (with automatic Safe Mode), **Between-Tick Dirty Redraw** (Windows, boosts high-FPS Exact rendering above ~350 FPS when Frame Extrapolation is off), **Overdraw Heatmap** (scaled up to `256x+`), and standalone **Fix GD Render Bugs**.
* **In-Game GitHub Releases Updater & Support Tools:** Built-in update checker against GitHub Releases (with verified atomic `.geode` replacement), **Copy Diagnostics**, and Geode **Support** info.

## Improved

* **Much Faster Level Loading & Zero Cold-Compile Freeze:** Consolidated Win64 compute shaders into canonical tiers with a one-time startup shader prewarm on GD's loading screen and overlapped async compilation with packing/overdraw analysis, cutting worst-frame cold load stalls by up to 97% on heavy 2.2 levels.
* **Faster Game Closing (Windows):** Added verified literal-DEFLATE encoding for incompressible Base64 saves and overlapped backup staging, cutting large-save exit times by up to 57% while staying 100% compatible with stock GD saves.
* **Auto Mode Calibration:** Added automatic per-hardware CPU/GPU timing calibration on Windows with background-load rejection so Auto Mode adapts cleanly across different PCs.
* **Expanded 2.2 Coverage & Early-Z Overdraw Pass:** Added GPU replay coverage for Mirror Portals, stacked Area/Enter triggers, and a compact L1-cached Early-Z opaque blocker pass with zoom-invariant viewport-clipped coverage, plus 8-vertex tight convex sprite hulls for `Perf` / `Potato` / `Custom`.

## Fixed

* **Mod Compatibility:** Added automatic CPU fallback for **Show Layout** and **Force Visibility** (MegaHack, Eclipse, QoLMod) with zero FPS overhead when inactive, plus full **Practice Checkpoint Permanence** and **Click Between Frames** compatibility.
* **Exit & Teardown Stability:** Cancelled pending updater network tasks on exit and hardened checkpoint, reset, and shader teardown paths across all platforms.

# v0.3.0

Major performance, level-loading, Practice parity, and visual-effects update for Geometry Dash 2.2091+ (Windows) with Geode 6.0.0+.

## Added

* **Visual Filters:** Live OpenGL post-processing filters (`Diff Glitch`, `Acid Rainbow`, `Chromatic Wave`, `Neon Edge`, `Thermal`, `Game Boy`, `Inverted`, `Noir`) with a live `Filter Intensity` slider (`0–100%`, locked when Feather or Visual Filters are off) and zero overhead when set to `Off`.
* **Mini Stats HUD (Debug):** Compact bottom-left overlay showing active `GPU | <coverage>% (<count>)` or `CPU` mode and any active Visual Filter.
* **Better Visuals (Experimental):** Upgraded from *Better Performance* with double-precision high-X pivot rotation (fixing vanilla GD's high-X rotation drift) and setup-baked gradient atlas seam alignment alongside extra GPU replay coverage.

## Improved

* **Much Faster 2.2 Shader & Draw Path:** Eliminated synchronous OpenGL `glGet*` state query stalls in `ShaderLayer::visit()` and draw-time compute setup, added compact anchor/representative routes with prefetching, journal-to-bounds Move coalescing, in-place flat-atlas order checks, and X-section indexed tile selection — pushing `Blackfire Backfire` to **611–646 FPS** (`~2×` Stock), `Sawdust` to **726–758 FPS**, `Backbeat Revenge` to **745–775 FPS**, and cutting CPU draw work on `WHAT` by **31%**.
* **Faster Level Loading, Startup & Saves:** Parallelized level string splitting, object creation, and renderer setup with SIMD parsing, `libdeflate` decompression, and atomic save writing.
* **Faster Hitboxes & Native Area Updates:** Optimized `Show Hitboxes` polygon rendering (`CCDrawNode`) and native CPU Area / Area Tint updates.
* **Expanded 2.2 GPU Replay Coverage:** Extended exact GPU replay to Area Rotate, detail-blend composites, and additional Area Tint combinations (`Blackfire 83.7%`, `Sawdust 87.6%`, `Backbeat 83.4%`, `WHAT 98.5%`).

## Fixed

* **2.2 Practice Mode Checkpoint Parity:** Fixed five vanilla GD 2.2091 reset/restore parity bugs affecting 2.2 Area Fade, Area Scale/Rotate, black/glow opacity state, 3-decimal scale rounding, and Scale vs Area Scale offset restoration (verified `0` differing RGB pixels across in-process and detached Practice scans on `Sawdust` and `Future Funk`).
* **Auto-Checkpoints & Settings Polish:** Fixed Practice Mode auto-checkpoint handling and organized mod settings into **General**, **Visual Filters**, **Experimental**, and **Debug**.

# v0.2.0

Major 2.2 GPU coverage, performance, and stability update for Geometry Dash 2.2091+ (Windows) with Geode 6.0.0+.

## Added

* **Optimization Mode (`Auto` / `CPU` / `GPU`):** `Auto` automatically chooses GPU replay or CPU-only optimization based on your GPU and level density (avoiding GPU overhead on sparse levels and software rasterizers). `CPU` keeps native rendering with Feather's CPU optimizations, and `GPU` forces compatible GPU replay.
* **Better Performance (Experimental):** Optional toggle that replays additional edge-case decoration effects with the same shader precision as default mode, trading minor alignment/blending differences for extra FPS on heavy 2.2 levels.
* **Expanded 2.2 GPU Coverage:** Added GPU replay and section detachment for classic Enter effects (`22–28`, `56–59`, `1915`), direct Area Scale journaling, Area Edit / polar Move angle variance, Relative Rotation Scale, shaded details with Enter Tint, shader-pass ordinary edge fade & Area Tint glows, and additional rotating/synced Enhanced animations.
* **Enabled by Default & Grouped Settings:** Feather is now enabled by default with clean **General**, **Experimental**, and **Debug** sections in Geode settings.
* **Bismuth Incompatibility Declaration:** Public release builds declare `iliashdz.bismuth` as incompatible in Geode so both renderers cannot load simultaneously and conflict.

## Improved

* **Much Faster 2.2 & Mega-Object Performance:** Per-tile active-combo evaluation, bounded Area Move tile culling, dirty-page palette & batched GPU HSV compute, direct native draws for native-only atlas visits, and coherent persistent-mapped ring streaming for particles.
* **Huge Update & Draw Overhead Fixes:** Fixed a `getColorAction` leak that created unused color actions every tick, bypassed empty particle barriers, and eliminated redundant OpenGL state queries in shader passes.
* **2.2 Shader & Level Gains:** `Khorne` rose to **861.6 FPS** (`4.2×` Stock), `Sawdust` reached **733 FPS** (`+57%`), `Blackfire Backfire` reached **531.5 FPS** strict / **564.6 FPS** Better Performance (`+53–63%`), `Backbeat Revenge` now activates in Auto and beats Stock, and `WHAT` runs at **564.5 FPS** (`3.2×` Stock) — all at `0` differing pixels.

## Fixed

* **2.2 ShaderLayer Parity:** Fixed remaining 2.2 shader-pass visual differences on `Blackfire Backfire`, `Backbeat Revenge`, and `Sawdust` (now verified `0` differing RGB pixels across every frame).
* **Practice Mode Checkpoint Restores:** Fixed background and spinning-decoration desyncs after restoring Practice Mode checkpoints (verified across repeated rewinds on `Future Funk` and `Backbeat Revenge`).
* **Edge-Case Object Parity:** Fixed locked keyhole color inserts (`ID 1276`), eased-Move glow composites (`Future Funk`), and oblique black decoration affines (`Khorne`).

# v0.1.0

First beta release of **Feather** for Geometry Dash 2.2091+ (Windows) with Geode 6.0.0+.

## Added

* **GPU-Driven Rendering Pipeline:** Moves object culling and rendering onto the GPU (OpenGL 4.3+), skipping offscreen sections and combining batches into far fewer draw calls.
* **Full 2.1 \& 2.2 Visual Parity:** Preserves exact draw order, blending, colours, HSV \& Pulse effects, glow \& detail layers, text objects, and camera-locked UI, verified at 0 differing pixels vs. stock GD on quite a few levels.
* **2.2 Effects \& Shaders:** Full GPU support inside 2.2 shader passes, plus GPU handling for **Scale, Area** (Move, Rotate, Scale, Fade, Tint), **Enter** (stacked Move, Rotate, Scale, Fade, Tint), and **Follow / Keyframe / Rotate** groups.
* **Decoupled Gameplay Rendering:** Renders gameplay visuals (solids, slopes, spikes, saws, portals, pads, orbs, coins, pickups, and breakables) on the GPU while leaving hitboxes, collision, and player physics 100% untouched.
* **GPU Particle Batching:** Combines compatible particle draw calls in exact draw order while keeping particle movement and RNG identical to stock.
* **Faster Movement \& Rotation:** Accelerates group movement and rotation math on the CPU while staying bit-for-bit identical to vanilla GD.
* **Multithreaded Level Loading:** Uses multiple CPU threads during level setup and caches compiled shaders so large levels load faster.
* **Full Gameplay Lifecycle Support:** Verified across pause/resume, manual restarts, automatic retries, practice checkpoints, and switching levels with zero memory or GPU leaks.
* **Live Pixel Diff (Debug):** Optional debug toggle that highlights any visual differences between stock GD and Feather amplified 8x in real time.

