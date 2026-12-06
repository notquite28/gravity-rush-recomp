# Repository Guidelines

## Project Overview

Native Android port of *Gravity Rush* with an experimental Windows host built
from source. Translate the original ARMv7 code ahead of time and replace Vita
APIs with native implementations. Use an owned PCSA00011 version 01.01 dump.
No emulator or interpreter ships with the game; Unicorn is a test dependency.

## Architecture & Data Flow

- `recomp/` reads decrypted `eboot.bin.elf` and emits C, function tables, and boot
  data patches. `runtime/core/boot.c` maps ELF data segments and starts guest
  threads. Imports dispatch by NID through subsystem `RtExport` tables.
- `runtime/platform.h` separates guest services from Android and SDL2 hosts.
  Guest threads share memory but own separate `GuestCtx` and TLS state.
- `shadertool/` translates GXP offline into hash-keyed SPIR-V and reflection JSON.
  GXM consumes these together. Keep translator metadata, shader ABI, and Vulkan
  bindings consistent; GXM does not compile game shaders during gameplay.
- Standard Android packages separate 30/60 fps game libraries. The key-free
  ARM64 bootstrap builds one selectable guest module on-device and caches game
  code and shaders separately. `main.cpp` validates and loads that guest module
  against the native host ABI before booting it in `:game`.
- Launcher preferences become `gr_settings.txt`; `gr_env.txt` overrides them.
  First-run setup is Import → Graphics → Controls → Ready. The in-game cog uses
  a non-focusable `PopupWindow`, because ordinary overlay views do not render
  reliably over the `NativeActivity` surface.

## Key Directories

| Path | Use |
| --- | --- |
| `recomp/`, `recomp/test/` | ARM/Thumb discovery, C emission, Unicorn comparisons. |
| `runtime/core/` | Boot, imports, memory, threads, files, saves. |
| `runtime/gxm/`, `shadertool/` | Graphics API decoding, Vulkan scenes/submission, shader translation. |
| `runtime/media/`, `runtime/input/` | Audio/video and controller/touch/motion adapters. `media_all.c` includes `.inc.c` files; do not compile them separately. |
| `android/app/src/main/` | Java launcher/menu, NDK host, importer, resources. |
| `android/tools/` | Bootstrap staging, separate game/shader recipes, cache keys, payload audit, focused Java tests. |
| `desktop/`, `tools/`, `meta/` | Windows SDL2 host, patch generators, analysis and dated test evidence. |

## Development Commands

Run from the root unless shown otherwise. Set absolute paths for `elf`, `glslang`,
`kit`, and `cache`; keep private inputs and staging outside the checkout.

```sh
python recomp/main.py --elf "$elf"
python tools/patches60.py --only-60 --elf "$elf"
python recomp/main.py --elf "$elf" --patches meta/patches_60fps.json --stage 2 --out gen60s2
(cd shadertool && python scan.py "$elf" && GLSLANG="$glslang" python build_all.py)
```

- Private standard Android: `bash android/ci_build_arm64.sh /absolute/private-inputs`.
  With matching generated code/assets staged:
  `(cd android && bash ./gradlew assembleDebug -Pabis=arm64-v8a -Pbuild60=true)`.
  This still runs the native build. `-Pprebuilt=DIR` bypasses CMake and requires
  the correct libraries under ABI subdirectories.
- Bootstrap: stage with `python android/tools/stage_bootstrap.py --ndk
  "$ANDROID_HOME/ndk/27.0.12077973" --capstone-python "$bindings" --out "$kit"
  --cache "$cache"`, where `bindings` is the parent of the Capstone package.
  Build with `(cd android && bash ./gradlew assembleRelease -PbootstrapTools="$kit")`.
  Do not combine `bootstrapTools` with `prebuilt`, `genDir`, `build60=true`, or
  non-ARM64 ABIs. See `BUILD.md` for complete staging prerequisites.
- Audit: `python android/tools/verify_bootstrap_apk.py "$apk" "$kit"`, before and
  after signing. Align before signing; verify certificate, package/version,
  non-debuggability, and `zipalign -c -P 16 4 "$apk"` separately.
