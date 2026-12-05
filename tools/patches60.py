#!/usr/bin/env python3
"""Build and verify the machine-readable 60fps patch set from meta/timing.md.

Reads:
  - <repo>/meta/timing.md
  - <dump>/eboot.bin.elf
  - <repo>/meta/functions.json (for per-function triplet reader cross-check)

Writes:
  - <repo>/meta/patches_60fps.json

Never modifies eboot.bin.elf or any other file.
"""

import argparse
import bisect
import collections
import json
import os
import re
import struct
import sys

import capstone
from capstone import arm as A

PORT_DIR = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
TIMING_MD = os.path.join(PORT_DIR, "meta", "timing.md")
FUNCTIONS_JSON = os.path.join(PORT_DIR, "meta", "functions.json")
OUT_JSON = os.path.join(PORT_DIR, "meta", "patches_60fps.json")
OUT_JSON_120 = os.path.join(PORT_DIR, "meta", "patches_120fps.json")
EBOOT_ELF = os.path.normpath(os.path.join(PORT_DIR, "..", "reverse", "PCSA00011", "eboot.bin.elf"))

# Segment mapping specified for PCSA00011 eboot.bin.elf (ET_SCE_EXEC)
EXPECTED_SEG0 = (0x1000, 0x81000000, 0x5253C8)   # (file_off, vaddr, filesz) RX
EXPECTED_SEG1 = (0x527000, 0x81526000, 0x816F4)  # (file_off, vaddr, filesz) RW

STAGE1_ADDRS = {
    0x81006992,  # Display cap flag (movs r1, #1 -> #0)
    0x81528280,  # Master dt (1/30f -> 1/60f)
    0x81528284,  # Master FPS (30.0f -> 60.0f)
    0x81528288,  # Master 75 kHz ticks/frame (2500 -> 1250)
    0x815A41EE,  # Embedded Lua wait() consts[1] (1.0f -> 0.5f)
}

CORE_IDS = {
    0x81006992: "s1_display_cap_flag",
    0x81528280: "s1_master_dt_sec",
    0x81528284: "s1_master_fps_hz",
    0x81528288: "s1_master_ticks_75khz",
    0x815A41EE: "s1_lua_wait_const",
    0x81527D90: "s2_challenge_timer_fps_div",
    0x810CD47C: "s2_lua_task_delay_ticks",
    0x810E123A: "s2_anim_tick_810e123a",
    0x810E1824: "s2_anim_vfx_tick_810e1824",
    0x810E210E: "s2_anim_tick_810e210e",
    0x810A4AEA: "s2_obj_anim_tick_810a4aea",
    0x810EFB12: "s2_polydemo_tick",
    0x81044CEC: "s2_screenfade_rgba_scale",
    0x81044D4E: "s2_screenfade_alpha_scale",
    0x8107937A: "s2_hudfatal_qte_scale_8107937a",
    0x81084BBA: "s2_hudfatal_qte_scale_81084bba",
    0x8120302C: "s2_hudfatal_window_8120302c",
    0x81204794: "s2_hudfatal_window_81204794",
    0x8121C4C6: "s2_hudfatal_window_8121c4c6",
    0x81220A32: "s2_hudfatal_window_81220a32",
    0x8111874A: "s2_timer_setmin_mul60",
    0x81118876: "s2_timer_setmax_mul60",
    0x810CFAEC: "s2_async_gc_budget_active",
    0x810CFAF2: "s2_async_gc_budget_blanked",
    0x81042DB2: "s2_soundtick_sleep_us_opt",
    0x811A4D54: "s2_airborne_damping",
}

TIMING_MD_TRIPLET_COUNTS = {
    0x81528280: 151,
    0x81528284: 34,
    0x81528288: 258,
}


class ElfImage:
    def __init__(self, path):
        with open(path, "rb") as fh:
            self.raw = fh.read()
        if self.raw[:4] != b"\x7fELF":
            raise ValueError(f"{path} is not a valid ELF file")
        phoff = struct.unpack_from("<I", self.raw, 28)[0]
        phnum = struct.unpack_from("<H", self.raw, 44)[0]
        self.segs = []
        for i in range(phnum):
            p_type, off, vaddr, paddr, filesz, memsz, flags, align = struct.unpack_from(
                "<8I", self.raw, phoff + 32 * i
            )
            if p_type == 1:
                self.segs.append(
                    {
                        "index": len(self.segs),
                        "off": off,
                        "vaddr": vaddr,
                        "filesz": filesz,
                        "memsz": memsz,
                        "flags": flags,
                        "data": self.raw[off : off + filesz],
                    }
                )
        if len(self.segs) < 2:
            raise ValueError("Expected at least 2 PT_LOAD segments in eboot.bin.elf")
        s0, s1 = self.segs[0], self.segs[1]
        assert (s0["off"], s0["vaddr"]) == EXPECTED_SEG0[:2], f"seg0 mismatch: {s0['off']:#x} -> {s0['vaddr']:#x}"
        assert (s1["off"], s1["vaddr"]) == EXPECTED_SEG1[:2], f"seg1 mismatch: {s1['off']:#x} -> {s1['vaddr']:#x}"
        self.seg0 = s0
        self.seg1 = s1

    def seg_of(self, va):
        for s in self.segs:
            if s["vaddr"] <= va < s["vaddr"] + s["filesz"]:
                return s
        return None

    def read_va(self, va, size):
        s = self.seg_of(va)
        if s is None or va + size > s["vaddr"] + s["filesz"]:
            return None
        o = va - s["vaddr"]
        return s["data"][o : o + size]

    def is_ro(self, va):
        """Matches recomp/elfload.py:Image.is_ro(): True for seg0 RX (0x81000000..0x815253c8)."""
        return self.seg0["vaddr"] <= va < self.seg0["vaddr"] + self.seg0["filesz"]


def clean_md_text(s):
    s = s.strip()
    s = s.replace("`", "").replace("\u2192", "->").replace("\u00b5", "u").replace("\u2212", "-")
    s = re.sub(r"\s+", " ", s)
    return s


