"""Instruction decoding (capstone, IT tracking) and per-function control-flow discovery."""
from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB, CS_MODE_ARM
from capstone import arm as A

# capstone ARM_CC_* -> ARM condition number (0=eq .. 14=al)
CC2COND = {A.ARM_CC_EQ: 0, A.ARM_CC_NE: 1, A.ARM_CC_HS: 2, A.ARM_CC_LO: 3, A.ARM_CC_MI: 4, A.ARM_CC_PL: 5,
           A.ARM_CC_VS: 6, A.ARM_CC_VC: 7, A.ARM_CC_HI: 8, A.ARM_CC_LS: 9, A.ARM_CC_GE: 10, A.ARM_CC_LT: 11,
           A.ARM_CC_GT: 12, A.ARM_CC_LE: 13, A.ARM_CC_AL: 14, A.ARM_CC_INVALID: 14}

REGMAP = {A.ARM_REG_R0: 0, A.ARM_REG_R1: 1, A.ARM_REG_R2: 2, A.ARM_REG_R3: 3, A.ARM_REG_R4: 4, A.ARM_REG_R5: 5,
          A.ARM_REG_R6: 6, A.ARM_REG_R7: 7, A.ARM_REG_R8: 8, A.ARM_REG_R9: 9, A.ARM_REG_R10: 10,
          A.ARM_REG_R11: 11, A.ARM_REG_R12: 12, A.ARM_REG_SP: 13, A.ARM_REG_LR: 14, A.ARM_REG_PC: 15}

FLAG_SETTERS_NO_S = {'cmp', 'cmn', 'tst', 'teq'}
COND_SUFFIX = {0: ('eq',), 1: ('ne',), 2: ('hs', 'cs'), 3: ('lo', 'cc'), 4: ('mi',), 5: ('pl',), 6: ('vs',),
               7: ('vc',), 8: ('hi',), 9: ('ls',), 10: ('ge',), 11: ('lt',), 12: ('gt',), 13: ('le',), 14: ()}


class Ins:
    __slots__ = ('addr', 'size', 'thumb', 'cs', 'cond', 'name', 'setflags', 'in_it', 'bytes')

    def __init__(self, cs, thumb, in_it=False):
        self.cs = cs
        self.addr = cs.address
        self.size = cs.size
        self.thumb = thumb
        self.cond = CC2COND.get(cs.cc, 14)
        name = cs.insn_name()
        if name == 'movs':
            name = 'mov'
        self.name = name
        if name == 'it':
            self.cond = 14
        # capstone's update_flags is unreliable (e.g. adc.w): derive S from the printed mnemonic
        mn = cs.mnemonic.split('.')[0]
        if self.cond != 14 and mn[-2:] in COND_SUFFIX[self.cond]:
            mn = mn[:-2]
        self.setflags = (mn == name + 's') or name in FLAG_SETTERS_NO_S
        self.in_it = in_it
        self.bytes = bytes(cs.bytes)

    @property
    def next(self):
        return self.addr + self.size

    def __repr__(self):
        return '%08x: %s %s' % (self.addr, self.cs.mnemonic, self.cs.op_str)

    # ---- operand helpers ----
    @property
    def ops(self):
        return self.cs.operands

    def regop(self, i):
        o = self.cs.operands[i]
        assert o.type == A.ARM_OP_REG
        return REGMAP[o.reg]

    @property
    def pc(self):
        return self.addr + (4 if self.thumb else 8)


