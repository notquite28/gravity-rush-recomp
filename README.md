# Gravity Rush static recompilation for Android and Windows

<p align="center">
  <b>The PS Vita classic, running natively on Android phones and Windows PCs: no emulator.</b><br>
  30 fps · experimental 60/120 fps · widescreen · higher resolution · gyro · gamepad &amp; touch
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
| Frame rate | 30 fps | Stock **30 fps**, patched **60 fps**; experimental **120 fps** |
| Screen | 960×544, 16:9 | Higher resolution, **widescreen** for modern phones (HUD placed at the edges) |
| Controls | Vita buttons, touch, gyro | Bluetooth/USB **gamepads**, on-screen **touch controls**, phone **gyro** |
| Graphics | Vita GPU | **Vulkan** (tested on Adreno 830 / Samsung Galaxy S25+, and NVIDIA on PC) |
| Saves | Vita memory card | In-app save slots, **import/export** saves, import from a real Vita or Vita3K |

## What's different from upstream?

[The original port](https://github.com/h5nlol/GRportStaticRecomp) already provided the static recompiler, Vulkan renderer, shader translator, Android PKG importer, Windows host, and experimental 60/120 fps patches. This fork adds:

- **Android frame-rate selection.** The standard APK packages distinct stock 30 fps and stage-2 60 fps binaries. The bootstrap builds both rates into one cached module with one shader cache. Choose the rate before Play; no mid-game switching.
- **Guided setup and build transfer.** First-time setup walks through Import, Graphics, Controls, and Ready. Export a compatible compiled build ZIP to another Android device to avoid recompiling there; game data and saves move separately.
- **In-game settings cog.** A single top-right button opens Resume, performance controls, Recenter, Share log, touch controls, settings, and Quit. No held Back gesture is needed.
- **Custom Adreno Vulkan drivers.** Use the System driver, import a trusted driver ZIP, or fetch the pinned Turnip v27 R2 directly from the ARM64 launcher. The choice applies to the next game launch. Logs identify the actual Vulkan driver, and pipeline caches from incompatible drivers are ignored.
- **Performance monitoring.** Choose Off, Minimal, Medium, or Full in the launcher or in-game cog. Minimal shows FPS; Full includes CPU, memory, temperatures, GPU timings, and the active Vulkan driver. All visible modes record the same diagnostic CSV.
- **Gameplay and rendering fixes.** The 60 fps patch preserves the airborne sideways damping needed to reach the first cutscene's next gravity volume. The renderer fixes the translucent duplicate viewport caused by a Vita 4× multisample target.
- **On-device Android bootstrap.** Import a decrypted dump or supply your own PKG and license. For PKG import, use a local key bundle or let the app download the required Vita3K source files. Game code and shaders are built offline on the phone; the APK includes no Vita keys or prebuilt game output.
- **Self-contained game-code discovery.** The bootstrap resolves bounded jump tables from the ELF, caps the instruction decoder cache, and finds shader data without needing Ghidra sidecars or an extracted asset archive during the build.
- **Android CI.** The release workflow audits and signs one installable ARM64 APK and attaches it to a draft GitHub release. The standard developer build stays private.

## Status

- The bootstrap version is **0.3.8**, Android version code **11**. Install over the existing bootstrap with the same signing certificate; do not uninstall or clear data.
- The standard Android build packages distinct stock 30 fps and patched 60 fps libraries. An earlier 60 fps build reached control of Kat after the airborne damping fix; reaching gameplay did not establish correct cutscene timing.
- The ARM64 bootstrap builds both rates offline and caches game code and shaders separately. 0.3.8 restores the opening camera and post-fall timing at 60 fps on the Retroid Pocket 6. Use 30 fps on builds through 0.3.7 to avoid the opening speedup. See [the timing investigation](meta/fps60_status.md).
- 120 fps remains experimental and is not in either current dual-rate Android build.

See [PROGRESS.md](PROGRESS.md) for test results, known limits, and outstanding work.
See the [Android bootstrap changelog](CHANGELOG.md) for release summaries.

## Game inputs and distribution

Use your own legally obtained copy of *Gravity Rush*, PCSA00011 version 01.01. This repository does not ship the game dump, license, private key header, recompiled game code, or translated game shaders.

The only APK intended for [GitHub Releases](https://github.com/notquite28/gravity-rush-recomp/releases) is `gravity-rush-bootstrap-arm64.apk`. It includes both 30 and 60 fps modes, but no game files, Vita keys, or prebuilt game output. The standard build is for private development and is never a release download.

To import a PKG without a `.grkeys` file, select the package and matching license, then tap **Download Vita3K sources and import**. The app caches the keys privately after a successful import. Future imports can use cached keys, a local bundle, or a decrypted ZIP offline. See the [import guide](BUILD.md#import-a-pkg-and-license) for requirements. Release drafts are not public downloads.

This is an unofficial fan project. PlayStation, PS Vita, and Gravity Rush belong to their respective owners. This project is not affiliated with or endorsed by Sony Interactive Entertainment.

## Android setup and controls

Install the bootstrap APK without uninstalling an existing copy if you want to
keep its data. On a new installation, follow **Import → Graphics → Controls →
Ready** using your own supported dump. Start with 30 fps and the System driver.
Lower the internal resolution if performance is poor.

Use **App → Check for updates** to download and confirm future updates in
Android's installer. Bootstrap 0.3.6 and earlier users can download the latest
APK manually and install it in place. See [Update in place](BUILD.md#update-in-place).

The launcher has **Graphics**, **Controls**, **Saves & data**, and **App** tabs.
Settings save automatically and apply on the next Play. **Run setup guide**
under App reopens the guide without resetting your choices. The first Play
builds game code and shaders offline; later launches reuse compatible output.

Tap the **settings cog in the top-right corner**. Recenter and Share log
are inside that menu rather than separate floating buttons. The cog stays
visible even if an older installation hid the shortcut buttons. A held physical
Back button remains an alternative, but a held Android Back gesture is not
required. Returning to Graphics & control settings or quitting loses progress
since the last save.

To move devices, use **Saves & data → Export compiled build ZIP** on the source,
then **Import compiled build ZIP** on the destination with the same compatible
bootstrap release. Import the game data separately and transfer saves through
the save controls. Compiled ZIPs contain game-derived native code; keep them
private and import only trusted exports. See [BUILD.md](BUILD.md) for import,
transfer, driver, and performance instructions.

To skip Android compilation, download the [PC builder source release](https://github.com/notquite28/gravity-rush-recomp/releases/tag/pc-builder-v0.1.0)
and follow the [Linux build instructions](BUILD.md#build-the-bootstrap-cache-on-a-pc).
It builds private import ZIPs from your own game. It does not replace the Android APK.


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
  patches change the step and rescale per-frame constants for 60 and 120 fps. Byte verification does not prove
  correct timing in other cutscenes or during gameplay.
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
