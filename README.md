<p align="center">
  <img src="docs/banner.webp" alt="Gravity Rush" width="100%">
</p>

<p align="center">
  <b>The PS Vita classic, running natively on Android phones and Windows PCs: no emulator.</b><br>
  60 fps · experimental 120 fps · widescreen · higher resolution · gyro · gamepad &amp; touch
</p>

<p align="center">
  <img alt="status" src="https://img.shields.io/badge/status-work%20in%20progress-orange">
  <img alt="platforms" src="https://img.shields.io/badge/platforms-Android%20arm64%20%7C%20Windows-blue">
  <img alt="license" src="https://img.shields.io/badge/license-GPL--2.0--or--later-green">
</p>

---

## What is this?

*Gravity Rush* (2012) is a PlayStation Vita game where you play Kat, who can shift gravity and fall in any direction.
This project makes that game run **directly on modern devices**, the way a game made for them would.

Normally, playing a Vita game on a phone means an **emulator**: a program that pretends to be a Vita and
translates the game's instructions while it runs. That costs a lot of performance.

This project does the translation **once, ahead of time**. The game's original machine code is converted into
regular C code, then compiled for your phone or PC like any other app. Around it sits a new layer written from
scratch that does the jobs the Vita's own system used to do: graphics, sound, controls, saving and loading.

The result is a normal Android app (or Windows program) that runs the original game's logic at full speed,
with improvements the Vita couldn't do.

## What you get

| | Original PS Vita | This port |
| :-- | :-- | :-- |
| Frame rate | 30 fps | **60 fps**, experimental **120 fps** |
| Screen | 960×544, 16:9 | Higher resolution, **widescreen** for modern phones (HUD placed at the edges) |
| Controls | Vita buttons, touch, gyro | Bluetooth/USB **gamepads**, on-screen **touch controls**, phone **gyro** |
| Graphics | Vita GPU | **Vulkan** (tested on Adreno 830 / Samsung Galaxy S25+, and NVIDIA on PC) |
| Saves | Vita memory card | In-app save slots, **import/export** saves, import from a real Vita or Vita3K |

## Status

Work in progress. Tested so far:

- ✅ Boots and plays through the early chapters on an S25+ and on Windows
- ✅ Steady 60 fps on the phone; 120 fps mode works
- ✅ Combat, projectiles and Kat's moves at the right speed at 60/120 fps
- ✅ Widescreen HUD, markers, comic-style cutscenes
- ✅ Launcher with settings, save slots, in-game menu
- 🔧 Being fixed: some see-through effects on Adreno GPUs, pop-in, stick feel at 120 fps
- ❔ Later chapters are untested: expect bugs

Detailed per-area notes live in `meta/*_status.md`.

## ⚠️ You must bring your own game

This repository contains **no game files, no game code, no shaders and no keys**, and no
pre-built APK is provided, since a built app contains code converted from the game.

To use it you need your **own legally obtained copy** of *Gravity Rush* (PCSA00011). Everything made from
the game (the converted code, translated shaders, function tables) is produced on your machine from your copy by
the tools here, and is never committed.

This is a fan project. It is not affiliated with, endorsed by, or sponsored by Sony Interactive Entertainment.
"PlayStation", "PS Vita" and "Gravity Rush" are trademarks of their owners. The banner is official promotional
artwork © Sony Interactive Entertainment, shown for identification only.

---

## How it works (for the curious)

```
 your game copy                    this repo                                result
 ──────────────                    ─────────                                ──────
 eboot.bin (ARMv7)  ──►  recomp/      ARMv7 → C (once, offline)   ──┐
 GXP shaders        ──►  shadertool/  SGX543 USSE → SPIR-V          ├──►  Android APK / grport.exe
                         runtime/     Vita system APIs, rewritten  ──┘
                         android/, desktop/   platform hosts
```

- **Static recompiler** (`recomp/`): disassembles the game's ARMv7/Thumb-2 code and emits C for every function,
  with jump tables resolved and the guest CPU state in a `GuestCtx`. Calls into the Vita OS become calls into the runtime.
- **Runtime** (`runtime/`): a from-scratch reimplementation of the Vita APIs the game imports:
  - `core`: kernel, threads, sync, memory, file I/O, savedata
  - `gxm`: the Vita's SceGxm graphics API, implemented on **Vulkan**
  - `media`: audio out, AAC/video decoding
  - `input`: buttons, sticks, touch, motion
- **Shader translator** (`shadertool/`): converts the game's GPU shaders (GXP, SGX543 USSE) to SPIR-V offline.
- **Frame-rate patches** (`tools/patches60.py`): the game's logic runs on a fixed 30 fps step. These verified binary
  patches change the step and rescale per-frame constants (movement, camera, projectiles, combos) so the game plays
  at the same speed at 60 and 120 fps.
- **Hosts**: `android/` (Java launcher + NDK native code, AAudio, gamepad/touch/gyro, PKG import and
  decryption of *your own* game package) and `desktop/` (SDL2, Windows).

## Building

### 1. Generate the game-derived parts (from your own dump)

1. Analyse `eboot.bin.elf` (Ghidra scripts in `meta/scripts/`, `tools/imports.py`) to produce `meta/functions.json`,
   `meta/jumptables.json`, `meta/imports*.json` (git-ignored). NID tables: `meta/db.yml`, `runtime/core/nid_*`.