class Decoder:
    def __init__(self, image):
        self.im = image
        self.mt = Cs(CS_ARCH_ARM, CS_MODE_THUMB)
        self.mt.detail = True
        self.ma = Cs(CS_ARCH_ARM, CS_MODE_ARM)
        self.ma.detail = True
        self.cache = {}
        self.cache_limit = 0  # 0 retains the desktop build's cross-function cache

    def trim_cache(self):
        # Only between functions or probes: IT decoding caches its following slots.
        if self.cache_limit and len(self.cache) >= self.cache_limit:
            self.cache.clear()

    def decode(self, addr, thumb):
        key = (addr, thumb)
        r = self.cache.get(key)
        if r is not None or key in self.cache:
            return r
        md = self.mt if thumb else self.ma
        code = self.im.read(addr, 4)
        if code is None:
            code = self.im.read(addr, 2)
            if code is None:
                self.cache[key] = None
                return None
        lst = list(md.disasm(code, addr, 1))
        if not lst:
            self.cache[key] = None
            return None
        cs = lst[0]
        if thumb and cs.insn_name() == 'it':
            n = len(cs.mnemonic) - 1      # it, itt, ite, ittt ...
            chunk = self.im.read(addr, 2 + 4 * n) or self.im.read(addr, 2 + 2 * n)
            seq = list(md.disasm(chunk, addr, n + 1)) if chunk else []
            self.cache[key] = Ins(cs, True)
            # compute IT conditions ourselves (capstone sometimes loses IT state)
            itb = cs.bytes[0]
            firstcond = (itb >> 4) & 0xf
            mask = itb & 0xf
            for k, s in enumerate(seq[1:]):
                if k == 0:
                    cnd = firstcond
                else:
                    cnd = (firstcond & 0xe) | ((mask >> (4 - k)) & 1)
                k2 = (s.address, True)
                ii = Ins(s, True, in_it=True)
                ii.cond = cnd
                if ii.size == 2 and ii.name not in FLAG_SETTERS_NO_S:
                    ii.setflags = False
                else:
                    mn = s.mnemonic.split('.')[0]
                    for suf in COND_SUFFIX.values():
                        for x in suf:
                            if mn.endswith(x) and len(mn) > 2 and mn[:-2].startswith(ii.name):
                                mn = mn[:-2]
                    ii.setflags = (mn == ii.name + 's') or ii.name in FLAG_SETTERS_NO_S
                self.cache[k2] = ii
            return self.cache[key]
        r = Ins(cs, thumb)
        self.cache[key] = r
        return r


def target_imm(ins):
    """branch immediate target for b/bl/blx/cbz/cbnz"""
    for o in ins.ops:
        if o.type == A.ARM_OP_IMM:
            return o.imm & 0xffffffff
    return None


class ConstTracker:
    """very small forward constant propagation for movw/movt/mov/ldr-literal/adr within a block"""

    def __init__(self, im):
        self.im = im
        self.v = {}

    def reset(self):
        self.v = {}

    def step(self, ins):
        n = ins.name
        ops = ins.ops
        try:
            if ins.cond != 14:
                # conditional: kill destinations
                self._kill_dst(ins)
                return
            if n == 'movw' and ops[1].type == A.ARM_OP_IMM:
                self.v[ins.regop(0)] = ops[1].imm & 0xffff
                return
            if n == 'movt' and ops[1].type == A.ARM_OP_IMM:
                d = ins.regop(0)
                if d in self.v:
                    self.v[d] = (self.v[d] & 0xffff) | ((ops[1].imm & 0xffff) << 16)
                return
            if n == 'mov' and len(ops) == 2 and ops[1].type == A.ARM_OP_IMM:
                self.v[ins.regop(0)] = ops[1].imm & 0xffffffff
                return
            if n == 'mov' and len(ops) == 2 and ops[1].type == A.ARM_OP_REG and ops[1].shift.type == 0:
                s = REGMAP.get(ops[1].reg)
                d = ins.regop(0)
                if s in self.v:
                    self.v[d] = self.v[s]
                else:
                    self.v.pop(d, None)
                return
            if n == 'ldr' and len(ops) == 2 and ops[1].type == A.ARM_OP_MEM and ops[1].mem.base == A.ARM_REG_PC \
                    and ops[1].mem.index == 0:
                a = ((ins.pc & ~3) + ops[1].mem.disp) & 0xffffffff
                if self.im.is_ro(a):
                    self.v[ins.regop(0)] = self.im.u32(a)
                    return
            if n == 'adr':
                self.v[ins.regop(0)] = ((ins.pc & ~3) + ops[1].imm) & 0xffffffff
                return
        except (AssertionError, KeyError, IndexError):
            pass
        self._kill_dst(ins)

    def _kill_dst(self, ins):
        # conservative: kill all registers written
        try:
            regs_read, regs_write = ins.cs.regs_access()
        except Exception:
            self.v = {}
            return
        for r in regs_write:
            k = REGMAP.get(r)
            if k is not None:
                self.v.pop(k, None)
        if ins.name in ('bl', 'blx', 'svc'):
            self.v = {}

    def get(self, r):
        return self.v.get(r)


