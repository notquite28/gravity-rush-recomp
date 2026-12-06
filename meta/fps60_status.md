# 60 fps variant - status

## Retroid replay: opening timing fixed at 60 fps

Tested in a separate Android probe build on the Retroid Pocket 6 at 1× internal
resolution with Turnip Mesa 27.0.0-devel (`2648b2059f`). Bootstrap 0.3.8
includes the fix. Builds through 0.3.7 do not.

| Matched visual interval | 30 fps | 60 fps before | 60 fps with fix |
|---|---:|---:|---:|
| Opening camera | 6.0 s | 2.9 s | 6.1 s |
| Post-fall camera | 3.4 s | 1.7 s | 3.4 s |

The master clock held at about 75,000 ticks/s in both modes. The two demo
camera tracks sampled their own timeline, which still advanced by 2,500 ticks
per update at 60 fps. Trace samples showed about 150,000 and 146,000 camera
ticks/s before the fix. The stage-2 patch at `0x810efb12` in `f_810ef908`
changes only the per-update step to 1,250. Both camera tracks returned to about
75,000 ticks/s; the authored frame-to-tick conversions and thresholds stayed
unchanged.

The patched run presented at 59.9–60.0 fps in steady windows. The prerecorded
movie matched the 30 fps reference with a slope of 1.0000 over 109 frame matches
spanning 69 seconds. The patch manifest verified 227 entries with zero rejects.
The player also reported no apparent timing issues in the cutscenes seen
since applying the fix. That is an informal playthrough observation. The
matched replay verifies only the two opening intervals and movie speed, not
every cutscene, gameplay physics, or 120 fps playback.

## 2026-12-05: Bootstrap 0.3.5 regression baseline

Matched recordings showed roughly 2x faster in-engine camera and scene
progression at 60 fps. The prerecorded intro movie played at the same speed
in both modes.

Bootstrap 0.3.6 changes menu access and the Android version metadata, not the
guest timing patches. The 0.3.5 measurements below remain the regression
baseline. No timing fix or new physics validation is part of 0.3.6.

### Tested configuration

- Signed bootstrap APK 0.3.5, version code 8, ARM64.
- Imported compiled game and shader cache from the OnePlus, not a fresh guest
  recompilation for this test. Game cache key
  `9c9f6be21d753fa9661e4a626aeea307a996f847ee729de97a8572393d247ebf`.
- Both runs used 1x internal resolution, widescreen enabled, and Turnip
  Mesa 27.0.0-devel, git `2648b2059f`.
- Startup logs confirmed `fps=30` and `fps=60`. Steady `PERF fps:` windows
  measured about 29.9 to 30.1 and 60.0 to 60.1 respectively. The difference
  is not the old 20 fps stock-mode baseline described below.

### Measurements

Intervals compare matching scene positions, not time since launch or the first
touch. Downscaled frame matching sampled the opening at 10 Hz and the later
sequence at 5 Hz. Treat these as approximate scene timings, not exact physics
integration measurements.

| Matched segment | 30 fps elapsed | 60 fps elapsed |
|---|---:|---:|
| Opening camera movement | 6.0 s | 2.9 s |
| Post-fall camera/scene progression | 3.4 s | 1.6 s |

Opening landmarks occur at 26.0 and 32.0 seconds in `30fps.mp4`, versus 20.9
and 23.8 seconds in `60fps.mp4`. Post-fall landmarks occur at 53.0 and 56.4
seconds in `30fps-apple-matched.mp4`, versus 52.8 and 54.4 seconds in
`60fps-physical.mp4`.

The prerecorded sequence has 136 textured frame matches spanning the 75 to
145 second comparison window. Their timestamps satisfy
`60fps-physical time = 30fps-apple-matched time - 2.2 seconds`, with slope
1.0 at the sampled resolution. The different start offset is not a playback
speed difference.

### Reproduction and limits

1. Keep graphics settings and driver unchanged between modes. Confirm selected
   mode, actual presentation rate, and actual Vulkan driver in the native log.
2. Record the opening camera move through the "Tap the Apple" prompt.
3. Tap the apple physically until it detaches. The user reported about three
   taps in the matched 30 fps run. Earlier injected ADB touches did not trigger
   the fall, so do not use the first attempted tap as the timing origin.
4. Let the automatic apple sequence and prerecorded intro play without skipping.
   Advance the cat dialogue normally afterward; it waits for user input.
5. Compare matching visual landmarks. Exclude boot/loading delays, time waiting
   for touch, and dialogue waiting time.

