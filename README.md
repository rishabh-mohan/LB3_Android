# LEGO Batman 3: Beyond Gotham for Android

A clean-room ARM64 Android static-recompilation port of the PC (Steam Direct3D 9) version of LEGO Batman 3: Beyond Gotham. You supply the binaries and archives from your own Steam copy, lift them to C11 with `recomp32`, and build an ARM64 Android APK with Gradle.

Credit goes to **Toby** for pioneering static x86-to-C LEGO recompilation on Android in [LBM_Android](https://github.com/ttom795/LBM_Android), which inspired this project. All recompiler, VM, Win32, audio, and D3D9 bridge code in this repository was written from scratch under the MIT license.

This repository contains no game executables, game assets, generated lifted code, or proprietary GPU driver blobs.

## Architecture

- `recomp32/`: Python x86-32 static recompiler built on Capstone and pefile. Lifts `LEGOBatman3.exe`, `d3dx9_43.dll`, and `D3DCompiler_43.dll` (104,291 functions across 353 C11 files with 0 unhandled opcodes) into `generated/`. Also holds `d3d9_idl_gen.py`, which generates the 32-bit-to-64-bit D3D9 COM thunks in `gfx/d3d9_gen.cpp`.
- `vm/`: 32-bit guest address-space arena, PE32 loader, indirect-call dispatcher, `setjmp` emulation, x87 math helpers, Perf/Eco frame pacing, and 62 native ARM64 NEON, CRT, and Vorbis overrides (`vm/native_accel.c`).
- `win32/`: Win32 filesystem, threading, synchronization, registry, CRT, DirectInput/XInput, XAudio2 mixer, SDL2 host loop, and a loose-file mod VFS (`win32/kernel_fs.c`).
- `gfx/`: D3D9 COM proxy bridging 32-bit guest calls to 64-bit `dxvk-native` over Vulkan 1.1, BC1/BC2/BC3 texture decoding, universal Vulkan driver loader (`gfx/vk_loader.c`), and a single-draw-call virtual gamepad and FPS HUD (`gfx/virtual_pad.cpp`).
- `android/`: Gradle project (`com.rishabh.lb3`) targeting `arm64-v8a` on Android 9 (API 28) and newer, bundling SDL2 2.30.9, `dxvk-native`, `libadrenotools`, and MIT-licensed Mesa Turnip.
- `tests/`: Automated x86-32 instruction semantics and NDK ARM64 cross-compile checks (`tests/test_x86_ops.py`).

## Prerequisites

- Android device with an ARM64 CPU, Android 9 (API 28) or newer, Vulkan 1.1 support, at least 4 GB of RAM, and roughly 9.5 GB of free storage for PC game files.
- Your own legally purchased Steam PC copy of LEGO Batman 3: Beyond Gotham (`LEGOBatman3.exe`, `GAME.DAT`, `GAME0.DAT`, `GAME1.DAT`, `GAME2.DAT`, `__DISC__`, and optional `DLC*.DAT*` files), plus 32-bit `d3dx9_43.dll` and `D3DCompiler_43.dll` from the DirectX June 2010 Redistributable.
- Build host tools: Python 3.10 or newer (`capstone` and `pefile`), JDK 17, Android SDK Platform 34, Build-Tools 34, CMake 3.22.1, and Android NDK 27.1.12297006.

## Build from source

1. Install the Python dependencies:

   ```sh
   pip install capstone pefile
   ```

2. Place `LEGOBatman3.exe`, `d3dx9_43.dll`, and `D3DCompiler_43.dll` in `game_bins/` at the repository root.

3. Lift the three binaries into `generated/`:

   ```sh
   python recomp32/run_lift.py --bins game_bins --out generated
   ```

4. Set `JAVA_HOME` to JDK 17 and `ANDROID_HOME` (or `sdk.dir` in `android/local.properties`) to your Android SDK path, then build either flavor:

   ```sh
   cd android
   ./gradlew assemblePerfDebug
   ./gradlew assembleEcoDebug
   ```

   On Windows PowerShell, run `.\gradlew.bat assemblePerfDebug` or `.\gradlew.bat assembleEcoDebug`.

   - `perf`: Uncapped target FPS with highest supported display refresh rate.
   - `eco`: 30 FPS default cap with 60 Hz display pacing and lower thermal draw.

   Built APKs appear under `android/app/build/outputs/apk/perf/debug/` and `android/app/build/outputs/apk/eco/debug/`.

## Install on Android

1. Install the APK on your device (`adb install -r app-perf-debug.apk` or `app-eco-debug.apk`).
2. Launch the app once so Android creates `Android/data/com.rishabh.lb3/files/game/` and `Android/data/com.rishabh.lb3/files/save/`.
3. Copy `LEGOBatman3.exe`, `d3dx9_43.dll`, `D3DCompiler_43.dll`, `GAME.DAT`, `GAME0.DAT`, `GAME1.DAT`, `GAME2.DAT`, `__DISC__`, and any owned `DLC*.DAT*` archives into `Android/data/com.rishabh.lb3/files/game/`.
4. Launch the game. The first boot compiles shaders into the cache; later launches start faster.

## Controls and runtime configuration

Bluetooth and USB gamepads work automatically and hide the on-screen touch overlay until you tap the screen. On touchscreens, the left half acts as the left stick and dragging empty space on the right half rotates the camera.

- Double-tap the top-center bar to turn the live FPS counter on or off.
- Hold Back and Start for 0.8 seconds (touch or gamepad) to cycle touch overlay opacity (`100%`, `65%`, `35%`, hidden) and save to `save/touch.cfg`.

Optional files in `Android/data/com.rishabh.lb3/files/save/`:

| File | Effect |
| :--- | :--- |
| `fps_cap.txt` | Integer FPS cap override (`0` for uncapped, `1` to `240`). |
| `vk_driver.txt` | `auto` (default), `stock` (system `libvulkan.so`), or `turnip` (bundled MIT Mesa Turnip on Adreno 6xx/7xx). |
| `use_stock_vk.txt` | Presence forces the system `libvulkan.so` driver. |
| `tu_debug.txt` | Value forwarded to `TU_DEBUG` when Mesa Turnip is active. |
| `gpu_vendor.txt` | Optional desktop GPU vendor override (`keep`, `intel`, `nvidia`, or `amd`). |
| `touch.cfg` | Persisted `opacity_idx` (`0` to `3`) and `show_fps` (`0` or `1`). |
| `dxvk.conf` / `dxvk_eco.conf` | Auto-seeded DXVK settings for `perf` and `eco` flavors. |
| `mods/<path>` | Loose-file mod overrides loaded ahead of packed `.DAT` archives without unpacking. |

## Verification

Run the x86-32 recompiler verification suite with a host `gcc` compiler installed:

```sh
python tests/test_x86_ops.py
```

When `generated/` and an Android NDK toolchain (`ANDROID_NDK_HOME` or `ANDROID_HOME`) are present, the script also checks zero unhandled opcodes and cross-compiles sampled generated shards with ARM64 NDK Clang.

## Credits and licenses

- **Toby** for [LBM_Android](https://github.com/ttom795/LBM_Android), which pioneered static x86-to-C recompilation of PC LEGO games on Android and inspired this project.
- See [CREDITS.md](CREDITS.md), [LICENSE](LICENSE), and [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md) for full attribution and open-source license texts.
