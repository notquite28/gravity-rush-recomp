# Gravity Rush (`PCSA00011`) — Verified 60 FPS Patch Set Summary

Generated from [timing.md](timing.md) and verified against `<dump>/PCSA00011/eboot.bin.elf` by [patches60.py](../tools/patches60.py).

---

## 1. Counts per Stage

The verifier checks 26 core sites, 195 `movt` sites, and six additional projection patches against the original ELF. The 32 asset-keyframe `movt #0x3d08` sites remain excluded, with no overlap or unaccounted sites.

| Stage | Parsed | Verified (`patches`) | Rejected (`rejected`) | Verified Breakdown |
| :--- | :---: | :---: | :---: | :--- |
| **Stage 1** (display cap, timestep triplet, Lua `wait`) | 5 | **5** | **0** | `4` `data32` (seg1) + `1` `thumb_insn` (seg0: `0x81006992`) |
| **Stage 2** (inlined constants, timers, budgets, projection, `movt`) | 222 | **222** | **0** | `1` `data32` (seg1: `0x81527d90`) + `221` `thumb_insn` |
| **Total** | **227** | **227** | **0** | `5` `data32` + `222` `thumb_insn` |

Notes on Stage 2 verified entries:
- `s2_lua_task_delay_ticks` (`0x810cd47c`, 8B) and `s2_anim_tick_810e123a` (`0x810e123a`, 8B) each span two adjacent 4-byte Thumb-2 instructions (`subs.w`/`adds.w` pair); both instructions individually pass the strict same-length, same-opcode, immediate-only check.
- `s2_soundtick_sleep_us_opt` (`0x81042db2`, `movw r0, #0x8235 -> #0x411a`) is included in Stage 2 verified patches and tagged optional (`SoundTick` is already variable-`dt`).
- `s2_polydemo_tick` (`0x810efb12`) changes the active demo step from 2,500 to 1,250 ticks. It leaves authored frame conversions alone. The [Retroid replay](fps60_status.md) confirmed the opening and post-fall camera timing at 60 fps.

---

## 2. Formerly Rejected Entries (6 Stage-2 `thumb_insn` Patches) -> now ACCEPTED as sanctioned rewrites

The six sites below matched their original bytes but cannot be expressed as an immediate-only change. `tools/patches60.py` accepts them through `SANCTIONED_REWRITES`: original bytes must match the ELF, original and replacement disassembly must match the reviewed strings, and the total lengths must match. The manifest records the verifier's note and `sanctioned_rewrite: true` for each.

| ID | Addr | Orig -> New (60 fps) | Why it is correct |
| :--- | :--- | :--- | :--- |
| `s2_screenfade_rgba_scale` | `0x81044cec` | `vcvt.u32.f32 s0,s0` -> `vcvt.u32.f32 s0,s0,#1` (`bceec00a` -> `bfeeef0a`) | Preceded by `vmul s0 = sec * 30.0f`; fixed-point form (1 fraction bit) returns `trunc(x * 2)` = `sec*60` frames. Round-toward-zero, same saturation. `FUN_81044cd0`. |
| `s2_screenfade_alpha_scale` | `0x81044d4e` | same | `FUN_81044d06`. Fade counter is decremented once per DrawThread frame. |
| `s2_hudfatal_qte_scale_8107937a` | `0x8107937a` | `vcvt.s32.f32 s0,s0` -> `... s0,s0,#1` (`bdeec00a` -> `beeeef0a`) | `FUN_81079348`: `sec*30.0f` boss finisher frames -> `sec*60`. |
| `s2_hudfatal_qte_scale_81084bba` | `0x81084bba` | same | `FUN_81084b6a`. |
| `s2_timer_setmin_mul60` | `0x8111874a` | `lsls.w lr,r2,#5; subs.w lr,lr,r2; subs.w r2,lr,r2` (`r2*30`) -> `lsls.w lr,r2,#6; sub.w r2,lr,r2,lsl #2; nop.w` (`r2*64 - r2*4 = r2*60`) | Same 12 bytes. Flags written by the old `subs.w` are dead: next flag consumer is `cmp.w r0,#-1` at `0x8111876a`, and in between `lsls r0,r1,#2` overwrites NZC. `lr` is a scratch there (function pushes/pops it). Thumb-2 `nop.w` is `af f3 00 80`. `FUN_8111866a`. |
| `s2_timer_setmax_mul60` | `0x81118876` | same | `FUN_81118796`, identical shape (`cmp.w r0,#-1` at `0x81118896`). |

Recompiler: `recomp/ops_fp.py` already emits `fp32_to_{u32,s32}(fp32_scale(s0, n), ...)` for the fixed-point form (verified in `gen60s2/gen_000.c`, `gen_001.c`); `nop.w` is in `NOPS`; the `lsl/sub` pair compiles to `(x << 6)` / `a - (r2 << 2)` (verified in `gen60s2/gen_002.c`).

