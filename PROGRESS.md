# Project progress

This derivative starts from [h5nlol/GRportStaticRecomp](https://github.com/h5nlol/GRportStaticRecomp). See [BUILD.md](BUILD.md) for build and device instructions. Keep APKs and private inputs local.

## macOS bootstrap 0.1.0

One local Apple Silicon run on 2026-12-07 used the unpublished, ad-hoc-signed
candidate built from `260b8d5`. An owned PCSA00011 01.01 PKG imported
successfully and continued through the first native build and launch.

| Step | Observed result |
| --- | --- |
| PKG import | Executable verification logged no percentage. The importer returned `result 0: OK` after about 9 seconds, excluding the preceding source downloads and importer build. |
| First build | The recompiler reported 21,114 functions, three unsupported instructions, and one unresolved item. All 617 shaders translated and validated, and `grport` linked and passed the arm64 check. |
| First launch | The runtime selected MoltenVK 1.4.2. It logged guest heap allocation warnings during gameplay and continued logging afterward. No crash appeared in the portion reviewed. |

This verifies the local PKG-to-launch path, not a full playthrough, cache reuse,
save restoration across an app replacement, or update discovery. The WSL PC
builder and Android builds were not rerun for this candidate. Keep the draft
unpublished until the [release checks](BUILD.md#prepare-a-macos-release-candidate)
are complete. See [local files, logs, and saves](BUILD.md#local-files-logs-and-saves)
for where to find diagnostics and back up saves.

## Windows desktop status

The repository includes an experimental native Windows host in `desktop/`.
[Historical desktop runs](meta/fps60_status.md#120-fps-variant-experimental-desktop-verified-2026-11-28)
reached the early post-movie tutorial. They do not
verify gameplay on the current branch or a full playthrough. There is no
downloadable Windows executable. To try it, follow the
[source build instructions](BUILD.md#manual-generation-and-windows).
The Linux PC builder, including the WSL 2 route, produces Android import ZIPs
only and is not the desktop host.

## Bootstrap 0.4.0

The [published Android 0.4.0 APK](https://github.com/notquite28/gravity-rush-recomp/releases/tag/bootstrap-v0.4.0)
uses version code 13 and the same game and shader cache keys as 0.3.9. The
guided startup checks below used a separate QA app, not a signed update over
0.3.9. The two Vulkan presentation fixes are not a confirmed fix for Mali
stutter or flicker.

The unreleased **Skip startup screens** option was checked on a local Linux
test host at 30 fps. The default showed all three screens. With the option on,
**Tap the Apple** appeared about ten seconds earlier, and tapping made the
apple fall. A side-by-side Android preview installed on the Retroid; the
startup sequence was not replayed on that preview.

## Guided startup checks on Retroid Pocket 6

2026-12-11. Fresh debug bootstrap launcher installed alongside 0.3.9 as a
separate QA app. It used the bootstrap's existing native libraries and a
matching compiled ZIP from Downloads. The regular install was not updated
or cleared. No on-device game compilation ran.

| Check | Device result |
| --- | --- |
| Compiled ZIP rejection | A save ZIP was rejected as a compiled build. The launcher stayed on **Prepare game** and did not start a build. |
| Compatible cache | The compiled ZIP opened **Ready to play**. After removing and reimporting the game data, the retained cache skipped **Prepare game**. |
| Save import and launch | **Ready to play → Import a save** imported a ZIP before first launch. **Continue** loaded the checkpoint into gameplay at 30 fps on the Qualcomm system driver. **Saves & data** also showed the import button. |
| Removal lifecycle | An on-device test attempted Play during removal and recreated the launcher while deletion was still active. The new screen showed progress, then returned to **Game files**. Hashes of the saved files and compiled cache were unchanged. |
| Settings | **Advanced display options** exposed the GPU driver settings. After fixing the first-run row, the device showed the selected driver name and the correct arrow on opening, expanding, collapsing, and reselecting **System driver**. |

This run did not exercise a release-signed update, a cold game build, 60 fps,
or gameplay on a custom driver.

## Android diagnostics checks on Retroid Pocket 6

The withdrawn `0.3.10-mali.2` preview was tested on the Retroid's Adreno GPU
at 1080p / 60 fps with Turnip v27 R2. These were gameplay checks, not a
controlled comparison against 0.3.9.

- With overlay and recording off, the first gravity change and building landing
  hitched, then play smoothed out. Turning on **Minimal** with recording still
  off felt about the same.
- With the overlay hidden, the sensors and GPU timing captures reported
  roughly 60 FPS in most gameplay samples. Both showed an early dip in the
  1% low, and neither recorded a pacing overflow. This doesn't identify the
  cause of the hitches or quantify recording overhead.
- Quick Share transferred both CSVs after a file-manager share target failed to
  leave a visible copy in Downloads. Current source saves timestamped files
  directly to Downloads before sharing. Export publication and failure cleanup
  passed focused checks; the new Downloads flow hasn't been checked on-device.
- The simplified Diagnostics menu compiled for both Android variants and passed
  focused selection and disclosure checks. It hasn't been checked on-device.

No Mali hardware was tested. [Mali stutter and flicker](https://github.com/notquite28/gravity-rush-recomp/issues/1)
remain unverified. See [the player troubleshooting guide](BUILD.md#troubleshooting-and-diagnostics)
for test settings and reporting instructions.

## Bootstrap 0.3.9

Android version code 12. The game build shares function discovery between
30 and 60 fps and runs at most two Clang workers. The optimized Retroid build
booted at the selected 60 fps. Updating from 0.3.8 requires one guest rebuild
while reusing compatible shaders. No full optimized OnePlus build was timed.

## Bootstrap 0.3.8

Android version code 11. The 60 fps timing patch fixes the two measured opening
camera intervals. The performance overlay has three detail levels and Off.
Updating in place preserves data and saves. Both cache keys differ from the
published 0.3.7 APK, so the next Play rebuilds game code and shaders.

## Bootstrap 0.3.6

Android version code 9. This patch replaces the separate Recenter and Share log
shortcuts with a persistent top-right settings cog. Both actions remain in the
menu, along with performance controls, touch controls, settings, and Quit.
The old hide-shortcuts preference cannot hide the cog.

The release retains the compatible 0.3.5 game and shader build identities.
It predates the opening timing fix and still needs 30 fps for the original
opening timing.

## Verified on the Retroid Pocket 6

| Area | Result | Limit |
| --- | --- | --- |
| Standard Android APK | The signed arm64 package has distinct 30 fps and stage-2 60 fps game libraries. It installs as `com.gravityport.app`. | The standard package includes generated game code, shaders, and the current importer’s console key material. |
| GPU selection | The launcher can select System or import a trusted driver ZIP. It also offers the pinned Turnip v27 R2 fetch. The device reported Mesa Turnip in `Vulkan driver:` when tested with R2. | A custom loader-open message alone does not establish which driver Vulkan selected. Retest graphics changes on matched driver, scene, and render settings. |
| Opening cutscene at 60 fps | The installed standard build reached the follow-up dialogue and returned control to Kat. | The heavier scene still dipped to about 46 fps at 1×. Graphics profiling showed more time waiting for the GPU. The 0.75× preset was not benchmarked in that comparison. |
| Translucent duplicate viewport | The quadrant duplicate was absent in the checked device frame. The Vulkan pixel test passed at 1× and 1.5×. | This checks the affected pass, not every transparency effect or driver. |
| Offline Android bootstrap | The Retroid built the shared guest module and all 617 shaders. With the original `args.txt`, the same cache presented at 29.3 and 58.4 fps during the first 10 seconds of the corresponding launches. Switching rates did not rebuild the module or shaders. | The first shared build took about 22 minutes. The opening cutscene result above is from the standard build. |
| Bootstrap PKG import | The Retroid imported PCSA00011 01.01 using only the PKG and matching `work.bin` with **Download Vita3K sources and import**. It returned to Play in about 19 seconds. The installed ELF, archive, and startup arguments matched their expected hashes, and no temporary import directory remained. An earlier test verified manual key-bundle import. | This test verified the import, not first Play or gameplay. |
| Bootstrap opening timing at 60 fps | On the Retroid at 1× with Turnip, the clock fix restored the opening camera interval from 2.9 s to 6.1 s and the post-fall interval from 1.7 s to 3.4 s. The 30 fps reference took 6.0 s and 3.4 s. | The private probe stayed near 60 fps and movie playback matched. This does not verify physics, other cutscenes, or the experimental 120 fps build. |
| Performance overlay detail | On the Retroid at 1× with Turnip, all four modes switched in-game. The diagnostic CSV continued across visible modes, and Off stopped sampling. The idle apple scene presented at 59.9–60.0 fps with Off, Minimal, and Full. | The short CPU samples varied even with the overlay Off. They do not isolate overhead or establish performance in busier scenes. |
| Compiled build transfer | A compatible compiled game and shader ZIP exported from the OnePlus imported on the Retroid with bootstrap 0.3.5. The game data was transferred separately. | The ZIP contains native code derived from the game, not saves, game data, settings, keys, or drivers. See [compiled build transfer](BUILD.md#move-a-compiled-build-to-another-android-device) for private use between your own devices. |
| Android save transfer | A signed development APK on the Retroid imported a plaintext save alongside an unused 65 MiB deleted-slot file. A mixed retail backup offered the plaintext autosave and an authenticated encrypted slot. Selecting the recovered slot preserved the previous save, exported the recovered payload byte for byte, and loaded into gameplay with Continue. | Tested ZIP import and export at 30 fps. Orphan recovery when a vacant index record retains its salt passed a synthetic native test, not a separate device replay. |
| In-game cog preview | A signed preview installed over bootstrap 0.3.5 without clearing data. Tapping the cog opened the real menu with Recenter and Share Log, and the game reused its compiled cache. Settings remained byte-identical and the runtime presented near 30 fps with Turnip. | The Android 15 gesture-navigation check used an isolated NativeActivity surface and passed 35 UI assertions. It did not run the ARM64 game or verify gyro calibration there. The Retroid check used the preview before the 0.3.6 version bump. |

The [timing investigation](meta/fps60_status.md) separates prerecorded playback from the in-engine opening, records the native clock measurements, and gives replay steps.

## PC and phone build times

The PC and OnePlus 0.3.8 tests started from the same decrypted PCSA00011 01.01
inputs and built both frame rates plus all 617 shaders. These are single runs.

| Device | Time | What was timed |
| --- | ---: | --- |
| Ryzen 7 7700, Linux, bootstrap 0.3.8 recipe | 10m 44s | Build the shared guest and translate shaders. Writing the two ZIPs took another 4s. |
| Same PC, bootstrap 0.3.9 recipe | 7m 36s | Same dump and PC builder. The optimized recipe took 29% less build time. ZIP packaging took another 4s. |
| OnePlus | About 47m 12s | First Play with an empty cache until the build log recorded completion. Second Play reused both cache entries. |
| Retroid Pocket 6, earlier bootstrap | About 22m | An earlier cold, dual-rate build. Different device and build, not a controlled comparison. |
| Retroid Pocket 6, optimized test APK | 15m 18s | One cold build with shared discovery and two Clang workers. Built both rates and all 617 shaders. |

The PC took about one quarter of the OnePlus time in this run. PKG decryption,
USB transfer, and ZIP import were not included in that comparison. The PC-built
cache imported on the OnePlus and presented frames about 15 seconds after Play
at the selected 60 fps, without rebuilding. The PC PKG path was checked for
invalid arguments, license size, and key bundles; a real PKG was not built end
to end in this run.
The 0.3.9 PC build produced a byte-identical guest and shader files compared
with the 0.3.8 PC archive tested on the OnePlus. The compiled ZIP records the new
game cache key and must be imported on a matching Android build.

The recipe translates the guest separately for each frame rate, then merges
the results before native compilation. The OnePlus build logged 21,014 shared
functions and 100 mode-dependent functions. The merged library compiled in
88 translation units, one at a time. Building both variants adds translation
work, but the earlier 22-minute Retroid build also supported both modes. The
tests did not capture comparable CPU clock and thermal traces, so they do not
explain the OnePlus gap. Switching frame rates does not invalidate either cache.

The optimized Retroid build reused stock discovery for the 60 fps pass, then
compiled the 88 native files with at most two Clang workers. Generation took
5m 45s and native compilation took 8m 19s. The patched C and boot patches
matched independent discovery byte for byte, and the Retroid booted the new
cache at 60 fps on the Qualcomm System driver. The run was about seven minutes
shorter than the historical Retroid build. The changes ran together, so this
does not isolate either change's contribution.

## Intermittent rendering issues

- **Dialogue text flashes in the top-left.** Reported when tapping to advance a dialogue bubble: the same text briefly appears outside the bubble, then disappears. The 60 fps recording of two advances in the Kat/Dusty dialogue showed the old text clear and the next line appear normally. A later retry also did not reproduce the flash. On recurrence, note the line being advanced and whether the flashed text is the outgoing or incoming line. Capture the tap and the next few frames before changing settings.
- **Transient green artifacts.** Green rendering artifacts sometimes appear and clear on their own. No affected frame or exact timestamp was captured. The checked bootstrap session ran at 60 fps and 2× on the Qualcomm System driver, using framebuffer-fetch path B. The runtime log and game-process logcat showed no missing shader, Vulkan error, or device loss. The guest logged repeated `gheap mspace: out of memory` warnings, but none can be tied to a green frame. There is no evidence yet that this is the previously fixed duplicate viewport. Capture the scene and device time first; then compare System and Turnip at the same frame rate and render scale if the scene can be replayed.

## What changed

- **Timing.** At 60 fps the opening demo was still advancing 2,500 ticks per update even though the master clock used 1,250. The stage-2 patch matches the demo's step to the master step without changing authored frame times. The separate airborne damping patch preserves the original wall-time retention rate. Both patch manifests verify 227 entries with no rejects. The 120 fps adjustments have not been replayed.
- **Rendering.** A transparency pass uses a 360×204 Vita viewport and writes a four-sample, 2×2 grid into a 720×408 target. The single-sample Vulkan backend now maps that logical viewport across the full attachment for that layout. Ordinary half-resolution passes stay separate.
- **On-device compilation.** The launcher runs the bundled tools from its installed native library directory. It compiles common functions once and includes both versions of changed functions. The game library and shaders are cached separately by build inputs, not by APK update time or frame rate. Play selects the function versions and boot data patches before starting the guest. No separate Termux installation or phone download is required.
- **Launcher and menu.** Setup imports game files, prepares a build if
  needed, and opens Ready to play. Graphics and controls are in Launcher
  settings. Current source opens the in-game menu on one Back press and
  shows the cog only when on-screen touch controls are visible.

## Before any public binary release

- The standard APK uses the private key-bearing importer. The bootstrap accepts a decrypted ZIP or a PKG with a matching license. PKG import can fetch Vita3K sources on demand or use a local `.grkeys` file offline. The bootstrap APK does not include Vita keys, game data, or precompiled game output.
- The dump importer rejects bad ELF and archive hashes, missing files, unexpected paths, duplicate entries, and cancellation without publishing a partial install.
- Earlier 0.3.0 and 0.3.1 audits led to resolving symlinked Termux notices, removing gdbm, Readline, and liblzma, and inventorying the NDK files. Those historical candidates are not the current release baseline.
- The signed bootstrap 0.3.5 workflow passed its payload and signer checks, and its compiled-build export/import path was exercised between the OnePlus and Retroid. The 0.3.6 menu code was then exercised in an in-place Retroid preview and on an Android 15 gesture-navigation UI fixture. These checks do not establish correct 60 fps cutscene timing, first Play from an empty cache for 0.3.6, or complete gameplay coverage.
