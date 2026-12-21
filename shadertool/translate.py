"""GXP (USSE) -> GLSL 450 translator (own implementation).

Entry point: translate(gxp_bytes) -> (glsl_source, reflection_dict)
"""
import struct, math
import gxp as G
import usse_isa
from usse import *
import consts


class Unsupported(Exception):
    pass


# value = (expr, kind, n); kind in 'f','i','u','b'
def gtype(kind, n):
    if kind == 'f': return 'float' if n == 1 else f'vec{n}'
    if kind == 'i': return 'int' if n == 1 else f'ivec{n}'
    if kind == 'u': return 'uint' if n == 1 else f'uvec{n}'
    if kind == 'b': return 'bool' if n == 1 else f'bvec{n}'


def kind_of(t):
    if t in FLOATS: return 'f'
    if t in SIGNED: return 'i'
    return 'u'


def popcount(m): return bin(m).count('1')


def bits(m): return [i for i in range(4) if m & (1 << i)]


class Ctx:
    """per-program-phase translation context"""
    pass


PRED_EXT = {0: None, 1: ('P', 0, False), 2: ('P', 1, False), 3: ('P', 2, False), 4: ('P', 3, False),
            5: ('P', 0, True), 6: ('P', 1, True), 7: 'PN'}
PRED_VEC = {0: None, 1: ('P', 0, False), 2: ('P', 1, False), 3: ('P', 2, False), 4: ('P', 0, True), 5: ('P', 1, True),
            6: ('P', 2, True), 7: 'PN'}
PRED_SHORT = {0: None, 1: ('P', 0, False), 2: ('P', 1, False), 3: ('P', 0, True)}