def is_return_like(ins):
    """returns 'ret' for bx lr / pop pc / ldm sp!,{..pc} / ldr pc,[sp],#4 / mov pc,lr"""
    n = ins.name
    ops = ins.ops
    if n == 'bx' and ins.regop(0) == 14:
        return True
    if n == 'mov' and len(ops) == 2 and ops[0].type == A.ARM_OP_REG and REGMAP.get(ops[0].reg) == 15 \
            and ops[1].type == A.ARM_OP_REG and REGMAP.get(ops[1].reg) == 14:
        return True
    if n == 'pop' and any(o.type == A.ARM_OP_REG and o.reg == A.ARM_REG_PC for o in ops):
        return True
    if n in ('ldm', 'ldmia') and REGMAP.get(ops[0].reg) == 13 and ins.cs.writeback and \
            any(o.type == A.ARM_OP_REG and o.reg == A.ARM_REG_PC for o in ops[1:]):
        return True
    if n == 'ldr' and ops[0].type == A.ARM_OP_REG and ops[0].reg == A.ARM_REG_PC and ops[1].type == A.ARM_OP_MEM \
            and ops[1].mem.base == A.ARM_REG_SP and ins.cs.post_index:
        return True
    return False


def writes_pc(ins):
    ops = ins.ops
    n = ins.name
    if n in ('b', 'bx', 'bl', 'blx', 'cbz', 'cbnz', 'tbb', 'tbh'):
        return n not in ('bl', 'blx') or (n == 'blx' and False)
    if n in ('pop', 'ldm', 'ldmia', 'ldmib', 'ldmda', 'ldmdb'):
        return any(o.type == A.ARM_OP_REG and o.reg == A.ARM_REG_PC for o in ops)
    if len(ops) >= 1 and ops[0].type == A.ARM_OP_REG and ops[0].reg == A.ARM_REG_PC and \
            n not in ('str', 'strb', 'strh', 'push', 'stm', 'stmdb', 'cmp', 'cmn', 'tst', 'teq', 'mcr'):
        return True
    return False


class Func:
    def __init__(self, addr, thumb):
        self.addr = addr
        self.thumb = thumb
        self.insns = {}          # addr -> Ins
        self.labels = set()      # intra-function branch targets
        self.calls = set()       # (target_with_thumb_bit) direct calls
        self.tailcalls = set()
        self.switches = {}       # insn addr -> list of targets
        self.bad = set()         # addresses where decoding failed
        self.unresolved = set()  # indirect jumps we could not resolve
        self.const_calls = {}    # insn addr -> resolved target (with thumb bit) for blx/bx reg
        self.switch_unordered = set()  # switches whose target list is not index-ordered (from ghidra)
        self.fallthrough = {}    # last insn addr -> function (with thumb bit) we fall into

    @property
    def size(self):
        if not self.insns:
            return 0
        last = max(self.insns)
        return self.insns[last].next - self.addr