def parse_timing_md(path):
    """Parse Section 7.1 (core patches), Section 7.2 (MOVT 1/30f patches), and Section 5.2 exclusions."""
    with open(path, "r", encoding="utf-8") as fh:
        txt = fh.read()

    # Section 5.2 excluded 0x3D088889 addresses (must NOT appear in Stage 2)
    m52 = re.search(r"### 5\.2.*?\n(.*?)\n2\. \*\*27", txt, re.S)
    excluded_3d08 = set()
    if m52:
        excluded_3d08 = {int(x, 16) for x in re.findall(r"0x81[0-9a-fA-F]{6}", m52.group(1))}

    entries = []

    # Section 7.1
    m71 = re.search(r"### 7\.1.*?\n(.*?)\n### 7\.2", txt, re.S)
    if not m71:
        raise ValueError("Could not locate Section 7.1 in timing.md")
    for line in m71.group(1).splitlines():
        if not line.startswith("|"):
            continue
        cols = [c.strip() for c in line.strip().strip("|").split("|")]
        if len(cols) < 8 or not cols[0].isdigit():
            continue
        va = int(cols[1].strip("`"), 16)
        size = int(cols[2])
        orig_hex = cols[3].strip("`").lower()
        new_hex = cols[5].strip("`").lower()
        what = clean_md_text(cols[7])
        stage = 1 if va in STAGE1_ADDRS else 2
        kind = "data32" if va >= EXPECTED_SEG1[1] else "thumb_insn"
        pid = CORE_IDS.get(va, f"s{stage}_core_{va:08x}")
        entries.append(
            {
                "id": pid,
                "addr": va,
                "expected_size": size,
                "kind": kind,
                "orig": orig_hex,
                "new": new_hex,
                "stage": stage,
                "what": what,
                "source": "timing.md §7.1",
            }
        )

    # Section 7.2
    m72 = re.search(r"### 7\.2.*?\n(.*)", txt, re.S)
    if not m72:
        raise ValueError("Could not locate Section 7.2 in timing.md")
    for line in m72.group(1).splitlines():
        if not line.startswith("|"):
            continue
        cols = [c.strip() for c in line.strip().strip("|").split("|")]
        if len(cols) < 7 or not cols[0].startswith("`0x"):
            continue
        va = int(cols[0].strip("`"), 16)
        fn = cols[1].strip("`")
        orig_hex = cols[2].strip("`").lower()
        new_hex = cols[4].strip("`").lower()
        subsys = clean_md_text(cols[6])
        entries.append(
            {
                "id": f"s2_movt_dt_{va:08x}",
                "addr": va,
                "expected_size": len(orig_hex) // 2,
                "kind": "thumb_insn",
                "orig": orig_hex,
                "new": new_hex,
                "stage": 2,
                "what": f"{fn}: {subsys} (1/30f -> 1/60f movt)",
                "source": "timing.md §7.2",
            }
        )

    return entries, excluded_3d08


# ---------------------------------------------------------------------------------------------------------
# Sanctioned (hand-reviewed) form-changing rewrites.  The generic verifier only accepts "same instruction,
# immediate-only change". These sites need different instructions, so they are
# accepted only if original bytes match
# the ELF AND the original / new disassembly equals the exact strings below (same total byte length, no
# branch/PC-relative instructions, flags dead afterwards -- see meta/fps60_status.md section "Rejected sites").
#   addr -> (orig_disasm, new_disasm_60, new_disasm_120)
SANCTIONED_REWRITES = {
    0x81044CEC: ("vcvt.u32.f32 s0, s0", "vcvt.u32.f32 s0, s0, #1", "vcvt.u32.f32 s0, s0, #2"),
    0x81044D4E: ("vcvt.u32.f32 s0, s0", "vcvt.u32.f32 s0, s0, #1", "vcvt.u32.f32 s0, s0, #2"),
    0x8107937A: ("vcvt.s32.f32 s0, s0", "vcvt.s32.f32 s0, s0, #1", "vcvt.s32.f32 s0, s0, #2"),
    0x81084BBA: ("vcvt.s32.f32 s0, s0", "vcvt.s32.f32 s0, s0, #1", "vcvt.s32.f32 s0, s0, #2"),
    0x8111874A: (
        "lsls.w lr, r2, #5; subs.w lr, lr, r2; subs.w r2, lr, r2",
        "lsls.w lr, r2, #6; sub.w r2, lr, r2, lsl #2; nop.w",
        "lsls.w lr, r2, #7; sub.w r2, lr, r2, lsl #3; nop.w",
    ),
    0x81118876: (
        "lsls.w lr, r2, #5; subs.w lr, lr, r2; subs.w r2, lr, r2",
        "lsls.w lr, r2, #6; sub.w r2, lr, r2, lsl #2; nop.w",
        "lsls.w lr, r2, #7; sub.w r2, lr, r2, lsl #3; nop.w",
    ),
    # Preserve the 30 Hz retention per second. vmla uses only d1[0]; r0 and
    # the flags from adds are dead at the end of this branch. At 120 Hz the
    # lane multiply frees the vdup slot for the second square root.
    0x811A4D54: (
        "adds.w r0, r4, #0x1dc; vld1.32 {d1[]}, [r0]; vadd.f32 d0, d2, d0; "
        "vldr d2, [sp, #0x10]; vdup.32 q2, d0[0]; vldr d3, [sp, #0x18]; vmul.f32 q2, q8, q2",
        "vldr s2, [r4, #0x1dc]; vsqrt.f32 s2, s2; vadd.f32 d0, d2, d0; "
        "vldr d2, [sp, #0x10]; vdup.32 q2, d0[0]; vldr d3, [sp, #0x18]; vmul.f32 q2, q8, q2",
        "vldr s2, [r4, #0x1dc]; vsqrt.f32 s2, s2; vadd.f32 d0, d2, d0; "
        "vldr d2, [sp, #0x10]; vsqrt.f32 s2, s2; vldr d3, [sp, #0x18]; vmul.f32 q2, q8, d0[0]",
    ),
}