This confirms incorrect in-engine cutscene timing. It does not isolate the
Havok gravity solver, prove that all cutscenes are affected, or identify the
responsible patch. No code fix was made. The device was left at 30 fps and 1x;
its original resolution was 2x.

### Evidence and next investigation

Private recordings, native logs, frame-match CSVs, and `comparison.json` are
preserved outside the repository in
`~/Downloads/gr-cutscene-comparison-2026-12-05/` on the test PC. Do not commit
or redistribute these game-derived captures or private logs.

- First verify that the imported guest cache selects the intended 60 fps
  function table and applies the expected boot-time data patches. A host
  `fps=60` line alone does not prove that the guest timing patches took effect.
- Trace the opening camera and apple sequence's timeline/animation updates.
  Check elapsed-time consumers and per-frame script counters separately.
  `meta/timing.md` documents known frame-counted `wait()` loop hazards, but
  this test did not establish that they caused this regression.
- Fix generators or the verified patch pipeline, not `gen*/` or the input ELF.
  Require zero rejected patches, rebuild the guest cache, and replay both
  modes against these same visual landmarks.
- Recheck the prerecorded movie after any fix. Its playback rate currently
  matches between modes. Test gameplay physics separately before claiming
  that the physics solver is corrected.

The desktop tests below are historical. See
[Windows desktop status](../PROGRESS.md#windows-desktop-status) for current support.

## UPDATE 2026-11-28: the 6 rejected sites are now patched (219/219), 120 fps set generated
- `tools/patches60.py` keeps the generic "same insn, immediate-only" verifier, plus an explicit `SANCTIONED_REWRITES` table for the 6 form-changing sites
  (orig bytes must match the ELF, orig and new disassembly must equal exact reviewed strings, same byte length):
  fade rgba/alpha `vcvt.u32.f32 s0,s0` -> `..., #1` (x2 via 1 fixed-point fraction bit; 60.0f is not a vmov imm8), HUDFatal QTE `vcvt.s32.f32 ... #1`,
  timer `r2*30` (`lsls #5; subs; subs`) -> `lsls.w lr,r2,#6; sub.w r2,lr,r2,lsl #2; nop.w` (`r2*60`, flags dead before the next `cmp.w`; same 12 bytes).
  `meta/patches_60fps.json` now has 219 patches, 0 rejected (details: `meta/patches_60fps.md` section 2). No site had to be skipped as 30fps-shared.
- `python tools/patches60.py` also writes `meta/patches_120fps.json` (EXPERIMENTAL, 219/219 verified, derive_120()). Recompiled with
  `python recomp/main.py --patches meta/patches_120fps.json --stage 2 --out gen120` -> `gen120/` (generated only, NOT built, NOT run).
  Values: dt 0x3c088889, 120.0, 625 ticks, Lua wait 0.25, challenge divisor 120, movt #0x3c08, fades/QTE `vcvt #2`, timers `r2*120`, HUDFatal 1200.
  Runtime still needs a 120 Hz virtual vblank / present mode to use it (see "120 fps variant" below).
- `gen60s2/` regenerated: `python recomp/main.py --patches meta/patches_60fps.json --stage 2 --out gen60s2` (~160 s; 21114 fns, 100% translated).
  Generated code checked: `fp32_scale(..., 1)` at 4 sites (gen_000.c x3, gen_001.c x1), `(x << 6)`/`a - (r2 << 2)` in f_8111866a / f_81118796.
- Build: `build60/` (GR_GEN_DIR=gen60s2, GR_GEN_OPT `-O1;-g0`, cache verified) built OK with `cmake --build build60 -j3`.
- 340 s run (`GR_AUTOTOUCH="70-165/1.5:0.5,0.5;0.5,0.35;0.5,0.65"`, GR_FRAME_STATS=1, log `build60/run60b.out`, frames `meta/shots/frame_t*.png`):
  no crash, 59-60 fps steady (frames counter 1678 -> 19498 over 303 s = 59.0 fps; "presented 21000 frames, 59.0 fps recently"), 0 display-queue stalls.
  Log clock = wall + 10 s. Timeline: health warning plateau ~t=4..10.5 s (unchanged), opening 3D scene by ~25 s, movie fade-out (mean 249 -> 186 -> 173 -> 122 -> 0)
  takes ~3 s at 97..100 s, movie ends (MovieAudioThread exit) at **261.7 s** (30 fps reference: ~267 s; ~5 s sooner because the 60 build boots/loads faster
  and the movie is wall-clock driven), black -> fade-in 261.4-263.4 s (~2 s), then the static "Meow! (The paw icon...)" tutorial frame (mean 106.99, identical to the
  reference screen, `meta/shots/frame_t300.0s.png`) reached at ~263.5 s and held to the end of the run (reference reached it "~300 s" at its dump time).
  Fade durations in wall seconds (about 2-3 s) look like the intended ones rather than 2x faster (~1 s) or 2x slower; no pixel-exact 30 fps comparison exists
  (the only 30 fps run, build60/run30.out, was the stalling 20 fps one). The fade/QTE/timer sites are only truly exercised by gameplay, which is still behind the Meow tutorial.


## Result
`gen60s2` (stage 1+2) boots and runs at **59-60 fps steady** on the desktop build (display `frames:` counter, 1 s buckets, 100 s run,
GR_AUTOTOUCH script). Game speed is normal (not 2x): the health warning lasts ~6.5 s wall time (mean-brightness plateau t=4..10.5 s after boot).
The same eboot at 30 fps (gen/) runs at only 20 fps on the current runtime (see Issues), where the warning lasts ~9.5 s = 6.3 s x (30/20),
i.e. the 60 build matches the "ideal 30 fps" game-time. No subtitle/animation was seen running fast; "Tap the Apple" prompt reached at ~20 s and
stays until the scripted touch (70 s) as before. Movie (~85 s+, black frame with spinner) is the known media blocker, unrelated.
Frames: `build60/shots_60/frame_t030|060|090.0s.png`. Nothing needed hand-editing in gen*/.

## What changed (runtime/core + CMake only)
- `runtime/core/boot.c`: after `loader_load_eboot()` and before any guest code, every `g_data_patches[]` entry `{addr,value}` is written to guest memory
  (logged as `data patch 81528280: 3d088889 -> 3c888889`; 5 patches for gen60s2/gen60: dt 1/60, 60.0 Hz, 1250 ticks, Lua wait const 0.5, challenge-timer div 60 [s2 only 5th]).
  gen/'s empty `{0,0}` entry is skipped.
- `CMakeLists.txt`: cache option `GR_GEN_DIR` (`gen` default | `gen60` | `gen60s2`) selects the generated dir (glob + optional CMakeLists).
- Display cap: stage 1 patches the Thumb insn at 0x81006992 (cap flag -> 1), so the game calls `sceDisplayWaitSetFrameBufMulti(1)`; runtime/gxm
  `display_wait_vblank(n)` honours n on a 60 Hz virtual vblank, and Vulkan present is FIFO (vsync, follows monitor refresh). No runtime change was needed
  there (gxm not touched). On a 60 Hz monitor FIFO caps at 60; on a 120 Hz monitor the virtual vblank still paces at 60.

## How to build each variant
Env: add WinLibs mingw64/bin to PATH. Use own build dir per variant.
```
cmake -S  -B build60 -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_C_COMPILER=gcc -DCMAKE_CXX_COMPILER=g++ -DGR_GEN_DIR=gen60s2 "-DGR_GEN_OPT=-O1;-g0"
cmake --build build60 -j3
```
- 30 fps: `-DGR_GEN_DIR=gen` (done in `build60_30/`), stage 1 only: `-DGR_GEN_DIR=gen60`, full: `gen60s2`.
- Build tip: RelWithDebInfo adds -g to the gen TUs (11 x ~10 MB) and gcc hits "variable tracking size limit exceeded, retrying" which is extremely slow.
  Passing `"-DGR_GEN_OPT=-O1;-g0"` (note: a list, not a space) cuts a gen build to ~35 min at -j3 on a loaded machine.
- Run: `VK_LOADER_LAYERS_DISABLE='~implicit~' GR_FRAME_STATS=1 GR_AUTOTOUCH="70-165/1.5:0.5,0.5;0.5,0.35;0.5,0.65" GR_DUMP_FRAMES=30,60,90 build60/grport.exe --data <dir>`.

## Issues found
1. **30 fps (gen/) pacing problem in runtime/gxm, not caused by this work**: with the current runtime the unpatched game renders at 20 fps and from the opening 3D
   scene (~t=26 s) the display queue stalls (`GXM: sync object wait timed out (display queue stalled?)`, frame rate collapses to ~1 fps, reproducible 2/2 runs).
   Cause is likely that the game's display-queue callback calls `sceDisplayWaitSetFrameBufMulti(2)` and `display_wait_vblank(2)` (virtual 60 Hz clock, waits
   after the present's own vsync) costs ~3 vblanks/frame, and the queue then falls behind. The 60 build (n=1) never stalled. For the GXM agent: pace the callback
   against the actual present rather than adding the wait on top; this also matters if 30 fps is kept as an option.
2. No missed fixed-step site was observed up to the movie (health warning, opening scene, Tap-the-Apple, loading). Gameplay/story (subtitles, Lua timers,
   combat) is not reachable yet because of the movie blocker, so stage-2 inlined sites (QTE, fades, timers, the 6 rejected patches) are untested in game.
   Re-verify once past the intro: subtitle duration, screen fades (s2_screenfade_*, currently rejected = not applied, fades will run 2x fast in gen60s2),
   QTE/HUD scale and `SetMin/SetMax` timers (rejected `s2_timer_*` = 2x-wrong), challenge timer.
3. (Resolved 2026-11-28, see UPDATE at top: the 6 formerly rejected stage-2 patches are applied.)
4. Frame dumps run via `GR_DUMP_FRAMES` use wall seconds since boot (log clock starts at 10.0 s).

## 120 fps variant (EXPERIMENTAL; desktop-verified 2026-11-28)
- `gen120/` regenerated with the later recomp changes (GSPIN) and the widescreen marker patch:
  `python tools/patches60.py` (219/219 verified vs the ELF, rewrites patches_60fps/120fps.json), then
  `python recomp/main.py --patches meta/patches_120fps.json --patches meta/patches_widescreen_markers.json --stage 2 --out gen120` (374 s, 21114 fns, 100% translated; the
  patcher checks every original byte against the ELF, "applied 219 + 1 entries"). Data patches at boot: dt 0x3c088889 (1/120), 120.0 Hz, 625 ticks, Lua wait 0.25, challenge divisor 120.
- Runtime: `runtime/gxm/gxm_display.cpp` has `g_vhz` (virtual vblank rate, 60 default; 120 when `GR_FRAMERATE >= 90`, logged `GXM: virtual vblank: 120 Hz`):
  used by `display_vcount`, `display_wait_vblank` (stage-1 patch makes the game call Multi(1) = one vblank per frame, now 8.33 ms), `display_wait_displayed` and the
  "far behind" catch-up threshold. No other 60 Hz assumptions exist (the game never reads a vcount; no other runtime/core timer is tied to 60). 30/60 unchanged.
  Present mode: the gxm swapchain already prefers MAILBOX > IMMEDIATE > FIFO (never blocks), pacing is the virtual vblank; on a 120 Hz panel MAILBOX shows every frame.
  Android: `ANativeWindow_setFrameRateWithChangeStrategy(120, FIXED_SOURCE)` + Game120Activity `preferredDisplayModeId`/`preferredRefreshRate` (see android_build.md section 12).
- Desktop build: `build120/` (`-DGR_GEN_DIR=gen120 "-DGR_GEN_OPT=-O1;-g0"`, `cmake --build build120 -j3`, no errors). Run:
  `GR_FRAMERATE=120 GR_FRAME_STATS=1 GR_AUTOTOUCH="70-165/1.5:0.5,0.5;0.5,0.35;0.5,0.65" grport.exe --data data` (log `build120/run120.out`, frames `build120/shots/`).
  Result (330 s run): **116.5-118 fps steady** (min 116.5 over 10 s windows; 36900 frames in the first 328 s; ~2.5% under 120 from vblank sleep jitter, no stalls, 0 display-queue timeouts), no crash.
  Game speed normal (same wall-clock timeline as the 60 build; per-second mean-brightness logs side by side):
  health warning plateau 12.9-17.9 s (60 build 12.7-17.7 s); opening 3D scene at 25.0 s (60: 25.8 s); movie thread starts 97.05 s and exits at **258.7 s**
  (60 build 261.7 s, 30 fps ref ~267 s; the movie is wall-clock driven, boot is faster); movie end fade-out ~3 s (60: ~3.5 s), black then fade-in ~1-2 s, then the same static
  "Meow!" tutorial frame (mean 106.95 vs 106.99). Fades/QTE/timers of gameplay are still unexercised (gameplay is behind the tutorial), same caveat as the 60 build.
  CPU cost per frame must stay < 8.3 ms: on the desktop the intro scenes fit; the S25+ in heavy city scenes is unknown (the 60 fps build was not always at 60 there).
- Android: arm64 APK with all three libs built (`android/friend_package/app-debug-arm64.apk`, 91 MB). NOT verified on a real 120 Hz phone: check the log for
  `setFrameRate(120, FIXED_SOURCE) -> 0`, `virtual vblank: 120 Hz`, `ADPF ... 8.33 ms`, and `PERF fps`.