- Experimental Windows host: see [BUILD.md](BUILD.md#manual-generation-and-windows)
  for the MinGW-w64 build of `grport.exe`. The empty function-table fallback
  compiles but cannot run the game. The WSL 2 PC builder produces Android
  import ZIPs, not `grport.exe`.
- Lint: no repo-wide lint command. `(cd shadertool && python lint_rbw.py)` checks
  shader register reads; inspect the report.

## Code Conventions & Common Patterns

- Match nearby C, C++, Python, and Java formatting; do not introduce a framework
  or alternate convention for a local change.
- Guest addresses/layouts stay 32-bit on 64-bit hosts. Use `GuestCtx` memory
  helpers, not host pointers in guest structs. Import adapters use `ARG`/`RET`;
  respect the import's actual FP ABI and AAPCS argument alignment.
- Register imports in sentinel-terminated `RtExport` arrays. Keep platform
  dependencies behind `platform.h`. GXM recording is thread-local; display
  callbacks wait for GPU completion.
- Keep import/build/download work off the UI thread. Deliver results to the
  current live Activity, not a destroyed instance. Preserve worker state across
  recreation; honor cancellation before publishing files or launching.
- Validate temporary output before publishing it. Cache hashes cover inputs,
  recipes, and contracts, not timestamps or APK versions. Bump
  `GR_GUEST_ABI_VERSION` in `runtime/guest_host_abi.h` for incompatible exported
  symbols/layouts/loader protocols, not ordinary host implementation changes.
  Update `runtime/gxm/SHADER_ABI.md` for shader contract changes.
- Fix generators, not `gen*/` or the input ELF. FPS patches belong in
  `tools/patches60.py`; distinguish per-frame constants from elapsed time.
- Keep failures visible and cleanup partial output. Do not silently replace a
  missing FPS library with another variant. `android/package_apk.sh` has such
  fallbacks and cannot verify a dual-rate build.

## Important Files

- `runtime/guest.h`, `runtime/guest_host_abi.h`, `runtime/core/rt_export.h`,
  `runtime/core/boot.c`: guest execution and import contracts.
- `runtime/gxm/gxm_api.cpp`, `gxm_vk_core.cpp`, `gxm_vk_draw.cpp`: call decoding,
  Vulkan setup/submission, scene/draw recording. Paths are under `runtime/gxm/`.
- `android/app/src/main/java/com/gravityport/app/LauncherActivity.java`,
  `MainActivity.java`, `GameBuild.java`, `GameBuildCache.java`,
  `GameBuildTransfer.java`, `BootstrapReleaseCheck.java`, `BootstrapUpdate.java`:
  setup, menu, build lifecycle, compatibility, transfer, and in-place updates.
  Check update size, digest, package, version, and signer before handing the
  APK to Android's user-confirmed installer.
- `android/app/src/main/cpp/main.cpp`, `platform_android.cpp`, `desktop/main.c`:
  native entry points and platform services.
- `CMakeLists.txt`, `android/app/build.gradle`,
  `android/app/src/main/cpp/CMakeLists.txt`: active build configuration.
- `README.md`, `BUILD.md`: current usage/build instructions. `PROGRESS.md` and
  `meta/fps60_status.md`: dated evidence and limits. Historical analysis in
  `DESIGN.md`/`meta/` does not override current source or device observations.

## Runtime/Tooling Preferences

Use C11/C++17, CMake/Ninja, Python 3 with Capstone, and glslang. Bootstrap staging
requires Python 3.12+, GNU `ar`, and `patchelf`. No Node/Bun project toolchain.
Android uses the Gradle wrapper, JDK 21, Java source level 17, SDK 35, build-tools
35.0.0, NDK 27.0.12077973, and CMake 3.31.6. Dependencies include volk,
Vulkan-Headers, and FAAD2 via `tools/fetch_aac.ps1`; bootstrap packages are pinned
in `android/tools/bootstrap-termux.lock`.

- Never commit dumps, licenses, keys, keystores, generated game code/metadata,
  translated game shaders, APKs, compiled-build ZIPs, saves, or private logs.
- Only the audited key-free bootstrap is eligible for public binary release.
  The standard APK contains private material. Obtain authorization before
  publishing, dispatching CI, installing, or manipulating a device.
- Preserve data with same-signer, same-package updates and increasing release
  version codes. Do not uninstall or clear storage to bypass a signing/cache
  problem. Compare `assets/game-build-keys.json` before promising cache reuse.
- Public binaries need matching source/build scripts and dependency source
  access under `THIRD_PARTY_NOTICES.md`, including FAAD2 and libiconv with its
  matching Termux recipe. Assets may be consolidated; do not remove source
  access just to reduce release clutter. Never publish private compiled exports.

## Testing & QA

- No unified runner or coverage threshold. Run the smallest checks covering the
  change after the final edit and report exactly what passed and what was not
  exercised. Packaging checks do not prove gameplay.
- Recompiler: generate into scratch with `python recomp/main.py --elf "$elf"
  --only HEXADDR --out "$scratch/gen"` and inspect `recomp_stats.json`.
  `--only` can delete old output chunks. The MinGW/Unicorn harness supports
  `python recomp/test/difftest.py insn --n-funcs 20`; inspect mismatch results,
  not just exit status. Follow its platform/toolchain requirements.
- Runtime: compile the touched `rt_*` target. Use bounded `media_test` input/decode
  checks or standalone `gxm_test --frames 21` for pixels. Compile the three
  shaders in `runtime/gxm/test/shaders/` first; CMake does not generate them.
- Android: `DeviceSensorsTest.java` has a Java `main`; compile it together with
  `DeviceSensors.java` into scratch. `GameBuildTransferTest.run(Context)` needs
  an Android instrumentation wrapper; no checked-in generic runner exists.
  Verify changed UI on an actual Android surface, not source assertions.
- Shader generation: require a nonzero manifest count and all shaders translated.
  FPS patches require zero rejects plus affected-scene replay. Stock ELF
  behavior is not an oracle for intentionally changed timing.
- On device, check `fps=` for selected mode, `PERF fps:` for presentation, and
  `Vulkan driver:` for actual driver. A loader-open line is not driver proof;
  host FPS alone does not establish applied guest patches. Compare matching
  visual landmarks at matched settings and exclude loading/input waits.
- Bootstrap 0.3.8 fixes the two measured 60 fps opening intervals. Recommend
  30 fps on earlier releases for original opening timing. The
  [Retroid replay](meta/fps60_status.md) does not verify physics or other
  cutscenes.
- Preserve saves, keep captures short and private, and ask the user for physical
  input when injected touches do not advance the scene. Do not repeatedly poll
  screenshots or interrupt the device after handing it back.
