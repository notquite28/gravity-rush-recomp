# Build guide

Use an owned *Gravity Rush* PCSA00011 01.01 dump. The executable is the decrypted `eboot.bin.elf`, not the encrypted Vita `eboot.bin`. Keep input paths, signing material, intermediate outputs, and APKs private. See [PROGRESS.md](PROGRESS.md) for what has been tested.

## Choose a target

| Build | Runs on | What is in the output |
| --- | --- | --- |
| Standard Android | ARM64, Android 10 or newer, Vulkan 1.1 | Native runtime, distinct 30 fps and stage-2 60 fps game libraries, translated shaders, and the key-bearing importer. |
| Offline Android bootstrap | ARM64, Android 10 or newer, Vulkan 1.1 | Native runtime, Python/Capstone, Clang/lld, glslang, build scripts, and the key-bearing importer. The phone generates the game module and shaders from the imported game. |
| Windows | MinGW-w64 with SDL2 and Vulkan | Executable with compiled game code. Launch with the owned app directory and ELF. |

The two APK builds share a Gradle output filename but have different app IDs. Save separate copies and do not mistake one for the other. Neither is meant for public distribution as built. The bootstrap avoids bundling the game executable, generated native game code, translated shaders, and private analysis sidecars; it **does not** remove console key material from the importer.

## Common dependencies

- Python 3, Capstone (standard CI uses 5.0.6), CMake, Ninja, and a Vulkan-capable target. For host shader generation, set `GLSLANG` to an absolute path to glslang with SPIRV-Tools support; the fallback path is a Windows executable. CI uses glslang 16.6.0.
- Put volk and Vulkan-Headers in `third_party/volk` and `third_party/Vulkan-Headers`. Standard CI pins both to `vulkan-sdk-1.4.328.1`. Fetch FAAD2 2.11.4 with `pwsh -NoProfile -File tools/fetch_aac.ps1` or use the same script in Windows PowerShell.
- For Android, use JDK 21, SDK platform 35, build-tools 35.0.0, NDK 27.0.12077973, and SDK CMake 3.31.6. Use `android/gradlew`. Set `JAVA_HOME` and `ANDROID_HOME`, and accept the SDK licenses. The ARM64 build fetches pinned libadrenotools sources at configure time.

## Standard Android APK

On a Linux build host, prepare a private input directory like this:

```text
private-inputs/
  eboot.bin.elf
  keys_private.h
  debug.keystore
  meta/functions.json
  meta/jumptables.json
```

The metadata must match the dump; `meta/imports.json` and `meta/imports_raw.json` are optional. See [meta/android_build.md](meta/android_build.md) for importer setup and [recomp/README.md](recomp/README.md) for the generator. The input bundle does not need `Gravite.psarc`; the installed game does. Reuse the signing key for APK updates so `adb install -r` can preserve app data.

```sh
export GLSLANG=/absolute/path/to/glslang
bash android/ci_build_arm64.sh /absolute/path/to/private-inputs
adb install -r android/app/build/outputs/apk/debug/app-debug.apk
adb shell am start -n com.gravityport.app/.LauncherActivity
```

This script verifies the supported ELF and signing key, generates both game variants and shaders, stages assets, signs the APK, and checks that its game libraries differ. When the importer header and assets are already staged and both `gen/` and `gen60s2/` have been generated, the packaging-only command is:

```sh
(cd android && bash ./gradlew assembleDebug -Pabis=arm64-v8a -Pbuild60=true)
```

Do not use `android/package_apk.sh` to verify FPS variants. Its fallback can copy an existing library under a missing mode’s filename. The current target does not package 120 fps.

## Offline Android bootstrap

The APK itself is built on a Linux host. It needs no game dump, analysis sidecars, or generated shaders at packaging time. The phone needs an owned `.pkg` and `work.bin` or the supported equivalent license to import the game. The APK’s importer still requires a locally prepared `android/app/src/main/cpp/import/keys_private.h` on the build host. It does not accept a user-supplied console key file on the phone yet.

