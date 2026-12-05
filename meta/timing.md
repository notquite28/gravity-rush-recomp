# Gravity Rush (`PCSA00011`) — 60 FPS Feasibility & Timing Analysis

## 1. Executive Verdict

**Does unlocking the 30 fps display cap alone make game logic run at 2x speed?**
**YES.** `Gravity Rush` (`eboot.bin.elf`, SDK `0x01692051`) is architected as a **fixed-timestep-per-frame engine** with **zero wall-clock delta-time (`dt`) measurement in its main game loop (`FUN_8114ec2c`)**. Flipping the display cap flag at `0x81006992` (`movs r1, #1` → `movs r1, #0`) removes `sceDisplayWaitSetFrameBufMulti(2)` in the GXM display callback (`FUN_810067d8`), doubling the presentation rate from 30 Hz to 60 Hz—which causes Havok physics, character movement, gravity physics, skeletal/facial/cloth animation, camera rotation, particle/VFX simulation, 2D Flash UI animations, screen fades, challenge mission stopwatches, boss finisher QTE windows, interactive comic transitions, and Lua `wait(N)` script delays to execute **twice per 33.33 ms**, running the game at **2.0× speed** (while pre-rendered H.264 MP4 cutscenes and 48 kHz PCM/ATRAC9 audio remain at 1.0× wall-clock speed, immediately desynchronizing polygonal cutscenes from audio).

**Is a clean 60 fps mode feasible in the native recompiled port?**
**YES — highly feasible with surgical patches to `eboot.bin.elf` alone (no `Gravite.psarc` repacking required):**
1. **Centralized Gameplay Timestep Triplet (`0x81528280..0x8152828b`)**: Over 90% of core 3D gameplay (player physics, gravity shifting, enemies, AI, projectiles, camera, skeletal animation, VFX emitters, and `Timer::Step`) reads a read-only `.data` triplet:
   - `0x81528280` (`DAT_81528280`) = `0.0333333351f` (`0x3D088889`, `1/30` s/frame, read by **151 functions** + Havok world step `FUN_8116b96e`) → **`0.0166666675f` (`0x3C888889`)**.
   - `0x81528284` (`DAT_81528284`) = `30.0f` (`0x41F00000`, Hz, read by **34 functions**) → **`60.0f` (`0x42700000`)**.
   - `0x81528288` (`DAT_81528288`) = `2500` (`0x000009C4`, integer ticks/frame on a **75,000 Hz** master tick clock, read by **258 functions** + global 64-bit tick counter `DAT_8168a758`). Because $75000 / 60 = 1250$ (`0x000004E2`) is an **exact integer**, 60 fps introduces **zero tick-rounding drift**.
