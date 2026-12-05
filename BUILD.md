# Build guide

Use an owned *Gravity Rush* PCSA00011 01.01 dump. The executable is the decrypted `eboot.bin.elf`, not the encrypted Vita `eboot.bin`. Keep input paths, signing material, intermediate outputs, and APKs private. See [PROGRESS.md](PROGRESS.md) for what has been tested.

## Choose a target

| Build | Runs on | What is in the output |
| --- | --- | --- |
| Standard Android | ARM64, Android 10 or newer, Vulkan 1.1 | Native runtime, distinct 30 fps and stage-2 60 fps game libraries, translated shaders, and the key-bearing importer. |
| Offline Android bootstrap | ARM64, Android 10 or newer, Vulkan 1.1 | Native runtime, Python/Capstone, Clang/lld, glslang, and build scripts. No key-bearing importer or game-derived output. |
| Windows | MinGW-w64 with SDL2 and Vulkan | Executable with compiled game code. Launch with the owned app directory and ELF. |

The APK builds share a Gradle output filename but have different app IDs. Save separate copies. The standard APK contains private material and must stay private. The key-free bootstrap stays private pending device verification and review of bundled toolchain redistribution terms.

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

Build the APK on a Linux host without a game dump, private importer header, analysis sidecars, or generated shaders. The phone imports a ZIP of the owned, already-decrypted PCSA00011 01.01 dump. The bootstrap does not build or package `libgrimport.so` and does not accept PKG or license files.

Install Python 3.12+, GNU `ar`, `patchelf`, and the Capstone Python bindings on the build host. Set `kit` to an absolute empty directory and `cache` to an absolute package-cache directory outside the checkout. Set up the common native dependencies first. From the repository root:

```sh
bindings=$(python -c 'import capstone; from pathlib import Path; print(Path(capstone.__file__).parent.parent)')
python android/tools/stage_bootstrap.py --ndk "$ANDROID_HOME/ndk/27.0.12077973" \
  --capstone-python "$bindings" --out "$kit" --cache "$cache"
(cd android && bash ./gradlew assembleDebug -PbootstrapTools="$kit")
adb install -r android/app/build/outputs/apk/debug/app-debug.apk
adb shell am start -n com.gravityport.app.bootstrap/com.gravityport.app.LauncherActivity
```

Put `eboot.bin.elf`, `Gravite.psarc`, and the original `args.txt` at the ZIP root, not in a containing folder. The launcher checks all three files against the supported dump. `args.txt` controls the game's startup region; without it the game can abort before the title screen. The four optional `sysdata/` PNGs are `icon.png`, `icon_autosave.png`, `icon_empty.png`, and `screenshot_overlay.png`. Do not include other files. After staging the required files in `dump_dir`:

```sh
(cd "$dump_dir" && zip -0 /absolute/path/to/GravityRush.zip eboot.bin.elf Gravite.psarc args.txt)
```

Copy the ZIP to the phone and choose **Choose decrypted dump ZIP**. The launcher validates the new ZIP before replacing an incomplete import. If an earlier bootstrap import left out `args.txt`, import the updated ZIP once. Saves stay in place.

The staging script downloads or reuses checksum-pinned packages listed in `android/tools/bootstrap-termux.lock`. Network access is for staging on the host, not for building on the phone. Do not combine `bootstrapTools` with `prebuilt`, `genDir`, `build60=true`, or a non-ARM64 ABI. The bootstrap does not share saves with the standard app.

The first **Play** builds both rates into one module and translates the shaders once. Keep the launcher open until the game starts. After that, choose **30 fps** or **60 fps** before pressing **Play**; switching does not rebuild anything. Completed output and `last-build.log` live under app-private `files/game-build/`. Updating the APK triggers a fresh build. The phone does not need Termux or internet access.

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

## Signing, verification, and CI

- A local bootstrap `assembleRelease` produces `android/app/build/outputs/apk/release/app-release-unsigned.apk`. Run `python android/tools/verify_bootstrap_apk.py APK "$kit"` to check for unexpected assets, native libraries, and compiled guest symbols. Sign with Android `apksigner` using the existing bootstrap update key. Keep that key out of the source tree.
- On the device, check `fps=` for the loaded mode, `PERF fps:` for presentation rate, and `Vulkan driver:` for the active driver. `adb logcat -d -s GravityPort` reads recent messages. Test a second Play for bootstrap cache reuse. For Vulkan changes, `runtime/gxm/test/` provides a pixel test; see [AGENTS.md](AGENTS.md).
- The **Android bootstrap release candidate** workflow builds the non-debuggable bootstrap without downloading game files. It signs with the existing update key (`GR_BOOTSTRAP_SIGNING_KEYSTORE_B64` secret), checks the pinned signer (`GR_BOOTSTRAP_CERT_SHA256` variable), and attaches an Age-encrypted APK and checksum to an unpublished `bootstrap-v*` release. Only builds with the same application ID and signer can update in place. The standard app and locally self-signed builds are separate.
- `.github/workflows/android.yml` builds the **standard** APK on `android-v*` tags or manual dispatch. It needs `GR_ANDROID_INPUTS_URL` as a private HTTPS input-archive secret and `GR_ANDROID_APK_RECIPIENT` as an `age` public recipient variable. It uploads encrypted `gravity-rush-arm64.apk.age` or encrypted diagnostics, not a release APK. Keep the corresponding Age identity local. Do not configure secrets or dispatch builds on another repository without authorization.
- Do not commit or attach game packages, extracted dumps, license files, key headers, keystores, generated C and metadata, shader caches, APKs, private build logs, or CI input bundles. Ignore rules are a backstop, not an audit.