2. `python recomp/main.py` (Python 3.11 + capstone; set `GR_ELF` to your ELF path) → `gen/*.c` (30 fps).
   For 60/120 fps: `python tools/patches60.py`, then
   `python recomp/main.py --patches meta/patches_60fps.json --stage 2 --out gen60s2` (or `patches_120fps.json` → `gen120`).
3. `python shadertool/scan.py <Gravite.psarc> <eboot.bin.elf>` then `python shadertool/build_all.py` → SPIR-V
   (needs glslang in `third_party/glslang`).

### 2. Desktop (Windows)

Requirements: CMake ≥ 3.20, Ninja, MinGW-w64 GCC (UCRT, e.g. WinLibs), Vulkan SDK/headers, SDL2 development files
(`third_party/SDL2-*`), volk and Vulkan-Headers under `third_party/`. Fetch the AAC decoder with
`powershell -ExecutionPolicy Bypass -File tools/fetch_aac.ps1`.

```
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build          # -DGR_MAX_JOBS / -DGR_MAX_GEN_JOBS if the generated code exhausts RAM
```

Run `grport.exe` with `GR_APP_ROOT` pointing at your `ux0/app/PCSA00011` folder.

### 3. Android

Requirements: Android SDK + NDK 27.0.12077973, CMake 3.31, JDK 21.

```
./build_android.ps1            # or: cd android && ./gradlew assembleDebug -Pabis=arm64-v8a
```

Install the APK, then import your game from the launcher (or push your data with `adb`, see `meta/android_build.md`,
which also lists the settings and debug switches).

The launcher offers a frame rate only when its game library is installed. Arm64
builds with driver support can use the System driver, import a trusted driver ZIP,
or fetch the pinned Turnip v27 R2 ZIP from GitHub. The choice applies on the next
Play and doesn't change the system driver or game saves.

### Tagged Android builds on GitHub

The workflow builds the `arm64-v8a` APK with stock 30 fps and patched 60 fps modes
on a GitHub-hosted runner when you push an `android-v*` tag. You can also run
**Android arm64 APK** manually from the Actions tab. It uploads only an encrypted APK.
On a public fork the encrypted
artifact is public; only the holder of the matching `age` identity can decrypt it.

1. Make a private input directory with these files at its root:

   ```text
   eboot.bin.elf           # decrypted PCSA00011 01.01 ELF from your own copy
   keys_private.h         # generated as described in meta/android_build.md §1.2
   debug.keystore         # keep and reuse this one for future APK updates
   meta/functions.json
   meta/jumptables.json
   ```

   Include `meta/imports.json` and `meta/imports_raw.json` if you generated them.
   The supported ELF contains all shaders. Keep `Gravite.psarc` out of the CI
   bundle; it is needed on the device, not by this workflow.

   To create the signing keystore once, run this inside the input directory:

   ```sh
   keytool -genkeypair -keystore debug.keystore -storetype PKCS12 \
     -storepass android -keypass android -alias androiddebugkey \
     -keyalg RSA -keysize 2048 -validity 10000 -dname 'CN=Android Debug'
   ```

2. Archive the directory contents with
   `tar -czf "$HOME/gr-inputs.tar.gz" -C /path/to/inputs .`.
   Store the archive privately and set the repository Actions secret
   `GR_ANDROID_INPUTS_URL` to a short-lived HTTPS download URL for it. Do not
   commit or attach the archive to a public release.
3. Run `age-keygen -o "$HOME/gr-android.agekey"` locally. Keep that identity file private
   and set the repository Actions variable `GR_ANDROID_APK_RECIPIENT` to its
   `age1...` public key. Enable Actions on the fork if prompted.
4. Tag the commit containing the workflow and push to your fork:

   ```sh
   git tag android-v0.2.0
   git push fork refs/tags/android-v0.2.0  # fork is the remote for your GitHub fork
   ```

5. Download and install after the run succeeds:

   ```sh
   gh run download RUN_ID -R OWNER/GRportStaticRecomp -n gravity-rush-arm64
   age -d -i "$HOME/gr-android.agekey" -o gravity-rush-arm64.apk gravity-rush-arm64.apk.age
   adb install -r gravity-rush-arm64.apk
   adb shell am start -n com.gravityport.app/.LauncherActivity
   ```

   Import your own PCSA00011 01.01 `.pkg` and license in the launcher. The build
   inputs archive does not replace the on-device import.

## Repository layout

| Folder | What's inside |
| :-- | :-- |
| `recomp/` | ARMv7 → C static recompiler |
| `runtime/` | Vita API reimplementation (`core`, `gxm`, `media`, `input`) |
| `shadertool/` | GXP → SPIR-V shader translator |
| `android/` | Android app (launcher, native host) |
| `desktop/` | Windows host (SDL2) |
| `tools/`, `meta/` | Analysis tooling, frame-rate patches, status notes |

## License

GPL-2.0-or-later (`LICENSE`). Android binaries are distributed under GPLv3 terms (Apache-2.0 NDK/AndroidX components).
Third-party components: `THIRD_PARTY_NOTICES.md`.