2. **Embedded Lua `wait(N)` Bytecode Constant (`0x815a41ee`)**: Precompiled Lua 5.1 system scripts are embedded directly inside `eboot.bin.elf` (`0x815a1d90..0x815a4f78`). Global `wait(n)` (chunk `0x815a3b3b`, Subproto #6) defaults `nil` to `consts[1]` (`1.0f`) and loops `while 0.0f < n` calling `_waitSandbox()` (1-frame coroutine yield) and `n = n - consts[1]`. Patching the single `float32` constant at **`0x815a41ee`** from `1.0f` (`0x3F800000`) to **`0.5f` (`0x3F000000`)** makes all **2,204** `wait(N)` and `Fn_Common_Wait(N)` calls across all **1,133** `.lua` scripts in `Gravite.psarc` run at exact 1.0× wall-clock duration at 60 fps (`N / 0.5 = 2N` frames), while **preserving 1-frame behavior for `wait()` with no arguments** (`0.5 - 0.5 = 0.0` → yields once).
3. **Inlined Subsystem Constants**: SNC constant-propagated `1/30f` (`0x3D088889`), `2500` (`0x9C4`), and `30` (`0x1E` / `30.0f`) into specific subsystems (2D Flash UI/HUD/Menus, `ComicDemo`, challenge stopwatch `DAT_81527d90`, `invokeTaskDelay`/`Loop`, screen fades, boss finisher `HUDFatal`, Havok `hkpWorldCinfo`, and 5 animation/VFX outliers). The core and `movt` patches are verified against `eboot.bin.elf` and kept separate from the **32** `0x3D088889` sites and **27** `0x9C4` sites that convert **30-fps authored asset keyframe indices into seconds/ticks** and must not be modified.

---

## 2. Frame Loop & Display Cap Architecture

```
GraviteMain thread (FUN_81000368 -> FUN_8114ec2c)           DrawThread (FUN_8100045a -> FUN_8114ed92)
──────────────────────────────────────────────────           ─────────────────────────────────────────
WaitSema(DAT_815a7704) [FUN_810003fc]  ◄─────────────────── SignalSema(DAT_815a7704) after prev scene build
  ├─ FUN_813df08c: Pad + Touch + Motion (gyro dq)
  ├─ FUN_810cf69c: Havok waitForCompletion + stepEndSt
  ├─ DAT_8168a758 += DAT_81528288 (2500 ticks @ 75 kHz)
  ├─ FUN_810cfad2: Entity/Anim/VFX/Lua update
  │    └─ FUN_8116b96e(DAT_81528280, world): Havok stepBeginSt + async jobs
  ├─ FUN_81120450: ComicDemo update (FUN_81121978)
  ├─ FUN_81104ab8 / FUN_81105a74: UI & Gameover update
  └─ SignalSema(DAT_815a7708) [FUN_81000414] ──────────────► WaitSema(DAT_815a7708)
                                                               ├─ FUN_81044dd6: Begin GXM scene
                                                               ├─ FUN_8104522c: Step ScreenFade (-1 frame)
                                                               ├─ Build & submit GXM draw lists
                                                               └─ FUN_810003c0 -> FUN_81005a86 -> FUN_81005a2e
                                                                    └─ sceGxmDisplayQueueAddEntry(cb = 0x810067d9)
                                                                         │
                                                                         ▼ (GXM Display Queue Thread)
                                                                    FUN_810067d8:
                                                                      if (DAT_8166994d != 0)
                                                                        sceDisplayWaitSetFrameBufMulti(2); // 30 FPS CAP
                                                                      sceDisplaySetFrameBuf(&fb, 1);
                                                                      sceDisplayWaitSetFrameBuf();
```

### Confirmed 30 FPS Cap Chain
1. **`FUN_81006974` (`0x81006974`, `decomp_000.c`)**: Initializes the engine display configuration struct. At **`0x81006992`** (`01 21`: `movs r1, #1`), it writes `1` to `*(uint8_t *)(param_1 + 0x18)` (`0x81006998`: `strb r1, [r0, #0x18]`).
2. **`FUN_81004d24` (`0x81004d24`, `decomp_000.c`)**: Copies `*(uint8_t *)(param_2 + 0x18)` into `*(uint8_t *)(0x81660ac0 + 0x8e8d)` = **`DAT_8166994d` (`0x8166994d`)**, and initializes `sceGxmInitialize` with display queue callback `0x810067d9` (`FUN_810067d8`).
3. **`FUN_810067d8` (`0x810067d8`, `decomp_000.c`)**: When `DAT_8166994d != 0`, calls `sceDisplayWaitSetFrameBufMulti(2)` (blocking until 2 vblanks = 33.33 ms have elapsed per flip), then calls `sceDisplaySetFrameBuf(&local_28, SCE_DISPLAY_UPDATETIMING_NEXTVSYNC)` and `sceDisplayWaitSetFrameBuf()`. When `DAT_8166994d == 0`, only the 1-vsync swap wait executes, pacing both `DrawThread` and `GraviteMain` at **60 Hz** (16.67 ms).

---

## 3. Exhaustive Audit of OS & Hardware Time Sources

Every time-related, synchronization, display, audio, and sensor import in `meta/imports.json` and `eboot.bin.elf` was traced across all 21,314 decompiled functions:

| Time Source / Import | NID / Stub VA | Call Sites | Where Deltas Flow & Impact on 60 FPS |
| :--- | :--- | :--- | :--- |
| `sceRtcGetCurrentTick` / `SceRtc` | *(not imported)* | 0 | Not linked in `eboot.bin.elf`. |
| `sceKernelGetSystemTimeWide` | *(not imported)* | 0 | Not linked in `eboot.bin.elf`. |
| `sceDisplayWaitVblankStart*` / `GetVcount` | *(not imported)* | 0 | Not linked; vblank pacing uses `sceDisplayWaitSetFrameBuf*` only. |
| `clock()` (`SceLibc`) | `0x52659552` / `0x8147ff60` | 1 (`FUN_810067d8`) | Computes an EMA-smoothed frame time in `DAT_81669948` (`0x81669948 = prev * 0.8f + dt_sec * 0.2f`). **Dead telemetry**: `DAT_81669948` has zero read references in the entire binary. |
| `sceKernelGetProcessTimeLow` | `0x40F8419C` / `0x81480540` | 259 (`0x8128xxxx..0x8146xxxx`) | Exclusively Havok `hkMonitorStream` microsecond profiling instrumentation (writes to TLS `TPIDRURO` monitor buffer when enabled). **Never feeds simulation.** |
| `sceKernelGetProcessTimeWide` | `0x131E613A` / `0x814804a0` | 7 direct (`6` media + `FUN_8114b870` wrapper w/ 16 callers) | **Wall-clock microsecond timer**. Used ONLY in the 7 isolated subsystems below; **never** enters `FUN_8114ec2c` simulation `dt`. |
| `sceDisplayWaitSetFrameBufMulti` | `0xDD0A13B8` / `0x8147fdd0` | 1 (`FUN_810067d8`) | Enforces the 2-vblank (30 fps) cap when `DAT_8166994d != 0`. |
| `sceDisplaySetFrameBuf` / `WaitSetFrameBuf` | `0x7A410B64` / `0x9423560C` | `FUN_810067d8`, `FUN_81005a02` | Standard next-vsync swap and 1-vsync completion wait. |
| `sceAudioOutOutput` | `0xBA2CE1C9` / `0x81480960` | 2 (`FUN_810492e0`, `FUN_81266e3c`) | Hardware-blocks dedicated audio threads (`sndx` mixer and `libSceAvPlayer` audio presenter) by 48 kHz PCM grain consumption. Independent of video framerate. |
| `sceMotionGetState` | `0xBDB32767` / `0x81480700` | 1 (`FUN_81003d5e` ← `FUN_813df08c`) | Sampled once per frame; `FUN_811523dc` computes relative incremental quaternion `dq = q_prev^-1 * q_curr` (`DAT_8168c2d0`/`d8`). Safe at 60 Hz (see §4.4). |

### Complete Trace of `sceKernelGetProcessTimeWide` (All Direct & `FUN_8114b870` Callers)
1. **FMV Cutscene A/V Sync (`libSceAvPlayer`: `FUN_8124c298`, `FUN_8124c2c4`, `FUN_8124c32a`, `FUN_8124c490`)**: Divides `sceKernelGetProcessTimeWide()` by `100` (10 kHz clock) to synchronize H.264 video PTS (`90 kHz / 9`) and audio decode timestamps. **Variable wall-clock + audio synced; plays at 1.0× speed at 60 fps.**
2. **`sndx` Audio Synthesizer CPU Load Meter (`FUN_8125077c`, `FUN_81264042`)**: Measures DSP synthesis time per 48 kHz buffer grain. Diagnostic only.
3. **`SoundTick` Thread (`FUN_81042aa0` init, `FUN_81042d36` loop)**: Dedicated thread created at `0x81042cbc`. Measures real elapsed microseconds via `FUN_8114b870()`, converts `(now - prev) * 1e-6f` to seconds, passes real `dt` to `FUN_81264a58` (`sndx` volume/pan/envelope tick), and sleeps `FUN_81000c94(0x8235)` (`sceKernelDelayThread(33333)` µs ≈ 30 Hz). **Already variable-timestep**; optionally halving `0x8235` → `0x411a` (`16666` µs) updates audio fades at 60 Hz.
4. **Save-Data Playtime Counter (`FUN_8104b510`, `FUN_8104bf8a`, `FUN_8104c096`, `FUN_8104d878`, `FUN_8104d88c`)**: Accumulates real wall-clock playtime minus pause duration (`"playtime"` field). **Unaffected by 60 fps.**
5. **Per-Frame Async I/O & Unload/GC Time-Slicer (`FUN_81182846`, `FUN_810cf966`)**: Loops processing deferred callbacks and asset unloads until `(FUN_8114b870() - start_us) >= budget_us`. The budget `DAT_81527940` is set each frame in `FUN_810cfad2` (`0x810cfaec` / `0x810cfaf2`) to **`3333` µs (`0xD05`)** during active rendering (~10% of a 33.3 ms frame) or **`16665` µs (`0x4119`)** while blanked (`DAT_8152793c != 0`, ~50% of a 33.3 ms frame). **Should be halved to `1666` µs (`0x682`) and `8333` µs (`0x208D`)** so GC bursts do not exceed a 16.67 ms 60 fps frame budget.
6. **Boss Dynamic-LOD FPS Estimator (`FUN_810736f4`, `FUN_810738cc`, `FUN_81074fb8`, `FUN_810752bc`)**: Used on complex multi-part bosses (e.g., `boss_spider2`) to drop secondary tentacles/effects when framerate dips below 30 fps. Measures wall-clock frame delta `dt` via `FUN_8114b870()` and clamps `fps = (dt >= 0.033333335f) ? (1.0f / dt) : 30.0f` over a 3-frame minimum window. At 60 fps (`dt ≈ 0.0167s`), it clamps to `30.0f` and keeps full boss detail enabled (harmless).
7. **Controller Idle Timeout (`FUN_8140ea78`)**: Compares `(now - last_input_us) * 1e-6f` against timeout threshold `param_1[0x6e]` in seconds. **Wall-clock driven; unaffected.**
8. **Lua Thread Cleanup (`FUN_8139d550`, `FUN_8139d5c4`)**: Calls `FUN_8114b870()` and discards return value before freeing state. Harmless.

---

## 4. Subsystem-by-Subsystem Timestep Analysis

### 4.1 Master Timestep Table (`.data` `0x81528280..0x8152828b`)
Verified in `eboot.bin.elf` segment 1 (`0x81526000`) with **zero runtime writes** anywhere in `.text` (note: Ghidra's decompilation of `FUN_81067110` shows `DAT_81528280 = local_d8` as a register-reuse artifact; Capstone disassembly of `0x81067ec8..0x81068080` confirms only `vldr s0, [r1]` reads occur):

| Address | Symbol | Original Hex (LE) | 30 FPS Value | 60 FPS Hex (LE) | 60 FPS Value | Role & Reference Count |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `0x81528280` | `DAT_81528280` | `89 88 08 3d` | `0.0333333351f` (`1/30` s) | `89 88 88 3c` | `0.0166666675f` (`1/60` s) | Master `dt` in seconds (151 direct functions + getter `FUN_81152866`) |
| `0x81528284` | `DAT_81528284` | `00 00 f0 41` | `30.0f` (Hz) | `00 00 70 42` | `60.0f` (Hz) | Master simulation framerate (34 functions; verified all 34 use it as sim FPS, e.g. `(16.0 / DAT_81528284) * 75000.0` in `FUN_812125a8`) |
| `0x81528288` | `DAT_81528288` | `c4 09 00 00` | `2500` (`uint32`) | `e2 04 00 00` | `1250` (`uint32`) | Master 75,000 Hz ticks/frame (258 functions + `DAT_8168a758` global `uint64` tick counter in `FUN_8114ec2c` & `Timer::Step` `FUN_8114ba18`) |

### 4.2 Havok Physics (`hkpWorld` & Ragdoll/Cloth/Keyframed Bodies)
- **Async World Step (`FUN_810cfad2` → `FUN_8116b96e` / `FUN_810cf69c` → `FUN_8116b800`)**: At the end of `FUN_810cfad2`, the engine calls `FUN_8116b96e(DAT_81528280, *DAT_8152791c)`, which invokes `FUN_812f30d0(dt, hkpWorld, hkJobQueue)` (`hkpSimulation::stepBeginSt(dt)` via vtable `+0x20`) and dispatches multithreaded physics jobs across `hkJobThreadPool` (`vtable+0x10`). At the top of the next frame (`FUN_810cf69c`), `FUN_8116b800` waits for worker completion (`vtable+0x14`) and calls `FUN_812f3068` (`hkpWorld::stepEndSt`). Updating `DAT_81528280` to `1/60f` automatically steps Havok at `1/60` s.
- **Hardcoded Havok Constants Requiring Patching**:
  1. **`hkpWorldCinfo::m_expectedDeltaTime` (`FUN_812f3b90` @ `0x812f3ce4`)**: Sets `param_1[0x1a] = 0x3D088889` (`1/30f`), used by `FUN_8116b506` when constructing `hkpWorld` (`FUN_812ee1f8`) to initialize `m_dynamicsStepInfo` solver defaults (`m_invDeltaTime`, contact resting velocity). Patch `movt r6, #0x3d08` → `movt r6, #0x3c88` (`1/60f`). (Notably, Havok's internal fallback defaults in `FUN_812ee1f8` and `FUN_81315db0` already use `0x3C888889` = `1/60f`.)
  2. **Keyframed Rigid-Body Velocity Helpers (`FUN_81169622` @ `0x81169662` & `FUN_8116967a` @ `0x811696ba`)**: Pass `0x3D088889` (`1/30f`) to `hkpMotion` vtable `+0x5c` / `+0x64` to compute `(targetTransform - currentTransform) / dt` velocities for moving platforms and kinematic colliders. Without patching to `1/60f`, kinematic platforms impart **0.5× velocity** on contact at 60 fps.

### 4.3 Skeletal, Facial, and Object Animation (75 kHz Tick Clock)
- Core animation playback (`FUN_81173aac`, `FUN_811710b4`, `FUN_810c080c`) advances in **75,000 Hz integer ticks** (`1 second = 75,000 ticks`, `1 30-fps asset keyframe = 2,500 ticks`, `1 60-fps step = 1,250 ticks`).
- While most entities pass `DAT_81528288` (`2500` → `1250`), **8 functions** bypass `DAT_81528288` with hardcoded immediates:
  - **4 functions computing `(int)(DAT_81683ecc * 0.033333335f * 3000.0f * 25.0f)`** where `DAT_81683ecc` (`1.0f`) is the global time-scale factor: `FUN_8106f854` (`0x8106f928`), `FUN_810c0ae4` (`0x810c0aee`), `FUN_813f9a84` (`0x813f9a8c`), and `FUN_813fd600` (`0x813fd608`). Patching `movt #0x3d08` → `#0x3c88` yields `1.0f * (1/60f) * 75000.0f = 1250` ticks/frame while preserving slow-motion scaling via `DAT_81683ecc`.
  - **4 functions hardcoding `2500` (`0x9C4`) ticks/frame**: `FUN_810e1226` (`0x810e123a`: `adds.w #0x1c4; adds.w #0x800`), `FUN_810e1816` (`0x810e1824`: `movw r0, #0x9c4`, also feeds `2500 / 75000.0f` into VFX `FUN_810c78be`), `FUN_810e2004` (`0x810e210e`: `movw r0, #0x9c4`), and `FUN_810a4a3a` (`0x810a4aea`: `movw r0, #0x9c4`). Must be halved to `1250` (`0x4E2` = `0xE2 + 0x400`).
- **CRITICAL**: The other **27 functions** containing `0x9C4` (`2500`) multiply or divide **30-fps authored animation keyframe numbers** by `2500` ticks/keyframe (e.g., `startTick = startFrame * 2500`, `curFrame = curTick / 2500` in `FUN_810ef310`, `FUN_811f7324`, `FUN_81234f46`, `FUN_81421828`, etc.) or test squared distance `50.0f^2 = 2500.0f` (`FUN_8115ac34`). Those **must stay `2500`** (see §5.2).

### 4.4 Player, Gravity Mechanics, Camera, and Gyro (`sceMotion`)
- **Player & Camera (`FUN_8105ce4a`, `FUN_81067110`, `FUN_810688ea`)**: Stick yaw/pitch rates (`stick * degPerSec * DAT_81528280 * PI / 180.0`), gravity acceleration, stamina drain/recovery, and blend timers read `DAT_81528280` (`dt`) and `DAT_81528288` (`ticks`).
- **Gyro Aiming (`FUN_813df08c` → `FUN_811523dc`)**: Reads `SceMotionState` orientation quaternion once per frame and computes `dq = Conjugate(q_prev) * q_curr`, storing `dq` into `DAT_8168c2d0`/`d8` (consumed in `FUN_8105ce4a`, `FUN_81060aaa`, `FUN_810688ea`, `FUN_81069c58`, `FUN_8106bd24`, `FUN_811983b6`, `FUN_811a469c`, `FUN_814385a4`). Because `SceMotionState` reports physical device orientation at sample time, composing incremental `dq` over two 16.67 ms frames equals composing `dq` over one 33.33 ms frame ($dq_1 \cdot dq_2 = q_0^{-1} q_1 \cdot q_1^{-1} q_2 = q_0^{-1} q_2$), **preserving exact 1:1 gyro sensitivity with half the input latency**.

### 4.5 Particles & VFX (`FUN_810c78be`, `FUN_811584ca`)
- Main scene particle and trail managers receive `DAT_81528280` (`dt`), except **4 outlier functions** that pass hardcoded `0x3D088889`: `FUN_810e4f54` (`0x810e4f78`), `FUN_810ed412` (`0x810ed420`), `FUN_81189f8c` (`0x81189fb6`), and `FUN_811bd0c0` (`0x811bd0ec`). All 4 are patched via `movt #0x3d08` → `#0x3c88`.

### 4.6 2D Flash/Layout UI, HUD, Menus, Screen Fades, Stopwatch & `HUDFatal`
This is the most subtle area of the binary because the UI engine's `vtable + 0xdc` (`seekAndStep(float dt_s0, float seekTime_s1, ...)`) and `FUN_81114b1c` wrapper are called in **two distinct modes**:
1. **Per-Frame Playback Step (`s0 = 0x3D088889`, `s1 = 0.0f`)**: Advances active UI animations (`fadein`, `fadeout`, `picin`, `txtin`, `fontflash`, menus, HUD transitions) by `dt` each frame. **Must be patched to `0x3C888889` (`1/60f`)** (note: `FUN_81143afe` already uses `0x3C888889` at two sites in the shipped binary!).
2. **Proportional Keyframe Seek (`s0 = 0.0f`, `s1 = keyframe_index * 0.033333335f` or `keyframe_index / 30.0f`)**: Queries clip length in 30-fps keyframes via `vtable + 0xc4` and seeks directly to a specific digit (`0..9`), HP/gravity gauge percentage, or compass angle by converting keyframe index to seconds (`* 1/30f` or `/ 30.0f`). **Must NOT be patched**—changing `1/30f` to `1/60f` in `s1` causes HUD numbers to display half their digit (`8` → `4`), gauges to stop at 50%, and the radar arrow to point at half the angle! Every single `0x3D088889` instruction in `.text` was VFP-dataflow-traced to separate **195 true `dt` step sites** from **32 non-step / keyframe-seek sites** (§5 & §7).
3. **Global Screen Fade (`FUN_81044cd0`, `FUN_81044d06` → `FUN_81046372` → `FUN_8104522c`)**: Lua `FadeIn`/`FadeOut` and C++ scene transitions convert fade duration in seconds to integer render frames via `(uint32_t)(sec * 30.0f)`, which `DrawThread` (`FUN_8104522c`) decrements by `1` per frame (`DAT_81683d60 = uVar4 - 1`). Replacing `vcvt.u32.f32 s0, s0` with fixed-point **`vcvt.u32.f32 s0, s0, #1`** (`0x81044cec`, `0x81044d4e`) computes `(uint32_t)(sec * 30.0f * 2.0f) = (uint32_t)(sec * 60.0f)` in 4 bytes in-place. Screen-fader timer `FUN_81104ab8` (`0x81104c28`) and gameover delay `FUN_81105a74` (`0x81105b0a`, `0x81105b4e`) are covered by `movt #0x3d08 → #0x3c88`.
4. **Challenge Mission Stopwatch & Countdown (`UI:timer*`, `DAT_81527d90` @ `0x81527d90`)**: `FUN_813cc6cc` adds `±100` per frame to `DAT_81687a28` and divides by `DAT_81527d90` (`30` = `0x0000001E`) to obtain centiseconds (`MM:SS:CC`), while `FUN_813cbd70` (`timerSetSec`) and `FUN_813cbe40` (`timerGetSec`) multiply/divide by `DAT_81527d90 * 100.0f`. Patching **`0x81527d90`** from `30` (`0x1E`) to **`60` (`0x3C`)**—plus patching the hardcoded `* 30` (`(x << 5) - x - x`) in the `{hh, mm, ss, cs}` Lua table branches of `FUN_8111866a` (`0x8111874a`) and `FUN_81118796` (`0x81118876`) to `* 60` (`(x << 6) - (x << 2)`)—keeps all challenge timers centisecond-accurate at 60 fps.
5. **Boss Finisher QTE (`HUDFatal`, `FUN_8110d180` / `FUN_813b7e04`)**: `FUN_813b7e04` increments frame counter `DAT_81686554` (`param_5[0x9b]`) by `+1` per frame against timeout `DAT_81686558` (`param_5[0x9c]`). While `FUN_812236ac` already scales by `DAT_81528284 * 20.0f`, six boss callers hardcode 30-fps frame counts: `FUN_81079348` (`0x8107937a`: `sec * 30.0f`), `FUN_81084b6a` (`0x81084bba`: `sec * 30.0f`), and `FUN_81202f9c` (`0x8120302c`), `FUN_81204704` (`0x81204794`), `FUN_8121c434` (`0x8121c4c6`), `FUN_812209f0` (`0x81220a32`) (`movs.w r0, #300` = 10 s). All 6 are patched in-place (`vcvt.s32.f32 s0, s0, #1` and `movs.w r0, #600`).

### 4.7 Interactive Comic Cutscenes (`ComicDemo`)
- `FUN_81121978` (`0x8112244a`), `FUN_81122f00` (`0x81122f4a`), `FUN_81123ba4` (`0x81123c14`), `FUN_813d4018` (`0x813d406a`), `FUN_813dc068` (`0x813dc08a`), `FUN_813dc0c4` (`0x813dc0e6`), `FUN_813dc37c` (`0x813dc472`), and `FUN_813dc508` (`0x813dc760`) step comic panel transitions, speech balloons, and auto-advance timers with hardcoded `0x3D088889` (`1/30f`). All 8 sites are included in the `movt #0x3d08 → #0x3c88` patch set.

### 4.8 Lua Scripting (`eboot.bin.elf` Embedded Chunks + `Gravite.psarc` 1,133 `.lua` Scripts)
1. **Embedded `wait(n)` (`0x815a3b3b` Subproto #6, `consts[1]` @ `0x815a41ee`)**:
   Disassembly of the embedded Lua 5.1 (`sizeof(lua_Number) = 4`) chunk at `0x815a3b3b` revealed:
   ```lua
   function wait(n)
     if n == nil then n = 1.0 end   -- consts[1] @ 0x815a41ee (float32 0x3F800000)
     while 0.0 < n do
       _waitSandbox()               -- C function FUN_810cc8bc -> lua_yield(L, 0) (1 frame)
       n = n - 1.0                  -- consts[1] @ 0x815a41ee
     end
   end
   ```
   In `Gravite.psarc`, `Fn_Common_Wait(N)` (`EventScript_Common.lua:4622`, 1,648 calls) simply calls `wait(N)` (plus 556 direct `wait(N)` calls, e.g., `Demo/ep14_07p.lua` `wait(460)` = 15.33 s polygonal cutscene sync, `autosave.lua` `wait(90)` = 3.0 s). Patching `0x815a41ee` from `1.0f` (`00 00 80 3f`) to **`0.5f` (`00 00 00 3f`)** is exact in binary32 (`2^-1`):
   - `wait(N)` (`N >= 1`): executes `2 * N` iterations (`N / 0.5`), taking exact `N / 30` wall-clock seconds at 60 fps.
   - `wait()` (`n == nil`, 1,760 polling sites): sets `n = 0.5f`, yields **1 frame**, sets `n = 0.5f - 0.5f = 0.0f`, and returns on the very next frame.
2. **Task Scheduler (`invokeTaskDelay` / `invokeTaskLoop` / `invokeTaskSchedule`)**:
   `FUN_810cc930` converts Lua delay seconds into 75 kHz ticks (`seconds * 3000.0 * 25.0`), stored at `task + 0x7c`/`0x80`. However, per-frame task runner `FUN_810cd462` (`0x810cd47c`) subtracts hardcoded **`2500`** (`subs.w r0, r3, #0x1c4; subs.w r0, r0, #0x800`) instead of `DAT_81528288`. Patching `0x810cd47c` to subtract **`1250`** (`#0xe2` + `#0x400`) restores exact `invokeTaskDelay`/`Loop` timing.
3. **`DemoEffect/*.lua` (`2500.0` in 9 files)**: Converts `startFrame`/`endFrame` of 30-fps polygonal cutscene animations into 75 kHz ticks (`frame * 2500.0`). Because `DAT_81528288 = 1250` advances the cutscene clock at 75,000 ticks/sec at 60 fps, `frame * 2500.0` remains exact and must **not** change.

---

## 5. Fixed-Step Inventory vs. Must-Keep Asset Constants

### 5.1 Summary of Fixed-Step Sites Requiring Modification for 60 FPS
| Subsystem | Address(es) | Original Constant / Op | 60 FPS Change | Controls |
| :--- | :--- | :--- | :--- | :--- |
| Display Cap | `0x81006992` (`FUN_81006974`) | `movs r1, #1` (`DAT_8166994d = 1`) | `movs r1, #0` | Disables `sceDisplayWaitSetFrameBufMulti(2)` in `FUN_810067d8` |
| Master `dt` (sec) | `0x81528280` (`DAT_81528280`) | `0.0333333351f` (`0x3D088889`) | `0.0166666675f` (`0x3C888889`) | Player, gravity, camera, enemies, Havok step, particles (151 fns) |
| Master FPS (Hz) | `0x81528284` (`DAT_81528284`) | `30.0f` (`0x41F00000`) | `60.0f` (`0x42700000`) | Rate conversions, `HUDFatal` `FUN_812236ac`, AI timers (34 fns) |
| Master Tick Step | `0x81528288` (`DAT_81528288`) | `2500` (`0x000009C4`) | `1250` (`0x000004E2`) | Global 75 kHz clock `DAT_8168a758`, `Timer::Step`, anims (258 fns) |
| Challenge Timer | `0x81527d90`, `0x8111874a`, `0x81118876` | `30` (`0x1E`), `r2 * 30` | `60` (`0x3C`), `r2 * 60` | Challenge mission stopwatch & countdown (`UI:timer*`) |
| Lua `wait(N)` | `0x815a41ee` (chunk `0x815a3b3b`) | `float32 1.0f` (`0x3F800000`) | `float32 0.5f` (`0x3F000000`) | All 2,204 `wait(N)` / `Fn_Common_Wait(N)` calls; keeps `wait()` = 1 frame |
| Lua Task Delay | `0x810cd47c` (`FUN_810cd462`) | `-2500` ticks (`#0x1c4 + #0x800`) | `-1250` ticks (`#0xe2 + #0x400`) | `invokeTaskDelay`, `invokeTaskLoop`, `invokeTaskSchedule` |
| Anim Tick Outliers | `0x810e123a`, `0x810e1824`, `0x810e210e`, `0x810a4aea` | `+2500` / `movw #0x9c4` | `+1250` / `movw #0x4e2` | Per-frame 75 kHz animation & cloth tick steps |
| Time-Scaled Ticks | `0x8106f928`, `0x810c0aee`, `0x813f9a8c`, `0x813fd608` | `DAT_81683ecc * 1/30f * 75000` | `movt #0x3c88` (`1/60f`) | Time-scaled entity/object 75 kHz animation steps |
| Havok Cinfo & Kin. | `0x812f3ce4`, `0x81169662`, `0x811696ba` | `0x3D088889` (`1/30f`) | `movt #0x3c88` (`1/60f`) | `hkpWorldCinfo::m_expectedDeltaTime` & kinematic body velocities |
| Airborne Sideways Damping | `0x811a4d54` (`FUN_811a469c`) | Retain velocity perpendicular to gravity by an authored factor each frame | Square root of the factor per frame | Preserves damping per second so Kat reaches the next gravity volume in the opening cutscene |
| VFX Outliers | `0x810e4f78`, `0x810ed420`, `0x81189fb6`, `0x811bd0ec` | `0x3D088889` (`1/30f`) | `movt #0x3c88` (`1/60f`) | `FUN_810c78be` / `FUN_811584ca` particle/effect steps |
| Screen Fades | `0x81044cec`, `0x81044d4e`, `0x81104c28`, `0x81105b0a/4e` | `vcvt.u32` (`*30`), `1/30f` | `vcvt.u32 #1` (`*60`), `1/60f` | DrawThread RGBA/alpha fades, UI fader, gameover delay |
| Boss `HUDFatal` | `0x8107937a`, `0x81084bba`, `0x8120302c`, `0x81204794`, `0x8121c4c6`, `0x81220a32` | `vcvt.s32` (`*30`), `movs.w #300` | `vcvt.s32 #1` (`*60`), `movs.w #600` | Boss finisher "Fatal Move" QTE duration windows |
| `ComicDemo` | 8 sites (`0x8112244a`..`0x813dc760`) | `0x3D088889` (`1/30f`) | `movt #0x3c88` (`1/60f`) | Comic panel pan/zoom, speech bubbles, auto-advance |
| 2D UI / HUD / Menu | 173 sites (`0x81109d86`..`0x813ca898`) | `0x3D088889` (`1/30f`) | `movt #0x3c88` (`1/60f`) | All 2D Flash/layout clip playback steps (`vtable+0xd8`/`+0xdc`) |
| Async/GC Budget | `0x810cfaec`, `0x810cfaf2` (`FUN_810cfad2`) | `3333` / `16665` µs | `1666` (`0x682`) / `8333` (`0x208d`) µs | Caps per-frame GC/unload slice to 10% / 50% of 16.67 ms |
| `SoundTick` *(Opt.)* | `0x81042db2` (`FUN_81042d36`) | `33333` µs (`0x8235`) | `16666` µs (`0x411a`) | Updates variable-`dt` `sndx` audio envelopes at 60 Hz instead of 30 Hz |

### 5.2 False-Positive Constants That MUST NOT Be Patched
1. **32 `0x3D088889` (`1/30f`) Sites Excluded from Patching** (verified via Capstone VFP register dataflow):
   - **20 UI 30-fps Asset Keyframe-to-Seconds Seek Sites** (`s0 = 0.0f, s1 = keyframe * (1/30f)` into `vtable+0xdc`):
     - `0x810f2cc0` (`FUN_810f2c80`): 30-fps keyframe table `*(float*) * (1/30f)` timestamp comparison.
     - `0x811125b6` (`FUN_81111a98`), `0x81115964` (`FUN_81115928`), `0x813b0482` & `0x813b0588` (`FUN_813b02d0`), `0x813b89ae`, `0x813b89f4` & `0x813b8ad0` (`FUN_813b7e04`), `0x813baaac` (`FUN_813ba700`), `0x813c2b7a` (`FUN_813c2334`), `0x813c5030` & `0x813c517a` (`FUN_813c4da8`), `0x813cb742` (`FUN_813ca8f0`), and `0x813ccab4`, `0x813ccb24`, `0x813ccb98`, `0x813ccc0c`, `0x813ccc82`, `0x813cccf6` (`FUN_813cc6cc`, 6 stopwatch digits).
   - **6 UI 2-Frame Toggle Seek Sites** (`vtable+0xdc(1/30f, 1/30f)` = keyframe 1 vs `(0, 0)` = keyframe 0):
     - `0x813adbb6`, `0x813adbe4`, `0x813adc7c` (`FUN_813ad964`) and `0x813bd3ee`, `0x813bd41c`, `0x813bd4b4` (`FUN_813bd200`).
   - **3 CSE-Shared Callee-Saved VFP Register Sites** (compiler loaded `1/30f` once into `s17`/`s18`/`s25` and reused it for both `vmul` 30-fps keyframe seeks and a single `s0` step):
     - `0x813af04e` (`FUN_813aee18`, `s17`), `0x813c29e8` (`FUN_813c2334`, `s18`), `0x813c3928` (`FUN_813c3780`, `s25` — used for 3 navigation/radar arrow angle seeks + 1 step). Keeping `1/30f` preserves exact HUD digit/compass seeks.
   - **2 Envelope Segment Duration Literals (`0.0333s` = 33.3 ms pulses)**: `0x8107bb7c` & `0x8107be10` (`FUN_8107b99e` → `FUN_8109a08a`).
   - **2 Boss Dynamic-LOD Wall-Clock Thresholds**: `0x81073dc8` (`FUN_810738cc`) & `0x810757ea` (`FUN_810752bc`).
2. **27 `0x9C4` (`2500`) Sites Excluded from Patching**:
   - **24 Asset 30-FPS Keyframe ↔ 75 kHz Tick Conversions**: `FUN_810ef310`, `FUN_810ef908`, `FUN_810f065a`, `FUN_810f0768`, `FUN_810f0db0`, `FUN_81185950`, `FUN_811874a8`, `FUN_8118762c`, `FUN_811876d0`, `FUN_811a26c8`, `FUN_811a2dc0`, `FUN_811f6b5c`, `FUN_811f6ce4`, `FUN_811f7324`, `FUN_811f89c4`, `FUN_81234f46`, `FUN_812350a2`, `FUN_813ea710`, `FUN_813ea7fc`, `FUN_8141c24c`, `FUN_8141dc28`, `FUN_81421828`, `FUN_81428644`, `FUN_8143aee0`.
   - **2 One-Shot Event Window Triggers at $t = 2500$ ticks ($1/30$ s)**: `FUN_81402a88`, `FUN_8143a08c` (`2499 < tick && tick < 2500 + DAT_81528288` — still fires exactly once at $t = 1/30$ s when `DAT_81528288 = 1250`!).
   - **1 Squared-Distance Constant (`50.0f^2 = 2500.0f`)**: `FUN_8115ac34`.
3. **198 `vmov.f32 sX, #30.0` Instructions Excluded from Patching**:
   - All remaining `vmov.f32 #30.0` sites in `.text` (outside the 4 screen-fade / `HUDFatal` converters in §7.1) are either UI `keyframe / 30.0f` seek divisions (`0x8110b0f8..0x813c6982`), 3D spatial/audio attenuation distances (`30.0m..200.0m` in `FUN_810d12e4` / `FUN_810d1bee`), or degree angles (`±30.0°`).

---

## 6. Risks & Remaining Edge Cases at 60 FPS

1. **Manual `for i = 1, N do wait() end` Loops in `Gravite.psarc` Lua Scripts (Medium-Low Risk)**:
   - Because `wait()` with **0 arguments** must continue to yield 1 frame so `while not cond do wait() end` polling loops do not lag, the **54** explicit `for`-loops calling `wait()` (0 args) execute in half the wall-clock time at 60 fps:
     - **16 loops in `MissionScript_Common.lua` (lines 1580, 1805)**: `waitinterval()` yields every 17 `Savedata:set` calls during save serialization. Running 2× faster simply halves save-serialization time (beneficial).
     - **6 loops in debug/test scripts** (`e3_b.lua`, `mob_test.lua`, `test_area_az2_kg.lua`, `test_KaiwaDemo.lua`, `_test_morimoto`, `test_mob`): Unused in retail progression.
     - **2 helper functions in `EventScript_Common.lua` (lines 2755 & 2852)**: `Font:missionBegin(id, sec)` and `Font:captionBegin(id, sec, layer)` run `for i = 0, sec * 30 do wait() end` after starting a banner/caption (note: the banner UI fade itself runs at 1× via C++, while the Lua coroutine resumes after `0.5 * sec`).
     - **30 loops across 13 event scripts** (`cm22`, `ep01_c`, `ep03_a`, `ep10_a`, `ep12_a`, `ep15_a`, `ep15_d`, `ep23_a`, `ep23_b`, `sm21_b`, `sm22_a`, `sm900_a`, `copy_savedata`): Short camera/event staging loops (typically 2–90 frames, plus `ep15_a.lua:121` 830-frame background loop and `sm900_a.lua:103` 300-frame loop). If any event beat feels slightly early during playtesting, those specific `.lua` files can be overridden via the runtime VFS without repacking `Gravite.psarc`.
2. **Havok Solver, Cloth & Ragdoll Substep Sensitivity (Low-Medium Risk)**:
   - Stepping `hkpWorld` with `dt = 1/60f` twice as often increases constraint-solver convergence stiffness slightly (fewer penetration errors, slightly tauter Kat scarf/hair Havok cloth springs). No unstable fixed-30 assumptions exist in Havok itself (`1/60f` is Havok's native default).
3. **Minor Cosmetic Unscaled Counters (Low Risk / Cosmetic)**:
   - **BGM Ducking Fade (`FUN_81163738`)**: Uses an unscaled parabolic step `vol ± (0.255 - (vol - 0.5)^2)` per frame (~0.2 s fade becomes ~0.1 s).
   - **3 CSE-Shared UI VFP Registers (`FUN_813aee18`, `FUN_813c2334`, `FUN_813c3780`) & `HUDFatal` Integer Scrub (`0x813b8998..0x813b89f4`)**: Kept at `1/30f` so HUD counters and radar angles seek accurately; one secondary flash sub-clip in each of those 4 widgets plays its transition in ~0.25 s instead of ~0.5 s. (Also note: if any Lua script calls `UI:fatalBegin(frames)` directly via `FUN_813b6984`, it passes integer frames; none of the main boss C++ states use the Lua binding.)
   - **`ComicDemo` Page Preload Throttle (`FUN_81121978` L398–403)**: Increments `puVar14 + 0xd8` to `4` frames between background page-slot readiness advances (advances in 67 ms instead of 133 ms—purely faster asset readiness).
4. **Recommendation for Variable / High Refresh Rates (60 / 120 / 144 Hz) in the Recompiled Port**:
   - Because this project statically recompiles `eboot.bin.elf` to C (`DESIGN.md`), once 60 fps is validated with the static patches below, the port can support **arbitrary variable refresh rates** (e.g., 60/120/144 Hz or frame-drop compensation) by updating `DAT_81528280 = clamped_dt`, `DAT_81528284 = 1.0f / clamped_dt`, `DAT_81528288 = (uint32_t)(clamped_dt * 75000.0f + 0.5f)` (with fractional tick remainder accumulation), and `0x815a41ee = clamped_dt * 30.0f` once per frame at the top of `func_8114ec2c`, while routing the hardcoded C sites to read `DAT_81528280` / `DAT_81528288`.

---

## 7. Minimal Byte-Verified 60 FPS Patch List (`eboot.bin.elf`)

Every address, original byte sequence, and replacement byte sequence below has been verified against `<dump>/PCSA00011/eboot.bin.elf` and round-trip disassembled with Capstone (ARMv7 Thumb-2 + VFPv3, little-endian).

### 7.1 Core `.data` & `.text` Patches

| # | Guest VA | Size | Original Bytes (Hex) | Original Instruction / Value | New Bytes (Hex) | New Instruction / Value | Subsystem / Purpose |
| :- | :--- | :-: | :--- | :--- | :--- | :--- | :--- |
| 1 | `0x81006992` | 2 | `0121` | `movs r1, #1` | `0021` | `movs r1, #0` | `FUN_81006974`: Disable 30 fps cap (`DAT_8166994d = 0`) |
| 2 | `0x81528280` | 4 | `8988083d` | `float 0.0333333351f` | `8988883c` | `float 0.0166666675f` | `DAT_81528280`: Master `dt` (`1/30` → `1/60` s/frame) |
| 3 | `0x81528284` | 4 | `0000f041` | `float 30.0f` | `00007042` | `float 60.0f` | `DAT_81528284`: Master simulation rate (`30` → `60` Hz) |
| 4 | `0x81528288` | 4 | `c4090000` | `uint32 2500` | `e2040000` | `uint32 1250` | `DAT_81528288`: Master 75 kHz ticks/frame (`75000/60 = 1250`) |
| 5 | `0x81527d90` | 4 | `1e000000` | `int32 30` | `3c000000` | `int32 60` | `DAT_81527d90`: Challenge stopwatch/countdown FPS divisor |
| 6 | `0x815a41ee` | 4 | `0000803f` | `float 1.0f` | `0000003f` | `float 0.5f` | Embedded Lua `wait()` (`0x815a3b3b` Subproto #6 `consts[1]`) |
| 7 | `0x810cd47c` | 8 | `b3f5e270b0f50060` | `subs.w r0, r3, #0x1c4; subs.w r0, r0, #0x800` | `b3f1e200b0f58060` | `subs.w r0, r3, #0xe2; subs.w r0, r0, #0x400` | `FUN_810cd462`: Lua `invokeTaskDelay`/`Loop` (`-2500` → `-1250` ticks) |
| 8 | `0x810e123a` | 8 | `10f5e27010f50060` | `adds.w r0, r0, #0x1c4; adds.w r0, r0, #0x800` | `10f1e20010f58060` | `adds.w r0, r0, #0xe2; adds.w r0, r0, #0x400` | `FUN_810e1226`: Entity animation tick step (`+2500` → `+1250`) |
| 9 | `0x810e1824` | 4 | `40f6c410` | `movw r0, #0x9c4` | `40f2e240` | `movw r0, #0x4e2` | `FUN_810e1816`: Entity animation & VFX step (`2500` → `1250`) |
| 10 | `0x810e210e` | 4 | `40f6c410` | `movw r0, #0x9c4` | `40f2e240` | `movw r0, #0x4e2` | `FUN_810e2004`: Entity animation tick step (`2500` → `1250`) |
| 11 | `0x810a4aea` | 4 | `40f6c410` | `movw r0, #0x9c4` | `40f2e240` | `movw r0, #0x4e2` | `FUN_810a4a3a`: Object animation tick step (`2500` → `1250`) |
| 12 | `0x81044cec` | 4 | `bceec00a` | `vcvt.u32.f32 s0, s0` | `bfeeef0a` | `vcvt.u32.f32 s0, s0, #1` | `FUN_81044cd0`: ScreenFade RGBA duration (`sec * 30 * 2 = sec * 60`) |
| 13 | `0x81044d4e` | 4 | `bceec00a` | `vcvt.u32.f32 s0, s0` | `bfeeef0a` | `vcvt.u32.f32 s0, s0, #1` | `FUN_81044d06`: ScreenFade alpha duration (`sec * 30 * 2 = sec * 60`) |
| 14 | `0x8107937a` | 4 | `bdeec00a` | `vcvt.s32.f32 s0, s0` | `beeeef0a` | `vcvt.s32.f32 s0, s0, #1` | `FUN_81079348`: Boss `HUDFatal` QTE frames (`sec * 30 * 2 = sec * 60`) |
| 15 | `0x81084bba` | 4 | `bdeec00a` | `vcvt.s32.f32 s0, s0` | `beeeef0a` | `vcvt.s32.f32 s0, s0, #1` | `FUN_81084b6a`: Boss `HUDFatal` QTE frames (`sec * 30 * 2 = sec * 60`) |
| 16 | `0x8120302c` | 4 | `5ff49670` | `movs.w r0, #0x12c` | `5ff41670` | `movs.w r0, #0x258` | `FUN_81202f9c`: Boss `HUDFatal` 10 s window (`300` → `600` frames) |
| 17 | `0x81204794` | 4 | `5ff49670` | `movs.w r0, #0x12c` | `5ff41670` | `movs.w r0, #0x258` | `FUN_81204704`: Boss `HUDFatal` 10 s window (`300` → `600` frames) |
| 18 | `0x8121c4c6` | 4 | `5ff49670` | `movs.w r0, #0x12c` | `5ff41670` | `movs.w r0, #0x258` | `FUN_8121c434`: Boss `HUDFatal` 10 s window (`300` → `600` frames) |
| 19 | `0x81220a32` | 4 | `5ff49670` | `movs.w r0, #0x12c` | `5ff41670` | `movs.w r0, #0x258` | `FUN_812209f0`: Boss `HUDFatal` 10 s window (`300` → `600` frames) |
| 20 | `0x8111874a` | 12 | `5fea421ebeeb020ebeeb0202` | `lsls.w lr, r2, #5; subs.w lr, lr, r2; subs.w r2, lr, r2` | `5fea821eaeeb8202aff30080` | `lsls.w lr, r2, #6; sub.w r2, lr, r2, lsl #2; nop.w` | `FUN_8111866a`: `UI:timerSetMin` table branch (`* 30` → `* 60`) |
| 21 | `0x81118876` | 12 | `5fea421ebeeb020ebeeb0202` | `lsls.w lr, r2, #5; subs.w lr, lr, r2; subs.w r2, lr, r2` | `5fea821eaeeb8202aff30080` | `lsls.w lr, r2, #6; sub.w r2, lr, r2, lsl #2; nop.w` | `FUN_81118796`: `UI:timerSetMax` table branch (`* 30` → `* 60`) |
| 22 | `0x810cfaec` | 4 | `40f60552` | `movw r2, #0xd05` | `40f28262` | `movw r2, #0x682` | `FUN_810cfad2`: Async/GC frame slice budget (`3333` → `1666` µs) |
| 23 | `0x810cfaf2` | 4 | `44f21912` | `movw r2, #0x4119` | `42f28d02` | `movw r2, #0x208d` | `FUN_810cfad2`: Blanked async/GC slice budget (`16665` → `8333` µs) |
| 24 | `0x81042db2` | 4 | `48f23520` | `movw r0, #0x8235` | `44f21a10` | `movw r0, #0x411a` | *(Optional)* `FUN_81042d36`: `SoundTick` sleep (`33333` → `16666` µs) |
| 25 | `0x811a4d54` | 28 | `14f5ee70a0f98f1c02ef000d9ded042bb4ff404c9ded063b00ffd44d` | Load the airborne sideways retention factor | `94ed771ab1eec11a02ef000d9ded042bb4ff404c9ded063b00ffd44d` | Load and take the square root | `FUN_811a469c`: Apply the square root of the 30 Hz sideways retention factor each frame |
| 26 | `0x810efb12` | 4 | `40f6c411` | `movw r1, #0x9c4` | `40f2e241` | `movw r1, #0x4e2` | `FUN_810ef908`: Advance the polygonal-demo clock by 1250 ticks per update at 60 fps |

### 7.2 Hardcoded `1/30f` (`0x3D088889` → `0x3C888889`) `MOVT` Patches (195 Sites Across 73 Functions)

Because `1.0f / 30.0f` (`0x3D088889`) and `1.0f / 60.0f` (`0x3C888889`) share identical low 16 bits (`0x8889`), every `movw <reg>, #0x8889` instruction remains untouched; only the paired 4-byte `movt <reg>, #0x3d08` instruction is patched to `movt <reg>, #0x3c88`:
- `r0`: `c3f60850` → `c3f68840` | `r1`: `c3f60851` → `c3f68841` | `r2`: `c3f60852` → `c3f68842`
- `r3`: `c3f60853` → `c3f68843` | `r6`: `c3f60856` → `c3f68846` | `lr`: `c3f6085e` → `c3f6884e`

| Patch VA | Function | Orig Hex | Orig Insn | New Hex | New Insn | Subsystem |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `0x8106f928` | `FUN_8106f854` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | Time-scaled 75 kHz anim step |
| `0x810c0aee` | `FUN_810c0ae4` | `c3f60851` | `movt r1, #0x3d08` | `c3f68841` | `movt r1, #0x3c88` | Time-scaled 75 kHz anim/VFX step |
| `0x810e4f78` | `FUN_810e4f54` | `c3f60851` | `movt r1, #0x3d08` | `c3f68841` | `movt r1, #0x3c88` | VFX `FUN_810c78be` step |
| `0x810ed420` | `FUN_810ed412` | `c3f60851` | `movt r1, #0x3d08` | `c3f68841` | `movt r1, #0x3c88` | VFX `FUN_810c78be` step |
| `0x81104c28` | `FUN_81104ab8` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | UI screen fader timer `-= dt` |
| `0x81105b0a` | `FUN_81105a74` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | Gameover countdown `-= dt` |
| `0x81105b4e` | `FUN_81105a74` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | Gameover min non-zero init |
| `0x81109d86` | `FUN_8110932e` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI clip step |
| `0x81109dec` | `FUN_8110932e` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI clip step |
| `0x8110b072` | `FUN_8110aff6` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI clip step |
| `0x8110b118` | `FUN_8110b0a0` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI clip step |
| `0x8110b1aa` | `FUN_8110b132` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI clip step |
| `0x8110bbda` | `FUN_8110bb82` | `c3f60851` | `movt r1, #0x3d08` | `c3f68841` | `movt r1, #0x3c88` | 2D UI clip step |
| `0x8110d252` | `FUN_8110d180` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | `HUDFatal` init clip step |
| `0x8110e1d2` | `FUN_8110e028` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | UI blink/pulse timer `+= dt` |
| `0x81111716` | `FUN_811113ec` | `c3f60853` | `movt r3, #0x3d08` | `c3f68843` | `movt r3, #0x3c88` | 2D HUD clip step |
| `0x81111a4c` | `FUN_811113ec` | `c3f60851` | `movt r1, #0x3d08` | `c3f68841` | `movt r1, #0x3c88` | 2D HUD clip step |
| `0x81111cc6` | `FUN_81111a98` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | 2D HUD gauge clip step |
| `0x81111d7a` | `FUN_81111a98` | `c3f60851` | `movt r1, #0x3d08` | `c3f68841` | `movt r1, #0x3c88` | 2D HUD gauge clip step |
| `0x81111dc2` | `FUN_81111a98` | `c3f60851` | `movt r1, #0x3d08` | `c3f68841` | `movt r1, #0x3c88` | 2D HUD gauge clip step |
| `0x81111dee` | `FUN_81111a98` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | 2D HUD gauge clip step |
| `0x81111e46` | `FUN_81111a98` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | 2D HUD gauge clip step |
| `0x81111f02` | `FUN_81111a98` | `c3f6085e` | `movt lr, #0x3d08` | `c3f6884e` | `movt lr, #0x3c88` | 2D HUD gauge clip step |
| `0x81111f4e` | `FUN_81111a98` | `c3f6085e` | `movt lr, #0x3d08` | `c3f6884e` | `movt lr, #0x3c88` | 2D HUD gauge clip step |
| `0x81111f7e` | `FUN_81111a98` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | 2D HUD gauge clip step |
| `0x81112538` | `FUN_81111a98` | `c3f60853` | `movt r3, #0x3d08` | `c3f68843` | `movt r3, #0x3c88` | 2D HUD gauge clip step |
| `0x81112840` | `FUN_81111a98` | `c3f60853` | `movt r3, #0x3d08` | `c3f68843` | `movt r3, #0x3c88` | 2D HUD gauge clip step |
| `0x8111434e` | `FUN_81114330` | `c3f60853` | `movt r3, #0x3d08` | `c3f68843` | `movt r3, #0x3c88` | 2D UI helper clip step |
| `0x81114394` | `FUN_81114378` | `c3f60853` | `movt r3, #0x3d08` | `c3f68843` | `movt r3, #0x3c88` | 2D UI helper clip step |
| `0x81116d04` | `FUN_81116168` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | 2D UI menu clip step |
| `0x81116e94` | `FUN_81116168` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI menu clip step |
| `0x81117694` | `FUN_81117662` | `c3f60851` | `movt r1, #0x3d08` | `c3f68841` | `movt r1, #0x3c88` | 2D UI clip step |
| `0x81117756` | `FUN_81117724` | `c3f60851` | `movt r1, #0x3d08` | `c3f68841` | `movt r1, #0x3c88` | 2D UI clip step |
| `0x8112244a` | `FUN_81121978` | `c3f60851` | `movt r1, #0x3d08` | `c3f68841` | `movt r1, #0x3c88` | `ComicDemo` per-frame step |
| `0x81122f4a` | `FUN_81122f00` | `c3f60851` | `movt r1, #0x3d08` | `c3f68841` | `movt r1, #0x3c88` | `ComicDemo` transition step |
| `0x81123c14` | `FUN_81123ba4` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | `ComicDemo` balloon/pan step |
| `0x81135112` | `FUN_811350f4` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI clip step |
| `0x81135130` | `FUN_811350f4` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI clip step |
| `0x8113a81a` | `FUN_8113a6d2` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI menu clip step |
| `0x8113a856` | `FUN_8113a6d2` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI menu clip step |
| `0x8113a8aa` | `FUN_8113a6d2` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI menu clip step |
| `0x8113a8e4` | `FUN_8113a6d2` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI menu clip step |
| `0x8113a964` | `FUN_8113a6d2` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI menu clip step |
| `0x8113a99e` | `FUN_8113a6d2` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI menu clip step |
| `0x8113bdf6` | `FUN_8113bd34` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | 2D UI map/menu clip step |
| `0x8113be74` | `FUN_8113bd34` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | 2D UI map/menu clip step |
| `0x8113c0c0` | `FUN_8113bd34` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI map/menu clip step |
| `0x8113c346` | `FUN_8113bd34` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI map/menu clip step |
| `0x8113c42e` | `FUN_8113bd34` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI map/menu clip step |
| `0x8113c6be` | `FUN_8113bd34` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI map/menu clip step |
| `0x8113c748` | `FUN_8113bd34` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | 2D UI map/menu clip step |
| `0x8113ea12` | `FUN_8113e9ce` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | 2D UI clip step |
| `0x8113ea70` | `FUN_8113ea3c` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI clip step |
| `0x8113ead6` | `FUN_8113ea3c` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI clip step |
| `0x8113f3c0` | `FUN_8113ee90` | `c3f60851` | `movt r1, #0x3d08` | `c3f68841` | `movt r1, #0x3c88` | 2D UI menu clip step |
| `0x8113f72e` | `FUN_8113ee90` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | 2D UI menu clip step |
| `0x8113fad0` | `FUN_8113ee90` | `c3f60851` | `movt r1, #0x3d08` | `c3f68841` | `movt r1, #0x3c88` | 2D UI menu clip step |
| `0x8113fc10` | `FUN_8113ee90` | `c3f60851` | `movt r1, #0x3d08` | `c3f68841` | `movt r1, #0x3c88` | 2D UI menu clip step |
| `0x8113fc96` | `FUN_8113ee90` | `c3f60851` | `movt r1, #0x3d08` | `c3f68841` | `movt r1, #0x3c88` | 2D UI menu clip step |
| `0x8113fe2a` | `FUN_8113ee90` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI menu clip step |
| `0x8113fe6a` | `FUN_8113ee90` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI menu clip step |
| `0x81140434` | `FUN_8113ee90` | `c3f60851` | `movt r1, #0x3d08` | `c3f68841` | `movt r1, #0x3c88` | 2D UI menu clip step |
| `0x811404c2` | `FUN_8113ee90` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI menu clip step |
| `0x81140646` | `FUN_8113ee90` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | 2D UI menu clip step |
| `0x811406bc` | `FUN_8113ee90` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | 2D UI menu clip step |
| `0x81140956` | `FUN_8114091e` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI clip step |
| `0x811409bc` | `FUN_8114091e` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI clip step |
| `0x81141696` | `FUN_81141180` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | 2D UI menu clip step |
| `0x81141c7e` | `FUN_81141180` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI menu clip step |
| `0x81141cc6` | `FUN_81141180` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI menu clip step |
| `0x81141d0e` | `FUN_81141180` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI menu clip step |
| `0x81141d56` | `FUN_81141180` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI menu clip step |
| `0x81141d9e` | `FUN_81141180` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI menu clip step |
| `0x81141e60` | `FUN_81141180` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI menu clip step |
| `0x81141ec2` | `FUN_81141180` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI menu clip step |
| `0x81141f0a` | `FUN_81141180` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI menu clip step |
| `0x81141f52` | `FUN_81141180` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI menu clip step |
| `0x81141f9a` | `FUN_81141180` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI menu clip step |
| `0x81141fe2` | `FUN_81141180` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI menu clip step |
| `0x81142100` | `FUN_8114203a` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | 2D UI menu clip step |
| `0x8114213e` | `FUN_8114203a` | `c3f60851` | `movt r1, #0x3d08` | `c3f68841` | `movt r1, #0x3c88` | 2D UI menu clip step |
| `0x811422a2` | `FUN_8114203a` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | 2D UI menu clip step |
| `0x8114245c` | `FUN_8114203a` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI menu clip step |
| `0x81142632` | `FUN_8114203a` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI menu clip step |
| `0x8114267a` | `FUN_8114203a` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI menu clip step |
| `0x811426c2` | `FUN_8114203a` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI menu clip step |
| `0x8114270a` | `FUN_8114203a` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI menu clip step |
| `0x81142752` | `FUN_8114203a` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI menu clip step |
| `0x811427a8` | `FUN_8114203a` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI menu clip step |
| `0x811429be` | `FUN_8114203a` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | 2D UI menu clip step |
| `0x811429f2` | `FUN_8114203a` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | 2D UI menu clip step |
| `0x81142bac` | `FUN_8114203a` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI menu clip step |
| `0x81143974` | `FUN_81143476` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | 2D UI clip step |
| `0x811448ca` | `FUN_81143afe` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI clip step |
| `0x81144afa` | `FUN_81143afe` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | 2D UI clip step |
| `0x81144c68` | `FUN_81143afe` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI clip step |
| `0x81144dc8` | `FUN_81143afe` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI clip step |
| `0x81145756` | `FUN_811452dc` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI clip step |
| `0x81145854` | `FUN_81145774` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | 2D UI clip step |
| `0x811458d0` | `FUN_81145774` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | 2D UI clip step |
| `0x81145980` | `FUN_81145774` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | 2D UI clip step |
| `0x811459a8` | `FUN_81145774` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | 2D UI clip step |
| `0x811459dc` | `FUN_81145774` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | 2D UI clip step |
| `0x81145ef2` | `FUN_81145ec4` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI clip step |
| `0x811461b0` | `FUN_81145ec4` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI clip step |
| `0x811461f2` | `FUN_81145ec4` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI clip step |
| `0x81146404` | `FUN_81146210` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI clip step |
| `0x81146446` | `FUN_81146210` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI clip step |
| `0x8114660e` | `FUN_81146210` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | 2D UI clip step |
| `0x81146638` | `FUN_81146210` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | 2D UI clip step |
| `0x81146af8` | `FUN_81146a2a` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI clip step |
| `0x81146bce` | `FUN_81146a2a` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI clip step |
| `0x81169662` | `FUN_81169622` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | Havok kinematic velocity `dt` |
| `0x811696ba` | `FUN_8116967a` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | Havok kinematic velocity `dt` |
| `0x81189fb6` | `FUN_81189f8c` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | VFX `FUN_811584ca` step |
| `0x811bd0ec` | `FUN_811bd0c0` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | VFX `FUN_811584ca` step |
| `0x811ee41a` | `FUN_811ede06` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI layout clip step |
| `0x811ee490` | `FUN_811ede06` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI layout clip step |
| `0x811eecf0` | `FUN_811ee52e` | `c3f60853` | `movt r3, #0x3d08` | `c3f68843` | `movt r3, #0x3c88` | 2D UI layout clip step |
| `0x811eed9e` | `FUN_811ee52e` | `c3f60853` | `movt r3, #0x3d08` | `c3f68843` | `movt r3, #0x3c88` | 2D UI layout clip step |
| `0x811eedc4` | `FUN_811ee52e` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI layout clip step |
| `0x811eee20` | `FUN_811ee52e` | `c3f60853` | `movt r3, #0x3d08` | `c3f68843` | `movt r3, #0x3c88` | 2D UI layout clip step |
| `0x811eeea4` | `FUN_811ee52e` | `c3f60853` | `movt r3, #0x3d08` | `c3f68843` | `movt r3, #0x3c88` | 2D UI layout clip step |
| `0x811eeeca` | `FUN_811ee52e` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI layout clip step |
| `0x812f3ce4` | `FUN_812f3b90` | `c3f60856` | `movt r6, #0x3d08` | `c3f68846` | `movt r6, #0x3c88` | Havok `hkpWorldCinfo::m_expectedDeltaTime` |
| `0x813ac946` | `FUN_813ac8ec` | `c3f60851` | `movt r1, #0x3d08` | `c3f68841` | `movt r1, #0x3c88` | 2D UI layer step rate (`+0x08`) |
| `0x813ac9d2` | `FUN_813ac978` | `c3f60851` | `movt r1, #0x3d08` | `c3f68841` | `movt r1, #0x3c88` | 2D UI layer step rate (`+0x08`) |
| `0x813adacc` | `FUN_813ad964` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | UI ease-in timer `+= dt` |
| `0x813aef50` | `FUN_813aee18` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D HUD clip step |
| `0x813b0406` | `FUN_813b02d0` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D HUD clip step |
| `0x813b0660` | `FUN_813b02d0` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D HUD `fontflash` step |
| `0x813b39ae` | `FUN_813b393c` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D HUD clip step |
| `0x813b39f4` | `FUN_813b393c` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D HUD clip step |
| `0x813b456c` | `FUN_813b40dc` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D HUD clip step |
| `0x813b45bc` | `FUN_813b40dc` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | 2D HUD clip step |
| `0x813b7276` | `FUN_813b726c` | `c3f60851` | `movt r1, #0x3d08` | `c3f68841` | `movt r1, #0x3c88` | `HUDFatal` clip step |
| `0x813b7d54` | `FUN_813b750c` | `c3f60851` | `movt r1, #0x3d08` | `c3f68841` | `movt r1, #0x3c88` | `HUDFatal` init clip step |
| `0x813b8024` | `FUN_813b7e04` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | `HUDFatal` update clip step |
| `0x813b82c0` | `FUN_813b7e04` | `c3f60851` | `movt r1, #0x3d08` | `c3f68841` | `movt r1, #0x3c88` | `HUDFatal` update clip step |
| `0x813b84aa` | `FUN_813b7e04` | `c3f60851` | `movt r1, #0x3d08` | `c3f68841` | `movt r1, #0x3c88` | `HUDFatal` update clip step |
| `0x813b8524` | `FUN_813b7e04` | `c3f60851` | `movt r1, #0x3d08` | `c3f68841` | `movt r1, #0x3c88` | `HUDFatal` update clip step |
| `0x813b85f2` | `FUN_813b7e04` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | `HUDFatal` update clip step |
| `0x813b886e` | `FUN_813b7e04` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | `HUDFatal` update clip step |
| `0x813b889e` | `FUN_813b7e04` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | `HUDFatal` update clip step |
| `0x813ba834` | `FUN_813ba700` | `c3f60851` | `movt r1, #0x3d08` | `c3f68841` | `movt r1, #0x3c88` | 2D HUD gauge clip step |
| `0x813ba858` | `FUN_813ba700` | `c3f60851` | `movt r1, #0x3d08` | `c3f68841` | `movt r1, #0x3c88` | 2D HUD gauge clip step |
| `0x813ba8b8` | `FUN_813ba700` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D HUD gauge clip step |
| `0x813ba90c` | `FUN_813ba700` | `c3f60851` | `movt r1, #0x3d08` | `c3f68841` | `movt r1, #0x3c88` | 2D HUD gauge clip step |
| `0x813ba948` | `FUN_813ba700` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | 2D HUD gauge clip step |
| `0x813ba988` | `FUN_813ba700` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | 2D HUD gauge clip step |
| `0x813ba9ec` | `FUN_813ba700` | `c3f60851` | `movt r1, #0x3d08` | `c3f68841` | `movt r1, #0x3c88` | 2D HUD gauge clip step |
| `0x813baa34` | `FUN_813ba700` | `c3f60853` | `movt r3, #0x3d08` | `c3f68843` | `movt r3, #0x3c88` | 2D HUD gauge clip step |
| `0x813bef20` | `FUN_813bec10` | `c3f60851` | `movt r1, #0x3d08` | `c3f68841` | `movt r1, #0x3c88` | UI info tutorial (`fadein`/`picin`/`txtin`) |
| `0x813bf044` | `FUN_813bec10` | `c3f60851` | `movt r1, #0x3d08` | `c3f68841` | `movt r1, #0x3c88` | UI info tutorial (`fadein`/`picin`/`txtin`) |
| `0x813bf140` | `FUN_813bec10` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | UI info tutorial (`fadein`/`picin`/`txtin`) |
| `0x813bf182` | `FUN_813bec10` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | UI info tutorial (`fadein`/`picin`/`txtin`) |
| `0x813bf1b2` | `FUN_813bec10` | `c3f60851` | `movt r1, #0x3d08` | `c3f68841` | `movt r1, #0x3c88` | UI info tutorial (`fadein`/`picin`/`txtin`) |
| `0x813bf200` | `FUN_813bec10` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | UI info tutorial (`fadeout`/`picout`) |
| `0x813bf23c` | `FUN_813bec10` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | UI info tutorial (`fadeout`/`picout`) |
| `0x813bf270` | `FUN_813bec10` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | UI info tutorial (`fadeout`/`picout`) |
| `0x813bf29c` | `FUN_813bec10` | `c3f60851` | `movt r1, #0x3d08` | `c3f68841` | `movt r1, #0x3c88` | UI info tutorial (`fadeout`/`picout`) |
| `0x813bf3cc` | `FUN_813bec10` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | UI info tutorial (`picbackout`) |
| `0x813bf442` | `FUN_813bec10` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | UI info tutorial (`picbackout`) |
| `0x813bf476` | `FUN_813bec10` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | UI info tutorial (`picbackout`) |
| `0x813bf4a6` | `FUN_813bec10` | `c3f60851` | `movt r1, #0x3d08` | `c3f68841` | `movt r1, #0x3c88` | UI info tutorial (`picbackout`) |
| `0x813bf5dc` | `FUN_813bec10` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | UI info tutorial (`picbackin`) |
| `0x813bf652` | `FUN_813bec10` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | UI info tutorial (`picbackin`) |
| `0x813bf68a` | `FUN_813bec10` | `c3f60851` | `movt r1, #0x3d08` | `c3f68841` | `movt r1, #0x3c88` | UI info tutorial (`picbackin`) |
| `0x813c1b08` | `FUN_813c1af4` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | 2D HUD navigation marker step |
| `0x813c1b3c` | `FUN_813c1af4` | `c3f60853` | `movt r3, #0x3d08` | `c3f68843` | `movt r3, #0x3c88` | 2D HUD navigation marker step |
| `0x813c1b7c` | `FUN_813c1b68` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | 2D HUD navigation marker step |
| `0x813c1bb2` | `FUN_813c1b68` | `c3f60853` | `movt r3, #0x3d08` | `c3f68843` | `movt r3, #0x3c88` | 2D HUD navigation marker step |
| `0x813c230e` | `FUN_813c22a4` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D HUD navigation marker step |
| `0x813c30c4` | `FUN_813c30b0` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | 2D HUD clip step |
| `0x813c3104` | `FUN_813c30b0` | `c3f60853` | `movt r3, #0x3d08` | `c3f68843` | `movt r3, #0x3c88` | 2D HUD clip step |
| `0x813c3144` | `FUN_813c3130` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | 2D HUD clip step |
| `0x813c317a` | `FUN_813c3130` | `c3f60853` | `movt r3, #0x3d08` | `c3f68843` | `movt r3, #0x3c88` | 2D HUD clip step |
| `0x813c375a` | `FUN_813c3734` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D HUD clip step |
| `0x813c6508` | `FUN_813c5c60` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | 2D UI clip step |
| `0x813c6838` | `FUN_813c67b8` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI clip step |
| `0x813c6c5c` | `FUN_813c69b4` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | 2D UI clip step |
| `0x813c6ee6` | `FUN_813c69b4` | `c3f60852` | `movt r2, #0x3d08` | `c3f68842` | `movt r2, #0x3c88` | 2D UI clip step |
| `0x813c754e` | `FUN_813c69b4` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI clip step |
| `0x813c7880` | `FUN_813c77a0` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI clip step |
| `0x813c7bb0` | `FUN_813c77a0` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI clip step |
| `0x813c7cc2` | `FUN_813c77a0` | `c3f60850` | `movt r0, #0x3d08` | `c3f68840` | `movt r0, #0x3c88` | 2D UI clip step |
| `0x813ca824` | `FUN_813ca7c4` | `c3f60851` | `movt r1, #0x3d08` | `c3f68841` | `movt r1, #0x3c88` | 2D HUD clip step |
| `0x813ca898` | `FUN_813ca7c4` | `c3f60851` | `movt r1, #0x3d08` | `c3f68841` | `movt r1, #0x3c88` | 2D HUD clip step |
| `0x813d406a` | `FUN_813d4018` | `c3f60851` | `movt r1, #0x3d08` | `c3f68841` | `movt r1, #0x3c88` | `ComicDemo` panel step |
| `0x813dc08a` | `FUN_813dc068` | `c3f60851` | `movt r1, #0x3d08` | `c3f68841` | `movt r1, #0x3c88` | `ComicDemo` panel step |
| `0x813dc0e6` | `FUN_813dc0c4` | `c3f60851` | `movt r1, #0x3d08` | `c3f68841` | `movt r1, #0x3c88` | `ComicDemo` panel step |
| `0x813dc472` | `FUN_813dc37c` | `c3f60851` | `movt r1, #0x3d08` | `c3f68841` | `movt r1, #0x3c88` | `ComicDemo` panel step |
| `0x813dc760` | `FUN_813dc508` | `c3f60851` | `movt r1, #0x3d08` | `c3f68841` | `movt r1, #0x3c88` | `ComicDemo` panel step |
| `0x813f9a8c` | `FUN_813f9a84` | `c3f60851` | `movt r1, #0x3d08` | `c3f68841` | `movt r1, #0x3c88` | Time-scaled 75 kHz anim step |
| `0x813fd608` | `FUN_813fd600` | `c3f60851` | `movt r1, #0x3d08` | `c3f68841` | `movt r1, #0x3c88` | Time-scaled 75 kHz anim step |
