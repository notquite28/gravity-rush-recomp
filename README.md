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

## Quick start

You need an ARM64 phone with Android 10 or newer and Vulkan 1.1, plus a dump
from your own PS Vita copy of *Gravity Rush*, PCSA00011 version 01.01.
[The APK does not include the game.](#game-inputs-and-distribution)

### Phone only: build on the device

1. Open the [stable Android release listed below](#status) and download
   `gravity-rush-bootstrap-arm64.apk` from **Assets**. If you already have
   the bootstrap installed, [update in place](BUILD.md#update-in-place) to
   keep your saves and data.
2. Open the app. If asked to import game files, choose **Decrypted game ZIP**
   for a [decrypted dump](BUILD.md#import-a-decrypted-zip-no-keys). If you have a
   `.pkg` and its matching `work.bin` or `.rif`, choose **PKG + license** and
   follow the [PKG import guide](BUILD.md#import-a-pkg-and-license).
3. If **Prepare game** appears, tap **Build on this device** and leave the
   launcher open. This runs offline with two compiler workers. If your APK
   offers **Faster build (4 workers)**, you can use it for this build, but it
   takes more memory and may heat up the device. Already have a compatible
   compiled ZIP? Import it here to skip the build. An in-place update can
   retain both the game files and a compatible compiled build, so you may see
   neither prompt.
4. Tap **Play**. Start with **30 fps** and **System driver**. Internal resolution
   defaults to **2×**. To use **1×**, open **Graphics → Internal resolution** in
   the launcher settings. If you're on **Ready to play**, launch the game first,
   then press Back or tap the in-game cog and choose **Launcher settings**.
   Saves and custom drivers are optional.

Want to compile on a computer instead? See [PC and phone setup](#pc-and-phone-build-on-pc-then-import).
If the game crashes, runs slowly, or shows a black screen, see
[Android troubleshooting](#android-troubleshooting).

### Tested Android GPUs

Most Android testing has been on **Qualcomm Adreno**, including the Galaxy
S25+ and Retroid Pocket 6. On one **Google Pixel 7 with a Mali-G710**,
**MaliSX2 0.7.0** worked at 60 fps and 2× resolution, with a median of
59.9 presented fps over an 11-minute capture. The Pixel's System driver hit
device loss in a separate run; PanVK 26.3.1 showed a black screen.
See [how to try MaliSX2 on the Pixel 7](BUILD.md#try-malisx2-on-pixel-7) and
[the full test results](PROGRESS.md#pixel-7-mali-driver-comparison).
This is one Mali device, not a compatibility claim for other Mali GPUs.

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
| Graphics | Vita GPU | **Vulkan**. See [tested Android GPUs](#tested-android-gpus). |
| Saves | Vita memory card | In-game saves and [Android save transfer](BUILD.md#import-and-export-saves) |

## What's different from upstream?

[The original port](https://github.com/h5nlol/GRportStaticRecomp) already provided the static recompiler, Vulkan renderer, shader translator, Android PKG importer, Windows host, and experimental 60/120 fps patches. This fork adds:

- **Android frame-rate selection.** The standard APK packages distinct stock 30 fps and stage-2 60 fps binaries. The bootstrap builds both rates into one cached module with one shader cache. Choose the rate before Play; no mid-game switching.
- **Guided setup and build transfer.** Import the game, prepare a build if needed, then play. Move a compatible compiled ZIP between your own Android devices to skip compilation there.
- **In-game menu.** Resume, performance controls, Recenter, Share Log, touch controls, settings, and Quit. See [how to open the menu](BUILD.md#open-the-in-game-menu) for your build.
- **Custom Vulkan drivers.** Import a trusted driver ZIP on supported ARM64 builds. The launcher can download Turnip v27 R2 for Adreno; Mali uses different drivers. The choice applies on the next Play, and the log shows which driver actually loaded.
- **Optional performance monitor.** Turn it on from the in-game menu if you want to see FPS or record measurements. See [Diagnostics](BUILD.md#compare-performance-runs).
- **Gameplay and rendering fixes.** The 60 fps patch preserves the airborne sideways damping needed to reach the first cutscene's next gravity volume. The renderer fixes the translucent duplicate viewport caused by a Vita 4× multisample target.
- **On-device Android bootstrap.** Import a decrypted dump or supply your own PKG and license. For PKG import, use a local key bundle or let the app download the required Vita3K source files. Game code and shaders are built offline on the phone; the APK includes no Vita keys or prebuilt game output.
- **Self-contained game-code discovery.** The bootstrap resolves bounded jump tables from the ELF, caps the instruction decoder cache, and finds shader data without needing Ghidra sidecars or an extracted asset archive during the build.
- **Android CI.** The release workflow audits and signs one installable ARM64 APK and attaches it to a draft GitHub release. The standard developer build stays private.

## Status

- [Android 0.4.5](https://github.com/notquite28/gravity-rush-recomp/releases/tag/bootstrap-v0.4.5)
  is the stable APK. It fixes a fallback fiber stack leak and adds an opt-in
  Turnip flicker workaround. Install over the existing app without uninstalling
  or clearing data. See the [changelog](CHANGELOG.md) for test limits.
- **Adreno 650 on Turnip:** The [combined diagnostic prerelease](https://github.com/notquite28/gravity-rush-recomp/releases/tag/bootstrap-v0.4.5-a650-barrier-lrz-test)
  is separate from stable. The orange holes in [issue #18](https://github.com/notquite28/gravity-rush-recomp/issues/18)
  remain unresolved.
- **Windows is experimental and build-from-source only.** Earlier native desktop builds reached the opening and an early tutorial. This fork has no Windows download, and the current revision has not been verified for Windows gameplay. See the [desktop build guide](BUILD.md#manual-generation-and-windows).
- The [experimental Apple Silicon macOS bootstrap](BUILD.md#macos-bootstrap) has reached gameplay in an unpublished local build. See the [macOS test results](PROGRESS.md#macos-bootstrap-010) for what was tested.
- The Android bootstrap's 60 fps patch matches the two measured opening camera intervals at 30 fps. Other gameplay and cutscene timing are not covered by [that replay](meta/fps60_status.md).
- The bootstrap caches game code and shaders separately. A [Retroid cold build](PROGRESS.md#pc-and-phone-build-times) took 15m 18s with the recipe introduced in 0.3.9. That is one device measurement, not an estimate for every phone.

See the [troubleshooting FAQ](BUILD.md#faq-known-fixes-and-workarounds) for
past fixes and workarounds, [PROGRESS.md](PROGRESS.md) for test results and
limits, and the [Android bootstrap changelog](CHANGELOG.md) for release summaries.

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

## PC and phone: build on PC, then import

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

   For a `.pkg` and `work.bin`, see the
   [PKG command and local key setup](BUILD.md#build-the-bootstrap-cache-on-a-pc).
   To use `--compile-jobs N`, run the command from this checkout with a
   bootstrap APK whose bundled recipe supports it. The v0.1.1 source
   archive and the published 0.4.1 APK do not support this option.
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

Starting with **0.4.1**, an update that needs new game code or shaders opens
**Prepare game**. Choose an offline build or import a compatible compiled ZIP.
You don't need to reimport the game or restore your saves. If the installed
build is still compatible, the update skips preparation.

The launcher has **Graphics**, **Controls**, **Saves & data**, and **App & help** tabs.
Settings save automatically and apply on the next **Play**. Switching between
30 and 60 fps does not rebuild the game. **App & help → Run setup guide**
reopens setup without resetting your choices.

Development builds with [**Anisotropic filtering**](BUILD.md#anisotropic-filtering)
can sharpen textures viewed at an angle. The [**Bloom optimization** test build](BUILD.md#test-bloom-optimization)
also lets you try reducing redundant texture copies without changing the
intended image. Both options are off by default and are absent from the
published 0.4.5 APK.

In **0.4.1**, **App & help → Game language** defaults to **Device language**.
You can choose US English, French, Spanish, or Brazilian Portuguese for the
next launch. **Graphics → Startup** also lets you
[skip the startup screens](BUILD.md#skip-startup-screens) without skipping the
apple scene.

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

### Android save picker in 0.4.4

The in-game Save and Load lists show slot numbers and, when available, a
thumbnail, date, and episode name. Open **Info** or press controller **Y** on a
focused slot to inspect the checkpoint without loading it. See
[how to choose an installed save](BUILD.md#choose-an-installed-save) for controls
and version availability.

### Android 0.4.2

- [Build game code with four compiler workers](BUILD.md#build-and-play-on-the-phone)
  as a one-time choice on **Prepare game**. The default is still two workers.
- [Choose an installed save](BUILD.md#choose-an-installed-save) to load a
  specific checkpoint without reimporting it.
- [Share game diagnostics from the launcher](BUILD.md#share-diagnostics-after-the-game-closes)
  if the game closed before you could use the in-game menu.
- [Dual-source framebuffer blending](BUILD.md#test-dual-source-framebuffer-blending)
  is experimental and opt-in. The original blend path is still the default.

The save picker, previous-run diagnostics, and blending experiment build on
[h5nlol's upstream work](https://github.com/h5nlol/GRportStaticRecomp/commit/b43fa24663d18301859780fee05fb1a50d5bd595).

## Android troubleshooting

- **Slow, flickering, or crashing?** Try **30 fps, 1×, System driver** with
  the performance overlay off. On a Pixel 7, see the
  [MaliSX2 workaround](BUILD.md#try-malisx2-on-pixel-7) if System still fails.
- **Want to see FPS?** Open the in-game menu and choose **Performance overlay
  → Minimal**. Choose **Medium** instead if you need to record a CSV.
- **Still stuck?** See the [troubleshooting guide](BUILD.md#troubleshooting-and-diagnostics)
  and [what to include in a report](BUILD.md#report-a-problem). Don't uninstall
  or clear app data to troubleshoot.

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