class CFGBuilder:
    def __init__(self, image, decoder, imports_by_stub, jumptables=None):
        self.im = image
        self.dec = decoder
        self.imports = imports_by_stub   # stub addr -> import dict
        self.jt = jumptables or {}       # insn addr -> targets (ghidra)
        self.strong = {}                 # addr(no thumb bit) -> thumb ; function starts used for tail calls

    def resolve_tb(self, f, ins, prev):
        """TBB/TBH table targets. prev: list of preceding Ins in the same block."""
        mem = ins.ops[0].mem
        idx = REGMAP.get(mem.index)
        if REGMAP.get(mem.base) != 15:
            return None
        cnt = self._bound(prev, idx)
        if cnt is None and ins.addr in self.jt:
            f.switch_unordered.add(ins.addr)
            return list(self.jt[ins.addr])
        if cnt is None and not prev:
            cnt = self._incoming_table_bound(f, ins.addr, idx)
        base = ins.addr + 4
        esz = 1 if ins.name == 'tbb' else 2
        tg = []
        limit = cnt if cnt is not None else 1024
        lo = 1 << 40
        for i in range(limit):
            if cnt is None and base + esz * i >= lo:
                break
            e = self.im.u8(base + i) if esz == 1 else self.im.u16(base + 2 * i)
            if e is None:
                return None
            t = base + 2 * e
            lo = min(lo, t)
            tg.append(t)
        return tg

    @staticmethod
    def _incoming_table_bound(f, addr, idx):
        """Recover a table bound when the range check branches to the table block."""
        bounds = []
        for branch in f.insns.values():
            if branch.name != 'b' or target_imm(branch) != addr:
                continue
            if branch.in_it or branch.cond not in (9, 13):  # BLS or BLE
                return None
            cmp = f.insns.get(branch.addr - 2)
            if cmp is None or cmp.next != branch.addr:
                cmp = f.insns.get(branch.addr - 4)
            if cmp is None or cmp.next != branch.addr or cmp.name != 'cmp' or cmp.in_it:
                return None
            lhs, rhs = cmp.ops
            if lhs.type != A.ARM_OP_REG or REGMAP.get(lhs.reg) != idx or rhs.type != A.ARM_OP_IMM:
                return None
            if not 0 <= rhs.imm < 1024:
                return None
            bounds.append(rhs.imm + 1)
        return max(bounds, default=None)

    @staticmethod
    def _bound(prev, idx):
        """number of table entries from a preceding cmp/b{hi,hs,gt,ge} on the index (through movs/subs)."""
        regs = {idx: 0}      # reg -> offset such that idx = reg - offset
        for p in reversed(prev[-16:]):
            nm = p.name
            ops = p.ops
            if nm == 'cmp' and len(ops) == 2 and ops[0].type == A.ARM_OP_REG and ops[1].type == A.ARM_OP_IMM:
                r = REGMAP.get(ops[0].reg)
                if r in regs:
                    return ops[1].imm + 1 - regs[r]
                continue
            if len(ops) >= 1 and ops[0].type == A.ARM_OP_REG and REGMAP.get(ops[0].reg) in regs:
                d = REGMAP.get(ops[0].reg)
                off = regs.pop(d)
                if nm in ('mov', 'movs') and len(ops) == 2 and ops[1].type == A.ARM_OP_REG and ops[1].shift.type == 0:
                    regs[REGMAP.get(ops[1].reg)] = off
                elif nm in ('add', 'sub') and len(ops) == 3 and ops[1].type == A.ARM_OP_REG and \
                        ops[2].type == A.ARM_OP_IMM:
                    k = ops[2].imm if nm == 'sub' else -ops[2].imm
                    regs[REGMAP.get(ops[1].reg)] = off + k
                if not regs:
                    return None
        return None

    def resolve_ldr_pc_table(self, f, ins, prev):
        """ARM/Thumb2: ldr pc, [pc, rX, lsl #2] preceded by cmp rX,#n (ldrls)"""
        mem = ins.ops[1].mem
        if REGMAP.get(mem.base) != 15 or mem.index == 0:
            return None
        idx = REGMAP.get(mem.index)
        n = self._bound(prev, idx)
        if n is None:
            if ins.addr in self.jt:
                f.switch_unordered.add(ins.addr)
                return list(self.jt[ins.addr])
            return None
        base = ins.pc & ~3
        return [self.im.u32(base + 4 * i) for i in range(n)]

    def build(self, addr, thumb):
        f = Func(addr, thumb)
        self.dec.trim_cache()
        work = [addr]
        seen_blocks = set()
        ct = ConstTracker(self.im)
        while work:
            a = work.pop()
            if a in seen_blocks:
                continue
            seen_blocks.add(a)
            ct.reset()
            prev = []
            while True:
                if prev:
                    if a != addr and a in self.strong:
                        # fell through into another known function: tail call
                        f.fallthrough[prev[-1].addr] = a | (1 if self.strong[a] else 0)
                        f.tailcalls.add(a | (1 if self.strong[a] else 0))
                        break
                    if a in f.insns:
                        f.labels.add(a)
                        break
                if a in f.insns:      # block start already decoded as part of another block
                    break
                ins = self.dec.decode(a, thumb)
                if ins is None:
                    f.bad.add(a)
                    break
                f.insns[a] = ins
                stop = self._classify(f, ins, prev, ct, work)
                ct.step(ins)
                prev.append(ins)
                if stop:
                    break
                a = ins.next
        self._validate_consts(f)
        return f

    def _validate_consts(self, f):
        """Re-run constant tracking with the final label set: a value is only known if it was set on the
        straight-line path since the last join point (label). Drops const_calls that cross a label."""
        if not f.const_calls:
            return
        ct = ConstTracker(self.im)
        prev = None
        good = {}
        for a in sorted(f.insns):
            ins = f.insns[a]
            if a in f.labels or a == f.addr or prev is None or prev.next != a or                     (prev.name in ('b', 'bx') and prev.cond == 14 and not prev.in_it) or prev.name in ('tbb', 'tbh'):
                ct.reset()
            if a in f.const_calls:
                r = ins.regop(0)
                v = ct.get(r)
                if v is not None and v == f.const_calls[a]:
                    good[a] = v
            ct.step(ins)
            prev = ins
        for a in list(f.const_calls):
            if a not in good:
                del f.const_calls[a]
                f.unresolved.add(a)

    def _intra_or_tail(self, f, t, thumb, work, cond):
        if t != f.addr and t in self.strong and self.strong[t] == thumb:
            f.tailcalls.add(t | (1 if thumb else 0))
            return
        if t == f.addr or self.im.is_text(t):
            f.labels.add(t)
            work.append(t)

    def _classify(self, f, ins, prev, ct, work):
        n = ins.name
        thumb = f.thumb
        cond = ins.cond
        if n in ('b',):
            t = target_imm(ins)
            self._intra_or_tail(f, t, thumb, work, cond)
            return cond == 14 and not ins.in_it
        if n in ('cbz', 'cbnz'):
            t = ins.ops[1].imm & 0xffffffff
            self._intra_or_tail(f, t, thumb, work, 14)
            return False
        if n == 'bl':
            t = target_imm(ins)
            f.calls.add(t | (1 if thumb else 0))
            return False
        if n == 'blx':
            if ins.ops[0].type == A.ARM_OP_IMM:
                t = target_imm(ins)
                f.calls.add(t | (0 if thumb else 1))   # switches mode
            else:
                r = ins.regop(0)
                v = ct.get(r)
                if v is not None and self.im.is_text(v & ~1):
                    f.calls.add(v)
                    f.const_calls[ins.addr] = v
            return False
        if n == 'bx':
            if is_return_like(ins):
                return cond == 14 and not ins.in_it
            r = ins.regop(0)
            v = ct.get(r)
            if v is not None and self.im.is_text(v & ~1):
                f.tailcalls.add(v)
                f.const_calls[ins.addr] = v
            else:
                f.unresolved.add(ins.addr)
            return cond == 14 and not ins.in_it
        if n in ('tbb', 'tbh'):
            tg = self.resolve_tb(f, ins, prev)
            if tg is None:
                f.unresolved.add(ins.addr)
            else:
                f.switches[ins.addr] = tg
                for t in tg:
                    f.labels.add(t)
                    work.append(t)
            return True
        if n in ('udf', 'bkpt') or (n == 'svc'):
            return cond == 14 and not ins.in_it
        if writes_pc(ins):
            if is_return_like(ins):
                return cond == 14 and not ins.in_it
            if n == 'ldr' and ins.ops[1].type == A.ARM_OP_MEM and REGMAP.get(ins.ops[1].mem.base) == 15 and \
                    ins.ops[1].mem.index != 0:
                tg = self.resolve_ldr_pc_table(f, ins, prev)
                if tg:
                    f.switches[ins.addr] = tg
                    for t in tg:
                        tt = t & ~1
                        f.labels.add(tt)
                        work.append(tt)
                    return cond == 14 and not ins.in_it
            if ins.addr in self.jt:
                tg = self.jt[ins.addr]
                f.switch_unordered.add(ins.addr)
                f.switches[ins.addr] = tg
                for t in tg:
                    f.labels.add(t & ~1)
                    work.append(t & ~1)
                return cond == 14 and not ins.in_it
            f.unresolved.add(ins.addr)
            return cond == 14 and not ins.in_it
        return False
