# Gravity Rush static recompilation

<p align="center">
  <b>A native Android port of the PS Vita classic, with experimental macOS and Windows builds.</b><br>
  Android: 30/60 fps · widescreen · higher resolution · gyro · gamepad &amp; touch
</p>

<p align="center">
  <a href="PROGRESS.md"><img alt="Status: playable, in development" src="https://img.shields.io/badge/status-playable%2C%20in%20development-orange"></a>
  <a href="#status"><img alt="Platforms: Android ARM64; experimental Apple Silicon macOS and Windows" src="https://img.shields.io/badge/platforms-Android%20ARM64%20%2F%20macOS%20%2F%20Windows-blue"></a>
  <img alt="license" src="https://img.shields.io/badge/license-GPL--2.0--or--later-green">
  <a href="https://playported.com/ports/3107-gravity-rush/"><img alt="Listed on PlayPorted" src="https://playported.com/badge.svg"></a>
</p>

---

## What is this?

*Gravity Rush* (2012) is a PlayStation Vita game where you play Kat, who can shift gravity and fall in any direction.
This port translates the game's ARMv7 code to C ahead of time and compiles it
for the host CPU. The runtime replaces the Vita's graphics, audio, input, and
save APIs. It does not emulate the Vita CPU while you play.

## What you get