# Projectile-speed fixes (meta/projectile_timing.md).  Bullets move `pos += dir * speed` per logic frame (no dt) and the
# homing bullets blend `vel = lerp(vel, to_target, h)` per frame, so Lua `bullet_speed` / `bullet_homing_rate` (per-frame
# values authored at 30 fps) must be scaled by 30/fps when they are loaded (FUN_81072be0, the common shooter param
# struct used by cannon/sky enemies).  Each rewrite re-uses a dead `vmov.f32 s1,s0` slot for `vmul.f32 s0,s0,s2` and
# moves the constant of the following default into another slot (same total size, no flag/PC effects, VFP only).
SANCTIONED_REWRITES.update({
    0x81072D36: ("vmov.f32 s2, #2.500000e-01; vmov.f32 s1, s0",
                 "vmov.f32 s2, #5.000000e-01; vmul.f32 s0, s0, s2",
                 "vmov.f32 s2, #2.500000e-01; vmul.f32 s0, s0, s2"),
    0x81072D4A: ("vmov.f32 s0, s2", "vmov.f32 s0, #2.500000e-01", "vmov.f32 s0, #2.500000e-01"),
    0x81072D88: ("vmov.f32 s2, s17; vmov.f32 s1, s0",
                 "vmov.f32 s2, #5.000000e-01; vmul.f32 s0, s0, s2",
                 "vmov.f32 s2, #2.500000e-01; vmul.f32 s0, s0, s2"),
    0x81072D9C: ("vmov.f32 s0, s2", "vmov.f32 s0, s17", "vmov.f32 s0, s17"),
})

# id -> (addr, size, new60_hex or ('movt', imm16), new120_hex or ('movt', imm16), what)
EXTRA_PATCHES = [
    ("s2x_proj_bullet_speed_scale_a", 0x81072D36, 8, "b6ee001a20ee010a", "b5ee001a20ee010a",
     "FUN_81072be0 (common shooter params): bullet_speed Lua value (per-frame at 30 fps) *= 30/fps: s2=0.5 (0.25 @120), s0*=s2 in the dead vmov s1,s0 slot"),
    ("s2x_proj_bullet_speed_scale_b", 0x81072D4A, 4, "b5ee000a", "b5ee000a",
     "FUN_81072be0: bullet_size default 0.25 is now loaded directly (s2 became the speed scale)"),
    ("s2x_proj_bullet_homing_scale_a", 0x81072D88, 8, "b6ee001a20ee010a", "b5ee001a20ee010a",
     "FUN_81072be0: bullet_homing_rate (per-frame lerp factor) *= 30/fps (approx. 1-(1-h)^(30/fps)): s2=0.5 (0.25 @120), s0*=s2"),
    ("s2x_proj_bullet_homing_scale_b", 0x81072D9C, 4, "b0ee680a", "b0ee680a",
     "FUN_81072be0: attack_chance_min default now read from s17 directly (s2 became the homing scale)"),
    ("s2x_proj_groundshoot_speed_811fe994", 0x811FE994, 4, ("movt", 0x3E19), ("movt", 0x3D99),
     "FUN_811fdda4 (EnemyActionGroundShoot) pellet mode: bullet speed constant 0.3/frame -> 0.15 (60) / 0.075 (120)"),
    ("s2x_proj_groundshoot_homing_811fe99e", 0x811FE99E, 4, ("movt", 0x3DCC), ("movt", 0x3D4C),
     "FUN_811fdda4 pellet mode: bullet homing blend constant 0.2/frame -> 0.1 (60) / 0.05 (120)"),
]


def extra_entries(elf):
    """Projectile-timing fixes appended to the timing.md-derived list (orig bytes are read from the ELF)."""
    out = []
    for pid, va, size, n60, n120, what in EXTRA_PATCHES:
        orig = elf.read_va(va, size)
        if orig is None:
            raise ValueError(f"{pid}: {va:#x} not mapped")
        new = bytes.fromhex(n60) if isinstance(n60, str) else enc_imm16(orig, n60[1])
        out.append({"id": pid, "addr": va, "expected_size": size, "kind": "thumb_insn", "orig": orig.hex(),
                    "new": new.hex(), "stage": 2, "what": what, "source": "meta/projectile_timing.md"})
    return out


def _thumb_modimm(val):
    """Thumb-2 modified-immediate encoding of val -> (i, imm3, imm8) or None (no replicated patterns needed)."""
    if val < 256:
        imm12 = val
    else:
        imm12 = None
        for rot in range(8, 32):
            un = ((val << rot) | (val >> (32 - rot))) & 0xFFFFFFFF
            if 0x80 <= un <= 0xFF:
                if ((un >> rot) | (un << (32 - rot))) & 0xFFFFFFFF == val:
                    imm12 = (rot << 7) | (un & 0x7F)
                    break
        if imm12 is None:
            return None
    return (imm12 >> 11) & 1, (imm12 >> 8) & 7, imm12 & 0xFF


def enc_imm16(orig4, val):
    """Re-encode the imm16 of a Thumb-2 movw/movt (T3) keeping Rd and opcode."""
    h1, h2 = struct.unpack("<HH", orig4)
    h1 = (h1 & 0xFBF0) | ((val >> 12) & 0xF) | (((val >> 11) & 1) << 10)
    h2 = (h2 & 0x8F00) | (((val >> 8) & 7) << 12) | (val & 0xFF)
    return struct.pack("<HH", h1, h2)


def enc_modimm(orig4, val):
    """Re-encode the modified immediate of a Thumb-2 data-processing insn (movs.w/adds.w/subs.w #imm)."""
    e = _thumb_modimm(val)
    if e is None:
        raise ValueError(f"{val:#x} not encodable as Thumb modified immediate")
    i, imm3, imm8 = e
    h1, h2 = struct.unpack("<HH", orig4)
    h1 = (h1 & 0xFBFF) | (i << 10)
    h2 = (h2 & 0x8F00) | (imm3 << 12) | imm8
    return struct.pack("<HH", h1, h2)