Install Python 3.12+, GNU `ar`, `patchelf`, and the Capstone Python bindings on the build host. Set `kit` to an absolute empty directory and `cache` to an absolute package-cache directory outside the checkout. Set up the common native dependencies and private importer header first. From the repository root:

```sh
bindings=$(python -c 'import capstone; from pathlib import Path; print(Path(capstone.__file__).parent.parent)')
python android/tools/stage_bootstrap.py --ndk "$ANDROID_HOME/ndk/27.0.12077973" \
  --capstone-python "$bindings" --out "$kit" --cache "$cache"
(cd android && bash ./gradlew assembleDebug -PbootstrapTools="$kit")
adb install -r android/app/build/outputs/apk/debug/app-debug.apk
adb shell am start -n com.gravityport.app.bootstrap/com.gravityport.app.LauncherActivity
```

The staging script downloads or reuses checksum-pinned packages listed in `android/tools/bootstrap-termux.lock`. Network access is for staging on the host, not for building on the phone. Do not combine `bootstrapTools` with `prebuilt`, `genDir`, `build60=true`, or a non-ARM64 ABI. A clean import does not share saves with the standard app. Pick a rate and press Play. The first build at that rate keeps the launcher busy for several minutes; keep it open until the game starts. Completed output lives in app-private `files/game-build/`; `last-build.log` there records build diagnostics. APK updates cause a fresh build. No developer setup or Termux install is needed on the phone.

## Manual generation and Windows

Stage matching metadata under `meta/` when available. Set `elf` and `glslang` to absolute paths before running:

```sh
python recomp/main.py --elf "$elf"
python tools/patches60.py --only-60 --elf "$elf"
python recomp/main.py --elf "$elf" --patches meta/patches_60fps.json --stage 2 --out gen60s2
(cd shadertool && python scan.py "$elf" && GLSLANG="$glslang" python build_all.py)
```

The supported ELF contains the complete shader corpus. Check `shadertool/out/manifest.json` for a nonzero count and `translated == count`. The optional 120 fps patch output is generated when `--only-60` is omitted. Use `--meta-dir` with an empty directory to test ELF-only discovery. Keep `--only HEXADDR` output inside a scratch directory; generation removes stale chunks in the chosen output directory.

On Windows, unpack SDL2 under `third_party/SDL2-2.32.10/x86_64-w64-mingw32` and use a MinGW-w64 toolchain:

```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DGR_MAX_GEN_JOBS=2
cmake --build build --target grport
.\build\grport.exe --app C:\path\to\PCSA00011 --eboot C:\path\to\eboot.bin.elf
```

`--app` points to the decrypted app directory containing `Gravite.psarc`. Use `GR_SHADER_DIR` if the default shader directory is unsuitable. The empty function-table stub can compile but cannot run the game.

## Verification and private CI

- Check the APK signature with `$ANDROID_HOME/build-tools/35.0.0/apksigner verify APK`. For bootstrap packaging, check that there is no `assets/shaders/`, `assets/meta/`, or separate precompiled 60/120 fps game library. The bootstrap `libgravityport.so` should not export a compiled guest table.
- On the device, check `fps=` for the loaded mode, `PERF fps:` for presentation rate, and `Vulkan driver:` for the active driver. `adb logcat -d -s GravityPort` reads recent messages. Test a second Play for bootstrap cache reuse. For Vulkan changes, `runtime/gxm/test/` provides a pixel test; see [AGENTS.md](AGENTS.md).
- `.github/workflows/android.yml` builds the **standard** APK on `android-v*` tags or manual dispatch. It needs `GR_ANDROID_INPUTS_URL` as a private HTTPS input-archive secret and `GR_ANDROID_APK_RECIPIENT` as an `age` public recipient variable. It uploads encrypted `gravity-rush-arm64.apk.age` or encrypted diagnostics, not a release APK. Keep the corresponding Age identity local. Do not configure secrets or dispatch builds on another repository without authorization.
- Do not commit or attach game packages, extracted dumps, license files, key headers, keystores, generated C and metadata, shader caches, APKs, private build logs, or CI input bundles. Ignore rules are a backstop, not an audit.
