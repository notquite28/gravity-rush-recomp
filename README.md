# Gravity Rush static recompilation

<p align="center">
  <b>A native Android port of the PS Vita classic, with an experimental Windows build from source.</b><br>
  Android: 30/60 fps · widescreen · higher resolution · gyro · gamepad &amp; touch
</p>

<p align="center">
  <a href="PROGRESS.md"><img alt="Status: playable, in development" src="https://img.shields.io/badge/status-playable%2C%20in%20development-orange"></a>
  <a href="#status"><img alt="Platforms: Android ARM64; experimental Windows build from source" src="https://img.shields.io/badge/platforms-Android%20ARM64%20%2F%20Windows%20experimental-blue"></a>
  <img alt="license" src="https://img.shields.io/badge/license-GPL--2.0--or--later-green">
  <a href="https://playported.com/ports/3107-gravity-rush/"><img alt="Listed on PlayPorted" src="https://playported.com/badge.svg"></a>
</p>

---

## What is this?

*Gravity Rush* (2012) is a PlayStation Vita game where you play Kat, who can shift gravity and fall in any direction.
This project makes that game run **directly on modern devices**, the way a game made for them would.

Normally, playing a Vita game on a phone means an **emulator**: a program that pretends to be a Vita and
translates the game's instructions while it runs. That costs a lot of performance.

This project translates the game's original machine code ahead of time into C,
then compiles it to run natively. The runtime replaces the Vita's graphics,
audio, controls, and save APIs. It does not emulate the Vita CPU at runtime.

## What you get