def operand_key_non_imm(op):
    """Canonical tuple for comparing non-immediate ARM operands."""
    shift = (op.shift.type, op.shift.value)
    base = (op.type, shift, bool(op.subtracted))
    if op.type == A.ARM_OP_REG:
        return base + (op.reg,)
    if op.type == A.ARM_OP_MEM:
        return base + (op.mem.base, op.mem.index, op.mem.scale, op.mem.disp, op.mem.lshift)
    if op.type == A.ARM_OP_FP:
        return base + (op.fp,)
    if op.type == A.ARM_OP_CIMM:
        return base + (op.imm,)
    if op.type == A.ARM_OP_PIMM:
        return base + (op.imm,)
    if op.type == A.ARM_OP_SETEND:
        return base + (op.setend,)
    if op.type == A.ARM_OP_SYSREG:
        return base + (op.reg,)
    return base


def verify_entry(entry, elf, md_thumb, md_arm, excluded_3d08, fps=60):
    """Verify bytes against eboot.bin.elf and (for insn patches) verify via Capstone.

    Returns (ok: bool, reason: str | None, detail: dict).
    Never silently fixes any mismatch.
    """
    va = entry["addr"]
    kind = entry["kind"]
    orig_hex = entry["orig"]
    new_hex = entry["new"]

    if va in excluded_3d08:
        return False, "Address is in timing.md §5.2 asset-keyframe exclusion list", {}

    try:
        orig_bytes = bytes.fromhex(orig_hex)
        new_bytes = bytes.fromhex(new_hex)
    except ValueError as exc:
        return False, f"Invalid hex string: {exc}", {}

    if len(orig_bytes) != len(new_bytes):
        return False, f"Patch byte length mismatch: orig={len(orig_bytes)}B != new={len(new_bytes)}B", {}

    if len(orig_bytes) != entry["expected_size"]:
        return (
            False,
            f"Declared size ({entry['expected_size']}B) != orig byte length ({len(orig_bytes)}B)",
            {},
        )

    if orig_bytes == new_bytes:
        return False, "No-op patch: orig bytes identical to new bytes", {}

    actual_bytes = elf.read_va(va, len(orig_bytes))
    if actual_bytes is None:
        return False, f"Address {va:#010x} (+{len(orig_bytes)}B) is out of mapped file segments", {}

    if actual_bytes != orig_bytes:
        return (
            False,
            f"eboot.bin.elf orig byte mismatch at {va:#010x}: expected {orig_hex}, found {actual_bytes.hex()}",
            {},
        )

    if kind == "data32":
        if len(orig_bytes) != 4:
            return False, f"data32 patch must be 4 bytes, got {len(orig_bytes)}B", {}
        return True, None, {}

    if kind not in ("thumb_insn", "arm_insn"):
        return False, f"Unknown patch kind: {kind}", {}

    md = md_thumb if kind == "thumb_insn" else md_arm
    orig_insns = list(md.disasm(orig_bytes, va))
    new_insns = list(md.disasm(new_bytes, va))

    orig_dis_str = "; ".join(f"{i.mnemonic} {i.op_str}".strip() for i in orig_insns)
    new_dis_str = "; ".join(f"{i.mnemonic} {i.op_str}".strip() for i in new_insns)
    detail = {"orig_disasm": orig_dis_str, "new_disasm": new_dis_str}

    if sum(i.size for i in orig_insns) != len(orig_bytes):
        return (
            False,
            f"Capstone failed to fully disassemble orig bytes ({sum(i.size for i in orig_insns)}/{len(orig_bytes)}B): {orig_dis_str}",
            detail,
        )
    if sum(i.size for i in new_insns) != len(new_bytes):
        return (
            False,
            f"Capstone failed to fully disassemble new bytes ({sum(i.size for i in new_insns)}/{len(new_bytes)}B): {new_dis_str}",
            detail,
        )
    if len(orig_insns) != len(new_insns):
        return (
            False,
            f"Instruction count changed ({len(orig_insns)} -> {len(new_insns)}): '{orig_dis_str}' -> '{new_dis_str}'",
            detail,
        )

    reasons = []
    for idx, (oi, ni) in enumerate(zip(orig_insns, new_insns)):
        prefix = f"insn[{idx}] at {oi.address:#010x}" if len(orig_insns) > 1 else f"insn at {oi.address:#010x}"
        if oi.size != ni.size:
            reasons.append(
                f"{prefix}: instruction length changed ({oi.size}B -> {ni.size}B): '{oi.mnemonic} {oi.op_str}' -> '{ni.mnemonic} {ni.op_str}'"
            )
            continue
        if oi.id != ni.id or oi.mnemonic != ni.mnemonic or oi.cc != ni.cc or oi.update_flags != ni.update_flags:
            reasons.append(
                f"{prefix}: opcode/flags changed (not immediate-only): '{oi.mnemonic} {oi.op_str}' -> '{ni.mnemonic} {ni.op_str}'"
            )
            continue
        if len(oi.operands) != len(ni.operands):
            reasons.append(
                f"{prefix}: operand count changed ({len(oi.operands)} -> {len(ni.operands)}, opcode form changed): '{oi.mnemonic} {oi.op_str}' -> '{ni.mnemonic} {ni.op_str}'"
            )
            continue
        imm_diffs = 0
        op_err = None
        for op_i, (oo, no) in enumerate(zip(oi.operands, ni.operands)):
            if oo.type != no.type:
                op_err = f"{prefix}: operand[{op_i}] type changed ({oo.type} -> {no.type}): '{oi.mnemonic} {oi.op_str}' -> '{ni.mnemonic} {ni.op_str}'"
                break
            if oo.type == A.ARM_OP_IMM:
                if (oo.shift.type, oo.shift.value) != (no.shift.type, no.shift.value) or bool(oo.subtracted) != bool(no.subtracted):
                    op_err = f"{prefix}: operand[{op_i}] immediate modifier changed: '{oi.mnemonic} {oi.op_str}' -> '{ni.mnemonic} {ni.op_str}'"
                    break
                if oo.imm != no.imm:
                    imm_diffs += 1
            else:
                if operand_key_non_imm(oo) != operand_key_non_imm(no):
                    op_err = f"{prefix}: non-immediate operand[{op_i}] changed: '{oi.mnemonic} {oi.op_str}' -> '{ni.mnemonic} {ni.op_str}'"
                    break
        if op_err:
            reasons.append(op_err)
        elif imm_diffs == 0:
            reasons.append(
                f"{prefix}: no immediate operand changed: '{oi.mnemonic} {oi.op_str}' -> '{ni.mnemonic} {ni.op_str}'"
            )

    if reasons:
        san = SANCTIONED_REWRITES.get(va)
        if san is not None and kind == "thumb_insn":
            want_new = san[1] if fps == 60 else san[2]
            if orig_dis_str == san[0] and new_dis_str == want_new:
                detail["sanctioned_rewrite"] = True
                detail["generic_verifier_note"] = "; ".join(reasons)
                return True, None, detail
            return False, "sanctioned site but disassembly mismatch: " + "; ".join(reasons), detail
        return False, "; ".join(reasons), detail

    return True, None, detail