---

## 2b. EXPERIMENTAL 120 fps patch set (`meta/patches_120fps.json`, `gen120/`)

Derived automatically from the 60 fps set by `derive_120()` in `tools/patches60.py`. The same verifier passes all 227 entries. The new opening step has not been replayed at 120 fps.

| Item | 60 fps | 120 fps |
| :--- | :--- | :--- |
| `0x81528280` dt | `0x3c888889` | `0x3c088889` |
| `0x81528284` Hz | `60.0` | `120.0` (`0x42f00000`) |
| `0x81528288` ticks | 1250 (`0x4e2`) | 625 (`0x271`) |
| Lua `wait` const `0x815a41ee` | 0.5 | 0.25 (`0x3e800000`) |
| challenge divisor `0x81527d90` | 60 | 120 (`0x78`) |
| 195 `movt #0x3d08` | `#0x3c88` | `#0x3c08` |
| 2500-tick steps, including polygonal demos | 1250 | 625 (`0x71 + 0x200` for the `subs/adds.w` pairs) |
| HUDFatal windows (4) | 600 | 1200 (`0x4b0`) |
| GC budgets / soundtick (us) | 1666 / 8333 / 16666 | 833 / 4166 / 8333 |
| fade + QTE `vcvt` fixed-point | `#1` | `#2` |
| timer table `r2*N` | `<<6 - <<2` (60) | `<<7 - <<3` (120) |
| display cap flag | `0` | `0` (runtime must pace vblank at 120 Hz) |

---

## 3. Triplet Reader Cross-Check & Discrepancies with `timing.md`

Independent scan of all Thumb-2 `movw`/`movt` pairs (including register-copy propagation across `adds rD, rS, #0` and `mov rD, rS`) and PC-relative `ldr`/`ldr.w` literal-pool loads across seg0 (`0x81000000..0x815253c8`), mapped to `meta/functions.json`:

| Address | Symbol | `timing.md` Functions | Binary Scan: Sites (`movw/movt` + lit) | Binary Scan: Functions (in-range) | Binary Scan: Functions (incl. tail blocks) | Difference |
| :--- | :--- | :---: | :---: | :---: | :---: | :--- |
| `0x81528280` | `DAT_81528280` (`1/30f`) | 151 | **203** (`203` + `0`) | 151 | **153** | **+2 functions** (153 vs 151) |
| `0x81528284` | `DAT_81528284` (`30.0f`) | 34 | **41** (`41` + `0`) | 34 | **34** | **0** (exact match) |
| `0x81528288` | `DAT_81528288` (`2500`) | 258 | **527** (`526` + `1`) | 258 | **258** | **0** (exact match) |
| `0x81527d90` | `DAT_81527d90` (`30`) | *(not listed)* | **5** (`5` + `0`) | 5 | **5** | — |
| `0x815a41ee` | Lua `wait()` `consts[1]` | *(2,204 Lua calls)* | **0** (`0` + `0`) | 0 | **0** | Read by Lua VM from embedded bytecode chunk `0x815a3b3b` |

### Root Causes of Discrepancies
1. **`0x81528280` (`153` real reader functions vs `151` in `timing.md`)**:
   - `timing.md`'s count of `151` came from Ghidra's decompiled C (`meta/decomp/decomp_*.c`), which had two offsetting discrepancies of 2 functions each:
     - **2 functions omitted by Ghidra's decompiler** that genuinely load `0x81528280` in machine code: `FUN_810593c2` (`0x81059876..0x81059892`: `movw r2,#0x8280; movt r2,#0x8152; vldr s19,[r2]`) and `FUN_81077ae8` (`0x81077b36..0x81077b4a`: `movw r0,#0x8280; movt r0,#0x8152; vldr s17,[r0]`).
     - **3 outlined tail-block sites** lie outside the contiguous `[addr, addr+size)` bounds in `functions.json`: `0x81060a72` (tail of `FUN_8105f4d6`, already counted), `0x8106d918` (tail of `FUN_8106ce22`, **new**), and `0x810a3018` (tail of `FUN_810a2dcc`, **new**). Counting those brings the true reader function count to **153** (`203` reference sites total).
2. **`0x81528288` (`258` functions, `527` sites)**:
   - Exact function-count match (`258`), requiring two subtle patterns in the binary scan:
     - **2 copy-propagated `movw`/`movt` pairs** where SNC moved the low-halfword register before `movt` (`FUN_811fdda4`: `0x811fde06 movw r0,#0x8288` -> `0x811fde3a adds r2,r0,#0` -> `0x811fde40 movt r2,#0x8152`; `FUN_81435290`: `0x814359c6 movw r0,#0x8288` -> `0x814359ca adds r5,r0,#0` -> `0x814359cc movt r5,#0x8152`).
     - **1 literal-pool load** (the only PC-relative literal pool reference to any of the triplet addresses): `FUN_8123f438` at `0x8123f5a0` (`ldr r1, [pc, #0x30]`) reads pointer `0x81528288` from seg0 slot `0x8123f5d4`, then executes `ldr r1, [r1]`.
     - **12 sites** reside in outlined tail blocks whose owning functions are already among the 258.
