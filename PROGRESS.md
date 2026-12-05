# Project progress

This derivative starts from [h5nlol/GRportStaticRecomp](https://github.com/h5nlol/GRportStaticRecomp). See [BUILD.md](BUILD.md) for build and device instructions. Keep APKs and private inputs local.

## Verified on the Retroid Pocket 6

| Area | Result | Limit |
| --- | --- | --- |
| Standard Android APK | The signed arm64 package has distinct 30 fps and stage-2 60 fps game libraries. It installs as `com.gravityport.app`. | The standard package includes generated game code, shaders, and the current importer’s console key material. |
| GPU selection | The launcher can select System or import a trusted driver ZIP. It also offers the pinned Turnip v27 R2 fetch. The device reported Mesa Turnip in `Vulkan driver:` when tested with R2. | A custom loader-open message alone does not establish which driver Vulkan selected. Retest graphics changes on matched driver, scene, and render settings. |
| Opening cutscene at 60 fps | The installed standard build reached the follow-up dialogue and returned control to Kat. | The heavier scene still dipped to about 46 fps at 1×. Graphics profiling showed more time waiting for the GPU. The 0.75× preset was not benchmarked in that comparison. |
| Translucent duplicate viewport | The quadrant duplicate was absent in the checked device frame. The Vulkan pixel test passed at 1× and 1.5×. | This checks the affected pass, not every transparency effect or driver. |
| Offline Android bootstrap | The Retroid built the shared guest module and all 617 shaders. With the original `args.txt`, the same cache presented at 29.3 and 58.4 fps during the first 10 seconds of the corresponding launches. Switching rates did not rebuild the module or shaders. | The first shared build took about 22 minutes. The opening cutscene result above is from the standard build. |
| Bootstrap PKG import | The Retroid imported PCSA00011 01.01 using only the PKG and matching `work.bin` with **Download Vita3K sources and import**. It returned to Play in about 19 seconds. The installed ELF, archive, and startup arguments matched their expected hashes, and no temporary import directory remained. An earlier test verified manual key-bundle import. | This test verified the import, not first Play or gameplay. |

The opening pre-rendered `subtitlemovie.mp4` ran its audio thread for 14.51 s at 30 fps and 14.46 s at 60 fps in matched logs. This does not measure the animation or transitions of in-engine scenes. Compare the same automatic scene segment at both rates, without advancing dialogue, before changing the timing patches.

## Intermittent rendering issues

- **Dialogue text flashes in the top-left.** Reported when tapping to advance a dialogue bubble: the same text briefly appears outside the bubble, then disappears. The 60 fps recording of two advances in the Kat/Dusty dialogue showed the old text clear and the next line appear normally. A later retry also did not reproduce the flash. On recurrence, note the line being advanced and whether the flashed text is the outgoing or incoming line. Capture the tap and the next few frames before changing settings.
- **Transient green artifacts.** Green rendering artifacts sometimes appear and clear on their own. No affected frame or exact timestamp was captured. The checked bootstrap session ran at 60 fps and 2× on the Qualcomm System driver, using framebuffer-fetch path B. The runtime log and game-process logcat showed no missing shader, Vulkan error, or device loss. The guest logged repeated `gheap mspace: out of memory` warnings, but none can be tied to a green frame. There is no evidence yet that this is the previously fixed duplicate viewport. Capture the scene and device time first; then compare System and Turnip at the same frame rate and render scale if the scene can be replayed.

## What changed

- **Timing.** The game originally retained 95% of sideways airborne velocity every frame. Applying that same factor twice as often at 60 fps made Kat miss the next gravity volume during the scripted fall. The stage-2 patch takes the square root of the authored retention factor per 60 fps step, leaving the 30 fps code unchanged. The experimental 120 fps recipe uses a fourth root. The 60 and 120 fps patch manifests each verified 226 entries with no rejects; 120 fps gameplay was not reverified.
- **Rendering.** A transparency pass uses a 360×204 Vita viewport and writes a four-sample, 2×2 grid into a 720×408 target. The single-sample Vulkan backend now maps that logical viewport across the full attachment for that layout. Ordinary half-resolution passes stay separate.
- **On-device compilation.** The launcher runs the bundled tools from its installed native library directory. It translates the stock and patched ELF, then compiles common functions once and includes both versions of changed functions. The module and shader cache are keyed by APK update, not frame rate. Play selects the function versions and boot data patches before starting the guest. No separate Termux installation or phone download is required.

## Before any public binary release

- The standard APK uses the private key-bearing importer. The bootstrap accepts a decrypted ZIP or a PKG with a matching license. PKG import can fetch Vita3K sources on demand or use a local `.grkeys` file offline. The bootstrap APK does not include Vita keys, game data, or precompiled game output.
- The dump importer rejects bad ELF and archive hashes, missing files, unexpected paths, duplicate entries, and cancellation without publishing a partial install.
- The 0.3.0 Actions build passed its payload and signer checks and remains an encrypted draft. It omits Termux notices stored as symlinks to a shared license package. Updated staging resolves those links and adds the NDK notices; a local release build packaged 31 notice files and passed its payload and signer checks.
- The 0.3.1 candidate drops gdbm, Readline, and liblzma. The remaining libiconv and Zstandard binaries match Termux's ARM64 build checksums. The kit ships 44 inventoried NDK files instead of full header trees, plus the r30 libc++ and libc++abi license texts. Retroid smoke tests passed for the embedded Python, ARM64 compiler and linker, and shader validator; the APK payload audit also passed. The older encrypted draft is unchanged.