def _decode_thumb_movwt(h1, h2):
    if (h2 & 0x8000) != 0:
        return None
    op = h1 & 0xFBF0
    if op not in (0xF240, 0xF2C0):
        return None
    imm16 = ((h1 & 0xF) << 12) | (((h1 >> 10) & 1) << 11) | (((h2 >> 12) & 7) << 8) | (h2 & 0xFF)
    rd = (h2 >> 8) & 0xF
    return ("movw" if op == 0xF240 else "movt", rd, imm16)


def _decode_thumb16_reg_copy(h):
    if (h & 0xFFC0) == 0x1C00:  # adds Rd, Rn, #0
        return (h & 7), ((h >> 3) & 7)
    if (h & 0xFF00) == 0x4600:  # mov Rd, Rm
        rd = (h & 7) | ((h >> 4) & 8)
        rm = (h >> 3) & 0xF
        return rd, rm
    return None


def scan_data_references(elf, target_addrs, funcs_path):
    """Scan seg0 for Thumb-2 movw/movt pairs (with register-copy propagation) and literal-pool loads
    referencing target_addrs. Also reports literal-pool folding against all patch addresses.
    """
    seg0 = elf.seg0["data"]
    seg0_va = elf.seg0["vaddr"]
    seg0_len = len(seg0)

    funcs = []
    if os.path.exists(funcs_path):
        with open(funcs_path, "r", encoding="utf-8") as fh:
            raw_funcs = json.load(fh)
        funcs = sorted((f["addr"], f["addr"] + f["size"], f["name"]) for f in raw_funcs)
    f_starts = [f[0] for f in funcs]

    def fn_owner(va):
        i = bisect.bisect_right(f_starts, va) - 1
        if i < 0:
            return None, None, False
        fa, fe, nm = funcs[i]
        return fa, nm, (fa <= va < fe)

    target_set = set(target_addrs)
    target_lo = collections.defaultdict(list)
    for t in target_set:
        target_lo[t & 0xFFFF].append(t)

    movwt_sites = collections.defaultdict(list)
    for off in range(0, seg0_len - 4, 2):
        h1, h2 = struct.unpack_from("<HH", seg0, off)
        d = _decode_thumb_movwt(h1, h2)
        if d and d[0] == "movw" and d[2] in target_lo:
            _, rd, lo = d
            want_hi = {(t >> 16) & 0xFFFF: t for t in target_lo[lo]}
            tracked = {rd}
            cur = off + 4
            limit = min(seg0_len - 2, off + 128)
            while cur < limit:
                hb = struct.unpack_from("<H", seg0, cur)[0]
                is32 = (hb & 0xE000) == 0xE000 and (hb & 0x1800) != 0
                if is32 and cur + 4 <= seg0_len:
                    hb2 = struct.unpack_from("<H", seg0, cur + 2)[0]
                    d2 = _decode_thumb_movwt(hb, hb2)
                    if d2 and d2[0] == "movt" and d2[1] in tracked and d2[2] in want_hi:
                        tva = want_hi[d2[2]]
                        fa, nm, inr = fn_owner(seg0_va + off)
                        movwt_sites[tva].append(
                            {
                                "movw_va": f"{seg0_va + off:#010x}",
                                "movt_va": f"{seg0_va + cur:#010x}",
                                "fn_addr": f"{fa:#010x}" if fa is not None else None,
                                "fn_name": nm,
                                "in_func_range": inr,
                            }
                        )
                        break
                    if d2 and d2[0] == "movw" and d2[1] in tracked:
                        tracked.discard(d2[1])
                        if not tracked:
                            break
                    cur += 4
                else:
                    cp = _decode_thumb16_reg_copy(hb)
                    if cp:
                        dst, src = cp
                        if src in tracked:
                            tracked.add(dst)
                        elif dst in tracked:
                            tracked.discard(dst)
                    cur += 2

    # Literal-pool loads (Thumb-16 LDR literal and Thumb-2 LDR.W literal) referencing words equal to target_set
    lit_sites = collections.defaultdict(list)
    for tva in target_set:
        pat = struct.pack("<I", tva)
        pos = 0
        while True:
            idx = seg0.find(pat, pos)
            if idx == -1:
                break
            lit_va = seg0_va + idx
            if lit_va % 4 == 0:
                for scan_off in range(max(0, idx - 4096), min(seg0_len - 2, idx + 4096), 2):
                    h1 = struct.unpack_from("<H", seg0, scan_off)[0]
                    iva = seg0_va + scan_off
                    pc = (iva + 4) & ~3
                    matched = False
                    if (h1 & 0xF800) == 0x4800:  # Thumb-16 ldr Rt, [pc, #imm8*4]
                        if pc + (h1 & 0xFF) * 4 == lit_va:
                            matched = True
                    elif (h1 & 0xFF7F) == 0xF85F and scan_off + 4 <= seg0_len:  # Thumb-2 ldr.w Rt, [pc, #+-imm12]
                        h2 = struct.unpack_from("<H", seg0, scan_off + 2)[0]
                        u = (h1 >> 7) & 1
                        imm12 = h2 & 0xFFF
                        if (pc + imm12 if u else pc - imm12) == lit_va:
                            matched = True
                    if matched:
                        fa, nm, inr = fn_owner(iva)
                        lit_sites[tva].append(
                            {
                                "ldr_va": f"{iva:#010x}",
                                "pool_va": f"{lit_va:#010x}",
                                "fn_addr": f"{fa:#010x}" if fa is not None else None,
                                "fn_name": nm,
                                "in_func_range": inr,
                            }
                        )
            pos = idx + 1

    report = {}
    for tva in sorted(target_set):
        mw = movwt_sites[tva]
        lt = lit_sites[tva]
        in_range_fns = {x["fn_addr"] for x in mw if x["in_func_range"] and x["fn_addr"]} | {
            x["fn_addr"] for x in lt if x["in_func_range"] and x["fn_addr"]
        }
        all_owner_fns = {x["fn_addr"] for x in mw if x["fn_addr"]} | {
            x["fn_addr"] for x in lt if x["fn_addr"]
        }
        tail_sites = [x for x in mw if not x["in_func_range"]]
        entry = {
            "addr": f"{tva:#010x}",
            "movw_movt_sites": len(mw),
            "literal_pool_sites": len(lt),
            "total_sites": len(mw) + len(lt),
            "unique_funcs_in_range": len(in_range_fns),
            "unique_funcs_incl_tail_blocks": len(all_owner_fns),
            "tail_block_sites": len(tail_sites),
            "new_funcs_from_tail_blocks": sorted(all_owner_fns - in_range_fns),
            "literal_pool_slots": sorted({x["pool_va"] for x in lt}),
        }
        if tva in TIMING_MD_TRIPLET_COUNTS:
            t_cnt = TIMING_MD_TRIPLET_COUNTS[tva]
            entry["timing_md_funcs"] = t_cnt
            entry["diff_in_range"] = len(in_range_fns) - t_cnt
            entry["diff_incl_tail_blocks"] = len(all_owner_fns) - t_cnt
        report[f"{tva:#010x}"] = entry
    return report


