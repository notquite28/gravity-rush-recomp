# Changelog

## Unreleased

- **Graphics → Startup → Skip startup screens** skips the health warning and
  Sony Computer Entertainment logo and hides the Japan Studio logo. It is off
  by default. The apple scene and story cutscenes still play.
- Setup explains that players must supply a dump from their own legally owned
  PS Vita copy. Compiled build ZIPs are for moving builds between your own
  devices. The import dialog still warns that the ZIP contains executable code.
- The README and build guide describe the current Android release and its
  compatible build ZIPs. The README also discloses AI assistance in development.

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
- Fixes two Vulkan presentation ordering bugs that could contribute to flicker. A fix for the reported Mali slowdown and flicker has not been confirmed on Mali hardware.
- Adds [player troubleshooting and reporting instructions](BUILD.md#troubleshooting-and-diagnostics). Independent CSV capture and renderer experiments remain in the separate diagnostic build from source.

See the [Retroid setup checks](PROGRESS.md#guided-startup-checks-on-retroid-pocket-6).

## Android Mali diagnostic preview 2 (0.3.10-mali.2)

Android version code: `14` (diagnostic package only). The prerelease APK was withdrawn.

- Use the selected capture mode at launch. Keep slow sensor probes outside the pacing sample boundary and flag truncated pacing windows in the CSV.
- Log repeated swapchain acquire failures even when no frames are presented. Keep GPU timing start and stop off the presentation-side pacing lock.
- Name the preview and dev installs separately and point testers to the correct CSV setting.

## Android Mali diagnostic preview 1 (0.3.10-mali.1)

Android version code: `13` (diagnostic package only). The prerelease APK was withdrawn.

- Order the Vulkan present clear before the blit, and reuse acquire semaphores only after the submission that consumed them completes.
- Minimal shows FPS without sensor polling, GPU timestamps, or CSV recording. The preview can collect diagnostics separately from the overlay.
- Adds one-at-a-time renderer experiments and optional counters for [issue #1](https://github.com/notquite28/gravity-rush-recomp/issues/1). Mali performance and flicker are not yet verified.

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
