# Project progress

This derivative starts from [h5nlol/GRportStaticRecomp](https://github.com/h5nlol/GRportStaticRecomp). See [BUILD.md](BUILD.md) for build and device instructions. Keep APKs and private inputs local.

## Android Adreno 6xx framebuffer-fetch diagnostic

### Poco F3: orange holes, root cause unconfirmed

The Poco F3 reporter still saw orange holes after the pipeline barrier,
depth preservation, full render area, and FP16 tests. Their
[FP16 follow-up](https://github.com/notquite28/gravity-rush-recomp/issues/18#issuecomment-7929295433)
says Turnip v24 avoids the holes but has minor texture flicker.

- The code-25 candidate built from [`adeabc9`](https://github.com/notquite28/gravity-rush-recomp/commit/adeabc931f4178049537cf1bb0c0ec3ab47c8eaf)
  is a non-debuggable ARM64 bootstrap. The unsigned APK passed the payload
  audit and 16 KB alignment check. Its `assets/game-build-keys.json` matches
  the signed FP16 test APK byte for byte.
- After review, `rt_gxm` built and the 21-frame MoltenVK smoke test passed
  with the diagnostics off and forced on. The instrumented run checked
  barrier placement and that passes with no draws still clear.
- Robolectric covered update-control visibility on the regular and diagnostic
  builds. The APK version guard accepted code `25` and rejected code `20`.
- The signed code-25 build was published as a prerelease. In the [Poco F3
  follow-up](https://github.com/notquite28/gravity-rush-recomp/issues/18#issuecomment-7952518650),
  both diagnostics ran on Turnip `2648b2059f` with path A, 30 fps, 2×, and
  widescreen. The holes remained. The log shows `VK_ERROR_DEVICE_LOST` from
  fence waits before the present submit also failed. It does not identify
  the draw that caused the loss or prove either switch caused it.
- The attached logs for the earlier pipeline, render-area, and FP16 tests
  also show path A.
- The signed code-27 framebuffer-fetch APK passed the payload and 16 KB
  alignment checks and matches the code-25 signer and both cache keys.
  On the Android 35 emulator it installed over code 25 without changing
  the app UID or first-install timestamp. The new switch was disabled on
  System driver and enabled after selecting Turnip, without losing its
  saved state. Linux fiber regressions and a 21-frame desktop path-B
  smoke test passed.
- The [Poco F3 code-27 follow-up](https://github.com/notquite28/gravity-rush-recomp/issues/18#issuecomment-7970132614)
  still shows orange corruption on Turnip 27 R2 with path B and on TurnipZ
  v0.5.0 with path B. The R2 barriers-off screenshot also shows holes;
  its log confirms path A on relaunch, not during that screenshot. None of
  these three logs shows device loss. The captures do not rank A against B.
- A Retroid Pocket 6 replay on the same R2 revision showed no holes. A
  fountain trace checked 11,298 texture-binding resolutions across 144
  scene starts and found no address match against the active depth/stencil
  attachment. The fullscreen fog draw (`8373230bf390d23c`) samples depth and
  stencil after they are detached and blends back into HDR before the main
  bloom chain. This identifies a capture point, not a cause.

### Combined fetch and LG G8 comparison

[Vita3K+ v1.3](https://github.com/nckstwrt/Vita3K-Plus/blob/v1.3/vita3k/renderer/src/vulkan/scene.cpp#L514-L531)
uses per-draw fetch barriers alongside rasterization ordering where supported.
The code-28 source diagnostic adds this combination as opt-in path C. It
does not change depth or bloom, and it does not reproduce Vita3K+'s optional
raw HDR input attachment.

On the LG G8 ThinQ (Adreno 640, Android 12), the same Auldnoir fountain
checkpoint at 30 fps and 2× gave these results:

| Driver | Fetch path | Observed |
|---|---|---|
| LG system Qualcomm | B | Black world with HUD visible in two runs; two graphics pipeline creation failures per run. |
| Turnip 27.0.0 R2 (`2648b2059f`) | A and C | No orange holes in the fountain captures before and after a short camera turn. Both runs reached about 30 fps after loading. |
| [Turnip 24.1.0 R18 A6xx](https://github.com/K11MCH1/AdrenoToolsDrivers/releases/tag/v24.1.0_R18) (`d17779430f`) | C | No orange holes; one capture showed colored HUD artifacts. Background pipeline compilation contributed to objects appearing after load. |

At 1× and 30 fps, the LG also showed one-frame corruption on a courtyard
wall with R2 path A, without new pipeline compilation or Vulkan errors
around the capture. With only **Turnip flicker workaround** enabled
(`TU_DEBUG=flushall`), the next short courtyard capture showed no obvious
recurrence and the player reported the flicker stopped. The run dipped
to about 20–23 fps while moving through town, with longer GPU waits, and
returned to 30 fps in the courtyard. This is a workaround on the LG, not
evidence that the two devices have the same bug.

The unsigned ARM64 release APK passed the bootstrap payload audit and 16 KB
alignment check. The separate debug package exercised the launcher toggle
and path C on the LG. The 21-frame Vulkan smoke test passed on A, B, and C
with Lavapipe and on the C-to-B fallback with NVIDIA. For the Poco F3,
the useful next comparison is A versus C on a device that already
reproduces the orange holes on A. See the
[diagnostic guide](BUILD.md#adreno-650-diagnostic-build).

## Long-session fiber stack leak

[Issue #19](https://github.com/notquite28/gravity-rush-recomp/issues/19)
reports an Honor X9c crash on 0.4.4 after 44 minutes 38 seconds, and a
separate run on the reporter's patched fork that passed 50 minutes
without losing free guest address space. The leak was in the guest
runtime, not the GPU driver.

- On Linux x86-64, the
  [standalone fiber regression](runtime/core/test/fiber_stack_test.c)
  passed 4,000 reinitializations and checks for guest-owned stacks,
  contained and partially overlapping ranges, allocation failure, and
  finalization across a host switch. Stock code failed the reuse,
  allocation failure, and handoff checks; the first version of the patch
  failed the contained-range check.
- `rt_core` built on Linux.
- On a Retroid Pocket 6, a same-signer test APK from `main` installed over
  0.4.4 with matching game and shader cache keys. The launcher accepted a
  compiled build ZIP from Downloads, and the game reached the title screen
  without rebuilding. The boot log confirmed 60 fps mode and Turnip
  (Mesa 27.0.0-devel). The Retroid owner then reported no issues during a
  short gameplay session. A run past the original crash time and an
  Honor X9c retest are still pending.

## Android bootstrap 0.4.5

- The signed ARM64 APK passed the key-free payload, package/version, and
  16 KB alignment checks. Its signer and both cache keys match the public
  0.4.4 APK. Its native host and importer are byte-for-byte identical to
  the Retroid test APK above.
- The release APK imported a decrypted game ZIP on a fresh Android 35
  x86-64 emulator. On-device compilation stopped at the emulator's ARM64
  translation layer, which rejected an ARM64 `libxml2.so` dependency.
  First Play from an empty cache was not verified on 0.4.5. The unchanged
  tool payload passed the cold-build check on a native Retroid with 0.4.4.
- The Honor X9c long-session repro and visual flicker comparison have not
  been rerun on this release.

## Android bootstrap 0.4.4

- The signed [stable APK](https://github.com/notquite28/gravity-rush-recomp/releases/tag/bootstrap-v0.4.4)
  passed the payload and 16 KB alignment checks. It matches the 0.4.3
  signer, and both cache keys match 0.4.3 and the audio test build.
- The Retroid Pocket 6 installed 0.4.4 over the audio test build without
  clearing data. It started the game with the existing cache and logged
  the selected 60 fps mode and Turnip driver.
- In a fresh Android profile on the Retroid, the build with four workers
  compiled game code, translated all 617 shaders, and reached **Ready to
  play**. First Play reached **Tap the Apple** at the selected 30 fps
  setting on the Qualcomm system driver.
- An Android 35 emulator with ARM64 app support installed 0.4.4 directly
  over 0.4.3 and opened the launcher. Android kept the same package UID and
  first-install timestamp. Gameplay was not run on the emulator.

## Android bootstrap 0.4.4-audio-test

The [opt-in prerelease](https://github.com/notquite28/gravity-rush-recomp/releases/tag/bootstrap-v0.4.4-audio-test)
targets [issue #12](https://github.com/notquite28/gravity-rush-recomp/issues/12).
The RG556 log reports a 480-frame output burst while the game submits
256-frame audio blocks at 48 kHz. The mixer now keeps enough PCM queued
for the device callback and relearns its size when Android replaces the stream.

- Standalone playback with 480-frame pulls and 256-frame submissions
  produced all 51,200 expected stereo frames in order. A simulated
  1,024 → 256 → 1,024-frame stream change adjusted the queue in both
  directions and preserved queued PCM.
- The signed ARM64 APK passed the payload and 16 KB alignment checks,
  matches the 0.4.3 signer, and carries identical game and shader cache keys.
- A Retroid Pocket 6 installed the APK over 0.4.3 and reached the title
  screen at the selected 60 fps setting using its existing cache. Android
  showed an active 48 kHz stereo track with zero output underruns at inspection.
  That doesn't measure glitches inside the game's mixer.
- The [AYN Thor Max reporter](https://github.com/notquite28/gravity-rush-recomp/issues/12#issuecomment-7893455893)
  confirmed clean playback through the built-in speakers at the same settings.
  The [RG556 reporter](https://github.com/notquite28/gravity-rush-recomp/issues/12#issuecomment-7884790272)
  confirmed the crackling was gone with MaliSX2 0.7.1 but reported a loading
  crash with the system driver.
- A physical audio output switch and first Play with an empty cache were not tested on the prerelease.

## In-game save picker overlay

The Android Save and Load picker in 0.4.4-audio-test shows slot numbers, plus
thumbnails, timestamps, and episode names when present. **Info** or controller
**Y** opens the game's saved details without choosing a slot. Back returns to
the same row. Recovered checkpoints can still load without details or a
thumbnail.

- The focused save dialog test passed for native and `sdslot.dat` metadata,
  absent metadata, cancellation, and overwrite handling. The Android input
  gate and joystick rearm checks passed.
- A local Android 35 emulator ran the actual picker UI with fixture save
  metadata. Touch and injected controller events exercised Info, Back,
  selection, and the safe overwrite default; explicit overwrite required
  its own action. The ARM64 bootstrap built and passed the payload audit
  with unchanged guest and shader cache keys.
- After review, Android resource linking and Java compilation passed. Four
  Android 35 Robolectric scenarios covered controller focus recovery after
  scrolling, including when touch mode cleared focus, identical save names,
  reopening Info during a scroll, and a narrow layout at large text size.
  Save transfer, native dialog, input gate, and joystick rearm tests passed.
- The review fixes were not retested on a device. Actual game rendering
  under the overlay and physical controller input on a handheld have not
  been verified.

## Android bootstrap 0.4.3 audio hotfix

[Issue #11](https://github.com/notquite28/gravity-rush-recomp/issues/11)
contains two reports. The RG556 CSV shows uneven frame pacing but does not
record audio or identify the audio symptom. The separate missing-music report
shows both title music bank files opening, the ATRAC9 decoder running without
logged decode errors, and Android opening a stereo output stream. The log
does not show whether the decoder or game mixer produced audible music.

The game imports `sceAudioOutGetAdopt`. The port returned `0` even though it
does not hand audio output to a system music player. The
[Vita audio API](https://github.com/vitasdk/vita-headers/blob/master/include/psp2/audioout.h)
defines `1` as adopted, which also matches Vita3K. The host now reports `1`;
the guest ABI and shader contract did not change.

- The standalone media build and the MAIN, BGM, and VOICE import checks
  passed. The PCM output smoke test opened the stream but reported
  `PACING OFF`; it did not verify output timing.
- The ARM64 `0.4.2-audio-test` APK passed the signature, 16 KB alignment, and
  payload checks. Its cache keys matched 0.4.2 byte for byte. Android
  installed it over 0.4.2 on a Retroid Pocket 6 and reported version code 17.
  The app was not launched as part of the install check.
- The non-debuggable ARM64 release candidate, version code 18, passed both
  payload audits, the update certificate check, and 16 KB alignment. A fresh
  tool staging run matched the project recipes but changed tool bytes and
  both cache keys. The candidate retains the audited 0.4.2 tool kit rather
  than forcing a rebuild for a host-only fix. Both keys match 0.4.2.
- The exact APK from the [0.4.3 release](https://github.com/notquite28/gravity-rush-recomp/releases/tag/bootstrap-v0.4.3)
  updated the Retroid Pocket 6 in place from version code 17 to 18. The
  tester reported that background music works. First Play from an empty
  cache and playback on the other devices in issue #11 were not verified.

## Android bootstrap 0.4.2

The [release build](https://github.com/notquite28/gravity-rush-recomp/actions/runs/49920831162)
passed the unsigned and signed payload audits, update certificate check, and
16 KB alignment check. The [APK](https://github.com/notquite28/gravity-rush-recomp/releases/tag/bootstrap-v0.4.2)
is ARM64, version code 15. Comparing it with the signed 0.4.1 APK confirmed
that both cache keys changed and the guest ABI stayed the same.

The release candidate smoke test was reported successful. The report did not
specify which device or which individual save, controller, diagnostics, and
cache paths were exercised.

## Dual-source blending checks

The [implementation guide](docs/dual-source-blending.md) describes what we
took from h5nlol's renderer, how our implementation differs, and where it
falls back.

On 2026-12-14, a local non-debuggable bootstrap built from `2f92b02` was
installed under a separate package on a Retroid Pocket 6. The standard
launcher imported the owned dump and accepted the compiled ZIP made on the PC
for that APK. The ZIP contained 617 base shaders and 100 optional variants.
This exercised the cache import path instead of the on-device compiler.

With no `gr_env.txt` overrides, the game reached the opening apple scene.
The logs confirmed 30 fps mode, 2× internal resolution, the System Adreno
Vulkan driver, and dual-source blending `requested=0 enabled=0`. The earlier
private APK test forced 1× resolution, so its 1080p screenshot is not a
matched quality comparison. This check does not measure an FPS gain or compare
the same scene with the option on and off at 2×.

## Android save picker and previous-run diagnostics checks

On 2026-12-15, an unpublished bootstrap based on `44d3df4` updated the
existing installation in place on a Retroid Pocket 6 running Android 13.
The launcher found the existing save, and **Play selected save → Continue**
loaded slot 0 into gameplay. The launcher showed slots 0 and 1 after a
different checkpoint was added from backup; the original save files were
unchanged. Slot 1 was not loaded in-game.

The in-game load list opened and canceled, but its rows were nearly black on
black. The launcher matched a log to the Android exit record after a
deliberate quit and handed a ZIP to the share sheet. No archive was sent,
and no crash or ANR was induced.

The follow-up passed focused save-dialog, diagnostics archive, controller
rearm, input cutoff, staggered hat/stick, and log rotation failure checks.
Android Java, resources, and the affected ARM64 sources compiled. The updated
picker contrast, manual overwrite, physical controller handling, and trace
sharing have not been verified on-device.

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

## Bootstrap 0.4.1 release checks

Two Robolectric checks passed. With a missing compatible build, a fresh launch
opened **Prepare game**, and recreating the launcher after opening settings
kept the selected tab. With simulated build completion, **Ready to play**
survived recreation. This did not run an actual build or rotate a phone.

The **Skip startup screens** option was checked on a local Linux
test host at 30 fps. The default showed all three screens. With the option on,
**Tap the Apple** appeared about ten seconds earlier, and tapping made the
apple fall. A side-by-side Android preview installed on the Retroid; the
startup sequence was not replayed on that preview.

The [release build](https://github.com/notquite28/gravity-rush-recomp/actions/runs/49043243959)
passed payload audits before and after signing, plus the 16 KB alignment
check. The [published APK](https://github.com/notquite28/gravity-rush-recomp/releases/tag/bootstrap-v0.4.1)
is ARM64, version 0.4.1, code 14, non-debuggable, and signed with the same
certificate as 0.4.0.

Termux removed the pinned libffi and SQLite packages. Their replacements were
checked against the Termux package index. Both are bundled Python dependencies.
Comparing the signed APKs confirmed that both cache keys changed from 0.4.0
and the guest ABI stayed the same.

On a Retroid Pocket 6 running Android 13, the signed 0.4.1 APK installed over
0.4.0 without clearing data. With **Go straight to the game** enabled, it
opened **Prepare game**. The launcher rebuilt game code and shaders in
airplane mode and opened **Ready to play**. Both the Controls tab and
**Ready to play** survived activity recreation triggered by a font-size
change.

First Play on the rebuilt cache showed **Toca la manzana** with Spanish
selected. The runtime logged all three startup splash changes and the active
Turnip driver. It reported `fps=60` and averaged 60.0 presented FPS in
several 10-second samples during the opening. A second Play reused the cache
and showed the health warning with startup skipping off.

The imported game files remained in place. This installation had no checkpoint
before the update, so it did not test loading an existing save. A physical tap
advanced the apple scene after injected touch did not.

## Bootstrap 0.4.0

The [published Android 0.4.0 APK](https://github.com/notquite28/gravity-rush-recomp/releases/tag/bootstrap-v0.4.0)
uses version code 13 and the same game and shader cache keys as 0.3.9. The
guided startup checks below used a separate QA app, not a signed update over
0.3.9. The two Vulkan presentation fixes are not a confirmed fix for Mali
stutter or flicker.

## Pixel 7 Mali driver comparison

2026-12-12. One Pixel 7 with a Mali-G710, 2× internal resolution and
widescreen on. The runtime log confirmed the active driver for each run.

| Driver | Target | Observed result |
| --- | --- | --- |
| System Mali r54p0 | 30 fps | Reached Episode 1, then exited on `VK_ERROR_DEVICE_LOST` about 99 seconds after runtime boot. |
| [PanVK-kbase 26.3.1](https://github.com/zenithblue-oss/panvk-kbase-android/releases/tag/panvk-kbase-v26.3.1) | 30 fps | Black screen with touch controls visible. Swapchain creation repeatedly failed with `VK_ERROR_NATIVE_WINDOW_IN_USE_KHR`. |
| [MaliSX2 0.7.0](https://github.com/bmdhacks/malisx2/releases/tag/v0.7.0) | 60 fps | Reached later scenes with no device loss or swapchain creation errors in the supplied log. The game resumed presenting after returning from the background. |

The MaliSX2 log identifies the driver as `v1.r44p1-malisx2.0.7.0.s622bbfecb9a0`.
The 11m 09s Medium-overlay capture had 132 FPS samples: median **59.9**,
range **51.0–60.5**, and **111** samples at 59 fps or higher. The median
sampled 1% low was **48.4 fps**. Android reported light thermal throttling
during the capture. The tester reported faster-looking hair movement;
animation timing was not measured.

MaliSX2 worked in this session. See [how to install and verify the driver](BUILD.md#try-malisx2-on-pixel-7).
The 30 and 60 fps runs used different drivers and were not a matched benchmark.
This does not establish sustained locked 60 fps or resolve the
[Mali-G52 flicker report](https://github.com/notquite28/gravity-rush-recomp/issues/1).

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

These Retroid checks did not cover Mali. See the [Pixel 7 comparison](#pixel-7-mali-driver-comparison)
for later device results and the [player troubleshooting guide](BUILD.md#troubleshooting-and-diagnostics)
for test settings and reporting instructions. The Galaxy A14 flicker report remains open.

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

### Four-worker build checks

A Retroid Pocket 6 rebuilt game code twice with the same shaders already
cached. The test APKs differed only in the compiler worker default for the
build. The number of active Clang processes was sampled on the device.

| Workers | Time to compilation | Compile and link | Total to Ready to play | Lowest sampled available RAM |
| --- | ---: | ---: | ---: | ---: |
| 2 | 4m 48s | 8m 24s | 13m 13s | 3.05 GiB |
| 4 | 4m 47s | 5m 31s | 10m 18s | 2.91 GiB |

Four workers saved 2m 55s (22%) in this one pair of runs. The four-worker guest
rendered the opening scene at 30 fps on the Qualcomm system driver. The
two-worker APK also returned to **Prepare game** after cancellation, reused
its cache on a second **Play**, and loaded the matching PC-built ZIP without
rebuilding. These APKs tested the two worker counts, not the final launcher
confirmation for **Faster build (4 workers)**. The runs do not establish
memory or thermal limits for other devices.

On a Ryzen 7 7700 using the same dump and Clang/LLD, the revised recipe cut
guest generation from 203.5s to 167.5s. Compiling the same generated C took
177.3s with two workers and 97.1s with four. All three linked guest binaries
matched byte for byte.

A separate PC experiment cut shader translation from 63.2s to 17.3s with four
workers. All 617 shaders translated, and the 1,335 output files matched.
The full PC prototype took 4m 41s through writing both ZIPs. The old recipe's
separately timed stages totaled 7m 28s. Parallel shader translation is not
shipped. Storing the compiled ZIP without compression saved about 1.4s but
grew it from 32.6 MB to 86.6 MB, so ZIP compression stayed unchanged.

## Intermittent rendering issues

- **Dialogue text flashes in the top-left.** Reported when tapping to advance a dialogue bubble: the same text briefly appears outside the bubble, then disappears. The 60 fps recording of two advances in the Kat/Dusty dialogue showed the old text clear and the next line appear normally. A later retry also did not reproduce the flash. On recurrence, note the line being advanced and whether the flashed text is the outgoing or incoming line. Capture the tap and the next few frames before changing settings.
- **Transient green artifacts.** Green rendering artifacts sometimes appear and clear on their own. No affected frame or exact timestamp was captured. The checked bootstrap session ran at 60 fps and 2× on the Qualcomm System driver, using framebuffer-fetch path B. The runtime log and game-process logcat showed no missing shader, Vulkan error, or device loss. The guest logged repeated `gheap mspace: out of memory` warnings, but none can be tied to a green frame. There is no evidence yet that this is the previously fixed duplicate viewport. Capture the scene and device time first; then compare System and Turnip at the same frame rate and render scale if the scene can be replayed.

## What changed

- **Timing.** At 60 fps the opening demo was still advancing 2,500 ticks per update even though the master clock used 1,250. The stage-2 patch matches the demo's step to the master step without changing authored frame times. The separate airborne damping patch preserves the original wall-time retention rate. Both patch manifests verify 227 entries with no rejects. The 120 fps adjustments have not been replayed.
- **Rendering.** A transparency pass uses a 360×204 Vita viewport and writes a four-sample, 2×2 grid into a 720×408 target. The single-sample Vulkan backend now maps that logical viewport across the full attachment for that layout. Ordinary half-resolution passes stay separate.
- **On-device compilation.** The launcher runs the bundled tools from its installed native library directory. It compiles common functions once and includes both versions of changed functions. The game library and shaders are cached separately by build inputs, not by APK update time or frame rate. Play selects the function versions and boot data patches before starting the guest. No separate Termux installation or phone download is required.
- **Launcher and menu.** Setup imports game files, prepares a build if
  needed, and opens **Ready to play**. Graphics and controls are in **Launcher
  settings**. Since 0.4.0, one Back press opens the in-game menu and the cog
  appears only when on-screen touch controls are visible.

## Before any public binary release

- The standard APK uses the private key-bearing importer. The bootstrap accepts a decrypted ZIP or a PKG with a matching license. PKG import can fetch Vita3K sources on demand or use a local `.grkeys` file offline. The bootstrap APK does not include Vita keys, game data, or precompiled game output.
- The dump importer rejects bad ELF and archive hashes, missing files, unexpected paths, duplicate entries, and cancellation without publishing a partial install.
- Earlier 0.3.0 and 0.3.1 audits led to resolving symlinked Termux notices, removing gdbm, Readline, and liblzma, and inventorying the NDK files. Those historical candidates are not the current release baseline.
- The signed bootstrap 0.3.5 workflow passed its payload and signer checks, and its compiled-build export/import path was exercised between the OnePlus and Retroid. The 0.3.6 menu code was then exercised in an in-place Retroid preview and on an Android 15 gesture-navigation UI fixture. These checks do not establish correct 60 fps cutscene timing, first Play from an empty cache for 0.3.6, or complete gameplay coverage.