def _is_thumb_insn_start(seg0, seg0_va, funcs, f_starts, iva):
    """Confirm iva is an actual instruction boundary by walking Thumb halfword lengths from its function start."""
    i = bisect.bisect_right(f_starts, iva) - 1
    if i < 0:
        return False
    fa, fe, _ = funcs[i]
    if not (fa <= iva < fe):
        # Fallback for tail blocks: walk from fe
        cur = fe - seg0_va
    else:
        cur = fa - seg0_va
    target_off = iva - seg0_va
    while cur < target_off:
        h = struct.unpack_from("<H", seg0, cur)[0]
        is32 = (h & 0xE000) == 0xE000 and (h & 0x1800) != 0
        cur += 4 if is32 else 2
    return cur == target_off


def scan_literal_pool_targets_at_patch_addrs(elf, patch_addrs, funcs_path):
    """Check whether any real Thumb-16/Thumb-2 PC-relative LDR in seg0 loads directly from any patch address."""
    seg0 = elf.seg0["data"]
    seg0_va = elf.seg0["vaddr"]
    seg0_len = len(seg0)
    patch_set = set(patch_addrs)
    folded = collections.defaultdict(list)

    funcs = []
    if os.path.exists(funcs_path):
        with open(funcs_path, "r", encoding="utf-8") as fh:
            raw_funcs = json.load(fh)
        funcs = sorted((f["addr"], f["addr"] + f["size"], f["name"]) for f in raw_funcs)
    f_starts = [f[0] for f in funcs]

    for off in range(0, seg0_len - 2, 2):
        h1 = struct.unpack_from("<H", seg0, off)[0]
        iva = seg0_va + off
        pc = (iva + 4) & ~3
        target = None
        if (h1 & 0xF800) == 0x4800:  # Thumb-16 ldr Rt, [pc, #imm8*4]
            target = pc + (h1 & 0xFF) * 4
        elif (h1 & 0xFF7F) == 0xF85F and off + 4 <= seg0_len:  # Thumb-2 ldr.w Rt, [pc, #+-imm12]
            h2 = struct.unpack_from("<H", seg0, off + 2)[0]
            u = (h1 >> 7) & 1
            imm12 = h2 & 0xFFF
            target = (pc + imm12) if u else (pc - imm12)
        if target in patch_set and _is_thumb_insn_start(seg0, seg0_va, funcs, f_starts, iva):
            folded[target].append(iva)
    return {f"{k:#010x}": [f"{x:#010x}" for x in v] for k, v in sorted(folded.items())}


def scan_all_movt_3d08(elf):
    """Return set of all seg0 VAs with Thumb-2 movt rX, #0x3d08."""
    seg0 = elf.seg0["data"]
    seg0_va = elf.seg0["vaddr"]
    out = set()
    for off in range(0, len(seg0) - 4, 2):
        h1, h2 = struct.unpack_from("<HH", seg0, off)
        d = _decode_thumb_movwt(h1, h2)
        if d and d[0] == "movt" and d[2] == 0x3D08:
            out.add(seg0_va + off)
    return out


# ---------------------------------------------------------------------------------------------------------
# 120 fps (EXPERIMENTAL) variant: derived from the verified 60 fps set, every value scaled to 1/120 s per frame.
def _b(h):
    return bytes.fromhex(h)


