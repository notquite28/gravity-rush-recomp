# Project progress

This derivative starts from [h5nlol/GRportStaticRecomp](https://github.com/h5nlol/GRportStaticRecomp). See [BUILD.md](BUILD.md) for build and device instructions. Keep APKs and private inputs local.

## Verified on the Retroid Pocket 6

| Area | Result | Limit |
| --- | --- | --- |
| Standard Android APK | The signed arm64 package has distinct 30 fps and stage-2 60 fps game libraries. It installs as `com.gravityport.app`. | The standard package includes generated game code, shaders, and the current importer’s console key material. |
| GPU selection | The launcher can select System or import a trusted driver ZIP. It also offers the pinned Turnip v27 R2 fetch. The device reported Mesa Turnip in `Vulkan driver:` when tested with R2. | A custom loader-open message alone does not establish which driver Vulkan selected. Retest graphics changes on matched driver, scene, and render settings. |
| Opening cutscene at 60 fps | The installed standard build reached the follow-up dialogue and returned control to Kat. | The heavier scene still dipped to about 46 fps at 1×. Graphics profiling showed more time waiting for the GPU. The 0.75× preset was not benchmarked in that comparison. |
| Translucent duplicate viewport | The quadrant duplicate was absent in the checked device frame. The Vulkan pixel test passed at 1× and 1.5×. | This checks the affected pass, not every transparency effect or driver. |
| Offline Android bootstrap | The phone built the stock guest module, generated all 617 shaders, and presented frames. First build took about 17 minutes. A second Play reused the completed cache. It installs alongside the standard app as `com.gravityport.app.bootstrap`. | Device testing used already-extracted owned game data. The full PKG + `work.bin` flow and a complete 60 fps bootstrap build and boot remain to be tested. |

## What changed

- **Timing.** The game originally retained 95% of sideways airborne velocity every frame. Applying that same factor twice as often at 60 fps made Kat miss the next gravity volume during the scripted fall. The stage-2 patch takes the square root of the authored retention factor per 60 fps step, leaving the 30 fps code unchanged. The experimental 120 fps recipe uses a fourth root. The 60 and 120 fps patch manifests each verified 226 entries with no rejects; 120 fps gameplay was not reverified.
- **Rendering.** A transparency pass uses a 360×204 Vita viewport and writes a four-sample, 2×2 grid into a 720×408 target. The single-sample Vulkan backend now maps that logical viewport across the full attachment for that layout. Ordinary half-resolution passes stay separate.
- **On-device compilation.** The launcher runs the bundled compiler tools from its installed native library directory. It builds the imported ELF with a bounded decoder cache and compiles generated C in shards. A branch-to-table bound fix lets recompile discovery match the host stock baseline without bundled Ghidra sidecars. Stock phone generation matched the host for 21,114 discovered functions. The 60 fps sidecar-free host generation matched the patched reference. A completed build publishes a read-only guest module and validated shaders to app-private storage, keyed by installed APK update and frame rate; a partial build is not playable. No separate Termux installation or phone download is required to compile.

## Before any public binary release

- The current PKG importer inherits its key handling from upstream. Its console key constants come from the local build-time `keys_private.h`, not from the user’s `work.bin`, and are compiled into `libgrimport.so` in both APK variants. The license supplies a separate title-specific key. The bootstrap does not yet support a user-supplied console key file or direct import of a decrypted game dump in the launcher.
- To ship an APK without console keys, implement either runtime import of a separate user-supplied Vita key file or a decrypted-dump input that omits the key-based importer. Recheck the actual APK contents and applicable redistribution terms, including the bundled toolchain notices and corresponding source requirements.
- Verify fresh install and import, first build and cache reuse at 30 and 60 fps, invalid inputs, cancellation and retry, and the same rendering scene on the drivers being compared. Stick to local or expressly authorized private builds until then.
