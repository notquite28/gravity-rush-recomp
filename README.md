# Gravity Rush static recompilation for Android and Windows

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

## What's different from upstream?

[The original port](https://github.com/h5nlol/GRportStaticRecomp) already provided the static recompiler, Vulkan renderer, shader translator, Android PKG importer, Windows host, and experimental 60/120 fps patches. This fork adds:

- **Android frame-rate selection.** The standard APK packages distinct stock 30 fps and stage-2 60 fps binaries. The bootstrap builds both rates into one cached module with one shader cache. Choose the rate before Play; no mid-game switching.
- **Custom Adreno Vulkan drivers.** Use the System driver, import a trusted driver ZIP, or fetch the pinned Turnip v27 R2 directly from the ARM64 launcher. The choice applies to the next game launch. Logs identify the actual Vulkan driver, and pipeline caches from incompatible drivers are ignored.
- **Gameplay and rendering fixes.** The 60 fps patch preserves the airborne sideways damping needed to reach the first cutscene's next gravity volume. The renderer fixes the translucent duplicate viewport caused by a Vita 4× multisample target.
- **Offline, key-free Android bootstrap.** Import an owned, already-decrypted dump and build game code and shaders on the phone. The APK includes neither the key-bearing importer nor precompiled game output. The preparation screen shows the current step plus completed function, source-file, and shader counts as those totals become available.
- **Self-contained game-code discovery.** The bootstrap resolves bounded jump tables from the ELF, caps the instruction decoder cache, and finds shader data without needing Ghidra sidecars or an extracted asset archive during the build.
- **Private Android build and verification.** ARM64 CI verifies that the standard APK includes real, distinct frame-rate builds, then encrypts the APK and any diagnostics before uploading them as artifacts. The fork also adds reproducible build instructions and device test notes in [BUILD.md](BUILD.md) and [PROGRESS.md](PROGRESS.md).

## Status

- The standard Android build packages distinct stock 30 fps and patched 60 fps libraries. The Retroid Pocket 6 passed the opening cutscene at 60 fps after the timing fix; heavier scenes still drop below 60 fps.
- The separate ARM64 bootstrap imports a decrypted dump and builds both rates offline. After the initial build, select 30 or 60 fps before Play; both use the same cached module and shaders. See [PROGRESS.md](PROGRESS.md) for device test coverage.
- 120 fps remains experimental and is not in either current dual-rate Android build.

See [PROGRESS.md](PROGRESS.md) for test results, known limits, and outstanding work.

## Game inputs and distribution

Use your own legally obtained copy of *Gravity Rush*, PCSA00011 version 01.01. This repository does not ship the game dump, license, private key header, recompiled game code, or translated game shaders.

The standard Android APK includes game-derived code, shaders, and its key-bearing PKG importer. The key-free bootstrap uses a decrypted ZIP and includes neither that importer nor game-derived output. [BUILD.md](BUILD.md) lists the inputs and output boundaries. GitHub Actions builds signed bootstrap release candidates without game inputs and keeps the binaries encrypted while toolchain redistribution is under review.

This is an unofficial fan project. PlayStation, PS Vita, and Gravity Rush belong to their respective owners. This project is not affiliated with or endorsed by Sony Interactive Entertainment.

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

See [BUILD.md](BUILD.md) for the Windows build, the standard Android APK, the offline Android bootstrap, and the private CI workflow.

## Credits

This repository is based on [h5nlol/GRportStaticRecomp](https://github.com/h5nlol/GRportStaticRecomp), originally developed by h5nlol and upstream contributors. See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for dependency credits and licensing.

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