def derive_120(p):
    """Return (new_hex, what) for the 120 fps version of verified 60 fps patch p (orig bytes unchanged)."""
    pid = p["id"]
    o = _b(p["orig"])
    n = p["new"]
    if pid == "s1_display_cap_flag":
        return n, p["what"]
    if pid.startswith("s2x_proj_"):
        for xid, _va, _sz, _n60, n120, what in EXTRA_PATCHES:
            if xid == pid:
                return (bytes.fromhex(n120) if isinstance(n120, str) else enc_imm16(o, n120[1])).hex(), what
        raise KeyError(pid)
    if pid == "s1_master_dt_sec":
        return "8988083c", "DAT_81528280: Master dt (1/30 -> 1/120 s/frame)"
    if pid == "s1_master_fps_hz":
        return "0000f042", "DAT_81528284: Master simulation rate (30 -> 120 Hz)"
    if pid == "s1_master_ticks_75khz":
        return "71020000", "DAT_81528288: Master 75 kHz ticks/frame (75000/120 = 625)"
    if pid == "s1_lua_wait_const":
        return "0000803e", "Embedded Lua wait() consts[1] (1.0 -> 0.25)"
    if pid == "s2_challenge_timer_fps_div":
        return "78000000", "DAT_81527d90: Challenge stopwatch/countdown FPS divisor (30 -> 120)"
    if pid == "s2_airborne_damping":
        return "94ed771ab1eec11a02ef000d9ded042bb1eec11a9ded063ba0ffc049", p["what"].replace("square root", "fourth root")
    if pid in ("s2_lua_task_delay_ticks", "s2_anim_tick_810e123a"):
        return (enc_modimm(o[:4], 0x71) + enc_modimm(o[4:], 0x200)).hex(), p["what"].replace("1250", "625")
    if pid in ("s2_anim_vfx_tick_810e1824", "s2_anim_tick_810e210e", "s2_obj_anim_tick_810a4aea",
               "s2_polydemo_tick"):
        return enc_imm16(o, 625).hex(), p["what"].replace("1250", "625").replace("at 60 fps", "at 120 fps")
    if pid.startswith("s2_hudfatal_window_"):
        return enc_modimm(o, 1200).hex(), p["what"].replace("600", "1200")
    if pid == "s2_async_gc_budget_active":
        return enc_imm16(o, 833).hex(), p["what"].replace("1666", "833")
    if pid == "s2_async_gc_budget_blanked":
        return enc_imm16(o, 4166).hex(), p["what"].replace("8333", "4166")
    if pid == "s2_soundtick_sleep_us_opt":
        return enc_imm16(o, 8333).hex(), p["what"].replace("16666", "8333")
    if pid.startswith("s2_movt_dt_"):
        return enc_imm16(o, 0x3C08).hex(), p["what"].replace("1/60f", "1/120f")
    if pid.startswith("s2_screenfade_"):          # vcvt ..., #1 -> #2 (clear imm4:i bit 5 of 2nd halfword)
        h = bytearray(_b(n))
        h[2] &= 0xDF
        return h.hex(), p["what"].replace("sec * 30 * 2 = sec * 60", "sec * 30 * 4 = sec * 120")
    if pid.startswith("s2_hudfatal_qte_scale_"):
        h = bytearray(_b(n))
        h[2] &= 0xDF
        return h.hex(), p["what"].replace("sec * 30 * 2 = sec * 60", "sec * 30 * 4 = sec * 120")
    if pid in ("s2_timer_setmin_mul60", "s2_timer_setmax_mul60"):
        # lsls.w lr,r2,#7 ; sub.w r2,lr,r2,lsl #3 ; nop.w   (r2*128 - r2*8 = r2*120)
        return "5fea c21e aeeb c202 aff30080".replace(" ", ""), p["what"].replace("* 60", "* 120")
    raise KeyError(f"no 120 fps derivation for {pid}")


def build_120(patches, rejected, elf, md_thumb, md_arm, excluded_3d08):
    out, bad = [], []
    for p in patches:
        q = dict(p)
        for k in ("readers", "orig_disasm", "new_disasm", "generic_verifier_note", "sanctioned_rewrite"):
            q.pop(k, None)
        q["new"], q["what"] = derive_120(p)
        q["expected_size"] = len(_b(q["orig"]))
        q["addr"] = int(p["addr"], 16)
        ok, reason, detail = verify_entry(q, elf, md_thumb, md_arm, excluded_3d08, fps=120)
        q["addr"] = p["addr"]
        q.pop("expected_size", None)
        if ok:
            if detail.get("sanctioned_rewrite"):
                q.update(detail)
            out.append(q)
        else:
            q["reason"] = reason
            bad.append(q)
    return out, bad


