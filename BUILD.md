# Build guide

Just want to play on Android? Start with the [quick start](README.md#quick-start).
For graphics problems, see [Android troubleshooting](#troubleshooting-and-diagnostics).

Use a dump you made from your legally owned PS Vita copy of *Gravity Rush*
(PCSA00011 version 01.01). Check the [game files and distribution notice](README.md#game-inputs-and-distribution)
before dumping or decrypting the game. Use the decrypted `eboot.bin.elf`,
not the encrypted Vita `eboot.bin`. Do not publish private build inputs,
signing material, intermediate outputs, or standard APKs.
See [PROGRESS.md](PROGRESS.md) for what has been tested.

## Choose a target

| Build | Runs on | What is in the output |
| --- | --- | --- |
| Standard Android | ARM64, Android 10 or newer, Vulkan 1.1 | Native runtime, distinct 30 fps and stage-2 60 fps game libraries, translated shaders, and the key-bearing importer. |
| Offline Android bootstrap | ARM64, Android 10 or newer, Vulkan 1.1 | Native runtime, key-free PKG importer, Python/Capstone, Clang/lld, glslang, and build scripts. No Vita keys or game-derived output. |
| [Experimental macOS bootstrap](#macos-bootstrap) | Apple Silicon; OS minimum depends on the bundled tools; Xcode Command Line Tools | `gravity-rush-macos-arm64.dmg` with a first-run launcher. No Vita keys, game data, game code, or translated game shaders. |
| Experimental Windows desktop | x86-64 Windows, Vulkan; build with MinGW-w64 and SDL2 | `grport.exe` from a local build. Requires generated game code, translated shaders, and the owned decrypted game files. No prebuilt Windows release. |

The APK builds have separate app IDs. The standard APK contains private material and must stay private. Only audited key-free bootstraps are eligible for public binary releases. Drafts are not public downloads.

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

Build the APK on a Linux host without a game dump, private importer header, analysis sidecars, or generated shaders. The bootstrap imports your PCSA00011 01.01 dump and builds the game on the phone. It ships no Vita keys. Choose either a decrypted ZIP or a PKG and matching license.

The regular GitHub release is `gravity-rush-bootstrap-arm64.apk`. The
[key-free Mali diagnostic build](#mali-diagnostic-build) is available from
source; its prerelease APKs were withdrawn. The standard APK is for private
development only.

See the [changelog](CHANGELOG.md) for Android versions and the
[release checklist](#release-checks-and-ci) when preparing a new APK.

Install Python 3.12+, GNU `ar`, `patchelf`, and the Capstone Python bindings on the build host. Staging also uses CMake 3.31.6 and Ninja from the Android SDK. Set `kit` to an absolute empty directory and `cache` to an absolute package-cache directory outside the checkout. Set up the common native dependencies first. From the repository root:

```sh
bindings=$(python -c 'import capstone; from pathlib import Path; print(Path(capstone.__file__).parent.parent)')
export PATH="$ANDROID_HOME/cmake/3.31.6/bin:$PATH"
python android/tools/stage_bootstrap.py --ndk "$ANDROID_HOME/ndk/27.0.12077973" \
  --capstone-python "$bindings" --out "$kit" --cache "$cache"
(cd android && bash ./gradlew assembleDebug -PbootstrapTools="$kit")
adb install -r android/app/build/outputs/apk/debug/app-debug.apk
adb shell am start -n com.gravityport.app.bootstrap/com.gravityport.app.LauncherActivity
```

This debug build uses your local debug certificate. If you already installed an APK signed by the project's update key, use a build with that same signer to upgrade it; Android will reject a differently signed APK.

### Update in place

The launcher checks public GitHub releases in the background. To check
manually, use **App & help → Check for updates** (**App → Check for updates**
on 0.3.9). If an update is available, use **Update to …**. The launcher
ignores drafts and prereleases.

Choose **Download**, then **Install update**. The app checks the download size
and SHA-256, package name, version, and signing certificate before handing it to
Android. If Android asks you to allow installs from Gravity Rush, enable the
setting, return to the launcher, and tap **Install update** again. Android
still asks you to confirm. Canceling does not uninstall the app or erase data.
If Android stops the launcher while Settings is open, the launcher discards
the old download on restart. Download the update again to install it. If a
download fails, use **Check for updates** to get a fresh release offer.

If your installed version only links to GitHub, or Android blocks the in-app
installer, download the signed APK from Releases and open it manually.
Install over the existing app with the same signing certificate to keep your
game files, saves, settings, and imported drivers. Don't uninstall or clear
app data.

To leave `0.4.4-audio-test` or an Adreno 6xx diagnostic, download a stable
APK with a version code higher than the test build and install it manually.
Don't uninstall or clear app data. Stable 0.4.5 (code `26`) can replace the
barrier/LRZ test (code `25`), but not either framebuffer-fetch test (codes
`27` and `28`).
If a diagnostic used different cache keys, **Prepare game** rebuilds the
incompatible parts.

Starting with **0.4.1**, if an installed build is missing or incompatible,
the launcher opens **Prepare game** even if **Go straight to the game** is on.
Choose **Build on this device** or **Import compiled build ZIP**. You can open
**Launcher settings** without preparing the game. After a successful build,
press **Play** on **Ready to play**. Rotating the phone keeps the current screen.

When upgrading from **0.4.0** to **0.4.1**, the bundled build tools have changed,
so **Build on this device** rebuilds game code and retranslates shaders. An
old compiled ZIP does not match both new cache keys. To prepare a compatible
ZIP on a PC instead, use the 0.4.1 APK there too.

### Import a decrypted ZIP (no keys)

Put `eboot.bin.elf`, `Gravite.psarc`, and the original `args.txt` at the ZIP root, not in a containing folder. The launcher checks all three files against the supported dump. `args.txt` controls the game's startup region; without it the game can abort before the title screen. The four optional `sysdata/` PNGs are `icon.png`, `icon_autosave.png`, `icon_empty.png`, and `screenshot_overlay.png`. Do not include other files. After staging the required files in `dump_dir`:

```sh
(cd "$dump_dir" && zip -0 /absolute/path/to/GravityRush.zip eboot.bin.elf Gravite.psarc args.txt)
```

Copy the ZIP to the phone and choose **Choose decrypted dump ZIP**. The launcher validates the new ZIP before replacing an incomplete import. If an earlier bootstrap import left out `args.txt`, import the updated ZIP once. Saves stay in place.

### Import a PKG and license

Copy your PCSA00011 01.01 `.pkg` and its matching `work.bin` or `.rif` to the phone. Choose **Import PKG + license** and select both files. You can paste a zRIF under **Other import options** instead of selecting a license file.

For the first import, connect to the internet and tap **Download Vita3K support and import**. No `.grkeys` file is required. The app tries the current Vita3K sources first and uses a tested, checksum-verified revision if that fails. The download is for PKG decryption, not compilation. It does not install Vita3K, upload your game or license, or keep the source files.

After a successful import, the app saves the generated key bundle in private storage excluded from Android backups. For another import, select the PKG and license and tap **Import game** to use the cache offline. Selecting a local bundle overrides the cache for that import. **Clear cached Vita keys** under **Saves & data** removes the cache without touching the game or saves.

If the download fails and you don't have cached keys, prepare a bundle from your local Vita3K checkout with its submodules populated. The bundle is specific to this port; `prod.keys` and `work.bin` are not substitutes.

```sh
python android/tools/gen_keys_private.py /path/to/local/vita3k --runtime-bundle /private/path/vita-import.grkeys
```

Copy the resulting `.grkeys` file to your phone, tap **Choose Vita key bundle** under **Other import options**, and then tap **Import game**. Keep the bundle private. Both import options validate the decrypted files before installing them. A different region or revision will not work.

### Build and play on the phone

The staging script downloads or reuses checksum-pinned packages listed in `android/tools/bootstrap-termux.lock`. The optional Vita3K support download needs a connection on the phone. ZIP import, PKG import with cached keys or a local bundle, and the game build work offline. Do not combine `bootstrapTools` with `prebuilt`, `genDir`, `build60=true`, or a non-ARM64 ABI. The bootstrap does not share saves with the standard app.

After you import the game, the bootstrap opens **Ready to play** if a
compatible build is already installed. Otherwise, **Prepare game** offers
these choices:

- **Build on this device** builds the shared 30/60 fps library with two
  compiler workers and translates shaders offline. Keep the launcher open
  until **Ready to play** appears. You don't need Termux.
- **Faster build (4 workers)** appears if the game library is missing or
  incompatible and the APK supports changing the worker count. This choice
  applies to one build and does not change cache compatibility. It uses more
  memory and may heat up your device. If it fails, retry with **Build on this
  device**. The published 0.4.1 APK does not offer this choice.
- **Import compiled build ZIP** skips compilation if the ZIP matches this
  build. If the app rejects the ZIP, it returns to **Prepare game** without
  starting a build.

On **Ready to play**, launch the game or optionally import a save or choose a
GPU driver. The standard APK skips **Prepare game**. **App & help → Run setup
guide** reopens setup without resetting your settings.

Switching frame rates reuses the same build. On an update, the app can reuse the
game library and shader cache separately. The output and `last-build.log`
live under app-private `files/game-build/`.

The published 0.3.9 and 0.4.0 APKs use the same game and shader cache keys.
For newer versions, see [what to expect after updating](#update-in-place).

Settings apply on the next **Play**. Start with **30 fps** and **System
driver**. Internal resolution defaults to **2×**. For a lighter first run or
to troubleshoot poor performance, choose **1×** under **Graphics → Internal
resolution** in Launcher settings. If you're on **Ready to play**, use the
[in-game menu](#open-the-in-game-menu) to return to those settings after
launch. Leave diagnostics off for normal play.

Bootstrap 0.3.8 restores both measured in-engine opening camera intervals at
60 fps without changing movie playback speed. The first **Play** after updating
from 0.3.7 rebuilds the guest library and translates shaders again because both
cache keys changed. Imported game data and saves stay in place. Use 30 fps on
builds through 0.3.7 to avoid the opening speedup. See [the Retroid replay
and its limits](meta/fps60_status.md).

Updating from the Vita3K-source download build? Install over the old APK without clearing data. When **Reuse the previous game build?** appears, choose **Reuse** only if the existing game was built by that version. The old cache does not record its build inputs. If there is no compatible, complete candidate, only missing or changed parts are built. If the native loader rejects a prepared game library, the launcher asks you to prepare it again. Compatible shaders and saves stay in place.

To remove the installed copy, use **Saves & data → Remove installed game
files**. The launcher blocks **Play** until removal finishes. The bootstrap
keeps your saves and compiled build cache.

### Move a compiled build to another Android device

1. On the source device, choose **Saves & data → Export compiled build ZIP**.
2. On your other device, install the same bootstrap release and import your
   own game dump.
3. Choose **Import compiled build ZIP** on **Prepare game**. If setup is already
   complete, use **Saves & data → Import compiled build ZIP** instead.

The app checks the build identities and file checksums before installing the
ZIP. A build made with a different recipe needs to be rebuilt.

The ZIP contains native code derived from your game. Use your own export and
do not upload or share it. Checksums can spot a damaged ZIP, but can't tell
you whether the code is safe. The ZIP does not include game data, saves, Vita
keys, settings, GPU drivers, or device-specific Vulkan pipeline caches.
[Transfer saves separately](#import-and-export-saves).

### Import and export saves

These steps transfer progress, not the game itself. You can import a save
before your first launch or later from Launcher settings. Raw retail Vita
import and checkpoint selection are available in Android bootstrap 0.4.0
and later.

| Save source | What to copy to the Android device |
| --- | --- |
| Retail PS Vita, raw backup | Copy the entire `ux0:user/00/savedata/PCSA00011` folder for your Vita user. Keep `data*.bin`, `sce_sys` (including `sealedkey` and `sdslot.dat`), and `sce_pfs` (including `files.db` and `icv.db`) together. Copy the folder as-is or zip it without changing its layout. |
| Retail PS Vita, decrypted backup | Copy the decrypted `PCSA00011` folder or zip it. Keep the checkpoint files and their slot information, usually `sce_sys/sdslot.dat`. Plaintext saves do not need the Vita integrity files. |
| Vita3K or Vita3K+ | Close the game. In the emulator's [configured data directory](https://github.com/Vita3K/Vita3K/wiki/Configuration), look under `ux0/user/<user>/savedata/PCSA00011`, often with `00` as the user. Copy that folder or zip it. Keep the slot metadata supplied by your emulator, such as `sce_sys/sdslot.dat` or `SlotParam_*.bin`, alongside the `data*.bin` files. On Android, if your file picker cannot see the emulator's private directory, export or copy the save to Downloads before importing it. |
| Another Gravity Rush Recomp installation | On the source device, choose **Saves & data → Export save as ZIP**. Copy the resulting ZIP as-is. This also moves a save between the standard app and the bootstrap, which use separate storage. |

1. Put the folder or ZIP somewhere Android's picker can read, such as Downloads.
   Use one save folder per import. Do not pick a game dump or a compiled build ZIP.
2. In first-run setup, choose **Ready to play → Import a save**. After setup,
   open **Saves & data → Import a save** in Launcher settings. Choose **Folder**
   or **Zip file**.
   The first raw Vita import needs internet access to fetch support files.
   The app checks and decrypts the save on the device without uploading it.
3. Choose the checkpoint you want if a list appears. A mixed backup can show
   both readable and authenticated encrypted checkpoints. A recovered slot
   without its original metadata is labeled **Recovered slot**. If only one
   checkpoint with metadata is readable, the app installs it automatically.
4. Press **Play**, then **Continue**. Continue loads the imported checkpoint.
   This does not merge every slot into the in-game load list. The source
   stays untouched, and the app keeps a backup of the previous save before
   replacing it.

To keep a separate copy before importing or moving devices, use **Export save as
ZIP**. That ZIP contains the current port save, not the original Vita backup.

### Choose an installed save

On Android builds with **Choose a save**, open it from **Ready to play** or
Launcher settings. Select a checkpoint, tap **Play selected save**, then press
**Continue** at the title screen. The selection applies once. If the game is
already running, quit it before launching a different checkpoint.

Starting with **Play** instead opens the in-game Load list when you press
**Continue**.

In 0.4.4, the in-game Save and Load lists show the slot number
even for named saves. Thumbnails, dates, and episode names appear when
available.

- Tap **Info** on an occupied slot or focus the slot and press controller **Y**
  to see saved details such as play time, reputation, and precious gems.
  **Back** returns to the same slot without loading it. Info starts at the
  top each time you open it. Recovered saves may not have these details.
- If touch scrolling leaves the selected slot offscreen, pressing controller
  **A** first focuses a visible slot without choosing it. Press **A** again
  to activate the focused control.

Android bootstrap 0.4.2 and 0.4.3 do not have the **Info** panel or its **Y**
shortcut.

When the game offers a **Save** list, you can choose an empty slot or confirm
before replacing an occupied one. A manual save can coexist with the autosave.
**Choose a save** does not install or copy saves. The importer still installs
only the chosen checkpoint, in slot 0.

### Build the bootstrap cache on a PC

Use Linux or WSL 2 on Windows (not yet verified end to end), with `uv`, Clang, LLD, and
`glslangValidator`. For a PKG, also install a native C compiler (`cc`) and
prepare a private `.grkeys` bundle using the local Vita3K instructions above.
Use the same trusted ARM64 bootstrap APK that you install on the phone.
Run the command from the root of this checkout. The published
[PC builder v0.1.1 source archive](https://github.com/notquite28/gravity-rush-recomp/releases/tag/pc-builder-v0.1.1)
also supports the command below. The builder uses the recipe from the APK you
pass it. Bootstrap 0.3.9 introduced shared 30/60 fps discovery and two compiler
workers by default. The ZIPs are for Android only, not a Windows executable.

```sh
uv run --python 3.12 android/tools/build_bootstrap_on_pc.py \
  --apk /private/gravity-rush-bootstrap-arm64.apk \
  --pkg /private/GravityRush.pkg --work-bin /private/work.bin \
  --keys /private/vita-import.grkeys --out /private/gr-pc-build
```

If you already have the decrypted files, replace `--pkg`, `--work-bin`, and
`--keys` with `--dump /private/decrypted-game`. The tool prints separate times
for preparing the inputs, building game code and shaders, and writing the ZIPs.
With a compatible APK, add `--compile-jobs N` to select 1 to 8 Clang workers
on the PC. More workers can use more RAM. Use the
[PC builder from this checkout](android/tools/build_bootstrap_on_pc.py) for
this flag. Neither the v0.1.1 builder nor the recipe in the published 0.4.1
APK supports it. Omit the flag to use the selected APK's default. Selecting
a worker count does not change the ZIP's cache keys, but the ZIP must still
match the APK installed on your phone.

On the phone, import `decrypted-dump.zip` through **Decrypted game ZIP** if
needed. Choose **Import compiled build ZIP** on **Prepare game** or under
**Saves & data**, then select `compiled-build.zip` before pressing **Play**.
Keep both ZIPs and the license and key bundle private. The builder does not
upload files or copy the keys or license into either ZIP.

The build uses the selected APK's recipe and cache identities. It translates
both 30 and 60 fps variants, merges the shared code into one ARM64 library,
and translates the shaders once. The phone can use that cache at either frame
rate. A different APK can require a new cache even if the game dump is unchanged.
See [measured build times and test limits](PROGRESS.md#pc-and-phone-build-times).

### Skip startup screens

Starting with **0.4.1**, open **Graphics → Startup** in the launcher and enable
**Skip startup screens**. On the next **Play**, the game skips the health
warning and Sony Computer Entertainment logo and hides the Japan Studio logo.
The option is off by default. The apple scene and story cutscenes still play.

### Open the in-game menu

In **0.4.0 and later**, press **Back once** to open the menu. You can also tap
the cog when on-screen touch controls are visible. **Automatic** hides the controls
and cog when a gamepad is connected; **Hidden** hides both even without a
gamepad. The old `GR_HIDE_OVERLAY` override does not control the menu.
For older builds, see the
[0.3.9 guide](https://github.com/notquite28/gravity-rush-recomp/blob/bootstrap-v0.3.9/BUILD.md#open-the-in-game-menu).

The menu includes Resume, Performance overlay, Recenter, Share Log,
Share performance CSV, touch controls, Launcher settings, and Quit game.

Opening the menu does not restart the game. **Launcher settings** and **Quit
game** ask for confirmation because progress since the last save is lost.

## Troubleshooting and diagnostics

Try the matching step before changing advanced options. Keep your saves and
installed app data.

| Problem | What to try first |
|---|---|
| First launch is taking a long time | The first on-device build can take several minutes. Keep the launcher open while it builds. If it reports an error, save the error text rather than clearing data. |
| Compiled build ZIP rejected | Use a compatible export or choose **Build on this device**. A save ZIP isn't a compiled build. See [build transfer](#move-a-compiled-build-to-another-android-device). |
| Stutter, low frame rate, or flicker | Try **30 fps**, **1× internal resolution**, and **System driver** with the overlay off. Change one setting at a time when comparing runs. |
| Textures flicker with Turnip | [Try the Turnip flicker workaround](#try-the-turnip-flicker-workaround). |
| Repeated audio crackling | [Update to 0.4.4 or later](#update-in-place). If it still happens, use **Share Log** and report the device, audio output, and scene in [issue #12](https://github.com/notquite28/gravity-rush-recomp/issues/12). |
| Crash after extended play | [Update to 0.4.5 or later](#update-in-place) for the fallback fiber stack fix. On 0.4.4, an `EntityQueue` fiber with `stack 00000000` near the end of the log matches [issue #19](https://github.com/notquite28/gravity-rush-recomp/issues/19). If the crash recurs, [share diagnostics from that run](#share-diagnostics-after-the-game-closes) before relaunching. |
| Black screen or crash | If you're using a custom driver, switch back to **System driver** and retry at **30 fps, 1×**. If a Pixel 7 still fails on System, [try MaliSX2](#try-malisx2-on-pixel-7). An [RG556 reporter](https://github.com/notquite28/gravity-rush-recomp/issues/12#issuecomment-7884790272) got past a system-driver loading crash with MaliSX2 0.7.1. If the game was building rather than running, save the exact error. |
| In-game menu is missing | See [how to open the menu on your version](#open-the-in-game-menu). If on-screen controls are hidden, use **Back**. |
| Game text is in the wrong language | Starting with **0.4.1**, open **App & help → Game language**, choose a language, and relaunch the game. **Device language** follows Android's primary language and falls back to US English if unsupported. Leave the imported `args.txt` unchanged. An advanced `GR_LANG` override in `gr_env.txt` takes precedence over the launcher. |
| Continue doesn't load imported progress | Follow the [save transfer guide](#import-and-export-saves) and keep the original backup. Report where it came from and whether the importer offered a checkpoint choice. |
| Can't find a shared log or CSV | **0.4.0 and later** save a copy in **Downloads → Gravity Rush Diagnostics** when you choose to share it. **Off** and **Minimal** don't record a CSV in the regular build. On **0.3.9**, sharing hands the file to another app without saving a Downloads copy. |

### FAQ: known fixes and workarounds

**Music is missing, or the sound crackles. Which version fixes it?**
Background music was restored in 0.4.3
([issue #11](https://github.com/notquite28/gravity-rush-recomp/issues/11)).
0.4.4 fixed repeated audio crackling
([issue #12](https://github.com/notquite28/gravity-rush-recomp/issues/12)).
If crackling persists on a current build, share a log and note your device,
audio output, and scene. An RG556 loading crash on the system Vulkan driver
was a separate problem; the reporter got past it with MaliSX2 0.7.1.

**Why did the game crash after about 45 minutes?**
On 0.4.4, an `EntityQueue` line with `stack 00000000` matches the fallback
fiber stack leak in [issue #19](https://github.com/notquite28/gravity-rush-recomp/issues/19).
Upgrade to 0.4.5 or later. A short Retroid playtest passed with the fix, but
the original long-session crash has not been retested on the Honor X9c.

**The opening plays too fast at 60 fps. Is that fixed?**
Bootstrap 0.3.8 corrected the two measured opening camera sequences. On
0.3.7 or earlier, use 30 fps for original opening timing. The
[comparison](meta/fps60_status.md#retroid-replay-opening-timing-fixed-at-60-fps)
does not cover every cutscene or gameplay physics.

**Does the Turnip flicker switch fix the orange holes on Adreno 650?**
No confirmed fix for the holes. The 0.4.5 switch is an opt-in workaround for
[flickering textures or UI](https://github.com/notquite28/gravity-rush-recomp/issues/17)
and can lower frame rate. It helped with transient courtyard flicker on the
LG G8's Adreno 640. The [framebuffer-fetch diagnostic](#adreno-650-diagnostic-build)
tests the separate orange-corruption report in
[issue #18](https://github.com/notquite28/gravity-rush-recomp/issues/18).

**Why didn't Continue load my imported checkpoint?**
Use **Choose a save** in the launcher, select the checkpoint, then use
**Continue** in the game. The current picker shows checkpoint details when
available. Import installs one checkpoint; it does not merge multiple save
slots. See [save transfer](#import-and-export-saves).

### Try the Turnip flicker workaround

If textures flicker with a custom Turnip driver, open **Graphics → Advanced
display options → GPU driver** and turn on **Turnip flicker workaround**.
Exit and relaunch the game after changing it. Leave it off unless you see
flicker: it makes Turnip flush GPU caches after draws and can reduce frame
rate. Try a lower internal resolution if the slowdown is too noticeable.

To compare, replay the same scene with the same driver, internal resolution,
and frame rate setting, once with the switch off and once with it on. If
you previously set `TU_DEBUG` in `gr_env.txt`, remove that line before
comparing: it overrides the switch. Report the device, driver version, and
whether flicker or frame rate changed in [issue #17](https://github.com/notquite28/gravity-rush-recomp/issues/17).

### Test dual-source framebuffer blending

Normal play uses the original blend path, with no extra setup. To try the
experimental path on a build that includes it, set `GXM_FBF_DSB=1` in
`gr_env.txt` in the app's `Android/data/<package>/files/` folder and relaunch
the game. Remove that line or set it to `0` to use the original path. This
does not change internal resolution or the FPS mode.

For a useful comparison, use the same save and camera angle, with the same
driver, frame rate, and internal resolution. Leave `GXM_SCALE` unset so
**Graphics → Internal resolution** controls the render size. A 1080p
screenshot can still come from a lower-resolution render.

The `dual-source framebuffer blending` startup line tells you if the GPU
feature was enabled. A nonzero `dsb_draws` count in a `framebuffer blend
profile` line confirms that a draw actually used it. `fetch_draws` counts
draws that used the original path. Both can be nonzero in the same scene.
See [the implementation guide](docs/dual-source-blending.md) for eligibility,
fallbacks, and differences from upstream.

### Try MaliSX2 on Pixel 7

Android testing is mostly on Adreno. **MaliSX2 0.7.0** worked on one Pixel 7
with a Mali-G710 at 60 fps and 2× resolution. The System driver lost the
Vulkan device during one run, and PanVK 26.3.1 showed a black screen. See
[the Pixel 7 test results](PROGRESS.md#pixel-7-mali-driver-comparison) for
settings and performance. This does not establish support for other Mali
devices or fix the Galaxy A14 flicker report.

1. On the phone, download the [MaliSX2 0.7.0 Android driver ZIP](https://github.com/bmdhacks/malisx2/releases/download/v0.7.0/malisx2-0.7.0-7ff78affed.zip).
   Leave it zipped. Only install driver ZIPs you trust; they contain native code.
2. In the Gravity Rush launcher, open **Graphics → Advanced display options
   → GPU driver → Import driver ZIP**. On **Ready to play**, expand **GPU
   driver** instead. Select the downloaded ZIP.
3. Tap **Choose GPU driver**, select **MaliSX2**, then press **Play**. To check
   whether it fixes a specific problem, replay the same scene without changing
   resolution, frame rate, or overlay settings.
4. Open the in-game menu and choose **Share Log**. The `GXM: Vulkan driver:`
   line should include `malisx2.0.7.0`. The launcher selection alone doesn't
   prove the driver loaded.

This changes only the game's driver. It doesn't require root or replace the
phone's System driver. If it doesn't work, choose **System driver** again.
The launcher's Turnip download is for Adreno, not Mali.

### Share diagnostics after the game closes

On Android builds with **Share game diagnostics**, open it in Launcher settings
and select the log from the run you want to report. Use it before starting more
runs: newer logs can replace older ones. On Android 11 and later the launcher
can include the matching Android exit reason if the system still has it.
If Android retained a system trace, you can opt to include it in the ZIP.
Review the archive before sharing; it may contain local paths and system details.

This is separate from **Share Log** and **Share performance CSV** in the
in-game menu, which export data from the current run.

### Report a problem

Open the in-game menu and choose **Share Log** before relaunching if you can.
Include the app version, phone model, Android version, frame rate, resolution,
and steps to reproduce. Copy the `GXM: Vulkan driver:` line from the log so we
can see which driver actually ran. For a visual problem, note the scene, what
looked wrong, and whether it started after returning from Home. A short clip
is optional. If the game closes before you can open the menu, include the last
thing you saw and the exact error if one appeared.
Use [launcher diagnostics](#share-diagnostics-after-the-game-closes) to attach
the previous run if available.

Use [GitHub Issues](https://github.com/notquite28/gravity-rush-recomp/issues).
Review attachments before posting. Don't upload game dumps, licenses, keys,
saves, or compiled build ZIPs. Include a CSV only if you recorded one for the
run you're reporting.

### Compare performance runs

1. Open the in-game menu with **Back** or the cog. Choose **Performance overlay
   → Minimal** for FPS only, or **Medium** to record a CSV and see the 1% low,
   frame-pacing graph, and thermal status. **Full** records the same CSV and
   adds more readings to the overlay, including the driver.
2. Play the same scene at the same resolution and a similar starting battery
   temperature. Change only the setting you're testing. Record video separately
   so screen recording doesn't affect the comparison.
3. Choose **Share Log** after every run, before relaunching. Choose **Share
   performance CSV** only if you recorded a CSV on that run. Since 0.4.0, both
   save timestamped copies to **Downloads → Gravity Rush Diagnostics** before
   opening the share sheet.

Off and Minimal don't record a CSV in the regular build. The
[Mali diagnostic build](#mali-diagnostic-build) can record separately.

FPS and frame intervals come from accepted Vulkan presents, not display scanout.
The pacing graph shows peak intervals in chronological bins, capped at 50 ms.
**1% low** is the inverse mean of the slowest 1% of sampled intervals and needs
at least 100 samples. **Bat** is battery temperature; **SoC** is the hottest
readable CPU/GPU thermal zone. **Throttle None** means Android reports no
thermal throttling. **Driver** reports the active Vulkan driver, not the
selected launcher option.

On Adreno devices that expose the counters to the app, the overlay also shows device-wide GPU busy percentage, current/maximum GPU clock, and the game's KGSL kernel allocations. This memory figure does not include imported buffers or other GPU allocation categories. It uses shared system RAM; don't add it to PSS. Unreadable counters show a dash and are blank in the CSV.

**GPU work** estimates how much time the frame's scene and upload timestamp intervals cover. It excludes gaps and counts overlapping intervals only once. **Queue** is the full first-to-last span, so it includes the gaps. Neither is a hardware utilization counter: individual intervals can still overlap work from earlier submissions, and neither explicitly times the swapchain blit or measures display latency. Timestamp metrics need driver support. The overlay distinguishes startup sampling, no completed sample in the window, and unavailable timing. Both values and the 1% low are recorded in the CSV.

#### Adreno 650 diagnostic build

The [published barrier/LRZ prerelease](https://github.com/notquite28/gravity-rush-recomp/releases/tag/bootstrap-v0.4.5-a650-barrier-lrz-test)
did not fix the orange holes on the Poco F3 in
[issue #18](https://github.com/notquite28/gravity-rush-recomp/issues/18).
The [framebuffer-fetch prerelease](https://github.com/notquite28/gravity-rush-recomp/releases/tag/bootstrap-v0.4.5-a650-fetch-test)
tested explicit barriers (path B) instead of rasterization order (path A).
The holes remained. The source diagnostic tests both together (path C).
On the LG G8's Adreno 640, Turnip v27 R2 rendered the fountain on both A and C,
but neither run reproduced the holes. The system driver left the 3D world
black in that test. See the [device results](PROGRESS.md#android-adreno-6xx-framebuffer-fetch-diagnostic).
Build the diagnostic with `-Pa650Diagnostic=true`:

```sh
(cd android && bash ./gradlew assembleRelease -PbootstrapTools="$kit" -Pa650Diagnostic=true)
apk=/private/output/gravity-rush-bootstrap-a650-diagnostic-arm64.apk
expected_version_code=28
```

Skip the regular bootstrap build command: it overwrites the unsigned APK
with the non-diagnostic build. Go straight to
[Audit and sign a bootstrap APK](#audit-and-sign-a-bootstrap-apk) with the
variables above and the existing bootstrap update key. Verify version code
`28` before signing and before distributing.

Install the signed APK manually over a previous diagnostic or stable 0.4.5.
Don't uninstall or clear app data. Compare both cache keys with the installed
build before promising game or shader cache reuse.

The diagnostic has no in-app update check, and the stable launcher does not
offer prereleases. To return to stable, install a signed bootstrap APK with
package `com.gravityport.app.bootstrap`, the same signing certificate, and a
version code higher than `28`. Stable 0.4.5 (code `26`) is too old.

Under **Graphics → Advanced display options → GPU driver**, try **Adreno 6xx:
Combine framebuffer-fetch barriers and raster order** off, then on. Keep **Wait on pipeline
changes**, **Limit fast depth writes (LRZ)**, and **Turnip flicker workaround**
off for both runs. Remove any `GXM_FBFETCH`, `GXM_RENDER_AREA`,
`GXM_A650_CROSS_PASS_BARRIER`, `GXM_A650_FETCH_LRZ`, or `TU_DEBUG` override
in `gr_env.txt`. Remove `GXM_FBF_DSB` too: eligible draws otherwise use
dual-source blending rather than the fetch path reported at startup.

Use the same Turnip ZIP, Auldnoir fountain save, camera movement, 30 fps,
2× resolution, and aspect setting. Fully relaunch between runs. Check
`framebuffer fetch path: A` with the switch off and `framebuffer fetch path: C`
with it on. If the enabled run reports path B, the driver lacks rasterization-order
access and did not exercise C. Take screenshots with the FPS overlay and use
**Share Log** in each run. If the game closes, use **Share game diagnostics**
before the next launch. To repeat the old path-B comparison, set
`GXM_FBFETCH=B` in `gr_env.txt`.

If C clears the holes, that isolates the combined synchronization change.
It does not distinguish the per-draw barriers from the synchronization
added at render-pass start.

#### Mali diagnostic build

The public prereleases were withdrawn. Start with bootstrap 0.4.0 or later
on Mali for the presentation fixes. Compare the same scene at 30 fps with
the System driver and the overlay **Off**, then **Minimal**. Build the
separate diagnostic package only if you need independent capture or renderer
experiments.

Build and sign with the staged key-free kit and the diagnostic package's signing
key. Set `out` to an existing absolute output directory and
`diagnostic_keystore` to the preview keystore. Run from the repository root:

```sh
(cd android && bash ./gradlew assembleRelease -PbootstrapTools="$kit" -PmaliDiagnostic=true) || exit 1
unsigned=android/app/build/outputs/apk/release/app-release-unsigned.apk
bt="$ANDROID_HOME/build-tools/35.0.0"
apk="$out/gravity-rush-malidiag-arm64.apk"
# Refuse the regular bootstrap if its build overwrote the shared unsigned output.
package=$("$bt/aapt2" dump packagename "$unsigned")
test "$package" = com.gravityport.app.bootstrap.malidiag || exit 1
python android/tools/verify_bootstrap_apk.py "$unsigned" "$kit" || exit 1
"$bt/zipalign" -P 16 -f 4 "$unsigned" "$apk" || exit 1
"$bt/apksigner" sign --ks "$diagnostic_keystore" "$apk" || exit 1
"$bt/apksigner" verify --verbose --print-certs "$apk" || exit 1
"$bt/zipalign" -c -P 16 4 "$apk" || exit 1
python android/tools/verify_bootstrap_apk.py "$apk" "$kit"
```

Confirm the signing certificate matches the previous preview before distributing
an update. **Gravity Rush Mali Preview** is separate from the regular bootstrap.
An `assembleDebug` build adds `.dev` to its package ID and uses the **Gravity Rush
Mali Dev** label.
Import your own game and, optionally, a compatible compiled build ZIP and a save.
In **App & help → Diagnostics**, **Performance overlay** controls what's shown
on screen. **Record performance CSV** controls what is saved, even with the
overlay hidden. **Follow overlay** records only in Medium or Full; **Off**
stops recording. The other choices record frame pacing, with optional sensors
and GPU timing. The recording choice applies the next time you start the game.
For a low-overhead comparison, turn recording off and compare overlay **Off**
against **Minimal** in the same scene.

**Advanced troubleshooting** contains **Renderer experiment**, **Extra renderer
counters**, and **Detailed performance logging**. Leave these at their defaults
for timing comparisons. When isolating a [Mali issue](https://github.com/notquite28/gravity-rush-recomp/issues/1),
change one experiment per run.

## macOS bootstrap

This is an experimental Apple Silicon build. The disk image records the
minimum macOS version of its bundled tools. Install Apple’s Command Line
Tools (`xcode-select --install`), open the macOS DMG, and drag **Gravity Rush**
to **Applications**. Homebrew is needed to build the DMG, not to use it.

- **Import a PKG:** Choose your owned PCSA00011 v01.01 PKG and its 512-byte
  `work.bin` or RIF license. Choose **Download Vita3K sources and import**.
  The app fetches only the checksum-pinned source files used by Android’s
  tested fallback and decrypts on your Mac. It does not install Vita3K or
  upload the dump or license. After import, the app builds and launches the
  game. Use **Play** for later launches.
- **Use a decrypted folder:** Choose the folder containing `eboot.bin.elf`,
  `Gravite.psarc`, and `args.txt` from the supported dump.
- **Play:** The first run uses Apple’s toolchain and the included build tools
  to compile the native game and translate shaders. Later runs reuse a
  compatible build. The progress bar shows counts for downloads, extraction,
  decryption, and native compilation. It animates without a percentage during
  executable verification and other steps with no known total.
- **Updates:** The launcher checks GitHub for stable `macos-v*` releases
  with the ARM64 DMG. **Check for Updates** repeats the check. The app only
  opens the release page; downloading and replacing the app are manual.

### Local files, logs, and saves

In Finder, press **⌘⇧G** and enter `~/Library/Application Support/Gravity Rush/`.
Paths below are relative to that folder:

| Path | Contents |
| --- | --- |
| `imported/` | Decrypted game files from PKG import, including `eboot.bin.elf` and `Gravite.psarc`. If you choose an already-decrypted folder, the game files stay in that folder. |
| `data/save/` | Game saves. Quit the game before copying this folder for backup or restoring it. |
| `build.log` | Import, build, and game launch output. Open it with **Open Build Log** in the launcher. |
| `data/runtime.log` | Game runtime diagnostics after the native executable starts. |
| `builds/<hash>/` | The cached `grport` executable and translated shaders for a compatible build. |
| `vita-import.grkeys` | Private key bundle cached after a successful PKG import. Do not share it. |

When replacing **Gravity Rush.app**, keep the Application Support folder. The
build log is overwritten on the next import or Play; the runtime log is
overwritten when the game next starts. Copy the relevant log before retrying
a failure. Share only the relevant excerpt, with private paths removed. Do not
attach the whole state folder, game files, keys, saves, or compiled output.

### Prepare a macOS release candidate

On Apple Silicon, with Xcode or its Command Line Tools installed:

```sh
brew install python uv cmake ninja glslang sdl2-compat vulkan-loader molten-vk
out=/absolute/path/to/new/output-directory
python3 desktop/bootstrap/package.py --version 0.1.0 --out "$out"
```

The command assembles and audits an ad-hoc-signed test image. The output
contains the DMG, matching project/source-dependency archive, and `SHA256SUMS`.
For a distributable candidate, also pass
`--sign 'Developer ID Application: …' --notary-profile PROFILE` using an
authorized signing identity and a stored Apple notarytool profile. The packager
notarizes, staples, mounts read-only, and checks the resulting image. The
packager never creates a GitHub release or tag.

Before publishing, check the bundled tool provenance and [source
obligations](THIRD_PARTY_NOTICES.md#macos-bootstrap), verify the image on
a clean supported Mac, import an owned PKG and license, and test first Play,
cache reuse, saves across an app replacement, and update discovery. Attach
the three output files to a **draft** `macos-v<version>` release at the matching
source commit. Keep the asset name `gravity-rush-macos-arm64.dmg` unchanged.
Never attach the locally compiled `grport` or the contents of Application Support.

## Manual generation and Windows

The native Windows host is experimental and build-from-source only. Older
desktop builds reached an early tutorial in [historical tests](PROGRESS.md#windows-desktop-status),
but the current revision has not been verified on Windows. The Android APK and
PC builder ZIPs are not Windows game builds.

Stage matching metadata under `meta/` when available. Set `elf` and `glslang` to absolute paths before running:

```sh
python recomp/main.py --elf "$elf"
python tools/patches60.py --only-60 --elf "$elf"
python recomp/main.py --elf "$elf" --patches meta/patches_60fps.json --stage 2 --out gen60s2
(cd shadertool && python scan.py "$elf" && GLSLANG="$glslang" python build_all.py)
```

The supported ELF contains the complete shader corpus. Check `shadertool/out/manifest.json` for a nonzero count and `translated == count`. The optional 120 fps patch output is generated when `--only-60` is omitted. Use `--meta-dir` with an empty directory to test ELF-only discovery. Keep `--only HEXADDR` output inside a scratch directory; generation removes stale chunks in the chosen output directory.

On Windows, put MinGW-w64 `gcc` and `g++` on `PATH`, unpack the x86-64 SDL2
development files under `third_party/SDL2-2.32.10/x86_64-w64-mingw32`, and run
the following in PowerShell from the repository root after generating `gen/`
and `shadertool/out/` above. The generation block uses Bash syntax.

```powershell
cmake -S . -B build -G Ninja -DCMAKE_C_COMPILER=gcc -DCMAKE_CXX_COMPILER=g++ -DCMAKE_BUILD_TYPE=RelWithDebInfo -DGR_GEN_DIR=gen -DGR_MAX_GEN_JOBS=2
cmake --build build --target grport
.\build\grport.exe --app C:\path\to\PCSA00011 --eboot C:\path\to\eboot.bin.elf
```

`--app` points to the decrypted app directory containing `Gravite.psarc` and
the original `args.txt`. CMake copies `SDL2.dll` next to the executable. The
default shader directory is the checkout's `shadertool/out/`; override it with
`GR_SHADER_DIR` if needed. A successful build with the empty function-table
stub does not mean the game can launch.

## Signing, verification, and CI

### Build a signed bootstrap release

Use the staged key-free kit. Build the regular release variant, then follow the
audit and signing steps below. Set the expected version code for the release
you intend to distribute.

```sh
(cd android && bash ./gradlew assembleRelease -PbootstrapTools="$kit")
apk=/private/output/gravity-rush-bootstrap-arm64.apk
expected_version_code=20  # 0.4.4; change for a later release
```

### Audit and sign a bootstrap APK

Use the unsigned APK from your chosen build and the existing update keystore.
The release variant is not debuggable. Align before signing. `apksigner`
prompts for keystore passwords; keep them out of source and shell history.

```sh
(
    set -eo pipefail
    unsigned=android/app/build/outputs/apk/release/app-release-unsigned.apk
    bt="$ANDROID_HOME/build-tools/35.0.0"
    verify_identity() {
        "$bt/aapt2" dump badging "$1" |
            grep -F "package: name='com.gravityport.app.bootstrap' versionCode='${expected_version_code:?Set the intended version code}'"
    }
    verify_identity "$unsigned"
    python android/tools/verify_bootstrap_apk.py "$unsigned" "$kit"
    "$bt/zipalign" -P 16 -f 4 "$unsigned" "$apk"
    "$bt/apksigner" sign --ks "$keystore" "$apk"
    "$bt/apksigner" verify --verbose --print-certs "$apk"
    "$bt/zipalign" -c -P 16 4 "$apk"
    python android/tools/verify_bootstrap_apk.py "$apk" "$kit"
    verify_identity "$apk"
)
```

Set `kit`, `keystore`, and the output location to your local paths. The output
directory must exist. The payload audit rejects unexpected files and compares
the packaged importer byte for byte against the staged key-free library.
Before distributing, verify package `com.gravityport.app.bootstrap`, the
version name and code for the intended release, the ARM64 ABI, and the
expected signing certificate.
Compare `assets/game-build-keys.json` against the prior release before promising
cache reuse. Verify a SHA-256 checksum after copying the final APK.

The archived `0.4.4-audio-test` source bundle includes `audio-test.init.gradle`.
Use `--init-script /absolute/path/to/audio-test.init.gradle` only when
reproducing that prerelease from its own source bundle. The stable 0.4.4
source sets the version directly; build it without the init script.

Building a release APK does not publish a GitHub release or install an update.
Public distribution still requires the corresponding source and notices below.

### Release checks and CI

- Collect user-visible changes under **Unreleased** in [CHANGELOG.md](CHANGELOG.md).
  Before building, bump the regular bootstrap version name and code in
  `android/app/build.gradle`. Leave the standard and Mali diagnostic packages
  on their own version tracks. Move the changes into a versioned entry and use
  it for the GitHub draft notes. When the release goes public, add its link
  and publication date. Record actual checks and their limits in [PROGRESS.md](PROGRESS.md).
- Check the features in the [changelog](CHANGELOG.md) against the signed
  candidate before publishing the release notes. Update their
  status in [README.md](README.md) when they ship. Keep the PC builder
  option separate from the APK notes unless a compatible builder download
  is published alongside it.
- For the [Adreno diagnostic](#adreno-650-diagnostic-build), use its own
  build, audit, and signing instructions, not the regular release workflow.
  Verify the update certificate and both cache keys. If published, mark it as
  a prerelease and don't set it as latest. Keep issue #18 open until path C
  has been tested on hardware that reproduces the orange holes.
- On the candidate, try **Faster build (4 workers)** from **Prepare game**
  and verify that a later default build returns to two workers. The
  [Retroid timings](PROGRESS.md#four-worker-build-checks) used cached shaders
  and did not test the final confirmation prompt. Check that the PC builder
  accepts `--compile-jobs` with the candidate APK and that the resulting ZIP
  imports without a rebuild.
- Check the in-game save list for readable rows, confirmation before an
  overwrite, and physical controller input. Check that the launcher's
  diagnostics ZIP matches the selected run and that trace inclusion is
  optional. The [prior device checks](PROGRESS.md#android-save-picker-and-previous-run-diagnostics-checks)
  did not verify those paths after the follow-up fixes.
- Keep dual-source blending labeled opt-in unless the release default
  changes. Check the default and opt-in paths in the same scene at matched
  settings before making a quality or performance claim. The
  [prior device checks](PROGRESS.md#dual-source-blending-checks) do not show an
  FPS gain or a fix for the Poco hang.
- Restage early. If Termux has removed a pinned package, verify its replacement
  against the repository index and update the lock before building. Changes to
  a bundled Python dependency can invalidate both game and shader caches.
- Compare `assets/game-build-keys.json` in the signed candidate and previous APK.
  State in the release notes which parts can be reused. Test a same-signer
  update with **Go straight to the game** on. If either cache key changed, check
  that **Prepare game** appears, settings and **Ready to play** survive rotation,
  only incompatible parts are rebuilt, and a save still loads. Run a second
  **Play** to verify cache reuse. Exercise any new game language or startup
  settings on the candidate.
- On the device, check `fps=` for the loaded mode, `PERF fps:` for presentation rate, and `Vulkan driver:` for the active driver. `adb logcat -d -s GravityPort` reads recent messages. For Vulkan changes, `runtime/gxm/test/` provides a pixel test; see [AGENTS.md](AGENTS.md).
- `.github/workflows/android-bootstrap.yml` builds without any game files, signs with `GR_BOOTSTRAP_SIGNING_KEYSTORE_B64`, checks `GR_BOOTSTRAP_CERT_SHA256`, and re-audits the signed payload. It attaches the installable `gravity-rush-bootstrap-arm64.apk` to an unpublished `bootstrap-v*` draft. Before publishing, verify first Play from an empty game cache and make the corresponding source available alongside the APK as described in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md#offline-android-bootstrap-toolchain). Do not attach the private standard build.
- In-place updates require `com.gravityport.app.bootstrap`, the same signing certificate, and a version code that is not lower than the installed one. Launcher-only updates reuse the game build and keep saves. Restage the kit for releases: `game-build-keys.json` records the guest and shader inputs. Bump the version in `runtime/guest_host_abi.h` when changing the guest/host data layout or a symbol used by compiled guest code. Update the shader ABI contract for changes that affect translated shaders. Keep the signing key and Age identity out of source and release assets.
- Staging copies third-party notices into `assets/build-tool-licenses/` and lists the exact copied NDK inputs in `assets/bootstrap-ndk.sha256`. Put the matching project and dependency sources alongside any public bootstrap APK. See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for the exact sources and receipts.
- `.github/workflows/android.yml` builds the **standard** APK on `android-v*` tags or manual dispatch. It needs `GR_ANDROID_INPUTS_URL` as a private HTTPS input-archive secret and `GR_ANDROID_APK_RECIPIENT` as an `age` public recipient variable. It uploads encrypted `gravity-rush-arm64.apk.age` or encrypted diagnostics, not a release APK. Keep the corresponding Age identity local. Do not configure secrets or dispatch builds on another repository without authorization.
- Do not commit APKs or publish the standard APK. The key-free bootstrap is eligible for a public release once its payload and bundled dependencies have been reviewed. Keep game packages, extracted dumps, game license files, key headers, keystores, generated game code and metadata, shader caches, private build logs, and CI input bundles out of commits and releases.