class T:
    def __init__(self, g: G.Gxp, secondary=False):
        self.g = g
        self.second = secondary
        self.lines = []
        self.ind = 1
        self.ntmp = 0
        self.used = {TEMP: set(), PRIMATTR: set(), OUTPUT: set(), SECATTR: set(), FPINTERNAL: set()}
        self.uses_pred = set()
        self.need = set()      # helper function names needed
        self.repeat_increase = [[j for j in range(17)] for _ in range(4)]
        self.repeat_mult = [2, 2, 2, 2]
        self.discard = False
        self.sampler_uses = {}  # (index) -> (dim, is_cube)
        self.ub_used = set()
        self.notes = set()
        self.pc = 0
        self.read_out = False
        self.trace = []
        self.rwlog = []

    # ---------- emit helpers
    def emit(self, s):
        self.lines.append('    ' * self.ind + s)

    def tmp(self, kind, n, expr):
        name = f'v{self.ntmp}'; self.ntmp += 1
        self.emit(f'{gtype(kind, n)} {name} = {expr};')
        return name

    def W(self, bank, idx, write=False):
        self.used[bank].add(idx)
        self.rwlog.append(('W' if write else 'R', bank, idx, self.second))
        return f'{BANK_NAME[bank]}{idx}'

    # ---------- value helpers
    def vec(self, kind, comps):
        n = len(comps)
        if n == 1: return (comps[0], kind, 1)
        return (f'{gtype(kind, n)}({", ".join(comps)})', kind, n)

    def comp(self, val, i):
        e, k, n = val
        if n == 1: return e
        # e may be a complex expression; make sure it's parenthesised/ident
        if not e.replace('_', '').isalnum():
            e = f'({e})'
        return f'{e}.{"xyzw"[i]}'

    def comps(self, val):
        return [self.comp(val, i) for i in range(val[2])]

    def to_kind(self, val, kind):
        e, k, n = val
        if k == kind: return val
        if k == 'b':
            raise Unsupported('bool convert')
        if kind == 'f':
            if k == 'i': return (f'{gtype("f", n)}({e})', 'f', n)
            return (f'{gtype("f", n)}({e})', 'f', n)
        if kind == 'u':
            return (f'{gtype("u", n)}({e})', 'u', n)
        if kind == 'i':
            return (f'{gtype("i", n)}({e})', 'i', n)

    def bitcast_u(self, val):
        e, k, n = val
        if k == 'u': return val
        if k == 'f': return (f'floatBitsToUint({e})', 'u', n)
        if k == 'i': return (f'uvec{n}({e})' if n > 1 else f'uint({e})', 'u', n)
        raise Unsupported('bitcast')

    # ---------- element access
    def elem(self, bank, w0, c, typ, bias=0):
        """expression for component c of a register at word w0 (typed). returns (expr, kind)"""
        per = per_word(typ)
        word = w0 + c // per
        sub = c % per
        W = self.W(bank, word)
        if typ == F32: return f'uintBitsToFloat({W})', 'f'
        if typ == U32 or typ == I32:
            return (W, 'u') if typ == U32 else (f'int({W})', 'i')
        if typ == F16:
            return f'unpackHalf2x16({W}).{"xy"[sub]}', 'f'
        if typ in (U8, O8):
            return (f'(({W} >> {8*sub}u) & 0xFFu)' if sub else f'({W} & 0xFFu)'), 'u'
        if typ == I8:
            return f'bitfieldExtract(int({W}), {8*sub}, 8)', 'i'
        if typ == U16:
            return (f'(({W} >> {16*sub}u) & 0xFFFFu)' if sub else f'({W} & 0xFFFFu)'), 'u'
        if typ == I16:
            return f'bitfieldExtract(int({W}), {16*sub}, 16)', 'i'
        if typ == C10:
            return f'max(float(bitfieldExtract(int({W}), {10*sub}, 10)) / 255.0, -2.0)', 'f'
        raise Unsupported(f'elem type {typ}')

    def const_for(self, ch, typ):
        k = kind_of(typ)
        v = {C0: 0.0, C1: 1.0, C2: 2.0, CH: 0.5}[ch]
        if k == 'f': return f32c(v), 'f'
        if k == 'i': return str(int(v)), 'i'
        return f'{int(v)}u', 'u'

    def modifiers(self, val, op):
        e, k, n = val
        if op.abs and k != 'u':
            e = f'abs({e})'
        if op.neg:
            if k == 'u': e = f'(0u - {e})'
            else: e = f'(-{e})'
        return (e, k, n)

    def load(self, op, mask, shift=0):
        """returns value (expr,kind,n) with popcount(mask) comps"""
        idxs = bits(mask)
        n = len(idxs)
        typ = op.type
        bank = op.bank
        self.trace.append(('L', BANK_NAME[bank] if bank is not None else '?', op.num + (shift if bank != FPINTERNAL else shift), op.swz, op.type, mask))
        if bank == FPCONSTANT:
            return self.modifiers(self._load_fpconst(op, idxs), op)
        if bank in (IMMEDIATE, GLOBAL, SPECIAL):
            k = kind_of(typ)
            comps = []
            for i in idxs:
                ch = op.swz[i]
                if ch >= C0 and ch <= CH: comps.append(self.const_for(ch, typ)[0])
                else:
                    imm = op.num if bank == IMMEDIATE else 0
                    comps.append(f32c(float(imm)) if k == 'f' else (str(imm) if k == 'i' else f'{imm}u'))
            return self.modifiers(self.vec(k, comps), op)
        if bank == PREDICATE:
            self.uses_pred.add(op.num)
            return (f'pr{op.num}', 'b', 1)
        if bank == INDEX:
            self.need.add('idx')
            return (f'IDX{op.num - 1}', 'i', 1)
        if bank in (INDEXED1, INDEXED2):
            raise Unsupported('indexed bank')
        base = op.num + shift
        if bank == FPINTERNAL:
            if typ == F16: typ = F32
            elif typ in (I16, I8): typ = I32
            elif typ in (U16, U8): typ = U32
            base = (op.num << 2) + (shift << 2)
        k = kind_of(typ)
        comps = []
        for i in idxs:
            ch = op.swz[i]
            if ch >= C0 and ch <= CH:
                comps.append(self.const_for(ch, typ)[0])
            elif ch == CUNDEF:
                comps.append(self.const_for(C0, typ)[0])
            else:
                e, kk = self.elem(bank, base, ch, typ)
                comps.append(e)
        val = self.vec(k, comps)
        val = self.modifiers(val, op)
        if bank == OUTPUT: self.read_out = True
        return self.bind(val)

    def bind(self, val):
        import re
        e, k, n = val
        if n > 1 and re.search(r'[A-Za-z_]\w*\d|[a-zA-Z]\w*\(', e):
            return (self.tmp(k, n, e), k, n)
        return val

    def _load_fpconst(self, op, idxs):
        typ = op.type
        comps = []
        k = kind_of(typ)
        def mk(v):
            if k == 'f': return f32c(v)
            if k == 'i': return str(int(v))
            return f'{int(v)}u'
        for i in idxs:
            ch = op.swz[i]
            if C0 <= ch <= CH:
                comps.append(self.const_for(ch, typ)[0]); continue
            if typ in (F32, U32, I32):
                tab = consts.F32_CONSTANT_TABLE_BANK_1_RAW if ch == 1 else consts.F32_CONSTANT_TABLE_BANK_0_RAW
                raw = tab[op.num]
                if k == 'f': comps.append(f32c(struct.unpack('<f', struct.pack('<I', raw))[0]))
                elif k == 'i': comps.append(str(struct.unpack('<i', struct.pack('<I', raw))[0]))
                else: comps.append(f'{raw}u')
            else:
                tab = (consts.F16_CONSTANT_TABLE_BANK0, consts.F16_CONSTANT_TABLE_BANK1, consts.F16_CONSTANT_TABLE_BANK2,
                       consts.F16_CONSTANT_TABLE_BANK3)[ch]
                v = tab[op.num]
                comps.append(f32c(v))
        return self.vec('f' if k == 'f' else k, comps)

    # ---------- store
    def store(self, dest, val, mask, off=0, *, preserve_half_subnormals=False):
        typ = dest.type
        bank = dest.bank
        self.trace.append(('S', BANK_NAME[bank], dest.num + off, None, dest.type, mask))
        e, k, n = val
        if bank == PREDICATE:
            self.uses_pred.add(dest.num)
            self.emit(f'pr{dest.num} = {e};')
            return
        if bank == INDEX:
            self.need.add('idx')
            ee = e if k == 'i' else (f'int({e})' if k == 'u' else f'floatBitsToInt({e})')
            if typ in (U8, I8): ee = f'({ee} & 0xFF)'
            elif typ in (U16, I16): ee = f'({ee} & 0xFFFF)'
            self.emit(f'IDX{dest.num - 1} = {ee};')
            return
        if bank in (SPECIAL, GLOBAL, IMMEDIATE, FPCONSTANT):
            return
        if bank in (INDEXED1, INDEXED2):
            raise Unsupported('indexed store')
        idxs = bits(mask)
        if not idxs: return
        # source scalar list
        scal = self.comps(val)
        def src(j):
            return scal[min(j, len(scal) - 1)]
        base = dest.num + off
        if bank == FPINTERNAL:
            base = (dest.num << 2) + (off << 2)
            if typ in (F16, C10): typ = F32
            elif typ in SIGNED: typ = I32
            elif typ in UNSIGNED: typ = U32
        if typ in (F32, U32, I32):
            for j, i in enumerate(idxs):
                W = self.W(bank, base + i, True)
                s = src(j)
                if typ == F32:
                    s = s if k == 'f' else None
                    if s is None:
                        # int source to float storage -> bit pattern
                        raise Unsupported('int->F32 store')
                    self.emit(f'{W} = floatBitsToUint({s});')
                elif k == 'f':
                    raise Unsupported('float->int32 store')
                elif k == 'i':
                    self.emit(f'{W} = uint({src(j)});')
                else:
                    self.emit(f'{W} = {src(j)};')
            return
        per = per_word(typ)
        groups = {}
        for j, i in enumerate(idxs):
            groups.setdefault(i // per, []).append((i % per, src(j)))
        for g, items in sorted(groups.items()):
            W = self.W(bank, base + g, True)
            full = len(items) == per
            if typ == F16:
                if k != 'f': raise Unsupported('int->F16 store')
                d = dict(items)
                pack = 'packHalf2x16'
                if preserve_half_subnormals:
                    self.need.add('vpck_pack_half')
                    pack = 'vpckPackHalf'
                if full:
                    self.emit(f'{W} = {pack}(vec2({d[0]}, {d[1]}));')
                elif 0 in d:
                    self.emit(f'{W} = ({W} & 0xFFFF0000u) | ({pack}(vec2({d[0]}, 0.0)) & 0xFFFFu);')
                else:
                    self.emit(f'{W} = ({W} & 0xFFFFu) | ({pack}(vec2(0.0, {d[1]})) & 0xFFFF0000u);')
            elif typ == C10:
                d = dict(items)
                parts = []
                m = 0
                for sub, s in items:
                    parts.append(f'((uint(int(round(clamp({s}, -2.0, 2.0) * 255.0))) & 0x3FFu) << {10*sub}u)')
                    m |= 0x3FF << (10 * sub)
                keep = f'({W} & {(~m) & 0xFFFFFFFF}u)' if not full else '0u'
                self.emit(f'{W} = {keep} | {" | ".join(parts)};')
            else:
                bitsz = 8 * SIZE[typ]
                mk = (1 << bitsz) - 1
                parts = []
                m = 0
                for sub, s in items:
                    if k == 'f': raise Unsupported('float->int sub-word store')
                    sv = s if k == 'u' else f'uint({s})'
                    parts.append(f'(({sv} & {mk:#x}u) << {bitsz*sub}u)')
                    m |= mk << (bitsz * sub)
                keep = f'({W} & {(~m) & 0xFFFFFFFF}u)' if not full else '0u'
                self.emit(f'{W} = {keep} | {" | ".join(parts)};')

    # ---------- predicates
    def pred_cond(self, p):
        if p is None: return None
        if p == 'PN': raise Unsupported('PN predicate')
        _, n, neg = p
        self.uses_pred.add(n)
        return f'{"!" if neg else ""}pr{n}'

    # ---------- repeat offset (same scheme as hardware repeat semantics)
    def rep_off(self, op, rindex, mode, bank):
        # mode: 0 external, 1 internal, 2 both, 3 slmsi
        if mode in (1, 2):
            if bank == FPINTERNAL: return rindex
        if op.gpi: return 0
        if mode == 2:
            return rindex if bank == FPINTERNAL else rindex * 4
        if mode == 0 and bank != FPINTERNAL:
            return rindex * 4
        if mode == 3:
            inc = self.repeat_increase[op.index][rindex]
            if (TEMP <= bank <= SECATTR) or bank in (PREDICATE, INDEXED1, INDEXED2):
                inc *= self.repeat_mult[op.index]
            return inc
        return 0


from handlers import install  # noqa: E402
install(T)