def main():
    parser = argparse.ArgumentParser(description="Build and verify the frame-rate patches.")
    parser.add_argument("--elf", default=EBOOT_ELF, help="Path to the decrypted game ELF")
    parser.add_argument("--only-60", action="store_true", help="Skip the experimental 120 fps patch set")
    args = parser.parse_args()
    elf = ElfImage(args.elf)
    entries, excluded_3d08 = parse_timing_md(TIMING_MD)
    entries += extra_entries(elf)

    md_thumb = capstone.Cs(capstone.CS_ARCH_ARM, capstone.CS_MODE_THUMB)
    md_thumb.detail = True
    md_arm = capstone.Cs(capstone.CS_ARCH_ARM, capstone.CS_MODE_ARM)
    md_arm.detail = True

    # Cross-check triplet + challenge timer + lua wait readers
    data_ref_targets = [0x81528280, 0x81528284, 0x81528288, 0x81527D90, 0x815A41EE]
    ref_report = scan_data_references(elf, data_ref_targets, FUNCTIONS_JSON)

    # Check whether any patch address is a literal-pool constant folded by the recompiler
    all_patch_addrs = [e["addr"] for e in entries]
    lit_folded_at_patch = scan_literal_pool_targets_at_patch_addrs(elf, all_patch_addrs, FUNCTIONS_JSON)

    # Cross-check complete partition of movt #0x3d08 in seg0
    all_movt_3d08 = scan_all_movt_3d08(elf)
    sec72_addrs = {e["addr"] for e in entries if e["source"] == "timing.md §7.2"}

    patches = []
    rejected = []
    seen_addrs = set()

    for e in entries:
        va = e["addr"]
        va_hex = f"{va:#010x}"
        if va in seen_addrs:
            rejected.append(
                {
                    "id": e["id"],
                    "addr": va_hex,
                    "kind": e["kind"],
                    "orig": e["orig"],
                    "new": e["new"],
                    "stage": e["stage"],
                    "what": e["what"],
                    "reason": f"Duplicate patch address {va_hex}",
                }
            )
            continue
        seen_addrs.add(va)

        ok, reason, detail = verify_entry(e, elf, md_thumb, md_arm, excluded_3d08)
        item = {
            "id": e["id"],
            "addr": va_hex,
            "kind": e["kind"],
            "orig": e["orig"],
            "new": e["new"],
            "stage": e["stage"],
            "what": e["what"],
        }
        if va_hex in ref_report and va != 0x815A41EE:
            item["readers"] = ref_report[va_hex]["unique_funcs_incl_tail_blocks"]

        if ok:
            if detail.get("sanctioned_rewrite"):
                item.update(detail)
            patches.append(item)
        else:
            item["reason"] = reason
            if detail:
                item.update(detail)
            rejected.append(item)

    # Sort patches: stage 1 first, then stage 2; preserve timing.md logical order within stage
    # (already parsed in stage/table order; explicitly group stage 1 before stage 2)
    patches.sort(key=lambda x: (x["stage"], 0 if x["addr"] in {f"{a:#010x}" for a in CORE_IDS} else 1))

    s1_patches = [p for p in patches if p["stage"] == 1]
    s2_patches = [p for p in patches if p["stage"] == 2]
    s1_rej = [r for r in rejected if r["stage"] == 1]
    s2_rej = [r for r in rejected if r["stage"] == 2]

    doc = {
        "meta": {
            "title_id": "PCSA00011",
            "source_eboot": "reverse/PCSA00011/eboot.bin.elf",
            "source_audit": "meta/timing.md",
            "segments": {
                "seg0": {
                    "file_offset": f"{elf.seg0['off']:#x}",
                    "vaddr": f"{elf.seg0['vaddr']:#x}",
                    "filesz": f"{elf.seg0['filesz']:#x}",
                    "memsz": f"{elf.seg0['memsz']:#x}",
                    "recompiler_is_ro": True,
                },
                "seg1": {
                    "file_offset": f"{elf.seg1['off']:#x}",
                    "vaddr": f"{elf.seg1['vaddr']:#x}",
                    "filesz": f"{elf.seg1['filesz']:#x}",
                    "memsz": f"{elf.seg1['memsz']:#x}",
                    "recompiler_is_ro": False,
                },
            },
            "counts": {
                "total_parsed": len(entries),
                "verified_total": len(patches),
                "verified_stage1": len(s1_patches),
                "verified_stage2": len(s2_patches),
                "rejected_total": len(rejected),
                "rejected_stage1": len(s1_rej),
                "rejected_stage2": len(s2_rej),
                "excluded_asset_keyframe_3d08": len(excluded_3d08),
            },
            "movt_3d08_partition_check": {
                "total_in_seg0": len(all_movt_3d08),
                "patched_stage2": len(sec72_addrs),
                "excluded_asset_keyframe": len(excluded_3d08),
                "overlap": len(sec72_addrs & excluded_3d08),
                "unaccounted": len(all_movt_3d08 - (sec72_addrs | excluded_3d08)),
            },
            "recompiler_folding": {
                "data32_patches_in_ro_seg0": [
                    p["addr"] for p in patches + rejected if p["kind"] == "data32" and elf.is_ro(int(p["addr"], 16))
                ],
                "data32_patches_in_rw_seg1": [
                    p["addr"] for p in patches + rejected if p["kind"] == "data32" and not elf.is_ro(int(p["addr"], 16))
                ],
                "patch_addrs_targeted_by_pc_rel_ldr": lit_folded_at_patch,
                "insn_patches_in_seg0_baked_into_gen_c": sum(
                    1 for p in patches + rejected if p["kind"] != "data32" and elf.is_ro(int(p["addr"], 16))
                ),
            },
        },
        "triplet_crosscheck": ref_report,
        "patches": patches,
        "rejected": rejected,
    }

    with open(OUT_JSON, "w", encoding="utf-8", newline="\n") as fh:
        json.dump(doc, fh, indent=2)
        fh.write("\n")

    print(f"Wrote {OUT_JSON}")
    print(
        f"Parsed={len(entries)} | Verified={len(patches)} (stage1={len(s1_patches)}, stage2={len(s2_patches)})"
        f" | Rejected={len(rejected)} (stage1={len(s1_rej)}, stage2={len(s2_rej)})"
    )
    print(
        f"movt #0x3d08 partition: seg0={len(all_movt_3d08)}, patched={len(sec72_addrs)}, "
        f"excluded={len(excluded_3d08)}, overlap={len(sec72_addrs & excluded_3d08)}, "
        f"unaccounted={len(all_movt_3d08 - (sec72_addrs | excluded_3d08))}"
    )
    print("Triplet cross-check:")
    for addr in ("0x81528280", "0x81528284", "0x81528288"):
        r = ref_report[addr]
        print(
            f"  {addr}: timing.md={r['timing_md_funcs']} fns | scan={r['unique_funcs_in_range']} in-range / "
            f"{r['unique_funcs_incl_tail_blocks']} incl-tail fns | sites={r['total_sites']} "
            f"(movw/movt={r['movw_movt_sites']}, lit_pool={r['literal_pool_sites']})"
        )
    if rejected:
        print("Rejected entries:")
        for r in rejected:
            print(f"  [{r['id']}] {r['addr']}: {r['reason']}")

    if args.only_60:
        if rejected:
            sys.exit(1)
        return

    # ---- 120 fps experimental variant -------------------------------------------------------------
    p120, r120 = build_120(patches, rejected, elf, md_thumb, md_arm, excluded_3d08)
    doc120 = {
        "meta": dict(doc["meta"], experimental=True, target_fps=120,
                     note="EXPERIMENTAL 120 fps set derived from patches_60fps.json by tools/patches60.py (derive_120). "
                          "dt=1/120 (0x3c088889), 120.0 Hz, 625 ticks/frame, Lua wait const 0.25, challenge divisor 120."),
        "patches": p120,
        "rejected": r120,
    }
    doc120["meta"]["counts"] = dict(doc["meta"]["counts"], verified_total=len(p120),
                                    verified_stage1=sum(1 for p in p120 if p["stage"] == 1),
                                    verified_stage2=sum(1 for p in p120 if p["stage"] == 2),
                                    rejected_total=len(r120))
    with open(OUT_JSON_120, "w", encoding="utf-8", newline="\n") as fh:
        json.dump(doc120, fh, indent=2)
        fh.write("\n")
    print(f"Wrote {OUT_JSON_120}: verified={len(p120)} rejected={len(r120)}")
    for r in r120:
        print(f"  120 REJECTED [{r['id']}] {r['addr']}: {r['reason']}")
    if r120 or rejected:
        sys.exit(1)


if __name__ == "__main__":
    main()
