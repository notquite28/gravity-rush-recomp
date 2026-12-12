# recomp — ARMv7 (Thumb-2 + ARM) -> C static recompiler

Run `python recomp/main.py --elf "$elf"` from the repository root with the
absolute path to your decrypted executable. The default output is `gen/`.
Matching analysis JSON in `meta/` is optional; use `--meta-dir` with an empty
directory for ELF-only discovery. See [the build guide](../BUILD.md) and
[`runtime/guest.h`](../runtime/guest.h) for the guest interface.

Source files
- `elfload.py`   ELF / module_info / imports / exports / exidx parsing
- `discover.py`  function discovery (entry points, BL/BLX closure, exidx, data pointer scan, Ghidra JSON merge)
- `cfg.py`       per-function decoding (capstone, IT tracking), jump tables
- `translate.py` C emission, condition codes, IT blocks, labels, register locals, flag liveness
- `ops_int.py`   integer instruction semantics
- `ops_fp.py`    VFP/NEON semantics
- `main.py`      driver
- `test/`        differential tester (unicorn vs compiled C)

## FP plugin interface (ops_fp.py) — stable contract

The core decodes with capstone (`detail = True`, Thumb or ARM mode), resolves the instruction's
condition (ARM cond field or enclosing IT block) and wraps whatever the plugin returns in
`if (<cond>) { ... }` itself. The plugin must NOT handle conditions.

For every instruction whose mnemonic starts with `v` (this includes vmrs/vmsr, vmov core<->vfp,
vldm/vstm/vpush/vpop/vld*/vst*), the core calls

```python
ops_fp.emit(insn, em) -> list[str] | None
```

- `insn`: capstone `CsInsn` (detail on). Use `insn.mnemonic`, `insn.op_str`, `insn.operands`,
  `insn.writeback`, `insn.post_index`, `insn.address`, `insn.size`.
- return a list of C statements (lines, no trailing newline needed); `None` = unsupported ->
  core emits `rt_trap(c, 0x<addr>); /* unsupported: <asm> */`.
- If `ops_fp` cannot be imported, every such instruction is unsupported.

`em` helpers (all return C source strings):

| helper | meaning |
|---|---|
| `em.reg(n)` | C lvalue for core register n (0..14, capstone reg id also accepted via `em.reg_id(capstone_reg)`). Reading PC (15) is not allowed — use `em.pc_value(insn)`. |
| `em.reg_id(csreg)` | same as `reg` but takes a capstone `ARM_REG_*` id |
| `em.addr_expr(op)` | uint32 guest address expression for a capstone MEM operand (base+disp or base+/-index<<shift; PC-relative bases resolved to constants). Does not perform writeback. |
| `em.writeback(insn, op, nbytes)` | list[str]: base-register writeback statements for `[rn]!` / `[rn], #imm` / `[rn], rm` forms (nbytes = total transfer size for `vldmia rn!` style; ignored when an explicit offset exists) |
| `em.pc_value(insn)` | integer: value of PC as read by this insn (Thumb: addr+4, ARM: addr+8); for literals use `(em.pc_value(insn) & ~3) + disp` |
| `em.tmp()` | fresh C identifier, unique within the function; declare it yourself (`uint32_t t = ...;`) |
| `em.mem` | name of the local `uint8_t *` guest-memory base (use with guest.h `LD8/16/32/64(m,a)`, `ST8/16/32/64(m,a,v)`, `LDF32/LDF64/STF32/STF64`) |
| `em.flags_dst()` | for `vmrs APSR_nzcv, fpscr`: returns dict {'n','z','c','v'} of C lvalues for the core flags |
| `em.thumb` | bool: decoding mode |

Core state names inside a generated function: `c` (GuestCtx*), `m` (guest mem base), `r0..r12, sp, lr`
(locals), flags `fn fz fc fv` (locals, 0/1). VFP registers live directly in `c->vfp` (`c->vfp.s[i]`,
`c->vfp.d[i]`, `c->vfp.f[i]`, `c->vfp.fd[i]`), FPSCR in `c->fpscr`; helpers for those belong in
`runtime/guest_fp.h`, which `guest.h` includes at the end if `GUEST_HAVE_FP` is defined
(gen files define it).

