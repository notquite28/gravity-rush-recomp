# Repository Guidelines

## Project overview

This is a native port of the PS Vita game *Gravity Rush* for Android and Windows. It compiles the original ARMv7 game logic ahead of time and replaces the Vita system APIs in native code. Work from your own legally obtained PCSA00011 01.01 dump. No emulator or interpreter ships with the port; Unicorn is for tests only.

## Architecture & data flow

- `recomp/` translates the decrypted ELF into C, a guest function table, and boot-time data patches. The host executes the compiled C. `rt_boot()` still maps the original ELF's segments into guest memory for data and starts the guest entry point on a guest thread.
- Guest imports dispatch by NID to native Vita API implementations. The runtime asks the host for display, input, audio, and filesystem services through `runtime/platform.h`. The Android launcher stages the user's imported data and starts the selected native library in `:game`.
- `shadertool/` translates GXP to hash-keyed SPIR-V and reflection JSON offline. GXM loads those files; it does not compile the game's shaders at runtime. Keep the generator, reflection metadata, and Vulkan bindings in sync when changing the shader ABI.

## Key directories

| Path | Start here when changing |
| --- | --- |
| `recomp/`, `recomp/test/` | ARM/Thumb decoding, C emission, and instruction-level comparisons. |
| `runtime/core/` | Guest boot, memory, imports, threads, files, and saves. |
| `runtime/gxm/`, `shadertool/` | Vita graphics and shader translation. In GXM, `gxm_api.cpp` decodes guest calls, `gxm_vk_core.cpp` owns Vulkan setup and submission, and `gxm_vk_draw.cpp` records scenes and draws. |
| `runtime/media/`, `runtime/input/` | Audio/video, controller, touch, and motion adapters. `media_all.c` includes media `.inc.c` files; don't compile them separately. |
| `android/`, `desktop/` | Java launcher and NDK host; Windows SDL2 host. |
| `tools/`, `meta/` | Patch generators, Ghidra metadata scripts, and technical notes. |

## Development commands

Stage matching analysis metadata under `meta/`. Run generation from the repo root using absolute paths for `elf` and `glslang`:

```sh
python recomp/main.py --elf "$elf"                       # stock 30 fps into gen/
python tools/patches60.py --only-60 --elf "$elf"
python recomp/main.py --elf "$elf" --patches meta/patches_60fps.json --stage 2 --out gen60s2
(cd shadertool && python scan.py "$elf" && GLSLANG="$glslang" python build_all.py)
```

- **Android:** `bash android/ci_build_arm64.sh /path/to/private-inputs` stages inputs, generates code and shaders, and verifies the signed APK. With inputs and outputs already staged, use `(cd android && bash ./gradlew assembleDebug -Pabis=arm64-v8a -Pbuild60=true)`. The dual build requires stock `gen/` plus `gen60s2/`; it does not package 120 fps. Install with `adb install -r android/app/build/outputs/apk/debug/app-debug.apk` using the same signing key, then launch with `adb shell am start -n com.gravityport.app/.LauncherActivity`.
- **Windows:** With MinGW-w64 and SDL2 set up, run `cmake -S . -B build -G Ninja -DGR_MAX_GEN_JOBS=2` and `cmake --build build --target grport`. Run `build/grport.exe --app APP_DIR --eboot ELF`. The empty function-table fallback can compile but cannot run the game.
- **Lint:** No repo-wide lint command. `python lint_rbw.py` from `shadertool/` checks shader register reads; inspect its report.

## Code conventions & common patterns

- Match nearby C, C++, Python, and Java. Guest addresses are 32-bit even on a 64-bit host. Use the `GuestCtx` memory helpers and explicit guest layouts, never host pointers in guest structs. Import adapters use `ARG` and `RET` for integer ABI values; match the import's actual FP calling convention.
- Register Vita imports in the subsystem's sentinel-terminated `RtExport` table. Keep platform details behind `platform.h`. Guest threads share memory but have separate `GuestCtx` and TLS. GXM scene recording is thread-local; display callbacks wait for GPU completion.
- Android launcher preferences feed `gr_settings.txt`; the game reads `gr_env.txt` last for local overrides. Keep blocking imports off the UI thread and publish results back to the live Activity. Driver selection applies on the next Play.
- Change generators, not `gen*/`, and keep the input ELF unchanged. FPS changes belong in the verified patch pipeline (`meta/timing.md`, `tools/patches60.py`); scale per-frame constants separately from elapsed-time values.

## Important files

- `runtime/guest.h`, `runtime/core/rt_export.h`, `runtime/core/boot.c`: guest ABI, import adapters, and startup. `DESIGN.md` explains the contracts; prefer current source for details.
- `runtime/gxm/SHADER_ABI.md`: shader bindings and reflection contract. `recomp/README.md`: emitter interface and generation options.
- `CMakeLists.txt`, `android/app/build.gradle`, `android/app/src/main/cpp/CMakeLists.txt`: active build configuration. `LauncherActivity.java` and native `main.cpp` under `android/app/src/main/` are the Android entry points; `desktop/main.c` is the Windows entry point.
- `android/ci_build_arm64.sh` and `.github/workflows/android.yml` package the private standard APK. `.github/workflows/android-bootstrap.yml`, `android/tools/stage_bootstrap.py`, and `android/tools/verify_bootstrap_apk.py` build and audit the key-free ARM64 candidate. Don't use `android/package_apk.sh` to verify FPS variants; it can substitute libraries under missing variant names.

## Runtime/tooling preferences

Use C11/C++17, CMake and Ninja, Python 3 with Capstone for recompilation, and glslang for shaders. There is no Node or Bun toolchain. GXM needs volk and Vulkan-Headers; media uses FAAD2 via `tools/fetch_aac.ps1`. For Android use the Gradle wrapper, JDK 21, SDK 35, build-tools 35.0.0, NDK 27.0.12077973, and CMake 3.31.6.

Keep game dumps, game licenses, keys, keystores, generated game code and metadata, translated game shaders, and private logs out of commits and releases. Do not commit APKs. Only the audited key-free bootstrap is eligible for a public binary release, subject to the redistribution terms in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md). Do not publish or dispatch builds without authorization.

## Testing & QA

- **Recompiler:** Use `python recomp/main.py --elf "$elf" --only HEXADDR --out "$scratch/gen"` and inspect `recomp_stats.json`. `--only` can remove old chunks in the output directory, so use scratch. The Windows/MinGW `recomp/test/difftest.py` harness compares with Unicorn; scope `insn` using `--n-funcs` and inspect its results, not just the exit code. For FPS patches, require zero rejected patches and replay the affected scene; the stock ELF is not an oracle for changed timing.
- **Runtime:** Build the touched `rt_*` target for compile checks. For behavior, use `runtime/media/test/` (`media_test input` or a bounded decode) or the Windows/MinGW standalone `runtime/gxm/` build (`gxm_test --frames 21` for pixel checks). Compile the three test shaders in `runtime/gxm/test/shaders/` with glslang first; CMake doesn't generate them.
- **Shaders and Android:** Check `shadertool/out/manifest.json` for a nonzero count with all shaders translated. APK CI verifies packaging, not gameplay. On device, replay the affected scene at matched settings. Check startup `fps=` for the selected binary, `PERF fps:` for presentation rate, and `Vulkan driver:` for the actual driver. A loader-open line is not driver proof. Preserve saves and keep captures to the minimum needed.

There is no unified test runner or coverage threshold. Run the smallest check that exercises the change and report what you verified.
