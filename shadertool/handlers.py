"""Per-instruction USSE -> GLSL handlers (installed as methods on translate.T)."""
from usse import *
import usse
import consts

DTYPE_ENUM = [I8, I16, I32, C10, F16, F32, U8, U16, U32, O8]
SRC0_SW = [(CX,)*4, (CY,)*4, (CZ,)*4, (CW,)*4, (CX, CY, CZ, CW), (CY, CZ, CX, CW), (CX, CY, CW, CW), (CZ, CW, CX, CY)]
SRC1_SW = [(CX,)*4, (CY,)*4, (CZ,)*4, (CW,)*4, (CX, CY, CZ, CW), (CX, CY, CY, CZ), (CY, CY, CW, CW), (CW, CY, CZ, CW)]
SRC2_SW = [(CX,)*4, (CY,)*4, (CZ,)*4, (CW,)*4, (CX, CY, CZ, CW), (CX, CZ, CW, CW), (CX, CX, CY, CZ), (CX, CY, CZ, CZ)]
SW3 = [CX, CY, CZ, CW, C0, C1, C2, CH, CUNDEF]


def popcount(m): return bin(m).count('1')


def bits(m): return [i for i in range(4) if m & (1 << i)]


def is_default(sw, n):
    return all(sw[i] == i for i in range(n))