ops_fp may also expose `ops_fp.reads_flags(insn) -> bool` / `ops_fp.writes_flags(insn) -> bool`
(optional; default: `vmrs APSR_nzcv, fpscr` writes all NZCV, nothing else touches core flags).

## Usage
```
python recomp/main.py --elf "$elf"          # -> gen/gen_NNN.c, func_table.c, funcs.h, gen.h, imports.h, recomp_stats.json
python recomp/test/build_gen.py             # compile all of gen/ with gcc (WinLibs) -> test/build/compile_status.txt
python recomp/test/difftest.py insn --arm   # random-encoding fuzz (Thumb-2 incl. IT blocks + ARM) vs unicorn
python recomp/test/difftest.py func --leaf-only --limit 3000   # real eboot leaf functions vs unicorn
python recomp/test/difftest.py func --limit 4000               # any function (callees compiled too, imports faked)
python recomp/test/report.py                # -> meta/recomp_status.md
python recomp/test/showc.py thumb|arm HEX   # print generated C for raw instruction bytes (debug)
```
Include paths for generated code: `-I runtime -I gen`; compile with `-fwrapv -fno-strict-aliasing`.

## Code generation notes
- Registers are C locals (`r0..r12, sp, lr`) loaded at entry; a forward "dirty" analysis spills only
  registers modified since the last sync at calls/returns/indirect jumps; everything is reloaded after calls.
- Flags are locals `fn fz fc fv`; per-flag backward liveness computes only flags that are read later.
  cmp/sub/add/tst/logical-S followed (same straight-line block) by a condition become direct C compares
  (`(int32_t)ca < (int32_t)cb`), so most flags are never materialised. Flags are dead across calls/returns.
- Literal-pool loads from the read-only segment are constant-folded; movw/movt + `blx/bx reg` with a known
  constant become direct calls / tail calls.
- Returns compare the popped/branched PC with the entry LR (`rt_bad_return` otherwise); other indirect
  jumps: `if (pc == ret_lr) return; rt_call(c, pc); return;`.
- TBB/TBH and `ldr pc,[pc,rX,lsl#2]` tables are resolved from the bounding `cmp`; Ghidra jumptables.json is
  the fallback (target set only -> `switch` on the computed pc).
- IT-block conditions are computed from the IT encoding (capstone loses IT state sometimes); the S bit is
  derived from the mnemonic (capstone's update_flags is unreliable).
- Direct calls of the setjmp import (NID 0x50b326ce) emit `RT_GUEST_SETJMP(c)`.

## Patch sets (60 fps)
```
python recomp/main.py --elf "$elf" --patches meta/patches_60fps.json --stage 1 --out gen60     # stage 1 only
python recomp/main.py --elf "$elf" --patches meta/patches_60fps.json --stage 2 --out gen60s2   # stage 1+2
GR_GEN_DIR=gen60 python recomp/test/build_gen.py             # compile check of that dir
GR_GEN_DIR=gen60 python recomp/test/difftest.py func --limit 2500
```
- Only entries in `patches` with `stage <= N` are applied (the `rejected` list is never used). The original bytes are
  checked first; any mismatch aborts.
- Patches are applied to the in-memory ELF image before discovery/translation, so patched instructions,
  folded literal-pool constants and movw/movt immediates come out patched in the C.
- `<out>/data_patches.c` exports `g_data_patches[]` / `g_data_patch_count` (`struct GuestDataPatch` in guest.h)
  with every `data32` patch. The runtime must apply these to guest memory after loading seg1, because seg1
  is writable and is never constant-folded. Without `--patches` the table is empty (count 0).
- `<out>/patch_sites.txt` lists patched instructions that land somewhere the translator treats specially
  (IT block, conditional, branch target, IT instruction, movw/movt feeding a const-resolved call), and patches
  that are not decoded as code.
- 30 fps `gen/` stays the default output.
