# Gravity Rush native port — Android build, test and tester guide

These are historical notes from early standard and bootstrap builds. For
current installation, import, and packaging instructions, use
[the build guide](../BUILD.md). Device results and their limits are recorded
in [PROGRESS.md](../PROGRESS.md).

## Bootstrap 0.3.6

The ARM64 bootstrap uses version code 9. Update an existing bootstrap in place
with the same signer to preserve imported data, saves, settings, drivers, and
compatible compiled caches. The top-right settings cog opens the in-game menu;
Recenter and Share Log are inside it rather than separate floating shortcuts.
The old hide-shortcuts setting cannot remove this menu entry point.

The cog preview was installed and opened on the Retroid without rebuilding its
game cache or changing settings. An isolated Android 15 NativeActivity UI check
also exercised the menu with gesture navigation enabled. That release predates
the opening timing fix; see [the Retroid replay](fps60_status.md).

For guided import/setup, compiled-build transfer, driver selection, signing,
and release auditing, use [BUILD.md](../BUILD.md). The older standard-APK
instructions below are not the current public bootstrap installation flow.


Status (2026-11-27): the real runtime + generated code (`gen/`) run on Android. Verified on the x86_64 emulator `grport`
(API 35, Vulkan via host GPU): health warning -> opening 3D scene (floating island, apple tree) -> "Tap the Apple"
(real touch input works) -> apple falls -> black frame (= the known avPlayer/movie stall, same as desktop).
Screenshots: `port/meta/shots/android_*.png`. The arm64 build also boots on the same emulator through its ARM translation
layer (reaches the JAPAN Studio logo and the opening; `android_arm64_translated.png`), which exercises the arm64 code paths (setjmp,
fibers asm, mmap reservation) but is no substitute for real hardware: the first run on the S25+ is the real test.
A forced SIGSEGV writes the runtime crash dump (guest registers, last 256 imports) into `gravityport.log`; the previous run's log
is kept as `gravityport.prev.log`. Share Log (FileProvider + ACTION_SEND), pause/resume (HOME + relaunch) work.

- Package `com.gravityport.app`, `NativeActivity` subclass `MainActivity` (landscape, immersive, "Share Log" button).
- ABIs `arm64-v8a` (device) and `x86_64` (emulator). minSdk 29, target/compile 35, NDK 27.0.12077973, CMake 3.31.6, JDK 21.

## 1. Tester guide (the friend with the Samsung S25+)

NEW (wave 5): **only the APK, no PC, no adb.** You need the APK, the game's own `.pkg` (Vita PSN package of Gravity Rush, PCSA00011
version 01.01, ~1.5 GB) and its license (a zRIF text string, or the `work.bin` / `.rif` file). Steps:
1. Install `app-debug-arm64.apk` (installing over an older build keeps data and saves) and open **Gravity Rush**.
2. Tap **1. Import game (.pkg)** and pick the package with the system file picker (Downloads, SD card, ... no storage permission needed).
3. License: paste the zRIF text into the box (or tap **Paste**), **or** tap **Pick work.bin / .rif file** (a text file holding the zRIF works too).
4. Tap **Start import**. A progress bar shows "Copying game files" then "Decrypting game data" (a few minutes; keep the screen on, free space
   needed ~4 GB during the import, ~1.6 GB remain). The `.pkg` can be deleted afterwards.
5. The launcher now shows **Play** (plus Re-import and Delete game data; saves are kept by Delete).
Errors are shown in a dialog: "This build supports PCSA00011 version 01.01 only" (other version/region), wrong/mismatching license,
incomplete .pkg, not enough space. A failed or cancelled import cleans up after itself.

The old manual method (adb + `install_and_push.bat`) still works, but is no longer needed: shaders and `functions.json` ship inside the
APK (`assets/shaders`, `assets/meta/functions.json`, extracted to `<files>/shaders` and `<files>/meta/functions.json` on first start after an
update), and the importer produces `eboot.bin.elf` + `ux0/app/PCSA00011`.

### 1.1 Files and where they go (written by the importer; for reference)
Everything lives in the app's external files dir `/sdcard/Android/data/com.gravityport.app/files/` (call it `FILES`):

| What | Where | Produced by |
|---|---|---|
| game data folder `PCSA00011` (Gravite.psarc, sce_sys, ... 214 files, byte-identical to a Vita3K install) | `FILES/ux0/app/PCSA00011/` | importer |
| decrypted eboot ELF `eboot.bin.elf` (SHA-256 e73b0aaa...a325 is verified) | `FILES/eboot.bin.elf` | importer |
| marker `import_complete.txt` (written last; launcher shows Play only when marker + elf + Gravite.psarc exist) | `FILES/` | importer |
| translated shaders (~1235 `*.spv`/`*.json`) | `FILES/shaders/` | APK assets |
| symbol names for crash reports `functions.json` (optional) | `FILES/meta/functions.json` | APK assets |
| optional knobs file (see 1.4) | `FILES/gr_env.txt` | user |

What the runtime reads at run time: the eboot ELF (`rt_boot`), `ux0/app/PCSA00011/**` (Gravite.psarc, sce_sys, sce_module, sysdata via fios),
`shaders/`, `meta/functions.json` (only for naming guest functions in crash dumps; absent = fine), `gr_settings.txt`/`gr_env.txt`, plus its own
writable `save/`, `ux0/`, `pipeline_cache.bin`. Nothing else.

