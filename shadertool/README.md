# shadertool - offline GXP (PowerVR SGX543 USSE) -> SPIR-V translator

The translator converts GXP to Vulkan SPIR-V before gameplay. The bootstrap
does this during preparation; `runtime/gxm` loads the results when the game
runs. The standalone tools need Python 3 and glslang with SPIRV-Tools support.
Vita3K (https://github.com/Vita3K/Vita3K, GPL-2.0-or-later) was used as a reference for the GXP format /
USSE ISA, and some of its data is incorporated: the USSE bit patterns and field names (`usse_isa.py`), the constant tables
(`consts.py`, credit to motoharu) and the GXP header field names (`gxp.py`). These files carry Vita3K attribution; the
rest is original code. See [third-party notices](../THIRD_PARTY_NOTICES.md).
Game-derived data (`corpus/`, `out/`) is git-ignored and must never be committed.

From `shadertool/`, set `elf` and `glslang` to absolute paths and run:

```sh
python scan.py "$elf"
GLSLANG="$glslang" python build_all.py
```

The ELF alone contains the supported game's shaders. `scan.py` also accepts
an optional archive before the ELF path. `build_all.py` compiles for Vulkan
1.1 and validates each module with `--spirv-val`; add `--no-opt` to disable
optimization. Check `out/manifest.json`: `count` must be nonzero and
`translated` must equal `count`. `lint_rbw.py` checks register reads;
`cmp_dsm.py` compares operands against locally captured Vita3K logs.

## 1. Corpus (step 1)
* `Gravite.psarc` (PSARC v1.4, zlib, 65536-byte blocks, 19,720 files, 1.47 GB) is read by `psarc.py`; every member is
  decompressed in memory and scanned. It contains **no** GXP programs (only 4 stray `GXP\0` byte patterns inside `.gfx`
  files, rejected by the header sanity check).
* The decrypted `eboot.bin.elf` contains **617 unique GXP programs** (505 fragment, 112 vertex), one blob per program in the
  read-only data segment (guest vaddr listed in `corpus/index.json`, e.g. `0x81529210`). These are the complete shader
  set: the 104 programs Vita3K logged while running the game (`reverse/shaderlog`) are all byte-identical members.
* `corpus/index.json`: per program `hash, stage, size, ver, n_instr, sec_instr, params, flags, pa, sa, temp, phases,
  sources (file@offset), vaddrs`. Identity/hash = **FNV-1a 64 over bytes [0, header.size)** (SHADER_ABI.md section 1).

## 2. GXP parsing (`gxp.py`)
Header (`SceGxmProgram`, little endian, offset fields are relative to themselves): flags (fragment, discard, depth,
native colour, frag-colour, index/instance used), PA/SA/temp register counts, primary program (`n` 64-bit words) and
secondary program, parameter table (attributes, uniforms, samplers, uniform-buffer params with names, types,
component counts, containers, resource index), containers (`container -> SA base, size`; 0..14 = uniform buffer
index, 14 = default buffer, 16 = literals, 19 = data), literals (SA offset -> raw 32-bit pattern), uniform-buffer
memory infos (`reside_buffer, SA register holding the base address, base value`), dependent samplers (texture state
SA registers), literal-buffer data, vertex-output masks (`vo1/vo2/texcoord format`), fragment output type/count and
the per-varying fragment input descriptors (`attribute_info, resource_index, size, component_info`).

## 3. USSE -> GLSL (`usse_isa.py`, `usse.py`, `translate.py`, `handlers*.py`, `program.py`)
`usse_isa.py` holds the 35 instruction encodings (bit strings) and decodes a 64-bit word into named fields.
Register model: every register bank (T temp, P primary attribute, O output, S secondary attribute) is an array of 32-bit
words, emitted as scalar `uint` locals (`T12`, `P0`, `O3`, `S40`; FPINTERNAL = `I<n>` words, vec4 per internal register).
F32 = float bits; F16 values are packed in pairs (`unpackHalf2x16/packHalf2x16`, low half = even component); U8/S8/U16/S16
are packed little-endian and read with `bitfieldExtract`; C10 (3x10 bit) supported in load/store. Operand modifiers
(neg/abs), swizzles incl. constants (0, 1, 2, 0.5), write masks, partial-word writes (read-modify-write of the
untouched half), instruction repeat (`SMLSI`/`SMBO` tables, external/internal/both/slmsi modes), instruction predicates
(P0..P3, !P0, !P1; PN never occurs) and forward branches (`BR`: executed through "skip flags", no gotos; no backward
branches exist in the corpus) are all handled in the generated code. The secondary (sample-rate) program is emitted
before the primary one and works on SA registers.

VPCK stores to packed F16 construct half subnormal lanes in FP32. This avoids
Turnip drivers flushing those lanes during `packHalf2x16`. Rebuild the shader
cache to pick up the change; the guest code does not need to be rebuilt.

Instruction coverage (21,107 instructions in the corpus; **100 % translated, nothing skipped or approximated by a
no-op except PHAS/NOP/SPEC scheduling hints**):

| instruction | count | | instruction | count |
|---|---|---|---|---|
| V16NMAD (f16 mul/add/min/max/dp) | 5471 | | VBW (OR with immediate/register) | 714 |
| VPCK (pack/convert F32/F16/U8/S16/C10) | 2857 | | VLDST (LDR, uniform-buffer memory) | 454 |
| VMAD2 (f32/f16) | 2379 | | VTST (CMP -> predicate) | 245 |
| VMAD (3/4-component, GPI) | 1887 | | SMP (2D, gather4(+uv), lod modes) | 241 |
| VCOMP (rcp/rsq/log2/exp2) | 1314 | | I32MAD (IMAD) | 180 |
| VMOV / VMOVC | 1255 | | KILL / VTSTMSK / BR / SMLSI | 50 / 48 / 44 / 5 |
| V32NMAD (f32 mul/add/min/max/dp) | 1181 | | PHAS / SPEC / NOP | 828 / 780 / 330 |
| VDP (3/4-component) | 844 | | | |

Float semantics follow the hardware model used by public SGX543 documentation: FMA is `fma()`, F16 arithmetic is done in
fp32 and rounded to half on store, rcp = `1/x`, rsq = `inversesqrt`, log/exp are base 2 (`exp2(NaN)=1`).

## 4. Binding ABI

See the [shader ABI](../runtime/gxm/SHADER_ABI.md) for descriptor bindings, push
constants, vertex and fragment interfaces, and reflection fields used by the
runtime. Shaders that read the destination color use the framebuffer-fetch
binding and do their own blending.

## 5. Cache format
`out/` (all keyed by the 16-hex-digit FNV hash):

| file | content |
|---|---|
| `<hash>.spv` | SPIR-V binary (little endian words), validated, spirv-opt -O |
| `<hash>.json` | reflection for the matching SPIR-V module, `format_version` = 1 |
| `manifest.json` | `{format_version, count, translated, shaders:[{hash, stage, size, n_instr, vaddrs, sources, ok, spirv_size, error?}]}` |
| `glsl/<hash>.{vert,frag}.glsl` | generated GLSL (debug aid; not needed at runtime) |

`corpus/<hash>.gxp` are the extracted blobs (needed only to rebuild).

## 6. Validation & known limits
* 617/617 translate; 617/617 pass `--spirv-val`; `lint_rbw.py`: no program reads a T/I register before writing it.
* `cmp_dsm.py`: operand banks/numbers/swizzles/masks of 2,711 instruction instances in the 104 Vita3K-logged programs agree
  with Vita3K's own disassembly.
* These translation checks do not prove pixel equivalence with the Vita. See
  [runtime test results](../PROGRESS.md) for desktop and Android rendering checks.
  Hardware details inferred from Vita3K include single-component gather4
  layout, F16 rounding and float-to-int ties, texture result width, and
  secondary-program/PHAS ordering.
* Unsupported (and absent from the game): indexed register banks, PN predicate, backward branches, clip distances, GXM
  uniform buffers 7..13, SMP info mode (sb_mode 2), STR, C10 vertex attributes, depth-feedback (DEPTHF is implemented
  but unused).
