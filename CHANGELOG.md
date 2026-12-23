# Changelog

## Unreleased

### Android diagnostic build

- **Adreno 6xx: Combine framebuffer-fetch barriers and raster order** tests both
  together on a custom GPU driver. The switch defaults to off. This is an
  [issue #18 diagnostic](BUILD.md#adreno-650-diagnostic-build), not a confirmed fix.
  Android version code: `28`. No release APK has been published for this build.

### PC builder

- The [builder from source](BUILD.md#build-the-bootstrap-cache-on-a-pc)
  accepts `--compile-jobs N` to select 1 to 8 compiler workers with a
  compatible APK. Omit it to use the APK's default. The published v0.1.1
  builder and the recipe in the published Android 0.4.1 APK don't support it.

## [Android bootstrap 0.4.5-a650-fetch-test](https://github.com/notquite28/gravity-rush-recomp/releases/tag/bootstrap-v0.4.5-a650-fetch-test) - 2026-12-22

Android version code: `27`. Diagnostic for [issue #18](https://github.com/notquite28/gravity-rush-recomp/issues/18), not a confirmed fix.

- Adds **Adreno 650: Use framebuffer-fetch barriers** when a custom GPU driver
  is selected. Compare path A with explicit barriers (path B) using the
  [test guide](BUILD.md#adreno-650-diagnostic-build). Older experiments still
  default to off.
- Includes the stable 0.4.5 fiber stack fix. Install manually without
  uninstalling or clearing data. The game and shader caches match the
  barrier/LRZ test (code `25`). Stable 0.4.5 (code `26`) cannot be installed
  over this diagnostic in place.

## [Android bootstrap 0.4.5](https://github.com/notquite28/gravity-rush-recomp/releases/tag/bootstrap-v0.4.5) - 2026-12-22

Android version code: `26`.

- Fixed a fallback fiber stack leak that could exhaust the game's address
  space and crash during long sessions ([issue #19](https://github.com/notquite28/gravity-rush-recomp/issues/19)).
  Boot and short gameplay passed on a Retroid Pocket 6 with the fix. The
  original long-session crash has not been retested on the Honor X9c.
- Added an opt-in **Turnip flicker workaround** under **Graphics → Advanced
  display options → GPU driver** ([issue #17](https://github.com/notquite28/gravity-rush-recomp/issues/17)).
  Enable it only if textures flicker with a custom Turnip driver. It can lower
  frame rate and applies on the next game launch.

Install over 0.4.4 without uninstalling or clearing app data. The game code
and shader cache keys match 0.4.4. If you installed an [Adreno 650 diagnostic](https://github.com/notquite28/gravity-rush-recomp/releases/tag/bootstrap-v0.4.5-a650-barrier-lrz-test),
download and install 0.4.5 manually. It can replace those prereleases in place,
but may need to rebuild incompatible cache entries. This release does not
include the experimental Adreno 650 switches or claim to fix the orange holes
in [issue #18](https://github.com/notquite28/gravity-rush-recomp/issues/18).

## [Android bootstrap 0.4.5-a650-barrier-lrz-test](https://github.com/notquite28/gravity-rush-recomp/releases/tag/bootstrap-v0.4.5-a650-barrier-lrz-test) - 2026-12-22

Android version code: `25`. This is a diagnostic for
[issue #18](https://github.com/notquite28/gravity-rush-recomp/issues/18), not
a confirmed fix.

- Adds two independent switches for Turnip on Adreno 650: **Wait on pipeline
  changes** and **Limit fast depth writes (LRZ)**. Both default to off.
  See the [four-run test guide](https://github.com/notquite28/gravity-rush-recomp/blob/bootstrap-v0.4.5-a650-barrier-lrz-test/BUILD.md#adreno-650-diagnostic-build).
- The signed APK can be installed manually over earlier A650 tests (codes
  `21`–`24`) without clearing data. The game and shader cache keys match the
  FP16 test (code `24`). No in-app update check.

## [Android bootstrap 0.4.4](https://github.com/notquite28/gravity-rush-recomp/releases/tag/bootstrap-v0.4.4) - 2026-12-20

Android version code: `20`.

Install over 0.4.3. If you installed
[0.4.4-audio-test](https://github.com/notquite28/gravity-rush-recomp/releases/tag/bootstrap-v0.4.4-audio-test),
download and install the stable APK manually. Don't uninstall or clear data.

- Fixed an audio underrun that could cause repeated crackling. The
  [issue #12](https://github.com/notquite28/gravity-rush-recomp/issues/12)
  reporters confirmed clean speaker playback with the test build on the
  AYN Thor Max and on the Anbernic RG556 with MaliSX2 0.7.1. The RG556
  reporter also hit a loading crash with the system driver; this release
  does not claim to fix that crash.
- The [in-game Save and Load lists](BUILD.md#choose-an-installed-save) show
  slot numbers, thumbnails, dates, and episode names when available. **Info**
  or controller **Y** opens checkpoint details without loading the save.
- If touch scrolling moves the selected slot offscreen, controller **A**
  moves focus to a visible slot instead of choosing the hidden one.

## [Android bootstrap 0.4.3](https://github.com/notquite28/gravity-rush-recomp/releases/tag/bootstrap-v0.4.3) - 2026-12-18

Android version code: `18`.

- Corrected the audio output status the port reports to the game. Background
  music was confirmed working on a Retroid Pocket 6. See
  [issue #11](https://github.com/notquite28/gravity-rush-recomp/issues/11) for
  the other device reports.

0.4.3 can update 0.4.2 or `0.4.2-audio-test` (version code `17`), not the later
`0.4.4-audio-test` (version code `19`). Both build cache keys match 0.4.2,
so compatible compiled game code and shaders can be reused.

## [Android bootstrap 0.4.2](https://github.com/notquite28/gravity-rush-recomp/releases/tag/bootstrap-v0.4.2) - 2026-12-17

Android version code: `15`.

Install over 0.4.1 to keep imported game files, saves, settings, and drivers.
Don't uninstall or clear app data. Both the game code and shader cache keys
changed from 0.4.1. On **Prepare game**, build on the device or import a
compiled ZIP made for 0.4.2.

- On **Prepare game**, choose [**Faster build (4 workers)**](BUILD.md#build-and-play-on-the-phone)
  to compile missing game code with four workers for that build. **Build on
  this device** still uses two. Four workers use more memory but don't change
  cache compatibility for the same APK. In one [Retroid Pocket 6 comparison](PROGRESS.md#four-worker-build-checks)
  with shaders already cached, game preparation took 10m 18s instead of 13m 13s.
- [Choose an installed save](BUILD.md#choose-an-installed-save) in the
  launcher, then press **Continue** at the title screen to load it. You can
  also choose a slot from the in-game load list. When the game offers the
  save list, it asks before replacing an occupied slot. Import still installs
  one checkpoint; it doesn't merge a backup's slots.
- Use [**Share game diagnostics**](BUILD.md#share-diagnostics-after-the-game-closes)
  in the launcher if the game closed before you could share its log. On
  Android 11 or later, the ZIP can include the matching exit reason and, if
  Android retained one, a system trace you choose to include.
- [Experimental dual-source framebuffer blending](BUILD.md#test-dual-source-framebuffer-blending)
  is available on supported Vulkan drivers. It is off by default. Eligible
  draws can blend without reading the old pixel from the shader; other
  draws keep the original path.

The save picker, previous-run diagnostics, and blending experiment adapt
[h5nlol's upstream work](https://github.com/h5nlol/GRportStaticRecomp/commit/b43fa24663d18301859780fee05fb1a50d5bd595).

## [Android bootstrap 0.4.1](https://github.com/notquite28/gravity-rush-recomp/releases/tag/bootstrap-v0.4.1) - 2026-12-13

Android version code: `14`.

Install over the existing bootstrap to keep your imported game files, saves,
settings, and drivers. Don't uninstall or clear app data. Upgrading from
0.4.0 requires preparing game code and shaders again because the bundled
build tools changed. Choose **Build on this device** or **Import compiled
build ZIP** with a ZIP made for 0.4.1. See the [upgrade guide](BUILD.md#update-in-place).

- If the installed build is missing or incompatible, the launcher opens
  **Prepare game**, even with **Go straight to the game** enabled. Build or
  import a compatible ZIP when you're ready. A successful build opens
  **Ready to play** instead of launching the game.
- Rotating the phone keeps the current launcher screen and settings tab.
- **App & help → Game language** follows Android's primary language by default.
  If the game doesn't support that language, it uses US English. You can choose
  US English, French, Spanish, or Brazilian Portuguese for the next launch.
  This changes the game's language, not the launcher.
- **Graphics → Startup → Skip startup screens** skips the health warning and
  Sony Computer Entertainment logo and hides the Japan Studio logo. It is off
  by default. The apple scene and story cutscenes still play.
- Setup explains that players must supply a dump from their own legally owned
  PS Vita copy. Compiled build ZIPs are for moving builds between your own
  devices and contain executable code.
- The guides now cover the [Pixel 7 MaliSX2 workaround](BUILD.md#try-malisx2-on-pixel-7)
  and [what to share after a performance run](BUILD.md#compare-performance-runs).
  This release does not claim to fix the Galaxy A14 flicker report.

## [Android bootstrap 0.4.0](https://github.com/notquite28/gravity-rush-recomp/releases/tag/bootstrap-v0.4.0) - 2026-12-12

Android version code: `13`. Install over 0.3.9 to keep saves, settings, and
compatible compiled builds.

- An installed, compatible build takes you straight to **Ready to play**.
  Otherwise, build offline or import a compiled ZIP on **Prepare game**.
  A rejected ZIP does not start a build.
- Import a save or choose a GPU driver on **Ready to play**, or skip both and
  press **Play**. You can also import a save later under **Saves & data**.
- Expandable settings show an arrow. The first-run GPU driver button keeps
  the selected driver name visible. In settings, look under
  **Graphics → Advanced display options** for drivers and
  **App & help → Diagnostics** for performance options.
- Removing installed game files blocks **Play**, even if Android recreates
  the launcher during removal. Saves and the bootstrap build cache stay put.
- Import [saves from retail Vita, Vita3K, Vita3K+, or the Android port](BUILD.md#import-and-export-saves). Raw retail backups can include both readable and encrypted checkpoints. The importer lists recovered slots that pass the Vita integrity check, even if their original slot information is missing.
- Choose which checkpoint **Continue** should load. Android backs up the previous save, rejects ZIPs containing more than one save, and ignores deleted-slot payloads when importing a plaintext backup.
- **Share Log** and **Share performance CSV** save timestamped copies in **Downloads → Gravity Rush Diagnostics** before opening Android's share sheet. CSV filenames include the capture mode.
- Press **Back** once to open the in-game menu. The cog appears only when on-screen touch controls are visible.
- **Diagnostics** shows the current overlay selection on its button and keeps detailed logging under **Advanced troubleshooting**. **Minimal** shows FPS without recording; **Medium** and **Full** record a CSV.
- Fixes two Vulkan presentation ordering bugs that could contribute to flicker. The [Galaxy A14 slowdown and flicker report](https://github.com/notquite28/gravity-rush-recomp/issues/1) remains open.
- Adds [player troubleshooting and reporting instructions](BUILD.md#troubleshooting-and-diagnostics). Independent CSV capture and renderer experiments remain in the separate diagnostic build from source.

See the [Retroid setup checks](PROGRESS.md#guided-startup-checks-on-retroid-pocket-6)
and the [later Pixel 7 driver comparison](PROGRESS.md#pixel-7-mali-driver-comparison).
MaliSX2 0.7.0 was the driver that reached sustained gameplay in that Pixel 7
session. See [how to try it](BUILD.md#try-malisx2-on-pixel-7).

## Android Mali diagnostic preview 2 (0.3.10-mali.2)

Android version code: `14` (diagnostic package only). The prerelease APK was withdrawn.

- Use the selected capture mode at launch. Keep slow sensor probes outside the pacing sample boundary and flag truncated pacing windows in the CSV.
- Log repeated swapchain acquire failures even when no frames are presented. Keep GPU timing start and stop off the presentation-side pacing lock.
- Name the preview and dev installs separately and point testers to the correct CSV setting.

## Android Mali diagnostic preview 1 (0.3.10-mali.1)

Android version code: `13` (diagnostic package only). The prerelease APK was withdrawn.

- Order the Vulkan present clear before the blit, and reuse acquire semaphores only after the submission that consumed them completes.
- Minimal shows FPS without sensor polling, GPU timestamps, or CSV recording. The preview can collect diagnostics separately from the overlay.
- Adds one-at-a-time renderer experiments and optional counters for [issue #1](https://github.com/notquite28/gravity-rush-recomp/issues/1). This preview was not verified on Mali hardware.

## [PC builder 0.1.1](https://github.com/notquite28/gravity-rush-recomp/releases/tag/pc-builder-v0.1.1) - 2026-12-06

- Refreshed the source download and quick-start guide for Android bootstrap 0.3.9, including Windows setup through WSL 2.
- The same builder took 7m 36s with the 0.3.9 APK, down from 10m 44s with 0.3.8 on the same Ryzen 7 7700. The guest library and all 617 shaders were byte-identical. Compiled ZIPs must match the APK on the phone.
- This is a source-only release. The builder code is unchanged from 0.1.0, and no new Android APK is required.

## [0.3.9](https://github.com/notquite28/gravity-rush-recomp/releases/tag/bootstrap-v0.3.9) - 2026-12-06

Android version code: `12`.

- Faster first Play. Android builds both frame rates using one function discovery pass and two compiler workers. A Retroid Pocket 6 cold build took 15m 18s, compared with about 22m on an earlier build. Both frame rates and all 617 shaders are still built.
- The same Linux PC builder v0.1.0 took 7m 36s with the 0.3.9 APK, down from 10m 44s with 0.3.8 on a Ryzen 7 7700. Use the same APK version on the PC and phone.
- Install over 0.3.8 to keep imported game data, settings, and saves. First Play automatically rebuilds the guest library once and reuses a compatible shader cache.

## [PC builder 0.1.0](https://github.com/notquite28/gravity-rush-recomp/releases/tag/pc-builder-v0.1.0) - 2026-12-06

- Added a Linux desktop builder for private Android bootstrap import ZIPs. Use an owned PKG and matching license with a local key bundle, or start from an already decrypted dump. Run it with `uv` and import the ZIPs before the first Play to skip compilation on the phone.
- A Ryzen 7 7700 built the guest and all 617 shaders in 10m 44s. The OnePlus cold build took about 47m 12s in the same comparison. The OnePlus imported the PC-built cache and booted without recompiling.
- This source-only release works with Android bootstrap 0.3.8. No new APK or Android update is required.

## [0.3.8](https://github.com/notquite28/gravity-rush-recomp/releases/tag/bootstrap-v0.3.8) - 2026-12-05

Android version code: `11`.

- Fixed the opening camera and post-fall scenes running roughly twice as fast at 60 fps. Both intervals now match 30 fps on the Retroid Pocket 6, and the prerecorded movie still plays at the same speed.
- Choose Off, Minimal, Medium, or Full for the performance overlay in the launcher or in-game cog. All visible modes keep the same diagnostic CSV. Off stops sampling.
- Update in place to keep imported data and saves. The first **Play** after updating from 0.3.7 rebuilds game code and translates shaders again.

## [0.3.7](https://github.com/notquite28/gravity-rush-recomp/releases/tag/bootstrap-v0.3.7) - 2026-12-05

Android version code: `10`.

- Download and install bootstrap updates from **App → Check for updates**. The launcher verifies the APK before opening Android's installer for confirmation. Install the first updater-enabled build manually over 0.3.6.
- A failed download clears the old release offer so the next attempt checks GitHub again. If Android stops the launcher before installation, reopen it and download the update again.
- The performance overlay shows frame pacing, 1% low FPS, and the active Vulkan driver. GPU work is shown separately from the full queue span. Performance CSV exports include 1% low FPS and both GPU measurements.
- The performance sampler keeps a full five-second window at 120 fps in experimental builds. The public bootstrap still offers only 30 and 60 fps.
- The in-game settings cog is smaller and more translucent, with the same touch target.

## [0.3.6](https://github.com/notquite28/gravity-rush-recomp/releases/tag/bootstrap-v0.3.6) - 2026-12-05

Android version code: `9`.

- A permanent top-right cog opens the in-game menu without a long Back gesture. Recenter and Share Log moved into the menu.
- Install over the existing bootstrap to keep game data, saves, settings, and compatible 0.3.5 game and shader caches.
- The 60 fps in-engine cutscene timing bug remains. Use 30 fps pending a fix.