### 1.2 Import internals (android/app/src/main/cpp/import, own implementation from the format descriptions)
`gr_import.c` (+ `gr_crypto.c`: AES-128/256, SHA-1/256, HMAC, inflate with preset dictionary; `jni_import.c`; built as `libgrimport.so`, loaded only
by the launcher process; `GameImporter.java` + `LauncherActivity` UI). Streaming, never loads the .pkg (SAF file descriptor + `pread`):
- zRIF = base64 + zlib(preset dictionary) -> 512-byte rif; klicensee = rif[0x50..0x60]; rif content id must equal the pkg content id.
- PKG: AES-128-CTR (key = AES-ECB(pkg key for key type 2/3/4, iv)), item table, files written into `<files>/import_tmp/PCSA00011`.
- Pass 1 extracts only `sce_pfs/files.db`, `unicv.db`, `eboot.bin`, `param.sfo`, PFS-decrypts the eboot, SELF -> ELF (NPDRM metadata decryption,
  AES-CTR segments, zlib), SHA-256 compared with the baked hash of the eboot the gen code was recompiled from: a different version aborts
  early with "This build supports PCSA00011 version 01.01 only".
- Pass 2 extracts the rest; every encrypted image file is matched to its `unicv.db` signature table (HMAC of the first sector) and decrypted in place
  (per-0x8000-sector AES-CBC with key = AES-dec(contract key, klicensee), tweak/IV from the table's dbseed); files not in `files.db`
  (sce_pfs, sce_sys/package) are dropped; then the staging dir is renamed to `ux0/app/PCSA00011`, the ELF moved to `eboot.bin.elf`, marker written.
- In the private standard build, the importer compiles its key material from `import/keys_private.h` (git-ignored; generate with
  `python android/tools/gen_keys_private.py`, template `keys_example.h`). The bootstrap instead reads a local `.grkeys` bundle or
  prepares one from downloaded Vita3K source files and caches it privately after successful import.
- Desktop test harness: `android/tools/import_test_build.sh out.exe` then `out.exe game.pkg license(work.bin|zrif.txt) dest_dir`.
  Verified 2026-11-28 with `reverse/GravityRush.pkg` + `work.bin` and with the zRIF: 214 files byte-identical to `vita/ux0/app/PCSA00011`
  (including eboot.bin), `eboot.bin.elf` SHA-256 identical to `reverse/PCSA00011/eboot.bin.elf`; ~12 s on the PC.

### 1.2b Launching and controls
First start takes ~10 s to initialise, the health warning appears after ~20 s, the opening 3D scene at ~30-40 s. The game is landscape and
letterboxes the 16:9 picture (widescreen option in the launcher). Controls: touch screen = Vita front touch, a Bluetooth/USB gamepad = Vita buttons
(A=cross, B=circle, X=square, Y=triangle, shoulders/triggers, sticks, d-pad, Start/Select), gyro/accelerometer = Vita motion sensors.

### 1.3 Sending logs back
- In the app: tap **Share Log** (top right) -> pick Messenger/Drive/e-mail. It sends `gravityport.log` (everything the
  runtime prints, plus the crash dump with guest function name/registers when it crashes).
- After a crash the same button still works after relaunch, but the relaunch overwrites `gravityport.log`; the previous run
  is kept as `FILES/gravityport.prev.log` (send that one: `adb pull
  /sdcard/Android/data/com.gravityport.app/files/gravityport.prev.log`).
- With a cable: `adb pull /sdcard/Android/data/com.gravityport.app/files/gravityport.log` (+ `gravityport.prev.log`,
  `runtime.log`), and `adb logcat -d -s GravityPort > logcat.txt`; `adb logcat -d | findstr /i "gravityport tombstone DEBUG"`
  also catches native crashes (signal 11 with a tombstone) that never reached our handler.
- Please also tell us: phone/Android version, whether the picture/sound is right, and the lines
  `GXM: GPU ...`, `Vulkan driver: ...`, `framebuffer fetch path: ...`,
  `AAudio stream: ...`, `surface caps: ...` from the log.

### 1.4 Optional knobs: `FILES/gr_env.txt`
One `KEY=VALUE` per line (`#` comments), applied as environment variables before boot. Useful ones:
`GR_SCALE=2` render scale (0.5..4, gxm default 2.0 = 1920x1088),
`GXM_FBFETCH=B` force fetch barriers without rasterization order,
`GXM_FBFETCH=C` combine fetch barriers and rasterization order when supported,
`GR_TRACE_IMPORTS=1` (very verbose), `GXM_TRACE=1` (per draw), `GR_LOG_LEVEL=0` (debug), `GR_GYRO_SENS=1.0`,
`GR_GYRO_INVERT=<mask>`, `GR_ACCEL_SIGN=-1`, `GR_REAR_REGIONS=x0,y0,x1,y1` (screen region acting as the rear touch pad),
`GR_AUTOTOUCH` / `GR_AUTOPRESS` are desktop-only. Delete the file to go back to defaults.

## 2. Building

### 2.1 One command (both ABIs, Gradle runs CMake)
From ``: `.\build_android.ps1` (debug) / `-Configuration Release`; APK:
`port/android/app/build/outputs/apk/debug/app-debug.apk`. Single ABI: `cd android; .\gradlew.bat assembleDebug -Pabis=arm64-v8a`
(or `x86_64`). A full native build compiles the 113 MB of generated C: **~12 min per ABI on this PC** (full arm64 Gradle build measured: 11m43s), up to ~3 GB RAM per gen TU;
gen compiles are capped to 3 parallel jobs by `GR_MAX_GEN_JOBS` (set in `app/src/main/cpp/CMakeLists.txt`, override with
`-DGR_MAX_GEN_JOBS=N`); the generated code is built `-O1 -g0` (`GR_GEN_OPT`). Incremental rebuilds only recompile what changed
(except changes to `runtime/guest.h`, which every gen TU includes).

### 2.2 Structure
`app/src/main/cpp/CMakeLists.txt` does `add_subdirectory(<port>)` of the top-level `port/CMakeLists.txt` with
`GR_BUILD_DESKTOP=OFF` (no top-level edits), which provides `rt_core rt_gxm rt_media rt_input grgen`, and links them
whole-archive into `libgravityport.so` together with the Android shell:
- `main.cpp` — `android_main`: init, wait for the ANativeWindow, `rt_boot()`; the glue thread is the runtime's host main thread
  (it pumps `plat_pump_events()` every 4 ms: lifecycle, input, sensors).
- `platform_android.cpp` — `runtime/platform.h` for Android: paths, logging, `ANativeWindow` -> `VkSurfaceKHR`
  (`VK_KHR_android_surface`, created lazily; blocks until a window exists; TERM_WINDOW bumps `plat_surface_generation()` so the
  renderer rebuilds surface+swapchain), touch (letterbox-corrected, short taps held 120 ms so a game frame sees them), gamepad,
  gyro/accel (200 Hz `ASensorEventQueue`, converted with `inp_android_to_screen()` using the live display rotation),
  AAudio output (48 kHz s16 stereo, low latency, restarts on disconnect), JNI (display rotation, toast, log path).
- `gr_log.c` — logcat tag `GravityPort` + `FILES/gravityport.log` (every `rt_log` line goes here via `plat_log`; stderr is
  dup'ed into the same file so crash dumps are included); previous log rotated to `gravityport.prev.log`.
- `gr_crash.c` — early crash handler (before `rt_boot`); the runtime then installs its own guest-aware one.
- `MainActivity.java` — NativeActivity + Share Log overlay (FileProvider + ACTION_SEND), `showToast()` for the shell.
- `gr_vulkan.cpp`, `triangle_spv.h`, `shaders/` — the old shell-only triangle renderer; no longer built (kept for reference).

### 2.3 Fast dev loop (no Gradle-CMake)
`port/android/nativebuild/<abi>` holds my own CMake/Ninja build dirs; `port/android/dev_install.sh [abi]` runs ninja there, copies the
`.so` into `jnilibs-dev/`, builds the APK with `-Pprebuilt=<dir>` (skips CMake inside Gradle), installs on the connected
device/emulator and starts it. Data push for an emulator/phone with adb: `port/android/push_data.ps1`.
Configure once: `cmake -S app/src/main/cpp -B nativebuild/<abi> -G Ninja -DCMAKE_TOOLCHAIN_FILE=%NDK%/build/cmake/android.toolchain.cmake
-DANDROID_ABI=<abi> -DANDROID_PLATFORM=android-29 -DANDROID_STL=c++_static -DANDROID_SUPPORT_FLEXIBLE_PAGE_SIZES=ON -DCMAKE_BUILD_TYPE=Debug -DANDROID_NDK=%NDK%`.

### 2.4 Emulator (`grport`)
`emulator -avd grport -gpu host -no-snapshot -memory 6144` (WHPX; the AVD data partition is 6 GB: game data is 1.5 GB). Host
Vulkan is passed through (here: RTX 3060, no `VK_EXT_rasterization_order_attachment_access` -> fb_fetch path **B**; the Adreno
830 is expected to pick path **A** automatically: `gxm_vk_core.cpp` looks for the EXT/ARM extension). `adb shell` may only create
directories in `FILES` itself, not inside directories the app created (they are `rwxr-x---`); the app now creates dirs 0770, and
`push_data.ps1` is meant to run before the first launch. Drive virtual sensors: `adb emu sensor set gyroscope 0.4:-0.8:1.2`.
Touch: `adb shell input swipe X Y X Y 150` (a 150 ms press; the default `input tap` is very short).

## 3. Changes made outside `port/android`
- `runtime/core/fios.c`: `#include <unistd.h>` for `ftruncate` (bionic needs it).
- `runtime/guest.h`, `runtime/core/rt_setjmp.h`, `runtime/core/libc.c`, `runtime/core/kernel.c`: **clang-aarch64 has no
  `__builtin_setjmp/longjmp`** (the arm64 NDK build failed on every generated function using guest setjmp). New macros
  `RT_SJ_WORDS/RT_SJ_SET/RT_SJ_LONG`: unchanged `__builtin_*` everywhere except clang+aarch64, where bionic `_setjmp/_longjmp` with a
  40-word buffer is used. `RT_GUEST_SETJMP` (gen) keeps the same name and is still inline in the generated function's frame.
  (Requires the next recompiler run to keep using `RT_GUEST_SETJMP`; no gen/ edits.)
- No changes to the top-level CMakeLists, `runtime/gxm`, `runtime/media`, `shadertool`, `gen*`.

## 4. Known issues / notes for the other agents
- **Display rotation**: gxm picks `preTransform = caps.currentTransform` and renders unrotated. On a natural-portrait phone in a
  landscape activity that is `ROTATE_90`, which would give a sideways image. The Android platform layer therefore interposes the
  Vulkan loader entry points handed to gxm (`plat_vk_get_instance_proc_addr` returns a wrapper): it reports
  `currentTransform = IDENTITY` with the landscape window extent, and turns `VK_SUBOPTIMAL_KHR` from `vkQueuePresentKHR` into
  success (otherwise the swapchain was rebuilt every frame). The compositor does the 90 degree rotation. A cleaner, cheaper
  solution (render pre-rotated, or set `ci.preTransform` properly and ignore SUBOPTIMAL in `vk_present`) belongs in gxm
  (`gxm_vk_core.cpp` `create_swapchain`/`vk_present`) — I was told not to touch gxm, so this lives in the platform layer for now.
- Touch is mapped into the letterboxed 960x544 rect (aspect preserved by gxm's present blit). The picture is not stretched to 20:9.
- `plat_fatal` shows a toast and sets quit; `rt_fatal` then `_exit(3)`s.
- Android 13+ file managers cannot write to `Android/data`; adb is the supported copy method. Moving game data to a shared
  location would need MANAGE_EXTERNAL_STORAGE (not implemented).
- Data that must be copied is Sony-derived (eboot ELF, shaders, game files); never commit them or the friend package.
- Android lifecycle: the guest keeps running while paused; a lost window blocks the presenting thread in `plat_vk_create_surface`
  until a new window exists.
- Performance on Adreno 830 is untested; generated code is `-O1`. If it is CPU-bound try `-DGR_GEN_OPT="-O2 -g0"` (slower build)
  and `GR_SCALE=1`. The 60 fps patch sets are selectable: `gradlew assembleDebug -PgenDir=gen60` (or `gen60s2`) -> `-DGR_GEN_DIR` (top-level option; untested on Android).

## 5. Wave 2 (Nov 28): perf, controls, settings, packaging  (for the tester: install the new APK over the old one, data is kept)

What changed for the tester
- App is now called **Gravity Rush** with the cat icon on white. Opening it shows a small launcher/settings screen: **Play**, frame rate
  (30 / 60 fps), internal resolution (0.75x..3x, default 2x), PS4-style triggers on/off, left-stick multiplier (default 1.4x),
  FPS overlay, verbose performance log, "skip this screen next time". Settings are saved to `FILES/gr_settings.txt` (KEY=VALUE, same
  syntax as gr_env.txt, which still overrides it).
- **Exit/menu**: tap the top-right settings cog in game for Resume / performance overlay / Recenter / Share log / Share performance CSV /
  touch controls / Graphics & control settings / Quit game. A held physical Back button remains an alternative; held Back gestures are not required. Settings and Quit warn before ending the game process.
- **Controls**: Android L1 = Vita L, R1 = Vita R (R1 = gravity float). (Before, L1/R1 produced the PSTV L1/R1 bits that the game ignores,
  and the triggers were the Vita shoulders: that was the swap.) L2/R2 are the PS4 Remastered extras, implemented by synthesising the
  front-touch gestures the Vita game expects: **L2 + R2 held = Gravity Slide** (two fingers at the bottom corners, default
  (0.10,0.90) and (0.90,0.90) of the panel, override `GR_SLIDE_TOUCH=x1,y1,x2,y2`), **R2 alone (or tap) = dodge** (a 160 ms swipe from the screen centre in the
  left-stick direction, forward when the stick rests; R2 is held back 70 ms to see whether L2 follows). Left stick is multiplied by
  `GR_STICK_MULT` (1.4, clamped per axis) so diagonals reach full run speed. `GR_PS4_CONTROLS=0` turns the trigger gestures off (triggers then
  act as Vita L/R as well). The log shows "PS4 triggers: gravity slide touches DOWN/UP" and "dodge swipe dir" so we can see whether it fired.
  UNVERIFIED on hardware: the exact slide touch regions the game wants (taken from meta/gyro.md: "bottom-left + bottom-right").
- **FPS overlay**: top-left, from the launcher or the in-game menu (counts vkQueuePresentKHR).
- **60 fps**: the APK carries two native libs, `libgravityport.so` (gen, stock 30) and `libgravityport60.so` (gen60s2); the launcher picks
  `Game30Activity` or `Game60Activity` (both in process `:game`). APK ~80 MB (libs are compressed, `useLegacyPackaging=true`).
- **Perf**: the shipped libs are now `Release` (-O3 runtime incl. gxm/openh264/faad2; the old APK was a Debug CMake build = -O0 for everything
  but rt_core) with gen at `-O2 -g0`, stripped by Gradle, non-debuggable (still signed with the debug key so it installs over the old APK).
  The log now contains periodic perf summaries (every `GR_PERF` seconds, default 10, 0 = off):
  `PERF fps:` (presented fps avg/min/max), `PERF host CPU total ...top: <thread>[tid]=%` (all host threads, incl. the renderer),
  `PERF cpu freq: cpuN=MHz` (when readable), `PERF window: ...` + one `PERF   <guest thread> cpu % | guest-code % | <import> % | wait:<kind> %`
  line per busy guest thread (50 ms sampler: share of time executing recompiled code vs inside an import such as sceGxm*/sceDisplay* vs waiting on a
  semaphore/event/delay). That table is what tells us whether the game is CPU-bound or blocked. `GXM_PROFILE=1` (settings: verbose performance
  log, or gr_env.txt) additionally prints the gxm render-thread breakdown.
  Other perf changes: guest threads get host names, nice values (GraviteMain/DrawThread -8, gfx/display -6, audio -4, background +4; logged if
  refused) and CPU affinity (all cores >= 70% of the fastest core's frequency, GraviteMain/DrawThread on the >= 90% "prime" cores; topology is
  logged as `cpu topology:`); indirect guest calls (`rt_lookup`) use a hash instead of a 15-step binary search; the log file is buffered
  (it used to do a write() per line onto the FUSE-backed sdcard; WARN/ERROR lines and a 200 ms timer flush it) and logcat only gets WARN/ERROR + the first 400 info lines.
  No busy-waits / coarse sleeps were found in the core sync primitives (all condvar based; `kwait` uses `pthread_cond_timedwait`).
  The 4 GB guest space is a PROT_NONE+NORESERVE mapping committed with mprotect on demand, nothing is pre-touched.
- gyro: the earlier agent's `platform_android.cpp` edits compile and were reviewed (quaternion remap re-derived by hand for ROTATION_90, sensor
  queue, recenter); `meta/gyro_runtime_patch.diff` was applied to `runtime/platform.h` + `runtime/input/{input.h,input.c}` (the diff has CRLF line
  endings: `tr -d '\r' < diff | patch -p1`). Not yet verified on a real phone.

Build / package (arm64, no emulation): `android/build_native.sh arm64-rel gen` and `android/build_native.sh arm64-rel60 gen60s2`
(CMake+Ninja Release, `GR_GEN_OPT=-O2;-g0`, gen jobs capped at 3 each; ~25 min each from scratch), then `android/package_apk.sh` stages
both libs and runs Gradle `assembleRelease` -> `android/friend_package/app-debug-arm64.apk`. Icons: `python android/tools/make_icons.py`.
The Gradle-CMake route (`gradlew assembleDebug`) now also forces a Release native build (`-DGR_ANDROID_DEBUG=ON` to opt out) but only builds one gen variant.

## 6. Wave 3 (Nov 28): clocks / ADPF, GPU counters, tester defaults

Why: the S25+ log showed only ~156% of one core used and cpu0-5 sitting at 1152 MHz (max 3532), cpu6-7 at 1017-3283 MHz, fps 16-60: the
governor saw short, bursty, blocked threads and never ramped. Changes (android/ only, no gen/runtime edits):
- **ADPF** (`gr_perfhint.cpp`): an `APerformanceHint` session (libandroid, resolved with dlsym, Android 13+; older phones skip it) over the hot
  threads GraviteMain, DrawThread, HavokWorkerThread (both), SceGxmDisplayQueue, Gfx::Render*/VisibilityTest, GRAVITEANIM. Target work duration = frame
  time (33.3 ms at 30 fps, 16.7 ms at 60 fps, from `GR_FRAMERATE`); every `vkQueuePresentKHR` (the wrapper already in platform_android.cpp, so no
  gxm/platform.h hook was needed) reports the present-to-present interval as the actual duration (capped at 100 ms). Threads are re-scanned every
  2 s (guest threads start late) and the session is recreated when the set changes. `GR_HINT=0` disables it.
- **Game Mode**: manifest `appCategory="game"`, `isGame`, `res/xml/game_mode_config.xml` (performance mode supported, battery mode not), and
  `GameManager.setGameState(GAMEPLAY_UNINTERRUPTIBLE)` while the game is in front (API 33+). Screen is kept on (FLAG_KEEP_SCREEN_ON, already present).
- **Sustained performance mode** (optional, off by default since it can cap peak clocks): `GR_SUSTAINED=1` in `gr_env.txt` -> `Window.setSustainedPerformanceMode`.
- **Thread placement**: the existing policy in `runtime/core/kernel.c` (not touched, owned by the Havok agent) pins GraviteMain+DrawThread to the
  cores >= 90% of the fastest (cpu6-7 on the S25+), everything else to all 8 cores; with nothing else loaded that is already spread. The log now prints
  `PERF placement: <thread>[tid] last cpu N, allowed <list>` every ~15 s for the hot threads so we can see where they really run.
- **GPU line**: `PERF gpu busy X%, gpu clock Y MHz, battery temp, ADPF reports N` (kgsl `gpu_busy_percentage`, falls back to `gpubusy`; clock from
  `gpuclk` / devfreq / `clock_mhz`). Lines with unreadable GPU counters are reduced to battery temp + ADPF report count (a count that keeps rising = hints are flowing).
- **Defaults**: `GXM_RENDER_AREA=1` is now set natively when neither gr_settings.txt nor gr_env.txt sets it (set `GXM_RENDER_AREA=0` to compare).
- Build: `-O2 -g0` gen (cap 3 jobs), Release runtime, two libs (30 fps gen, 60 fps gen60s2) as in section 5.

Logs to send back (Share log in the in-game menu, or `gravityport.log`): the lines starting `ADPF:`, `cpu topology:`, `PERF fps`, `PERF host CPU`,
`PERF cpu freq`, `PERF gpu`, `PERF placement`, and the `PERF   <thread>` table, from a ~2 minute run in a heavy area (city + fighting). Please also note
the phone's Game Mode setting (Samsung: Game Booster / Settings > Advanced features > Game Launcher "performance"), whether battery saver was on, and if it
was warm. Try `GR_SUSTAINED=1` and `GR_HINT=0` in `gr_env.txt` as A/B runs if the clocks still stay low.

## 7. Wave 4 (Nov 28, 05:39): hang fix + gxm per-draw CPU pass + widescreen/touch  (APK only, install over the old one)

APK: `android/friend_package/app-debug-arm64.apk` (48 MB, release, debug-signed so it updates in place; keeps data/saves).
Built with both gen variants fully recompiled against the GSPIN/GBARRIER recomp (`gen` 30 fps and `gen60s2`, -O2 -g0, 3 jobs, no compile errors, no edits needed).
Contents: Havok spin-loop hang fix (GSPIN/GBARRIER, rt_spin_wait backoff), sceGxmDraw CPU pass (25 -> ~9 us/draw on desktop), widescreen gameplay
(launcher toggle "Widescreen gameplay", default ON, `GR_WIDESCREEN=1`; touch remapped via `gxm_present_rect`), ADPF/Game Mode from wave 3.

What the tester needs: **only the APK.** Shaders now ship inside the APK (`assets/shaders`, 1235 files = current `shadertool/out` *.spv/*.json, 14 widescreen
fragment shaders regenerated). `MainActivity.extractShaders()` (runs before the native thread starts) copies them to `<files>/shaders` whenever the APK
was updated (stamp file `shaders/.apkstamp` = package lastUpdateTime), overwriting the old ones. So the old `friend_package/support/shaders` folder
does NOT need re-copying (it was also refreshed from shadertool/out for completeness). `package_apk.sh` stages `shadertool/out/*.spv|json` into
`app/src/main/assets/shaders` (git-ignored) before Gradle; rebuild shaders -> rerun `package_apk.sh`.

Smoke test (x86_64 AVD `grport`, arm64 translation): installed over the old build, launcher OK, Play -> shaders extracted (1236 files + stamp),
gr_settings has GR_WIDESCREEN=1, log "GXM: widescreen on: aspect 2.2222", camera aspect patched at BeginScene, health warning -> opening island scene,
no crash/native signal in ~100 s (emulated fps is meaningless: 3-30). Not verified: touch alignment, anything on real hardware.

Logs to send back: Share Log after ~2 min of play in the city (fighting if possible) -> the `PERF fps`, `PERF host CPU`, `PERF cpu freq`, `PERF gpu`,
`PERF placement` lines and the `PERF   <thread>` table (compare DrawThread/VisibilityTestThread CPU% and sceGxmDraw % with the previous 69%/65%),
plus `GXM:` profile lines. Also report: any hang (screen frozen > 10 s), whether touch/HUD buttons line up in widescreen, floating reticle and comic panels.

## 8. Wave 5 (Nov 28): in-app import, icon, gxm crash fix, crash base address
- Import flow, formats and key handling: section 1 / 1.2. Emulator test (x86_64 AVD `grport`, arm64 APK through translation): pkg + work.bin pushed to
  Downloads, picked through the system picker, import finished in ~1 minute, 214 files + ELF sha OK, Play booted and streamed assets from the imported data.
- `libgrimport.so` is a separate small lib (build: `nativebuild/import-<abi>` standalone CMake, or via the main CMake `add_subdirectory(import)`); `package_apk.sh`
  stages it and `meta/functions.json` (-> `assets/meta`, git-ignored) into the APK.
- APK includes the gxm crash fix (fragment-program dedupe + HUD anchor inheritance): both gen variants relinked against the current rt_gxm before packaging.
- `crash_report` (runtime/core/rt_log.c) now also logs `CRASH: pc is in <lib>, load base <addr>, offset in lib <hex>` on Android (dladdr), so crash logs can be
  symbolised with `llvm-addr2line -e libgravityport.so <offset>` (use the unstripped lib from nativebuild).
- Icon: cat centred by the visual bounding box, adaptive foreground scaled 0.50 -> 0.54 of the 108 dp layer (farthest point stays inside the 72 dp visible circle).

## 9. Wave 6 (Nov 28): gxm perf round 2 + codegen speed  (APK only, install over the old one)
APK: `android/friend_package/app-debug-arm64.apk` (release, debug-signed -> updates in place, keeps data/saves/settings; no re-import needed).
Built with `android/build_native.sh arm64-rel gen`, `arm64-rel60 gen60s2` (both fully recompiled, -O2 -g0, because `runtime/guest_fp.h` is included by every gen TU), then `android/package_apk.sh`.
What changed for the tester (no new settings):
- gxm: uniform buffers the shader does not use are skipped per draw (needs `assets/shaders/*.json`, already bundled and re-extracted on update), direct depth sampling (about half the depth copies gone), submit batching (~13 -> ~7 submits/frame). Desktop: ~16 -> ~9-11 us per sceGxmDraw.
- codegen: native fp32 fast path for normal inputs (exact slow path otherwise; 0 mismatches over 1e9 pairs), direct-mapped `rt_lookup` table. Expected: less guest CPU in both 30 and 60 fps modes (GraviteMain/Havok/Draw threads).
- Includes everything from waves 3-5 (hang fix, widescreen, import, crash fixes).
Tester instructions: install the new APK over the old one, do not uninstall. Play as usual, then use the top-right cog menu -> Share Log to export diagnostics.
Compare in the log: `PERF fps`, `PERF host CPU`, `PERF cpu freq`, `PERF gpu` lines, the `PERF   <thread>` table (DrawThread / VisibilityTestThread CPU% and sceGxmDraw %, wave 4 city: 69%/65%), the `GXM:` profile lines; also report hangs (>10 s frozen) and crashes.
Build notes: no compile errors, no source edits needed. Libs grew (unstripped 65 -> 88 MB; in-APK 76 MB each) because of the inlined fp32 fast path, so the APK is ~64 MB (was 48 MB).
Smoke test (x86_64 AVD `grport`, installed over the wave 5 APK): launcher OK, Play -> "GXM: widescreen on", opening apple-tree scene rendering ~2.5 min in, no native crash signal. Not verified on hardware.

## 10. Wave 7 (Nov 28): controls round 2 (feedback_s25_6 items 7-11)
Settings are in the launcher Controls section and mirrored in the in-game cog menu where noted.
- **Gravity Slide steering with the left stick (item 7)**: while L2+R2 (or the virtual L2/R2) are held, the two synthesised slide fingers move together
  horizontally with left stick X (`platform_android.cpp: synth_touches_locked`). Max travel = `GR_SLIDE_STEER` x panel width (default 0.20, `0` = fingers
  static as before; launcher slider "Gravity Slide stick steering", 0..60 %); the offset is slew-limited (1.6 panel widths/s) so the game sees a moving
  finger, and both fingers keep their spacing (clamped to 0.02..0.98). Log line (max 1/s while steering): `slide steer: stick .. -> fingers x=..,..`.
  CAVEAT: meta/gyro.md says the game's slide steering reads the device roll quaternion while both bottom corners are touched; the tester says the Vita steers by
  moving the fingers. The default slide fingers moved from (0.10,0.90)/(0.90,0.90) to (0.22,0.90)/(0.78,0.90) so the pair has room to move (`GR_SLIDE_TOUCH` still overrides). Which one the game really uses is unverified; if the fingers do nothing, roll injection is the next step.
- **Camera reset on R3 (item 8)**: `runtime/input/input.c put_ctrl`: R3 (without L3, so the L3+R3 gyro-recenter chord is unchanged) also sets the D-pad down bit,
  which is the Vita camera reset. D-pad down still works. The touch controls have a "Cam" button (= R3).
- **Cross = Yes on Yes/No popups (item 9)**: `runtime/input/input.c yn_cross_filter`. Detection: the game has two static instances of its YesNo window class
  (vtable 0x8150f944): `0x81687b78` (Lua `yesnoView` / `yesnoWithPreGemCnt`, used by `Fn_Common_Yesno_Start` = quest/mission start) and `0x81687d68`
  (`yesnoView_Sys`, pause menu "quit to title" and FUN_81118bf0). Popup is open when guest bytes `+0x0c` (scene built) and `+0x0d` (shown) are set, `+0x0f` (locked)
  is clear and the word `+0x1ec` (result) is 0. A fresh Cross press (not one held while the popup appeared) writes `+0xe8 = 1`, which the window's update
  (FUN_813cdb40) turns into result "Yes" exactly like the Yes tap; the game's own cancel (Circle, `DAT_81683ec8` bit 3) already answers No. Cross is masked from
  the game while a popup is open. `GR_CROSS_YES=0` disables. Log: `Cross -> Yes on popup instance N`. Derived from the decompilation + the Lua scripts in the psarc
  (sm01_a.lua / EventScript_Common.lua); NOT yet exercised in a running game (no quest popup reached on the desktop/emulator).
- **Menu access**: the top-right settings cog replaces the separate Recenter and Share log shortcuts. Both actions remain in the menu. The cog is always visible; the obsolete `hide_overlay` preference and `GR_HIDE_OVERLAY` override no longer hide it. This avoids locking gesture-navigation users out of the menu.
- **On-screen touch controls (item 11)**: `TouchControls.java` (+ JNI `nativeTouchButton/nativeTouchStick` in MainActivity -> `platform_android.cpp`
  g_vk_*/g_vstick, merged into `plat_get_input` like a gamepad, so L2+R2 slide, R2 dodge, stick multiplier, L3/R3 chords all work). One non-focusable PopupWindow per
  control (split touch), so touches outside the controls still reach the game as Vita front touch. Layout (landscape): left stick bottom-left, face buttons
  bottom-right, camera (right) stick left of them, "Cam" (R3) above it, L2/L1 and R2/R1 on the screen edges at 20-45 % height, Select/Start small at the bottom
  centre; sizes scale with screen height (min 44 dp), semi-transparent, centre of the screen free. Setting: Auto (default: shown only while no gamepad is
  connected, re-evaluated on plug/unplug), Always on, Off, selected in the launcher or cycled in the cog menu, `GR_TOUCH_CONTROLS=auto|1|0` in gr_env.txt.
  L1/R1 = Vita L/R (R1 = float).

## 11. Wave 7 tester build (Nov 28): HUD/aspect + render fixes + controls round 2  (APK only, install over the old one)
APK: `android/friend_package/app-debug-arm64.apk` (63.7 MB, release, debug-signed -> updates in place, keeps data/saves/settings; do NOT uninstall, no re-import).
Built with `android/build_native.sh arm64-rel gen`, `arm64-rel60 gen60s2` (both recompiled: `gen_002.c` changed by the widescreen marker patch), then `android/package_apk.sh`. No compile errors, no source edits. Shaders staged into the APK were verified byte-identical to `shadertool/out` (1235 files incl. the 14 regenerated fragpos shaders; push constants 112 B). `keys_private.h` present.
Contents (since wave 6):
- Widescreen: world-marker projection patch (FUN_8115751c always uses the 16:9 boot aspect); aspect selector in the launcher (Native / 16:9 / 21:9 / 4:3 / custom), narrow mode, per-widget HUD anchoring, perspective-UI (float reticle) fix.
- Render: visibility-query fixes (skipped test -> visible, split accumulation, `GXM_VIS_HOLD=2`), main-menu white edge fix.
- Controls: Gravity Slide stick steering (`GR_SLIDE_STEER`), R3 = camera reset, Cross = Yes on quest popup, hide-overlay option, on-screen touch controls (auto when no gamepad). Details in section 10.
What to test: (1) float reticle no longer stretched; (2) HP bar does not jump/escape inside the quest circle; (3) pop-in of distant geometry (sky, tracks) - if still present, enable `GXM_VISLOG=1` in gr_env.txt and send the log; (4) Nevi arm (missing/flickering sub-object); (5) slide steering with the left stick during L2+R2 (does the character actually steer?); (6) Cross answers Yes on the quest start popup; (7) touch controls (visible without a gamepad, all buttons/sticks work, Cam button, hide-overlay option); (8) each aspect option, HUD alignment and touch alignment.
Smoke test (x86_64 AVD `grport`, installed over wave 6): launcher shows Frame rate, Resolution, Aspect options (21:9, 4:3, custom...), Controls (slide steering, touch controls Auto/Always/Off); Play -> "GXM: widescreen on: aspect 2.2222", opening scene renders with the on-screen touch controls (no gamepad), no native crash signal after ~100 s. Not verified on hardware: reticle, HP bar, pop-in, slide steering, quest popup.
Note: `package_apk.sh` printed "ninja: build log version is too new; starting over" and rebuilt arm64-rel fully (~10 min extra); harmless.

## 12. 120 fps (experimental, Samsung S25+ 120 Hz panel)
- Third native lib `libgravityport120.so` (= `gen120/`, from `meta/patches_120fps.json` + `meta/patches_widescreen_markers.json`, regenerated with
  `python recomp/main.py --patches meta/patches_120fps.json --patches meta/patches_widescreen_markers.json --stage 2 --out gen120`), `Game120Activity`
  (process `:game`, `android.app.lib_name=gravityport120`) and a third launcher radio "120 fps (experimental, needs a 120 Hz display)" (pref `framerate=120`,
  `GR_FRAMERATE=120` in gr_settings.txt). 30/60 are unchanged.
- Display: `Game120Activity.onCreate` sets `preferredDisplayModeId` (same physical size, refresh >= 119 Hz) and `preferredRefreshRate=120`; natively
  `platform_android.cpp request_window_frame_rate()` calls `ANativeWindow_setFrameRateWithChangeStrategy(window, 120, FIXED_SOURCE, ONLY_IF_SEAMLESS)` (API 31, falls back
  to `ANativeWindow_setFrameRate`, API 30; resolved with dlsym since minSdk is 29) whenever `GR_FRAMERATE >= 90`; the log shows `setFrameRate(120, FIXED_SOURCE) -> 0`.
  Present mode is unchanged (gxm prefers MAILBOX > IMMEDIATE > FIFO; `GXM_PRESENT_MODE=fifo` forces FIFO). Pacing comes from the runtime's virtual vblank, not the swapchain.
- ADPF target = 1000/120 = 8.33 ms automatically (`gr_perfhint.cpp` already derived it from `GR_FRAMERATE`).
- APK size: 63.7 MB with 2 libs -> **91.5 MB with 3 libs** (each lib 76.7 MB uncompressed, ~14-27 MB compressed), far below the 200 MB limit, so ONE APK carries all
  three variants (no separate flavour needed). Built 2026-11-28 with `build_native.sh arm64-rel120 gen120` + `package_apk.sh` (also rebuilt 30/60 libs for the gxm_display/platform_android change); install over the old APK, data is kept.
  Desktop verification of gen120: 116.5-118 fps, normal game speed (meta/fps60_status.md). Untested on the S25+ itself. `android/package_apk.sh` stages `nativebuild/arm64-rel120` -> `libgravityport120.so` (falls back to the 60 fps lib with a warning).
- Build: `android/build_native.sh arm64-rel120 gen120` then `android/package_apk.sh`.

## 13. Wave 8 (Nov 29): slide steering by injected tilt + save import/export  (source only; APK NOT rebuilt, see below)
- **Gravity Slide steering = injected roll (tester: the Vita steers by TILTING the console).** The platform layer sets `PlatInput.slide_active` / `slide_stick` (left stick X, -1..+1)
  while the slide is active (Android: L2+R2 on a gamepad or the on-screen controls, in `synth_touches_locked`; desktop `platform_sdl.c`: gamepad L2+R2; test scripts: `GR_INPUT_SCRIPT=slide:T0-T1:stick`).
  `runtime/input/input.c motion_update_locked/sceMotionGetState` (shared by both hosts) then adds a roll about the screen normal on top of the real phone tilt: target = -stick x `GR_SLIDE_TILT_DEG`
  (stick right = clockwise roll = steer right; sign verified from decomp_018 `FUN_81435290`, gyro.md 3.2), smoothed (tau 60 ms in, 150 ms out, so it ramps in/out and is 0 after the slide).
  It is applied consistently to `deviceQuat` (post-multiplied roll), `acceleration` (gravity vector rotated by -roll) and `angularVelocity.z` (+ roll rate). If the game re-anchors its relative orientation
  (`DAT_8168c2b0`, camera-mode changes) while a roll is injected, the anchor is corrected so the injected roll does not become the new neutral.
  Game side (decomp_018.c:39288-39330): steer = sign(x) * (|x| - 0.1) / 0.9 with x = sin(roll), so full-stick roll of 35 deg gives steer ~0.52, 45 deg ~0.67, 60 deg ~0.85 (the roll is NOT clamped to a full turn
  before that formula; use a larger angle for sharper turns).
- Settings: `GR_SLIDE_TILT_DEG` default **35** (launcher slider "Gravity Slide stick tilt", 0..70, pref `slide_tilt_deg`, 0 = off), `GR_SLIDE_STEER` default **0** (finger-moving alternative kept, slider 0..60 %).
- **Save import / export** (Launcher -> "Save data"): "Import save (Vita3K / Vita folder or .zip)" opens a dialog -> `ACTION_OPEN_DOCUMENT_TREE` (folder) or `ACTION_OPEN_DOCUMENT` (zip);
  "Export save (zip)" uses `ACTION_CREATE_DOCUMENT` (`gravity_rush_save.zip`, entries `save/data0000.bin`, `save/data0020.bin`, `save/sce_sys/...`). Code: `SaveTransfer.java`.
  Import: finds the folder holding the save (any depth: the Vita3K `.../savedata/PCSA00011` folder, a parent of it, or the `save` folder of this port, also inside a zip), copies ONLY
  `data<NNNN>.bin`, `sce_sys/sdslot.dat`, `sce_sys/slot<N>.bin` (whitelist -> no path traversal; empty files are skipped; needs a non-empty data file), stages them in `<files>/save_import_tmp`, then moves the old
  `<files>/save` to `<files>/save_backup_<yyyyMMdd_HHmmss>/` (the 5 newest backups are kept) and renames the staged folder to `<files>/save`. Result dialog says what was imported / where the backup is.
  Run while the game is not running (launcher only). Untested on a phone (no SAF picker on the desktop); the logic compiles (javac against android-35) and the runtime half is verified on desktop (runtime_core_status.md).
- APK: not rebuilt in this wave, because meta/widescreen_status.md and meta/gxm_status.md have no section dated today (latest 2026-11-28), i.e. the other agents' runtime/gxm work is not confirmed finished. Build later with
  `android/build_native.sh arm64-rel gen`, `arm64-rel60 gen60s2`, `arm64-rel120 gen120`, then `android/package_apk.sh` (one APK, all three variants).

## 14. Wave 9 (Nov 29): tester APK rebuilt (APK only, install over the old one)
APK: `android/friend_package/app-debug-arm64.apk` (91.5 MB, 3 native libs 30/60/120, release, debug-signed -> installs over the old APK, data/settings kept; do NOT uninstall).
Built with `build_native.sh arm64-rel gen`, `arm64-rel60 gen60s2`, `arm64-rel120 gen120` + packaging. Contains: section 13 (slide steering = injected tilt from the stick, launcher "Export save (zip)" / "Import save" via SaveTransfer.java),
Vita3K `sdslot.dat` support (runtime/core/stubs.c), START-skip media race fixes (runtime/media), and the final runtime/gxm of the HUD-anchoring and pop-in/120 draw-path agents (gxm lib compiled after their last edit, gxm_vk_draw.cpp 01:16). Shaders staged = byte-identical to `shadertool/out` (1235 files).
Tester: install over the old APK; to send his save use Launcher -> Save data -> "Export save (zip)" (Android blocks copying from Android/data) and send the zip; slide steering now uses the left stick as tilt (slider "Gravity Slide stick tilt", default 35 deg).
Build note: the ninja build logs were reset (version mismatch warnings) so the 30 fps build recompiled gen (without the .genlock, my mistake; the 60/120 builds held it). `package_apk.sh` would trigger another full rebuild for the same reason; the staging/gradle half was run by hand instead. Not tested on hardware.
