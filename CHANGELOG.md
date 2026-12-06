# Changelog

## Unreleased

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
