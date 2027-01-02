# OpenGP beta

A test build on top of OpenGP 1.1.4 bundling major performance and responsiveness improvements across the whole runtime, renderer, audio engine, disc loader, networking, and installer. Because so many parts changed at once, we are testing it on beta first before bringing it to the main release.

If you download it from this page instead of through the launcher, unpack it into a new folder so your own OpenGP and saves stay untouched.

## What's new in 1.1.4.1

- **Faster GPU rendering & macOS startup:** Specialized fast TEV shaders and compact vertex uploads for common draw states, plus precompiled Metal shaders (`.metallib`) on macOS so cold launches skip runtime shader compilation.
- **Faster graphics pipeline ([#14](https://github.com/OpenGP-dev/OpenGP/issues/14), [#16](https://github.com/OpenGP-dev/OpenGP/issues/16)):** Lock-free GX FIFO ring buffer, 4-wide SIMD vertex transforms and culling, and faster texture decoding.
- **Faster loading screens ([#17](https://github.com/OpenGP-dev/OpenGP/issues/17)):** Native zlib `.tpl` decompression and O(1) disc filesystem (FST) path lookup.
- **Faster game CPU, hardware & boot:** Inlined PowerPC hot ops, faster exception/threading/timer/MMIO paths, and faster native disc boot.
- **Faster disc loading:** Zero-copy memory-mapped ISO reading, parallel CHD preloading, an LRU CHD hunk cache, and hardware-accelerated SHA-1.
- **Faster audio mixing:** Bit-exact fast AX DSP mixing, bulk ARAM DMA, cached audio device handling, and buffered WAV recording.
- **Lower CPU use & snappier background work:** Adaptive main-loop pacing when idle, faster input polling, faster webcam/JPEG/PNG/Shift-JIS/ghost handling, non-blocking online request batching, event-driven Link cabinet discovery, cached Mario Card folders, and buffered EXI backup RAM.
- **Faster game installs & updates:** Faster recompiler code generation/disassembly and hardware-accelerated SHA-256 in the installer.

## To test

- **Graphics parity (GP 1 & GP 2):** Race several courses (including foggy, night, and busy tracks), take a camera photo, and watch attract demos.
  - **Check for:** Wrong colours, missing or flickering karts, shadows, fog, transparency, UI elements, or photo screens.
- **macOS cold startup & Metal shaders:** Launch GP 1 and GP 2 from cold start on Apple Silicon.
  - **Check for:** Faster startup, no shader errors in the console, and identical visuals to 1.1.4.
- **Loading screens & ISO/CHD startup:** Boot both ISO and CHD images and load into cups, courses, and Time Attack.
  - **Check for:** Faster boot and course transitions, with no corrupt textures, missing assets, or hangs.
- **Audio quality & sync:** Play races, menus, music, and sound effects (and test WAV dumping if you use it).
  - **Check for:** Crackles, pitch/volume differences, dropouts, or desync.
- **Slow PC mode:** If you use **Slow PC mode** (Escape > **Video**), race with it on and off on GP 1 and GP 2.
  - **Check for:** Proper pacing without broken frames, wrong shadows/photos, or hangs.
- **Linked cabinets & online Time Attack:** Link two or more cabinets (local or LAN) and play Time Attack with online ranking & ghosts enabled.
  - **Check for:** Reliable cabinet discovery, smooth linked races without disconnects or desyncs, and Time Attack times/ghosts saving and submitting cleanly.
- **Mario Cards & in-game menu:** Create, switch, and save Mario Cards, and open/close the Escape menu during races.
  - **Check for:** Card list updates cleanly, card saves and cabinet settings persist after closing the game, and no menu stutter or clipping issues.

## Reporting issues

When reporting a bug or confirming how this build runs, please include:

- Your PC specs (processor, graphics card, and operating system) and the version shown in the launcher (`1.1.4.1 beta`).
- `user/hang-report.txt` or `user/crash-report.txt` if the game stops responding or crashes.
- If you spot a visual or loading regression, try reproducing it with these diagnostic environment variables and mention whether any of them makes the issue go away:
  - `OPENGP_TEV_UBERSHADER=1` — forces the general 16-stage TEV shader instead of the specialized fast shaders.
  - `OPENGP_METAL_MSL=1` — compiles Metal shaders from MSL at runtime instead of using the precompiled `.metallib` (macOS).
  - `OPENGP_NO_ZLIB_HLE=1` — disables native zlib decompression and runs the game's original PowerPC decompressor.