3. **Additional observation (`.rodata` `0x3d088889`)**:
   - One raw `0x3D088889` (`1/30f`) word exists in seg0 `.rodata` at `0x814fcad0` (inside a parameter table `{1, 0.1f, 200.0f, 250, 0.0333333f, 0.6f, 4, 1, FLT_MAX}`), not referenced by any `movw/movt` or `timing.md` entry; left untouched.

---

## 4. How the Runtime & Recompiler Should Apply These Patches

### 4.1 Literal-Pool Constant Folding Audit (`recomp/elfload.py`, `ops_int.py`, `ops_fp.py`)
In this port's static recompiler:
- `recomp/elfload.py:74-76` defines `Image.is_ro(a)` as **seg0 only** (`0x81000000 <= a < 0x815253c8`).
- `recomp/ops_int.py:544-553` constant-folds PC-relative integer literal loads (`ldr/ldrh/ldrb/ldrsh/ldrsb Rt, [pc, #imm]`) into C immediates **only when `is_ro(a)` is True**.
- `recomp/ops_fp.py:276-285` does **not** constant-fold `vldr [pc, #imm]` — it always emits `LD32(m, 0x...u)` / `LD64(m, 0x...u)` reading live guest memory.

Checking every Stage-1 and Stage-2 patch address against this rule:
- **Stage-1 / Stage-2 `data32` addresses that are literal-pool constants folded by the recompiler: NONE (`0` of `5`).**
  - All 5 `data32` patch addresses reside in **RW seg1** (`0x81526000..0x815a76f4`, `is_ro == False`):
    - Stage 1: `0x81528280`, `0x81528284`, `0x81528288`, `0x815a41ee`
    - Stage 2: `0x81527d90`
  - Every generated C access to these 5 addresses reads live guest memory `c->mem` at runtime (e.g., `f_81152866` emits `LD32(m, (r0 + 0u))` for `0x81528280`). Even the single seg0 literal-pool load in `f_8123f438` (`0x8123f5a0`, pool slot `0x8123f5d4`) only folds the **pointer address** (`r1 = 0x81528288u;`), after which `ldr r1, [r1]` still reads `LD32(m, r1)` from live guest memory at runtime.
  - Confirmed programmatically: `0` of the 219 patch addresses are targeted by any real PC-relative `ldr`/`ldr.w` instruction in seg0.
- **Stage-1 / Stage-2 addresses that ARE baked into recompiled C (`port/gen/gen_*.c`): ALL `214` `thumb_insn` addresses (`1` Stage-1 + `207` Stage-2 verified + `6` Stage-2 rejected), all in seg0.**
  - Because `port/gen/*.c` is statically compiled from seg0 instructions (e.g., `f_81006974` bakes `0x81006992` as `r1 = 0x1u;`, and every Stage-2 `movt` is baked as `rX = (rX & 0xffffu) | 0x3d080000u;`), patching seg0 bytes in guest memory at runtime has **no effect** on recompiled C functions.

### 4.2 Recommended Application Pipeline
1. **Recompile time (for all `thumb_insn` patches — Stage 1 `0x81006992` + Stage 2 instruction patches):**
   - Load `patches_60fps.json` inside `recomp/elfload.py` (e.g., via an opt-in `--patches meta/patches_60fps.json --stage 1|2` flag on `recomp/main.py`) and apply all selected `thumb_insn` patches in-memory to `Image.segs[0].data` **without modifying `eboot.bin.elf` on disk**, then regenerate `port/gen/*.c`.
   - *(Note: If a runtime 30/60 toggle is desired for Stage 1 without recompiling twice, the native display layer in `runtime/gxm/` can ignore `sceDisplayWaitSetFrameBufMulti(2)` when 60 fps mode is active, while Stage 2's 207 inlined instruction patches still require recompilation from the in-memory patched image.)*
2. **Runtime boot (for all `data32` patches — Stage 1 `0x81528280`/`84`/`88`, `0x815a41ee`, Stage 2 `0x81527d90`):**
   - In `runtime/core/boot.c`, immediately **after `loader_load_eboot(eboot)`** (line 21) and **before `kthread_run_main()`** (line 41), verify `orig` bytes at `g_mem + addr` and write `new` bytes for every selected `data32` entry (and optionally mirror `thumb_insn` bytes into `g_mem` as well for consistency if any code ever inspects `.text`).
   - Fail loudly (log and abort patch application) if `orig` bytes do not match `g_mem + addr`.