def install(T):
    from translate import Unsupported, gtype, kind_of

    # ------------------------------------------------------------ conversions
    NORM = {U8: 255.0, I8: 127.0, C10: 255.0, U16: 65535.0, I16: 32767.0, U32: 4294967295.0, I32: 2147483647.0}

    def to_float_norm(self, val, typ, normal):
        e, k, n = val
        if k == 'f': return val
        out = f'{gtype("f", n)}({e})'
        if normal:
            out = f'({out} / {NORM[typ]})'
            if k == 'i':
                lo = -2.0 if typ == C10 else -1.0
                out = f'max({out}, {lo})'
        return (out, 'f', n)

    def to_int_norm(self, val, typ, normal):
        e, k, n = val
        if k != 'f': return val
        uns = typ in UNSIGNED
        if normal:
            fx = typ == C10
            lo = 0.0 if uns else (-2.0 if fx else -1.0)
            hi = 2.0 if fx else 1.0
            e = f'round(clamp({e}, {lo}, {hi}) * {NORM[typ]})'
        kk = 'u' if uns else 'i'
        return (f'{gtype(kk, n)}({e})', kk, n)

    T.to_float_norm = to_float_norm
    T.to_int_norm = to_int_norm

    def combine(self, vals_ab, swz, mask):
        """finalize(first, second, swizzle, 0, mask): pick comps from concatenation of two vals"""
        a, b = vals_ab
        ca, cb = self.comps(a), self.comps(b)
        allc = ca + cb
        out = []
        for i in bits(mask):
            ch = swz[i]
            if ch >= C0: out.append(self.const_for(ch, F32)[0])
            else: out.append(allc[ch])
        return self.vec(a[1], out)

    T.combine = combine

    # ------------------------------------------------------------ dispatch
    def get_pred(self, name, f):
        from translate import PRED_EXT, PRED_VEC, PRED_SHORT
        p = f.get('pred', 0)
        if name in ('v32nmad', 'v16nmad', 'vmad', 'vdp'): return PRED_VEC[p]
        if name in ('i32mad', 'depthf'): return PRED_SHORT[p]
        if name == 'kill': return {0: None, 1: ('P', 0, True), 2: ('P', 1, True), 3: ('P', 0, False)}[p]
        return PRED_EXT[p]

    def do_inst(self, w):
        name, f = usse_isa.decode(w)
        if name is None: raise Unsupported(f'undecodable {w:016x}')
        h = getattr(self, 'i_' + name, None)
        if h is None: raise Unsupported(f'no handler {name}')
        cond = self.pred_cond(self.get_pred(name, f))
        self.opname = name
        if cond:
            self.emit(f'if ({cond}) {{')
            self.ind += 1
        try:
            h(f)
        finally:
            if cond:
                self.ind -= 1
                self.emit('}')

    import usse_isa
    T.get_pred = get_pred
    T.do_inst = do_inst

    # ------------------------------------------------------------ helpers
    def fma_val(self, a, b, c):
        # a,b,c same kind float
        n = a[2]
        return (f'fma({a[0]}, {b[0]}, {c[0]})', 'f', n)

    T.fma_val = fma_val

    def rep_all(self, inst_ops, count, mode):
        return [[self.rep_off(op, r, mode, op.bank) for op in inst_ops] for r in range(count + 1)]

    T.rep_all = rep_all

    # ------------------------------------------------------------ VMAD2
    def i_vmad2(self, f):
        dt = F16 if f['dat_fmt'] else F32
        sec = self.second
        dest = dec_dest(f['dest_n'], f['dest_bank'], 0, True, 7, sec)
        s0 = dec_src0(f['src0_n'], f['src0_bank'], 0, True, 7, sec)
        s1 = dec_src12(f['src1_n'], f['src1_bank'], f['src1_bank_ext'], True, 7, sec, index=1)
        s2 = dec_src12(f['src2_n'], f['src2_bank'], f['src2_bank_ext'], True, 7, sec, index=2)
        mask = write_mask(dest.bank, f['dest_mask'], f['dat_fmt'])
        for o in (dest, s0, s1, s2): o.type = dt
        s0.swz = SRC0_SW[f['src0_swiz_bits01'] | (f['src0_swiz_bits2'] << 2)]
        s1.swz = SRC1_SW[f['src1_swiz_bits01'] | (f['src1_swiz_bit2'] << 2)]
        s2.swz = SRC2_SW[f['src2_swiz']]
        s0.abs = bool(f['src0_abs'])
        modifier(f['src1_mod'], s1); modifier(f['src2_mod'], s2)
        a = self.load(s0, mask); b = self.load(s1, mask); c = self.load(s2, mask)
        self.store(dest, self.fma_val(a, b, c), mask)

    T.i_vmad2 = i_vmad2

    # ------------------------------------------------------------ VMAD (gpi)
    def i_vmad(self, f):
        sec = self.second
        typ = 1 if f['opcode2'] == 0 else 2
        src1 = dec_src12(f['src1_n'], f['src1_bank'], f['src1_bank_ext'], True, 7, sec, index=1)
        dest = dec_dest(f['dest_n'], f['dest_bank'], f['dest_use_bank_ext'], True, 7, sec)
        s0 = Op(0); s0.bank = FPINTERNAL; s0.gpi = True; s0.num = f['gpi0_n']
        s2 = Op(2); s2.bank = FPINTERNAL; s2.gpi = True; s2.num = f['gpi1_n']
        if typ == 1:
            dest.swz = (CX, CY, CZ, CX)
        src1.swz = vec34_swizzle(f['src1_swiz'], f['src1_swiz_ext'], typ)
        s0.swz = vec34_swizzle(f['gpi0_swiz'], f['gpi0_swiz_ext'], typ)
        s2.swz = vec34_swizzle(f['gpi1_swiz'], f['gpi1_swiz_ext'], typ)
        src1.abs = bool(f['src1_abs']); src1.neg = bool(f['src1_neg'])
        s0.abs = bool(f['gpi0_abs']); s0.neg = bool(f['gpi0_neg'])
        s2.abs = bool(f['gpi1_abs']); s2.neg = bool(f['gpi1_neg'])
        self.repeat_mult = [2, 2, 2, 4]
        mask = f['write_mask']
        for r in range(f['repeat_count'] + 1):
            mode = f['repeat_mode']
            o0, o1, o2, od = [self.rep_off(o, r, mode, o.bank) for o in (s0, src1, s2, dest)]
            a = self.load(s0, mask, o0); b = self.load(src1, mask, o1); c = self.load(s2, mask, o2)
            self.store(dest, self.fma_val(a, b, c), mask, od)
        self.repeat_mult = [2, 2, 2, 2]

    T.i_vmad = i_vmad

    # ------------------------------------------------------------ VDP
    def i_vdp(self, f):
        sec = self.second
        typ = 1 if f['opcode2'] == 0 else 2
        src1 = dec_src12(f['src1_n'], f['src1_bank'], f['src1_bank_ext'], True, 7, sec, index=1)
        dest = dec_dest(f['dest_n'], f['dest_bank'], f['dest_use_bank_ext'], True, 7, sec)
        s2 = Op(2); s2.bank = FPINTERNAL; s2.gpi = True; s2.num = f['gpi0_n']
        s2.swz = vec34_swizzle(f['gpi0_swiz'], 0, typ)
        src1.swz = tuple(SW3[f[k]] for k in ('src1_swiz_x', 'src1_swiz_y', 'src1_swiz_z', 'src1_swiz_w'))
        src1.neg = bool(f['src1_neg']); src1.abs = bool(f['src1_abs'])
        s2.abs = bool(f['gpi0_abs'])
        wm = f['write_mask']
        smask = 0b0111 if typ == 1 else 0b1111
        for r in range(f['repeat_count'] + 1):
            mode = f['repeat_mode']
            o1, o2 = self.rep_off(src1, r, mode, src1.bank), self.rep_off(s2, r, mode, s2.bank)
            a = self.load(src1, smask, o1); b = self.load(s2, smask, o2)
            d = (f'dot({a[0]}, {b[0]})', 'f', 1)
            n = popcount(wm)
            v = self.vec('f', [self.tmp('f', 1, d[0])] * n) if n > 1 else d
            self.store(dest, v, wm, 0)
            wm = ((wm << 1) | (wm >> 3)) & 15

    T.i_vdp = i_vdp

    # ------------------------------------------------------------ V32NMAD / V16NMAD
    OPS32 = ['VMUL', 'VADD', 'VFRC', 'VDSX', 'VDSY', 'VMIN', 'VMAX', 'VDP']

    def alu_op(self, opname, s1, s2, mask, smask, same=False):
        """returns value for float ALU op. s1,s2 are Op's with types set"""
        a = self.load(s1, smask)
        if opname in ('VDSX', 'VDSY'):
            return (f'{"dFdx" if opname == "VDSX" else "dFdy"}({a[0]})', 'f', a[2])
        b = self.load(s2, smask)
        n = a[2]
        if opname == 'VADD': return (f'({a[0]} + {b[0]})', 'f', n)
        if opname == 'VSUB': return (f'({a[0]} - {b[0]})', 'f', n)
        if opname == 'VMUL': return (f'({a[0]} * {b[0]})', 'f', n)
        if opname == 'VMIN': return (f'min({a[0]}, {b[0]})', 'f', n)
        if opname == 'VMAX': return (f'max({a[0]}, {b[0]})', 'f', n)
        if opname == 'VFRC':
            if s1.bank == s2.bank and s1.num == s2.num and all((s1.swz[i] == s2.swz[i]) for i in bits(smask)):
                return (f'fract({a[0]})', 'f', n)
            return (f'({a[0]} - floor({b[0]}))', 'f', n)
        if opname == 'VDP':
            d = f'dot({a[0]}, {b[0]})' if n > 1 else f'({a[0]} * {b[0]})'
            return (d, 'f', 1)
        raise Unsupported(f'alu op {opname}')

    T.alu_op = alu_op

    def nmad(self, f, is32):
        sec = self.second
        opn = OPS32[f['op2']]
        dest = dec_dest(f['dest_n'], f['dest_bank_sel'], f['dest_bank_ext'], True, 7, sec)
        s1 = dec_src12(f['src1_n'], f['src1_bank_sel'], f['src1_bank_ext'], True, 7, sec, index=1)
        modifier(f['src1_mod'], s1)
        s2 = dec_src12(f['src2_n'], f['src2_bank_sel'], f['src2_bank_ext'], True, 7, sec, index=2)
        if f['src2_mod'] == 1: s2.abs = True
        t = F32 if is32 else F16
        dest.type = s1.type = s2.type = t
        enc = f['src1_swiz_0_6'] | (f['src1_swiz_7_8'] << 7) | (f['src1_swiz_9'] << 9) | (f['src1_swiz_10_11'] << 10)
        s1.swz = swizzle4_from_enc(enc)
        s2.swz = vec34_swizzle(f['src2_swiz'], False, 2)
        mask = f['dest_mask']
        smask = 0b1111 if opn == 'VDP' else mask
        val = self.alu_op(opn, s1, s2, mask, smask)
        if val[2] == 1 and popcount(mask) > 1:
            tv = self.tmp('f', 1, val[0])
            val = self.vec('f', [tv] * popcount(mask))
        self.store(dest, val, mask)

    T.i_v32nmad = lambda self, f: nmad(self, f, True)
    T.i_v16nmad = lambda self, f: nmad(self, f, False)

    # ------------------------------------------------------------ VCOMP (rcp/rsq/log/exp)
    def i_vcomp(self, f):
        sec = self.second
        dest = dec_dest(f['dest_n'], f['dest_bank'], f['dest_bank_ext'], True, 8, sec)
        s1 = dec_src12(f['src1_n'], f['src1_bank'], f['src1_bank_ext'], True, 8, sec, index=1)
        modifier(f['src1_mod'], s1)
        tt = [F32, F16, C10, None]
        if tt[f['src_type']] is None or tt[f['dest_type']] is None: raise Unsupported('vcomp type')
        s1.type = tt[f['src_type']]; dest.type = tt[f['dest_type']]
        smask = 1 << f['src_comp']
        wm = f['write_mask']
        ncomp = wm.bit_length()
        opn = ['VRCP', 'VRSQ', 'VLOG', 'VEXP'][f['op2']]
        for r in range(f['repeat_count'] + 1):
            o1 = self.rep_off(s1, r, 3, s1.bank); od = self.rep_off(dest, r, 3, dest.bank)
            a = self.load(s1, smask, o1)
            if opn == 'VRCP': e = f'(1.0 / {a[0]})'
            elif opn == 'VRSQ': e = f'inversesqrt({a[0]})'
            elif opn == 'VLOG': e = f'log2({a[0]})'
            else:
                x = self.tmp('f', 1, a[0])
                e = f'(isnan({x}) ? 1.0 : exp2({x}))'
            v = self.tmp('f', 1, e)
            val = self.vec('f', [v] * ncomp) if ncomp > 1 else (v, 'f', 1)
            self.store(dest, val, wm, od)

    T.i_vcomp = i_vcomp

    # ------------------------------------------------------------ VMOV
    def i_vmov(self, f):
        sec = self.second
        mdt = DTYPE_ENUM[f['move_data_type']]
        mt = f['move_type']
        if mt == 3: raise Unsupported('vmov type 3')
        cond = mt != 0
        u8cond = mt == 2
        dbl = mdt in (C10, F16, F32)
        bits_ = 7 if dbl else 6
        dest = dec_dest(f['dest_n'], f['dest_bank_sel'], f['dest_bank_ext'], dbl, bits_, sec)
        s1 = dec_src12(f['src1_n'], f['src1_bank_sel'], f['src1_bank_ext'], dbl, bits_, sec, index=1)
        dm = f['dest_mask']
        if mdt in (F16, F32): dm = write_mask(dest.bank, dm, mdt == F16)
        elif not dbl: dm = 1
        s1.swz = vec34_swizzle(f['src0_swiz'], False, 2) if dbl else SW_DEF
        s1.type = mdt; dest.type = mdt
        test_t = U8 if u8cond else mdt
        s0 = s2 = None
        if cond:
            cm = (f['test_bit_2'] << 1) | f['test_bit_1']
            s0 = dec_src0(f['src0_n'], f['src0_bank_sel'], f['end_or_src0_bank_ext'], dbl, bits_, sec)
            s0.type = test_t
            s2 = dec_src12(f['src2_n'], f['src2_bank_sel'], f['src2_bank_ext'], dbl, bits_, sec, index=2)
            s2.type = mdt
            if f['src0_comp_sel']: s0.swz = s1.swz
            s2.swz = s1.swz
        for o in (dest, s1, s0, s2):
            if o is not None and o.bank == SPECIAL: raise Unsupported('special regs in vmov')
        self.repeat_mult = [2] * 4 if mdt in (F16, F32) else [1] * 4
        for r in range(f['repeat_count'] + 1):
            o1 = self.rep_off(s1, r, 3, s1.bank); od = self.rep_off(dest, r, 3, dest.bank)
            a = self.load(s1, dm, o1)
            if cond:
                o0 = self.rep_off(s0, r, 3, s0.bank); o2 = self.rep_off(s2, r, 3, s2.bank)
                t = self.load(s0, dm, o0)
                b = self.load(s2, dm, o2)
                n = b[2]
                kk = t[1]
                zero = '0.0' if kk == 'f' else ('0' if kk == 'i' else '0u')
                op = {2: '<', 3: '<=', 1: '!=', 0: '=='}[cm]
                if n == 1:
                    c = f'({t[0]} {op} {zero})'
                    res = (f'({c} ? {a[0]} : {b[0]})', a[1], 1)
                else:
                    fn = {'<': 'lessThan', '<=': 'lessThanEqual', '!=': 'notEqual', '==': 'equal'}[op]
                    z = f'{gtype(kk, n)}({zero})'
                    c = f'{fn}({t[0]}, {z})'
                    res = (f'mix({b[0]}, {a[0]}, {c})', a[1], n)
            else:
                res = a
            self.store(dest, res, dm, od)
        self.repeat_mult = [2] * 4

    T.i_vmov = i_vmov

    # ------------------------------------------------------------ VPCK
    PCK = [U8, I8, O8, U16, I16, F16, F32, C10]

    def i_vpck(self, f):
        sec = self.second
        dt = PCK[f['dest_fmt']]; st = PCK[f['src_fmt']]
        dest = dec_dest(f['dest_n'], f['dest_bank_sel'], f['dest_bank_ext'], False, 7, sec)
        s1n = f['src1_n']
        sdbl = True
        if not is_float(st):
            s1n = f['comp0_sel_bit1'] | (s1n << 1); sdbl = False
        s1 = dec_src12(s1n, f['src1_bank_sel'], f['src1_bank_ext'], sdbl, 7, sec, index=1)
        s2 = dec_src12(f['src2_n'], f['src2_bank_sel'], f['src2_bank_ext'], True, 7, sec, index=2)
        dest.type = dt; s1.type = st
        if SPECIAL in (dest.bank, s1.bank, s2.bank): raise Unsupported('special in vpck')
        c0 = f['comp_sel_0_bit0']
        if st == F32: c0 |= (f['comp0_sel_bit1'] & 1) << 1
        else: c0 |= (f['src2_n'] & 1) << 1
        s1.swz = (c0, f['comp_sel_1'], f['comp_sel_2'], f['comp_sel_3'])
        scale = f['scale']
        dm = f['dest_mask']
        no_cycle = (is_float(st) and is_float(dt)) or (scale and (st == U8 or dt == U8))
        use_s2 = False
        if st == F32 and s2.bank != IMMEDIATE:
            same = s1.num == s2.num and s1.bank == s2.bank
            contig = dm in (1, 3, 7, 15)
            if (not is_default(s1.swz, popcount(dm))) or (not same) or (not contig):
                use_s2 = True
        if not no_cycle:
            tmp = s1.swz
            sw = list(tmp)
            check2 = st == U8 or dt == U8
            taken = 0
            for i in range(4):
                if dm & (1 << i):
                    if check2 and dm == 15: sw[i] = tmp[i % 2]
                    else:
                        sw[i] = tmp[taken]; taken += 1
            s1.swz = tuple(sw)
        self.repeat_mult = [1, 2, 2, 1] if is_float(st) else [1, 1, 1, 1]
        for r in range(f['repeat_count'] + 1):
            o1 = self.rep_off(s1, r, 3, s1.bank); o2 = self.rep_off(s2, r, 3, s2.bank); od = self.rep_off(dest, r, 3, dest.bank)
            if use_s2:
                a = s1.copy(); a.swz = SW_DEF
                b = s2.copy(); b.swz = SW_DEF
                cl = []
                for i in bits(dm):
                    ch = s1.swz[i]
                    if ch >= C0: cl.append(self.const_for(ch, F32)[0])
                    elif ch < 2: cl.append(self.load(a, 1 << ch, o1)[0])
                    else: cl.append(self.load(b, 1 << (ch - 2), o2)[0])
                src = self.vec('f', cl)
            else:
                src = self.load(s1, dm, o1)
            if is_float(dt) and not is_float(st):
                src = self.to_float_norm(src, st, scale)
            elif (not is_float(dt)) and is_float(st):
                src = self.to_int_norm(src, dt, scale)
            self.store(dest, src, dm, od, preserve_half_subnormals=True)
        self.repeat_mult = [2] * 4

    T.i_vpck = i_vpck

    # ------------------------------------------------------------ VBW (bitwise)
    def i_vbw(self, f):
        sec = self.second
        op1 = f['op1']
        opn = {2: 'OR' if f['op2'] else 'AND', 3: 'XOR', 4: 'ROL' if f['op2'] else 'SHL', 5: 'ASR' if f['op2'] else 'SHR'}.get(op1)
        if opn is None: raise Unsupported('vbw op')
        s1 = dec_src12(f['src1_n'], f['src1_bank'], f['src1_ext'], False, 7, sec, index=1)
        s2 = dec_src12(f['src2_n'], f['src2_bank'], f['src2_ext'], False, 7, sec, index=2)
        dest = dec_dest(f['dest_n'], f['dest_bank'], f['dest_ext'], False, 7, sec)
        t = U16 if f['bitwise_partial'] else U32
        s1.type = s2.type = dest.type = t
        self.repeat_mult = [1] * 4
        rot = f['src2_rot']
        for r in range(f['repeat_count'] + 1):
            o1 = self.rep_off(s1, r, 3, s1.bank); o2 = self.rep_off(s2, r, 3, s2.bank); od = self.rep_off(dest, r, 3, dest.bank)
            imm = f['src2_ext'] and s2.bank == IMMEDIATE
            if imm:
                value = f['src2_n'] | (f['src2_sel'] << 7) | (f['src2_exth'] << 14)
                if rot > 0:
                    if t == U16:
                        rr = rot & 15; v = value & 0xFFFF
                        value = ((v << rr) | (v >> (16 - rr))) & 0xFFFF
                    else:
                        value = ((value << rot) | (value >> (32 - rot))) & 0xFFFFFFFF
                if f['src2_invert']: value = ~value & 0xFFFFFFFF
                if t == U16: value &= 0xFFFF
                b = (f'{value}u', 'u', 1)
            else:
                b = self.load(s2, 1, o2)
                e = b[0]
                if rot:
                    rr = rot & 15 if t == U16 else rot
                    bs = 16 if t == U16 else 32
                    e = f'(({e} << {rr}u) | ({e} >> {bs - rr}u))'
                    if t == U16: e = f'({e} & 0xFFFFu)'
                if f['src2_invert']:
                    e = f'(~{e})'
                    if t == U16: e = f'({e} & 0xFFFFu)'
                b = (e, 'u', 1)
            a = self.load(s1, 1, o1)
            if opn == 'ROL': raise Unsupported('ROL')
            sym = {'OR': '|', 'AND': '&', 'XOR': '^', 'SHL': '<<', 'SHR': '>>', 'ASR': '>>'}[opn]
            if opn == 'ASR':
                e = f'uint(int({a[0]}) >> int({b[0]}))'
            else:
                e = f'({a[0]} {sym} {b[0]})'
            self.store(dest, (e, 'u', 1), 1, od)
        self.repeat_mult = [2] * 4

    T.i_vbw = i_vbw

    # ------------------------------------------------------------ VTST / VTSTMSK
    VF16 = [None, None, 'VADD', 'VFRC', 'VRCP', 'VRSQ', 'VLOG', 'VEXP', 'VDP', 'VMIN', 'VMAX', 'VDSX', 'VDSY', 'VMUL', 'VSUB', None]
    TEST_OPS = [
        ['FADD', None, None, 'FSUBFLR', 'FRCP', 'FRSQ', 'FLOG', 'FEXP', 'FDP', 'FMIN', 'FMAX', 'FDSX', 'FDSY', 'FMUL', 'FSUB', None],
        [None, None, None, None, None, None, 'IADD16', 'ISUB16', 'IMUL16', 'IADDU16', 'ISUBU16', 'IMULU16', 'IADD32', 'IADDU32', 'ISUB32', 'ISUBU32'],
        ['IADD8', 'ISUB8', 'IADDU8', 'ISUBU8', 'IMUL8', 'FPMUL8', 'IMULU8', 'FPADD8', 'FPSUB8', None, None, None, None, None, None, None],
        ['AND', 'OR', 'XOR', 'SHL', 'SHR', 'ROL', None, 'ASR', None, None, None, None, None, None, None, None]]

    def decode_test(alu_sel, alu_op, prec):
        if alu_sel == 0:
            return (VF16[alu_op], F32 if prec else F16)
        op = TEST_OPS[alu_sel][alu_op]
        dt = None
        if op in ('IADDU32', 'ISUBU32'): dt = U32
        elif op in ('ISUB32', 'IADD32'): dt = I32
        elif op in ('IADD16', 'ISUB16', 'IMUL16'): dt = I16
        elif op in ('IADDU16', 'ISUBU16', 'IMULU16'): dt = U16
        elif op in ('IADD8', 'ISUB8', 'IMUL8'): dt = I8
        elif op in ('IADDU8', 'ISUBU8', 'FPSUB8', 'IMULU8'): dt = U8
        if alu_sel == 2: dt = U8
        if alu_sel == 3: dt = U32
        return (op, dt)

    def int_alu(self, opn, s1, s2, smask):
        a = self.load(s1, smask); b = self.load(s2, smask)
        n = a[2]
        k = a[1]
        sym = {'IADD16': '+', 'IADDU16': '+', 'IADD32': '+', 'IADDU32': '+', 'IADD8': '+', 'IADDU8': '+',
               'ISUB16': '-', 'ISUBU16': '-', 'ISUB32': '-', 'ISUBU32': '-', 'ISUB8': '-', 'ISUBU8': '-', 'FPSUB8': '-',
               'IMUL16': '*', 'IMULU16': '*', 'IMUL8': '*', 'IMULU8': '*',
               'AND': '&', 'OR': '|', 'XOR': '^', 'SHL': '<<', 'SHR': '>>'}.get(opn)
        if sym is None: raise Unsupported(f'int alu {opn}')
        return (f'({a[0]} {sym} {b[0]})', k, n)

    T.int_alu = int_alu

    def vtst_impl(self, opn, ldt, s1, s2, zero_test, sign_test, load_mask, sub_family):
        # returns (bool expr, n)
        sub = opn in ('VSUB', 'ISUB8', 'ISUB16', 'ISUB32', 'ISUBU8', 'ISUBU16', 'ISUBU32', 'FPSUB8')
        k = kind_of(ldt)
        eq = (zero_test == 1)
        ops = (['!=', '<', '>'], ['==', '<=', '>='])[1 if eq else 0]
        if sign_test >= 3: raise Unsupported('sign test 3')
        sym = ops[sign_test]
        n = popcount(load_mask)
        if sub:
            a = self.load(s1, load_mask); b = self.load(s2, load_mask)
            lhs, rhs = a, b
        else:
            if is_float(ldt):
                lhs = self.alu_op(opn, s1, s2, load_mask, load_mask if opn != 'VDP' else 0b1111)
            else:
                lhs = self.int_alu(opn, s1, s2, load_mask)
            zero = '0.0' if k == 'f' else ('0' if k == 'i' else '0u')
            rhs = (zero, k, 1)
        if lhs[2] != 1 and rhs[2] == 1 and rhs[0] in ('0.0', '0', '0u'):
            rhs = (f'{gtype(k, lhs[2])}({rhs[0]})', k, lhs[2])
        if lhs[2] == 1:
            return (f'({lhs[0]} {sym} {rhs[0]})', 1)
        fn = {'!=': 'notEqual', '<': 'lessThan', '>': 'greaterThan', '==': 'equal', '<=': 'lessThanEqual', '>=': 'greaterThanEqual'}[sym]
        return (f'{fn}({lhs[0]}, {rhs[0]})', lhs[2])

    T.vtst_impl = vtst_impl

    def i_vtst(self, f):
        sec = self.second
        opn, ldt = decode_test(f['alu_sel'], f['alu_op'], f['prec'])
        if opn is None: raise Unsupported(f'vtst op {f["alu_sel"]} {f["alu_op"]}')
        cc = f['chan_cc']
        if cc >= 4: raise Unsupported('vtst chan_cc')
        lm = 1 << cc
        dbl = f['alu_sel'] == 0
        bm = 8 if dbl else 7
        s1 = dec_src12(f['src1_n'], f['src1_bank'], f['src1_ext'], dbl, bm, sec, index=1)
        s2 = dec_src12(f['src2_n'], f['src2_bank'], f['src2_ext'], dbl, bm, sec, index=2)
        s1.type = s2.type = ldt
        s2.swz = (CX,) * 4 if (f['src2_vscomp'] and f['alu_sel'] == 0) else SW_DEF
        if f['src1_neg']: s1.neg = True
        e, n = self.vtst_impl(opn, ldt, s1, s2, f['zero_test'], f['sign_test'], lm, False)
        self.uses_pred.add(f['pdst_n'])
        self.emit(f'pr{f["pdst_n"]} = {e};')

    T.i_vtst = i_vtst

    def i_vtstmsk(self, f):
        sec = self.second
        opn, ldt = decode_test(f['alu_sel'], f['alu_op'], f['prec'])
        if opn is None: raise Unsupported(f'vtstmsk op {f["alu_sel"]} {f["alu_op"]}')
        if f['tst_mask_type'] == 3: raise Unsupported('tstmsk type3')
        dbl = f['alu_sel'] == 0
        bm = 8 if dbl else 7
        s1 = dec_src12(f['src1_n'], f['src1_bank'], f['src1_ext'], dbl, bm, sec, index=1)
        s2 = dec_src12(f['src2_n'], f['src2_bank'], f['src2_ext'], dbl, bm, sec, index=2)
        dest = dec_dest(f['dest_n'], f['dest_bank'], f['dest_ext'], dbl, bm, sec)
        s1.type = s2.type = dest.type = ldt
        s2.swz = (CX,) * 4 if (f['alu_sel'] == 0 and f['src2_vscomp']) else SW_DEF
        if f['test_flag_2']: s1.neg = True
        if not f['test_wben']: raise Unsupported('vtstmsk no wben')
        is_vdp = opn in ('VDP', 'VF16DP')
        out4 = f['alu_sel'] == 0 and f['tst_mask_type'] == 2
        lm = 0b1111 if (is_vdp or out4) else 1
        e, n = self.vtst_impl(opn, ldt, s1, s2, f['zero_test'], f['sign_test'], lm, False)
        if ldt in (F16, F32):
            kk = 'f'; ones, zeros = '1.0', '0.0'
        else:
            ones_v = {I8: 0x7F, I16: 0x7FFF, I32: 0x7FFFFFFF, U8: 0xFF, U16: 0xFFFF, U32: 0xFFFFFFFF}[ldt]
            if ldt in SIGNED: kk = 'i'; ones, zeros = str(ones_v), '0'
            else: kk = 'u'; ones, zeros = f'{ones_v}u', '0u'
        nn = 4 if out4 else 1
        if n == 1 and nn == 1:
            val = (f'({e} ? {ones} : {zeros})', kk, 1)
        elif n == 1:
            val = (f'({e} ? {gtype(kk, nn)}({ones}) : {gtype(kk, nn)}({zeros}))', kk, nn)
        else:
            val = (f'mix({gtype(kk, n)}({zeros}), {gtype(kk, n)}({ones}), {e})', kk, n)
        self.store(dest, val, (1 << nn) - 1 if nn > 1 or True else 1)

    T.i_vtstmsk = i_vtstmsk

    # ------------------------------------------------------------ LIMM
    def i_limm(self, f):
        dest = dec_dest(f['dest_num'], f['dest_bank'], f['dest_bank_ext'], False, 7, self.second)
        dest.type = U32
        v = f['imm_value_first_21bits'] | (f['imm_value_bits21to25'] << 21) | (f['imm_value_bits26to31'] << 26)
        self.store(dest, (f'{v}u', 'u', 1), 1)

    T.i_limm = i_limm

    # ------------------------------------------------------------ I32MAD
    def i_i32mad(self, f):
        sec = self.second
        d = dec_dest(f['dest_n'], f['dest_bank'], f['dest_bank_ext'], False, 7, sec)
        s0 = dec_src0(f['src0_n'], f['src0_bank'], 0, False, 7, sec)
        s1 = dec_src12(f['src1_n'], f['src1_bank'], f['src1_bank_ext'], False, 7, sec, index=1)
        s2 = dec_src12(f['src2_n'], f['src2_bank'], f['src2_bank_ext'], False, 7, sec, index=2)
        sg = bool(f['is_signed'])
        dt32, dt16 = (I32, I16) if sg else (U32, U16)
        d.type = dt32; s0.type = dt16; s1.type = dt16
        s2.type = dt32 if f['src2_type'] == 2 else dt16
        m0 = 2 if f['src0_high'] else 1
        m1 = 2 if f['src1_high'] else 1
        m2 = 2 if (f['src2_type'] != 2 and f['src2_high']) else 1
        self.repeat_mult = [1] * 4
        for r in range(f['repeat_count'] + 1):
            o0, o1, o2, od = [self.rep_off(o, r, 3, o.bank) for o in (s0, s1, s2, d)]
            a = self.load(s0, m0, o0); b = self.load(s1, m1, o1); c = self.load(s2, m2, o2)
            self.store(d, (f'({a[0]} * {b[0]} + {c[0]})', a[1], 1), 1, od)
        self.repeat_mult = [2] * 4

    T.i_i32mad = i_i32mad

    # ------------------------------------------------------------ misc / no-ops
    T.i_phas = lambda self, f: None
    T.i_nop = lambda self, f: None
    T.i_spec = lambda self, f: None

    def i_kill(self, f):
        self.discard = True
        self.emit('discard;')
    T.i_kill = i_kill

    def i_depthf(self, f):
        s0 = dec_src0(f['src0_n'], f['src0_bank'], f['src0_bank_ext'], True, 7, self.second)
        v = self.load(s0, 1)
        self.emit(f'gl_FragDepth = {v[0]};')
        self.depth = True
    T.i_depthf = i_depthf

    def i_smlsi(self, f):
        def parse(idx, mode, val):
            if mode:
                for i in range(4):
                    self.repeat_increase[idx][i] = (val >> (2 * i)) & 3
            else:
                sv = val - 256 if val >= 128 else val
                for i in range(17): self.repeat_increase[idx][i] = i * sv
        parse(3, f['dest_inc_mode'], f['dest_inc']); parse(0, f['src0_inc_mode'], f['src0_inc'])
        parse(1, f['src1_inc_mode'], f['src1_inc']); parse(2, f['src2_inc_mode'], f['src2_inc'])
    T.i_smlsi = i_smlsi

    def i_smbo(self, f):
        def parse(idx, off):
            for i in range(17): self.repeat_increase[idx][i] = i + off
        parse(3, f['dest_offset']); parse(0, f['src0_offset']); parse(1, f['src1_offset']); parse(2, f['src2_offset'])
    T.i_smbo = i_smbo