| | Original PS Vita | This port |
| :-- | :-- | :-- |
| Frame rate | 30 fps | Stock **30 fps**, patched **60 fps**; experimental **120 fps** |
| Screen | 960×544, 16:9 | Higher resolution, **widescreen** for modern phones (HUD placed at the edges) |
| Controls | Vita buttons, touch, gyro | Bluetooth/USB **gamepads**, on-screen **touch controls**, phone **gyro** |
| Graphics | Vita GPU | **Vulkan** (tested on Adreno 830 / Samsung Galaxy S25+, and NVIDIA on PC) |
| Saves | Vita memory card | In-app save slots and [Android save transfer](BUILD.md#import-and-export-saves) |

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

- The latest Android bootstrap is **0.3.9**, version code **12**. Install updates over the existing bootstrap with the same signing certificate; do not uninstall or clear data.
- **Windows is experimental and build-from-source only.** Earlier native desktop builds reached the opening and an early tutorial. This fork has no Windows download, and the current revision has not been verified for Windows gameplay. See the [desktop build guide](BUILD.md#manual-generation-and-windows).
- The standard Android build packages distinct stock 30 fps and patched 60 fps libraries. An earlier 60 fps build reached control of Kat after the airborne damping fix; reaching gameplay did not establish correct cutscene timing.
- The ARM64 bootstrap builds both rates offline and caches game code and shaders separately. 0.3.8 restores the opening camera and post-fall timing at 60 fps on the Retroid Pocket 6. Use 30 fps on builds through 0.3.7 to avoid the opening speedup. See [the timing investigation](meta/fps60_status.md).
- 0.3.9 shortens the first build by sharing function discovery and compiling two C files at a time. The [Retroid cold build](PROGRESS.md#pc-and-phone-build-times) took 15m 18s, down from about 22m in an earlier run. The PC builder uses the same faster recipe when given the 0.3.9 APK.
- 120 fps remains experimental and is not in either current dual-rate Android build.

See [PROGRESS.md](PROGRESS.md) for test results, known limits, and outstanding work.
See the [Android bootstrap changelog](CHANGELOG.md) for release summaries.

## Game inputs and distribution

Use your own legally obtained copy of *Gravity Rush*, PCSA00011 version 01.01. This repository does not ship the game dump, license, private key header, recompiled game code, or translated game shaders.

The only APK intended for [GitHub Releases](https://github.com/notquite28/gravity-rush-recomp/releases) is `gravity-rush-bootstrap-arm64.apk`. It includes both 30 and 60 fps modes, but no game files, Vita keys, or prebuilt game output. The standard build is for private development and is never a release download.

To import a PKG without a `.grkeys` file, select the package and matching license, then tap **Download Vita3K sources and import**. The app caches the keys privately after a successful import. Future imports can use cached keys, a local bundle, or a decrypted ZIP offline. See the [import guide](BUILD.md#import-a-pkg-and-license) for requirements. Release drafts are not public downloads.

This is an unofficial fan project. PlayStation, PS Vita, and Gravity Rush belong to their respective owners. This project is not affiliated with or endorsed by Sony Interactive Entertainment.

## Quick start

You need your own copy of *Gravity Rush*, PCSA00011 version 01.01. Both
options below use the same [Android bootstrap APK](https://github.com/notquite28/gravity-rush-recomp/releases/tag/bootstrap-v0.3.9).
Install `gravity-rush-bootstrap-arm64.apk` on the phone. If you're updating,
install it over the existing app. Don't uninstall or clear its data.

### Phone only: build on the device

1. Copy your decrypted dump ZIP to the phone, or copy your `.pkg` and matching
   `work.bin`. Open the app and choose **Decrypted game ZIP** or **PKG + license**.
2. Select your files. For a PKG without cached keys or a local key bundle, tap
   **Download Vita3K support and import**.
3. On **Prepare game**, tap **Build on this device**. The build runs offline
   and can take several minutes. On **Ready to play**, you can import a save,
   choose a GPU driver on supported devices, or go straight to **Play**.
   Switching between 30 and 60 fps reuses the same build.

These labels describe the current source. In the linked 0.3.9 release,
finish the old setup guide, then tap **Play** to build on the device.

### PC and phone: build on PC, then import

This builds files for **playing on Android**, not a Windows copy of the game.

On Windows, use [WSL 2 with Ubuntu](https://learn.microsoft.com/windows/wsl/install).
Open the Ubuntu terminal and follow the Linux steps below, including installing
the Linux versions of the tools inside Ubuntu. Extract the source and build
under your Ubuntu home folder, not `/mnt/c`, for faster file access. The PC
builder does not run directly in PowerShell. WSL 2 has not been tested end to end.

1. In your Linux environment, extract the [PC builder source archive](https://github.com/notquite28/gravity-rush-recomp/releases/tag/pc-builder-v0.1.1).
   Install `uv`, Clang, LLD, and `glslangValidator`. Download the same bootstrap
   APK version you installed on the phone.
2. Open a terminal in the extracted folder. If you have a decrypted dump,
   point `--dump` to the **folder** containing `eboot.bin.elf`,
   `Gravite.psarc`, and `args.txt`. Choose a new output folder.

   ```sh
   uv run --python 3.12 android/tools/build_bootstrap_on_pc.py \
     --apk /path/to/gravity-rush-bootstrap-arm64.apk \
     --dump /path/to/decrypted-game \
     --out /path/to/gr-pc-build
   ```

   If you have a `.pkg` and `work.bin` instead, see the
   [PKG command and local key setup](BUILD.md#build-the-bootstrap-cache-on-a-pc).
3. Copy `decrypted-dump.zip` and `compiled-build.zip` from the output folder to
   the phone. Import `decrypted-dump.zip` through **Decrypted game ZIP** (**I have
   a decrypted ZIP** in 0.3.9). Skip this ZIP if the game data is already installed.
4. On **Prepare game**, choose **Import compiled build ZIP** and select
   `compiled-build.zip`. On 0.3.9, finish the old setup guide first, then use
   **Saves & data → Import compiled build ZIP** before pressing **Play**. If
   setup is already complete on either version, use the same **Saves & data**
   path. A compatible ZIP skips compilation on the phone. Keep both ZIPs private.

If you want to try running the game itself on Windows, use the separate
[experimental desktop build instructions](BUILD.md#manual-generation-and-windows).

## Android updates and controls

Use **App → Check for updates** on the linked 0.3.9 release, or
**App & help → Check for updates** in builds from the current source. Confirm
the update in Android's installer. Bootstrap 0.3.6 and earlier users can
download the latest APK manually and install it in place. See [Update in place](BUILD.md#update-in-place).

The launcher has **Graphics**, **Controls**, **Saves & data**, and **App & help** tabs.
Settings save automatically and apply on the next Play. **Run setup guide**
under App & help reopens setup without resetting your choices. Start with 30 fps and
the System driver. Lower internal resolution if performance is poor.

Tap the **settings cog in the top-right corner**. Recenter and Share log
are inside that menu rather than separate floating buttons. The cog stays
visible even if an older installation hid the shortcut buttons. A held physical
Back button remains an alternative, but a held Android Back gesture is not
required. Returning to Launcher settings or quitting loses progress
since the last save.

To move devices, use **Saves & data → Export compiled build ZIP** on the source,
then **Import compiled build ZIP** on the destination with the same compatible
bootstrap release. Import the game data separately. Compiled ZIPs contain
game-derived native code, not saves. Keep them
private and import only trusted exports. See [BUILD.md](BUILD.md) for import,
transfer, driver, and performance instructions.

### Import saves on Android

Before your first launch, choose **Ready to play → Import a save**. After
setup, open **Saves & data → Import a save** in Launcher settings. Choose
**Folder** or **Zip file**.
The [save transfer guide](BUILD.md#import-and-export-saves) shows what to copy
from a retail Vita, Vita3K or Vita3K+, and another installation of the port.
Choose a checkpoint when prompted, then use **Continue** in game. The app backs
up the previous save and leaves the import source untouched.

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

See [BUILD.md](BUILD.md) for the Android builds, experimental Windows host, and private CI workflow.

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
