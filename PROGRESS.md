# Project progress

This derivative starts from [h5nlol/GRportStaticRecomp](https://github.com/h5nlol/GRportStaticRecomp). See [BUILD.md](BUILD.md) for build and device instructions. Keep APKs and private inputs local.

## Bootstrap 0.3.6

Android version code 9. This patch replaces the separate Recenter and Share log
shortcuts with a persistent top-right settings cog. Both actions remain in the
menu, along with performance controls, touch controls, settings, and Quit.
The old hide-shortcuts preference cannot hide the cog.

The release retains the compatible 0.3.5 game and shader build identities.
It does not change the guest timing patches or fix the fast 60 fps in-engine
intro. Keep using 30 fps for original timing.

## Verified on the Retroid Pocket 6

| Area | Result | Limit |
| --- | --- | --- |
| Standard Android APK | The signed arm64 package has distinct 30 fps and stage-2 60 fps game libraries. It installs as `com.gravityport.app`. | The standard package includes generated game code, shaders, and the current importer’s console key material. |
| GPU selection | The launcher can select System or import a trusted driver ZIP. It also offers the pinned Turnip v27 R2 fetch. The device reported Mesa Turnip in `Vulkan driver:` when tested with R2. | A custom loader-open message alone does not establish which driver Vulkan selected. Retest graphics changes on matched driver, scene, and render settings. |
| Opening cutscene at 60 fps | The installed standard build reached the follow-up dialogue and returned control to Kat. | The heavier scene still dipped to about 46 fps at 1×. Graphics profiling showed more time waiting for the GPU. The 0.75× preset was not benchmarked in that comparison. |
| Translucent duplicate viewport | The quadrant duplicate was absent in the checked device frame. The Vulkan pixel test passed at 1× and 1.5×. | This checks the affected pass, not every transparency effect or driver. |
| Offline Android bootstrap | The Retroid built the shared guest module and all 617 shaders. With the original `args.txt`, the same cache presented at 29.3 and 58.4 fps during the first 10 seconds of the corresponding launches. Switching rates did not rebuild the module or shaders. | The first shared build took about 22 minutes. The opening cutscene result above is from the standard build. |
| Bootstrap PKG import | The Retroid imported PCSA00011 01.01 using only the PKG and matching `work.bin` with **Download Vita3K sources and import**. It returned to Play in about 19 seconds. The installed ELF, archive, and startup arguments matched their expected hashes, and no temporary import directory remained. An earlier test verified manual key-bundle import. | This test verified the import, not first Play or gameplay. |
| Bootstrap 0.3.5 matched cutscene timing | At the same 1x resolution and Turnip driver, matching in-engine opening and post-fall camera segments took roughly half as long at 60 fps. The prerecorded movie matched playback speed between modes. Both modes presented near their requested rates. | Cutscene timing remains incorrect at 60 fps. This comparison did not isolate the physics solver or establish a root cause. Use 30 fps. |
| Compiled build transfer | A compatible compiled game and shader ZIP exported from the OnePlus imported on the Retroid with bootstrap 0.3.5. The game data was transferred separately. | The ZIP contains native code derived from the game, not saves, game data, settings, keys, or drivers. Only import trusted exports. |
| In-game cog preview | A signed preview installed over bootstrap 0.3.5 without clearing data. Tapping the cog opened the real menu with Recenter and Share Log, and the game reused its compiled cache. Settings remained byte-identical and the runtime presented near 30 fps with Turnip. | The Android 15 gesture-navigation check used an isolated NativeActivity surface and passed 35 UI assertions. It did not run the ARM64 game or verify gyro calibration there. The Retroid check used the preview before the 0.3.6 version bump. |

The earlier `subtitlemovie.mp4` audio-thread comparison measured the prerecorded movie, not in-engine animation. The later matched camera recordings confirm a separate 60 fps timing bug. Measurements, reproduction steps, evidence location, and next investigation targets are in [meta/fps60_status.md](meta/fps60_status.md).

## Intermittent rendering issues

- **Dialogue text flashes in the top-left.** Reported when tapping to advance a dialogue bubble: the same text briefly appears outside the bubble, then disappears. The 60 fps recording of two advances in the Kat/Dusty dialogue showed the old text clear and the next line appear normally. A later retry also did not reproduce the flash. On recurrence, note the line being advanced and whether the flashed text is the outgoing or incoming line. Capture the tap and the next few frames before changing settings.
- **Transient green artifacts.** Green rendering artifacts sometimes appear and clear on their own. No affected frame or exact timestamp was captured. The checked bootstrap session ran at 60 fps and 2× on the Qualcomm System driver, using framebuffer-fetch path B. The runtime log and game-process logcat showed no missing shader, Vulkan error, or device loss. The guest logged repeated `gheap mspace: out of memory` warnings, but none can be tied to a green frame. There is no evidence yet that this is the previously fixed duplicate viewport. Capture the scene and device time first; then compare System and Turnip at the same frame rate and render scale if the scene can be replayed.

## What changed

- **Timing.** The game originally retained 95% of sideways airborne velocity every frame. Applying that same factor twice as often at 60 fps made Kat miss the next gravity volume during the scripted fall. The stage-2 patch takes the square root of the authored retention factor per 60 fps step, leaving the 30 fps code unchanged. The experimental 120 fps recipe uses a fourth root. The 60 and 120 fps patch manifests each verified 226 entries with no rejects; 120 fps gameplay was not reverified.
- **Rendering.** A transparency pass uses a 360×204 Vita viewport and writes a four-sample, 2×2 grid into a 720×408 target. The single-sample Vulkan backend now maps that logical viewport across the full attachment for that layout. Ordinary half-resolution passes stay separate.
- **On-device compilation.** The launcher runs the bundled tools from its installed native library directory. It compiles common functions once and includes both versions of changed functions. The game library and shaders are cached separately by build inputs, not by APK update time or frame rate. Play selects the function versions and boot data patches before starting the guest. No separate Termux installation or phone download is required.
- **Launcher and menu.** First-time setup follows Import, Graphics, Controls, and Ready. Settings are grouped into Graphics, Controls, Saves & data, and App, with Play always visible. The in-game top-right cog replaces separate Recenter and Share log shortcuts and opens the existing menu without relying on a held Back gesture. The cog cannot be hidden by the old shortcut-visibility preference.

## Before any public binary release

- The standard APK uses the private key-bearing importer. The bootstrap accepts a decrypted ZIP or a PKG with a matching license. PKG import can fetch Vita3K sources on demand or use a local `.grkeys` file offline. The bootstrap APK does not include Vita keys, game data, or precompiled game output.
- The dump importer rejects bad ELF and archive hashes, missing files, unexpected paths, duplicate entries, and cancellation without publishing a partial install.
- Earlier 0.3.0 and 0.3.1 audits led to resolving symlinked Termux notices, removing gdbm, Readline, and liblzma, and inventorying the NDK files. Those historical candidates are not the current release baseline.
- The signed bootstrap 0.3.5 workflow passed its payload and signer checks, and its compiled-build export/import path was exercised between the OnePlus and Retroid. The 0.3.6 menu code was then exercised in an in-place Retroid preview and on an Android 15 gesture-navigation UI fixture. These checks do not establish correct 60 fps cutscene timing, first Play from an empty cache for 0.3.6, or complete gameplay coverage.
