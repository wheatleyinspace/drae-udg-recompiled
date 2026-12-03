# Danganronpa Another Episode: Ultra Despair Girls — Recompiled (Android ARM64)

Static x86-64 → ARM64 port of *Danganronpa Another Episode: Ultra Despair Girls* (`udg_recomp`) running natively on Android (`arm64-v8a`) without Wine or x86 emulation.

> **Disclaimer:** This repository contains **only** the reimplementation/HLE layer, Android wrapper, and build scripts. No original game assets, executables, or copyrighted files are included. You must supply your own legal copy of the game.

## Features
- **Graphics (D3D11 / DXGI → Vulkan):** Win64→AAPCS64 COM bridge (`out_game/src/dxvk_bridge.*`) over DXVK Native v2.5.3 + SDL2 Vulkan WSI, CPU BC1–BC5 texture decompression, and 16:9 aspect-preserving presentation.
- **Dual GPU Support (Adreno Turnip + Mali):** Automatically detects Adreno (`ro.hardware.vulkan == adreno`) and loads Mesa Turnip (`libvulkan_turnip.so`) via `libadrenotools` with `TU_DEBUG=noconform` (enabling Vulkan 1.3 even on Adreno 610), while Mali and other GPUs use the system Vulkan driver untouched.
- **Audio (WASAPI → SDL_Audio):** Native `IMMDeviceEnumerator` / `IAudioClient` / `IAudioRenderClient` shim (`out_game/src/wasapi_sdl.*`) outputting 48 kHz stereo PCM.
- **DualShock 4 / XInput + Mobile Controls (`DualShockOverlayView.java`):**
  - Floating left stick, 8-way D-Pad disc (simultaneous diagonal support for Truth Bullet selection), follow-anchor right camera stick, and **gyroscope aiming** (`Off` / `Aim-only` / `Always`).
  - Smart `AIM (L2)` (hold to release, or quick-tap to lock until `FIRE` release).
  - Built-in **HUD Layout & Sensitivity Editor (`CFG`)** with drag-to-move, per-button scaling, add/remove toggles, camera speed unlock (`ov_fast_norm_stick`), and `SharedPreferences` persistence.
  - Physical controller support via `SDL_GameController`.

## Dependencies
- **[pcrecomp](https://github.com/sp00nznet/pcrecomp)** — x64 CPU/SEH runtime (`runtime/recomp64_cpu`) and static recompiler lifter. Automatically fetched via CMake `FetchContent` if `PCRECOMP_SRC` (or `third_party/pcrecomp` submodule) is not provided.

## Repository Structure
- `out_game/` — Game-specific Win64 HLE, overrides (`hle64.c`, `overrides64.c`), DXVK bridge, WASAPI shim, and Android entry point (`main_android.c`).
- `android/` — Android Gradle project (`com.wheatleyinspace.draeudg`), `GameActivity`, `DualShockOverlayView`, and NDK `CMakeLists.txt`.
- `ports/recipes/` — Docker/NDK build recipes for DXVK Native (`build_dxvk_android.sh`) and the Android APK (`build_android_port.sh`).

## Building (Android)
1. Use [pcrecomp](https://github.com/sp00nznet/pcrecomp) to lift your legal game executable into `recomp_funcs_*.c`.
2. Build DXVK Native for Android using `ports/recipes/build_dxvk_android.sh`.
3. Build the APK via `ports/recipes/build_android_port.sh` inside the Android NDK/SDK environment (set `PCRECOMP_SRC` to use a local `pcrecomp` checkout, or let CMake fetch it automatically).
4. Place your game data on the device at `/sdcard/udg/`.