| | Original PS Vita | This port |
| :-- | :-- | :-- |
| Frame rate | 30 fps target | Android bootstrap: **30 or 60 fps**. Experimental 120 fps patches are not shipped in the public APK. |
| Screen | 960×544, 16:9 | Higher resolution, **widescreen** for modern phones (HUD placed at the edges) |
| Controls | Vita buttons, touch, gyro | Bluetooth/USB **gamepads**, on-screen **touch controls**, phone **gyro** |
| Graphics | Vita GPU | **Vulkan** (tested on Adreno 830 / Samsung Galaxy S25+, and NVIDIA on PC) |
| Saves | Vita memory card | In-game saves and [Android save transfer](BUILD.md#import-and-export-saves) |

## What's different from upstream?

[The original port](https://github.com/h5nlol/GRportStaticRecomp) already provided the static recompiler, Vulkan renderer, shader translator, Android PKG importer, Windows host, and experimental 60/120 fps patches. This fork adds:

- **Android frame-rate selection.** The standard APK packages distinct stock 30 fps and stage-2 60 fps binaries. The bootstrap builds both rates into one cached module with one shader cache. Choose the rate before Play; no mid-game switching.
- **Guided setup and build transfer.** Import the game, prepare a build if needed, then play. Move a compatible compiled ZIP between your own Android devices to skip compilation there.
- **In-game menu.** Resume, performance controls, Recenter, Share Log, touch controls, settings, and Quit. See [how to open the menu](BUILD.md#open-the-in-game-menu) for your build.
- **Custom Adreno Vulkan drivers.** Use the System driver, import a trusted driver ZIP, or fetch the pinned Turnip v27 R2 directly from the ARM64 launcher. The choice applies to the next game launch. Logs identify the actual Vulkan driver, and pipeline caches from incompatible drivers are ignored.
- **Optional performance monitor.** Turn it on from the in-game menu if you want to see FPS or record measurements. See [Diagnostics](BUILD.md#compare-performance-runs).
- **Gameplay and rendering fixes.** The 60 fps patch preserves the airborne sideways damping needed to reach the first cutscene's next gravity volume. The renderer fixes the translucent duplicate viewport caused by a Vita 4× multisample target.
- **On-device Android bootstrap.** Import a decrypted dump or supply your own PKG and license. For PKG import, use a local key bundle or let the app download the required Vita3K source files. Game code and shaders are built offline on the phone; the APK includes no Vita keys or prebuilt game output.
- **Self-contained game-code discovery.** The bootstrap resolves bounded jump tables from the ELF, caps the instruction decoder cache, and finds shader data without needing Ghidra sidecars or an extracted asset archive during the build.
- **Android CI.** The release workflow audits and signs one installable ARM64 APK and attaches it to a draft GitHub release. The standard developer build stays private.

## Status

- The latest Android bootstrap is **0.4.0**, version code **13**. Install updates over the existing bootstrap with the same signing certificate; do not uninstall or clear data.
- **Windows is experimental and build-from-source only.** Earlier native desktop builds reached the opening and an early tutorial. This fork has no Windows download, and the current revision has not been verified for Windows gameplay. See the [desktop build guide](BUILD.md#manual-generation-and-windows).
- The [experimental Apple Silicon macOS bootstrap](BUILD.md#macos-bootstrap) has reached gameplay in an unpublished local build. See the [macOS test results](PROGRESS.md#macos-bootstrap-010) for what was tested.
- The Android bootstrap's 60 fps patch matches the two measured opening camera intervals at 30 fps. Other gameplay and cutscene timing are not covered by [that replay](meta/fps60_status.md).
- The bootstrap caches game code and shaders separately. A [Retroid cold build](PROGRESS.md#pc-and-phone-build-times) took 15m 18s with the recipe introduced in 0.3.9. That is one device measurement, not an estimate for every phone.

See [PROGRESS.md](PROGRESS.md) for test results, known limits, and outstanding work.
See the [Android bootstrap changelog](CHANGELOG.md) for release summaries.

## Game inputs and distribution

> [!IMPORTANT]
> **No game files are provided.** This repository and the public bootstrap APK
> do not include the game, game licenses, Vita keys, or prebuilt game code and
> shaders. The app does not download the game.
>
> You must legally own *Gravity Rush* for PS Vita and make your own dump
> (PCSA00011 version 01.01). Check the law where you live before dumping or
> decrypting the game. Rules on copying and bypassing copy protection vary by
> jurisdiction. Owning a copy does not automatically authorize either.
> Keep your dump, license, Vita keys, and compiled build ZIPs private. Do not
> upload or share them.

For examples, see the U.S. Copyright Office's guidance on
[software backups](https://www.copyright.gov/help/faq/faq-digital.html) and
[U.S. access-control law](https://www.copyright.gov/title17/92chap12.html#1201),
and the EU Court of Justice's
[*Nintendo v. PC Box* summary](https://eur-lex.europa.eu/legal-content/EN/SUM/?uri=CELEX:62012CJ0355)
on video games and copy protection.

The only APK intended for [GitHub Releases](https://github.com/notquite28/gravity-rush-recomp/releases) is `gravity-rush-bootstrap-arm64.apk`. It includes both 30 and 60 fps modes. The standard build is for private development and is never a release download.

The experimental [Apple Silicon macOS bootstrap](BUILD.md#macos-bootstrap) has a
separate `macos-v*` release channel. Its DMG contains no game files or Vita
keys. It can import a supported PKG and matching license or use a decrypted
folder, and builds the game locally. See [where macOS stores game files, logs,
and saves](BUILD.md#local-files-logs-and-saves).

This is an unofficial fan project. PlayStation, PS Vita, and Gravity Rush belong to their respective owners. This project is not affiliated with or endorsed by Sony Interactive Entertainment.

## Quick start

Install [bootstrap 0.4.0](https://github.com/notquite28/gravity-rush-recomp/releases/tag/bootstrap-v0.4.0)
on your phone. Use `gravity-rush-bootstrap-arm64.apk` and your own copy of
*Gravity Rush*, PCSA00011 version 01.01. Install updates over the existing
app. Don't uninstall or clear its data.

### Phone only: build on the device

1. Copy your decrypted dump ZIP to the phone, or copy your `.pkg` and matching
   `work.bin`. Open the app and choose **Decrypted game ZIP** or **PKG + license**.
2. Select your files. For a PKG without cached keys or a local key bundle, tap
   **Download Vita3K support and import**. See the
   [PKG import guide](BUILD.md#import-a-pkg-and-license) for offline options.
3. Tap **Build on this device** on **Prepare game**. The build runs offline
   and can take several minutes. If you already have a compatible build,
   setup skips this step.
4. On **Ready to play**, press **Play**. Importing a save or choosing a GPU
   driver is optional. Switching between 30 and 60 fps reuses the same build.

For your first run, use **30 fps** and the **System driver**. You can ignore
**Diagnostics** unless you're [troubleshooting a problem](#android-troubleshooting).

Current source builds can [skip the startup screens](BUILD.md#skip-startup-screens).
The option is not in the published 0.4.0 APK.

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
   the phone. Use **Decrypted game ZIP** to import the dump if the game files
   are not already installed.
4. Choose **Import compiled build ZIP** on **Prepare game** or under
   **Saves & data**, then select `compiled-build.zip`. A compatible ZIP
   skips compilation on the phone. Keep both ZIPs private.

If you want to try running the game itself on Windows, use the separate
[experimental desktop build instructions](BUILD.md#manual-generation-and-windows).

## Android updates and controls

Use **App & help → Check for updates** and confirm the update in Android's
installer. If your version does not offer in-app installation, download the
signed APK and [install it over the existing app](BUILD.md#update-in-place).

The launcher has **Graphics**, **Controls**, **Saves & data**, and **App & help** tabs.
Settings save automatically and apply on the next Play. **Run setup guide**
under **App & help** reopens setup without resetting your choices. Start at
30 fps and lower internal resolution if performance is poor. On devices that
support custom GPU drivers, expand **Advanced display options** in **Graphics**
to change drivers. Keep **System driver** unless you need a custom driver.

Press **Back once** to open the in-game menu, or tap the cog if on-screen
touch controls are visible. Returning to Launcher settings or quitting loses
progress since the last save. For 0.3.9, see the
[archived controls guide](https://github.com/notquite28/gravity-rush-recomp/blob/bootstrap-v0.3.9/BUILD.md#open-the-in-game-menu).

Moving to another phone? See [how to transfer a compiled build](BUILD.md#move-a-compiled-build-to-another-android-device).
Transfer game data and saves separately.

### Import saves on Android

Before your first launch, choose **Ready to play → Import a save**. After
setup, open **Saves & data → Import a save** in Launcher settings. Choose
**Folder** or **Zip file**.
The [save transfer guide](BUILD.md#import-and-export-saves) shows what to copy
from a retail Vita, Vita3K or Vita3K+, and another installation of the port.
Choose a checkpoint when prompted, then use **Continue** in game. The app backs
up the previous save and leaves the import source untouched.

## Android troubleshooting

- **Slow or flickering?** Start with 30 fps, the System driver, and the
  performance overlay off. Lower the internal resolution if it's still slow.
- **Can't start the game, import a build, or load a save?** See
  [common problems and what to try first](BUILD.md#troubleshooting-and-diagnostics).
  Don't uninstall or clear data to troubleshoot.
- **Still stuck?** See [what to include in a report](BUILD.md#report-a-problem).
  You don't need to turn on advanced diagnostics to file an issue.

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
  decryption of *your own* game package) and `desktop/` (SDL2 on Windows and macOS).

## Building

See [BUILD.md](BUILD.md) for Android builds, the experimental Apple Silicon and
Windows hosts, and the private Android CI workflow.

## Credits

This repository is based on [h5nlol/GRportStaticRecomp](https://github.com/h5nlol/GRportStaticRecomp), originally developed by h5nlol and upstream contributors. See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for dependency credits and licensing.

### AI assistance

AI coding assistants helped develop this fork, including code changes,
debugging, and documentation. See [PROGRESS.md](PROGRESS.md) for what was tested.

## Repository layout

| Folder | What's inside |
| :-- | :-- |
| `recomp/` | ARMv7 → C static recompiler |
| `runtime/` | Vita API reimplementation (`core`, `gxm`, `media`, `input`) |
| `shadertool/` | GXP → SPIR-V shader translator |
| `android/` | Android app (launcher, native host) |
| `desktop/` | Windows and macOS hosts; key-free macOS bootstrap |
| `tools/`, `meta/` | Analysis tooling, frame-rate patches, status notes |

## License

GPL-2.0-or-later (`LICENSE`). Android binaries are distributed under GPLv3 terms (Apache-2.0 NDK/AndroidX components).
Third-party components: `THIRD_PARTY_NOTICES.md`.
