"""Whole-program assembly: GXP -> (GLSL 450 source, reflection dict)."""
import struct, hashlib
import gxp as G
from usse import *
from translate import T, Unsupported, gtype
import handlers2
handlers2.install2(T)

# ---- ABI (see runtime/gxm/SHADER_ABI.md): ring SSBO set0/binding0, textures set1 (frag 0..15, vert 16..31), PC block
LOC_COLOR0, LOC_COLOR1, LOC_FOG, LOC_TEX0 = 0, 1, 2, 3     # varying locations
FB_BINDING = 32                  # set 1 binding 32: input attachment for programmable blending (ABI extension, see README)
MAX_UB = 15


def slot_of(buf):
    """GXM uniform buffer index -> ABI slot (0..6 user, 7 = default buffer 14)"""
    if buf <= 6: return buf
    if buf == 14: return 7
    raise Unsupported(f'uniform buffer index {buf} unsupported by ABI')


def fnv1a64(b):
    h = 0xcbf29ce484222325
    for x in b:
        h ^= x; h = (h * 0x100000001b3) & 0xFFFFFFFFFFFFFFFF
    return f'{h:016x}'


def is_branch(inst):
    high = inst >> 32; low = inst & 0xFFFFFFFF
    ok = (((high & ~0x07FFFFFF) & 0xFFFFFFFF) >> 27 == 0b11111) and ((((high & ~0xFFCFFFFF) & 0xFFFFFFFF) >> 20) == 0) \
        and not (high & 0x00400000) and ((((high & ~0xFFFFFE3F) & 0xFFFFFFFF) >> 6) in (0, 1))
    if not ok: return None
    off = low & 0xFFFFF
    if (inst & (1 << 38)) and (off & (1 << 19)): off -= (1 << 20)
    pred = (high & ~0xF8FFFFFF & 0xFFFFFFFF) >> 24
    return pred, off


def words_of(code):
    return [struct.unpack_from('<Q', code, 8 * i)[0] for i in range(len(code) // 8)]


def gen_code(t: T, words):
    """emit instructions; forward branches are executed with 'skip flags'"""
    n = len(words)
    br = {}
    for i, w in enumerate(words):
        b = is_branch(w)
        if b:
            pred, off = b
            if off <= 0: raise Unsupported('backward/zero branch')
            br[i] = (pred, i + off)
    targets = sorted(set(d for _, d in br.values()))
    for d in targets:
        if d > n: raise Unsupported('branch beyond end')
    active = []           # currently pending skip targets
    flags_decl = set()
    from translate import PRED_EXT
    open_cond = None
    def close():
        nonlocal open_cond
        if open_cond is not None:
            t.ind -= 1; t.emit('}'); open_cond = None
    def cond_for_active():
        if not active: return None
        return ' && '.join(f'!J{d}' for d in sorted(active))
    for i, w in enumerate(words):
        t.pc = i
        for d in list(active):
            if d == i: active.remove(d)
        want = cond_for_active()
        if want != open_cond:
            close()
            if want:
                t.emit(f'if ({want}) {{'); t.ind += 1; open_cond = want
        if i in br:
            pred, dest = br[i]
            c = t.pred_cond(PRED_EXT[pred])
            flags_decl.add(dest)
            t.emit(f'J{dest} = {c if c else "true"};')
            if dest not in active: active.append(dest)
            continue
        t.do_inst(w)
    close()
    return flags_decl


def build(gb: bytes):
    g = G.parse(gb)
    frag = g.is_fragment
    stage = 'frag' if frag else 'vert'
    C19 = g.containers.get(19)
    base19 = C19[0] if C19 else 0
    pre = T(g, False)
    pre.buf_sa = {}
    for (reside, off, val) in g.ubufs:
        pre.buf_sa[reside] = (base19 + off, val)
    pre.dep_sampler = {}
    param_cube = {p.res_index: ((p.sem_index >> 4) & 1) for p in g.params if p.category == 'sampler'}
    for (lay, sa) in g.dep_samplers:
        rsc = lay // 4
        pre.dep_sampler[base19 + sa] = (rsc, bool(param_cube.get(rsc, 0)))
    pre.smp_log = []
    pre.samp_ncomp = {p.res_index: p.ncomp for p in g.params if p.category == 'sampler'}
    pre.second = False
    return g, pre, stage


LAST = None


def param_cube_of(g, unit):
    for p in g.params:
        if p.category == 'sampler' and p.res_index == unit: return (p.sem_index >> 4) & 1
    return 0


def param_name_of(g, unit):
    for p in g.params:
        if p.category == 'sampler' and p.res_index == unit: return p.name
    return ''


OTYPE = {'F32': F32, 'F16': F16, 'C10': C10, 'U8': U8, 'S8': I8, 'U16': U16, 'S16': I16, 'U32': F32, 'S32': F32}


def translate(gb: bytes):
    global LAST
    g, t, stage = build(gb)
    LAST = t
    frag = g.is_fragment
    C19 = g.containers.get(19)
    base19 = C19[0] if C19 else 0
    refl = {'stage': 'fragment' if frag else 'vertex'}
    OFF = 8 if frag else 0           # ub_base offset of this stage
    ub_decl = []                      # (name, expr) of "uint ubN = pc.ub_base[..];"
    t.ind = 1
    pro = []
    def P(s): pro.append('    ' + s)
    ub_info = {}                      # gxm buffer index -> dict(words, memory_read)
    # ---------------- uniform containers -> SA registers
    for cidx, (base, size) in sorted(g.containers.items()):
        if cidx in (16, 17, 18, 19) or cidx >= MAX_UB: continue
        sl = slot_of(cidx)
        info = ub_info.setdefault(cidx, dict(index=cidx, slot=sl, words=0, memory_read=False))
        info['words'] = max(info['words'], size)
        if f'ub{cidx}' not in [d[0] for d in ub_decl]: ub_decl.append((f'ub{cidx}', f'pc.ub_base[{OFF + sl}]'))
        for q in range((size + 3) // 4):
            P(f'uvec4 c{cidx}_{q} = ring[ub{cidx} + {q}u];')
            for k in range(4):
                if q * 4 + k < size:
                    P(f'S{base + q * 4 + k} = c{cidx}_{q}.{"xyzw"[k]};'); t.used[SECATTR].add(base + q * 4 + k)
    # literal SA values
    lit_base = None
    for ci in (16, 19):
        if ci in g.containers: lit_base = g.containers[ci][0]; break
    if lit_base is not None:
        for off, raw in g.literals:
            P(f'S{lit_base + off} = {raw}u;'); t.used[SECATTR].add(lit_base + off)
    # memory-read buffers: SA register holds (slot << 28) + base_value (ABI slot, not GXM index)
    mem_slots = set()
    for (reside, off, val) in g.ubufs:
        sa = base19 + off
        if reside < MAX_UB:
            sl = slot_of(reside)
            P(f'S{sa} = {((sl << 28) + val) & 0xFFFFFFFF}u;'); t.used[SECATTR].add(sa)
            mem_slots.add(sl)
            info = ub_info.setdefault(reside, dict(index=reside, slot=sl, words=0, memory_read=False))
            info['memory_read'] = True
    for p in g.params:
        if p.category == 'ubuf' and p.res_index < MAX_UB and p.res_index in ub_info:
            ub_info[p.res_index]['words'] = max(ub_info[p.res_index]['words'], p.array_size // 4)
    # ---------------- vertex inputs
    inputs = []
    vary = g.vary
    in_decl = []
    if not frag:
        if g.flags & G.F_INDEX:
            P(f'P{vary["sem_index_off"]} = uint(gl_VertexIndex);'); t.used[PRIMATTR].add(vary['sem_index_off'])
        if g.flags & G.F_INSTANCE:
            P(f'P{vary["sem_inst_off"]} = uint(gl_InstanceIndex);'); t.used[PRIMATTR].add(vary['sem_inst_off'])
        attrs = sorted([p for p in g.params if p.category == 'attribute'], key=lambda p: p.res_index)
        loc = 0
        for p in attrs:
            ty = p.ptype
            if ty == 'C10': raise Unsupported('C10 attribute')
            nel = max(1, p.array_size)
            nc = p.ncomp
            if nc < 1 or nc > 4: raise Unsupported('attribute comps')
            kind = 'f' if ty in ('F32', 'F16') else ('u' if ty in ('U32', 'U16', 'U8') else 'i')
            gt = gtype(kind, nc)
            esz = {'F32': 4, 'F16': 2, 'U32': 4, 'S32': 4, 'U16': 2, 'S16': 2, 'U8': 1, 'S8': 1}[ty]
            ewords = (nc * esz + 3) // 4
            for e in range(nel):
                name = f'in_a{loc}'
                in_decl.append(f'layout(location = {loc}) in {gt} {name};')
                comp = [name] if nc == 1 else [f'{name}.{"xyzw"[k]}' for k in range(nc)]
                w0 = p.res_index + e * max(ewords, 1)
                P(f'// attribute {p.name}[{e}] {ty}x{nc} -> pa{w0}')
                if ty == 'F32':
                    words = [f'floatBitsToUint({c})' for c in comp]
                elif ty == 'F16':
                    cc = comp + ['0.0'] * (nc % 2)
                    words = [f'packHalf2x16(vec2({cc[i]}, {cc[i + 1]}))' for i in range(0, len(cc), 2)]
                elif ty in ('U32', 'S32'):
                    words = [c if ty == 'U32' else f'uint({c})' for c in comp]
                else:
                    bw = 8 * esz; per = 4 // esz; mk = (1 << bw) - 1
                    words = []
                    for i in range(0, nc, per):
                        parts = []
                        for j in range(per):
                            if i + j < nc:
                                c = comp[i + j]; c = c if kind == 'u' else f'uint({c})'
                                parts.append(f'(({c} & {mk:#x}u) << {bw * j}u)')
                        words.append(' | '.join(parts))
                for k, wexpr in enumerate(words):
                    P(f'P{w0 + k} = {wexpr};'); t.used[PRIMATTR].add(w0 + k)
                inputs.append(dict(name=p.name, resource_index=p.res_index + e * ewords, location=loc, glsl_type=gt, param_type=ty,
                                   components=nc, array_index=e, array_size=nel, semantic=p.semantic, semantic_index=p.sem_index,
                                   pa_words=ewords))
                loc += 1
        refl['attributes'] = inputs
    # ---------------- fragment inputs (iterators + non-dependent texture reads)
    frag_in = []
    samplers = {}
    need_in = {}
    fc_used = False
    if frag:
        descs = G.frag_descriptors(g)
        name_map = {0xD000: ('v_Position', None), 0xC000: ('v_Fog', LOC_FOG), 0xA000: ('v_Color0', LOC_COLOR0), 0xB000: ('v_Color1', LOC_COLOR1)}
        for i in range(10): name_map[i * 0x1000] = (f'v_TexCoord{i}', LOC_TEX0 + i)
        pa_off = 0
        for di, d in enumerate(descs):
            ai = d['attribute_info']
            if (ai & 0x4000F000) != 0xF000:
                iid = ai & 0x4000F000
                if iid & 0x40000000: nm, loc = 'v_SpriteCoord', None
                else:
                    if iid not in name_map: raise Unsupported(f'frag input id {iid:#x}')
                    nm, loc = name_map[iid]
                itype = ai & 0x30100000
                if itype == 0x20000000: pdt = F16
                elif itype == 0x10000000: pdt = U8
                elif itype == 0x100000: pdt = F32 if iid in (0xA000, 0xB000) else U8
                elif iid not in (0xA000, 0xB000): pdt = F32
                else: pdt = U8
                ncomp = ((ai >> 22) & 3) + 1
                if iid == 0xD000:
                    src = 'fragpos'; fc_used = True
                elif iid & 0x40000000:
                    src = 'vec4(gl_PointCoord, 0.0, 1.0)'
                else:
                    src = nm
                    need_in[nm] = loc
                mask = (1 << ncomp) - 1
                dest = Op(3); dest.bank = PRIMATTR; dest.num = pa_off; dest.type = pdt
                vv = (src, 'f', 4)
                if pdt == U8: vv = t.to_int_norm(vv, U8, True)
                t_save = t.lines; t.lines = pro; t.ind = 1
                t.store(dest, vv, mask)
                t.lines = t_save
                pa_off += ((d['size'] >> 4) & 3) + 1
            tci = ai & 0x40F
            if tci != 0xF:
                if tci == 0x400: tci = 10
                unit = d['resource_index']
                is_cube = bool(param_cube_of(g, unit))
                samplers[unit] = is_cube
                ct = (d['component_info'] >> 4) & 3
                sdt = {0: U8, 1: F16, 2: F16, 3: F32}[ct]
                sw = ai & 0x300
                prod = -1
                if sw == 0x300: prod = 2
                elif sw == 0x200: prod = 3
                if is_cube: prod = -1
                if tci == 10:
                    cexpr = 'vec4(gl_PointCoord, 0.0, 1.0)'
                else:
                    cn = f'v_TexCoord{tci}'
                    need_in[cn] = LOC_TEX0 + tci
                    cexpr = cn
                if is_cube: fn = f'texture(tex{unit}, {cexpr}.xyz)'
                elif prod >= 0: fn = f'textureProj(tex{unit}, vec3({cexpr}.xy, {cexpr}.{"xyzw"[prod]}))'
                else: fn = f'texture(tex{unit}, {cexpr}.xy)'
                qsize = ((d['size'] >> 6) & 3) + 1
                dest = Op(3); dest.bank = PRIMATTR; dest.num = pa_off; dest.type = sdt
                nc = min(4, qsize * per_word(sdt))
                P(f'{{ vec4 q{di} = {fn};')
                vv = (f'q{di}', 'f', 4)
                if sdt == U8: vv = t.to_int_norm(vv, U8, True)
                t_save = t.lines; t.lines = pro; t.ind = 2
                t.store(dest, vv, (1 << nc) - 1)
                t.lines = t_save; t.ind = 1
                P('}')
                pa_off += qsize
    # ---------------- secondary / primary
    flags1 = flags2 = set()
    t.lines = []; t.ind = 1
    t.second = True
    t.repeat_increase = [[j for j in range(17)] for _ in range(4)]
    if g.sec_code:
        flags1 = gen_code(t, words_of(g.sec_code))
    sec_lines = t.lines
    t.lines = []; t.ind = 1; t.second = False
    t.repeat_increase = [[j for j in range(17)] for _ in range(4)]
    t.repeat_mult = [2, 2, 2, 2]
    flags2 = gen_code(t, words_of(g.code))
    pri_lines = t.lines
    t.n_prog_log = len(t.rwlog)
    # programmable blending: O regs preloaded with destination colour when the program reads them before writing
    wr = set(); rbw = False
    for k, b, i, s in t.rwlog[:t.n_prog_log]:
        if b != OUTPUT: continue
        if k == 'W': wr.add(i)
        elif i not in wr: rbw = True
    fb_fetch = frag and bool(g.flags & G.F_FRAGCOLOR) and rbw
    fb_lines = []
    if frag:
        otype = OTYPE[g.vary['out_type']]
    if fb_fetch:
        d0 = Op(0); d0.bank = OUTPUT; d0.num = 0; d0.type = otype
        t.lines = fb_lines; t.ind = 1
        vv = ('subpassLoad(fb_in)', 'f', 4)
        if otype in (U8, I8, U16, I16): vv = t.to_int_norm(vv, otype, True)
        t.store(d0, vv, 15)
    pro[0:0] = fb_lines
    # ---------------- epilogue
    epi = []
    t.lines = epi; t.ind = 1
    outs = []
    if frag:
        native = bool(g.flags & G.F_NATIVECOLOR)
        d = Op(0)
        d.bank = OUTPUT if native else PRIMATTR
        d.num = 0
        d.type = otype
        off = g.vary['frag_out_start'] if (not native and g.vary['out_type'] == 'F16') else 0
        col = t.load(d, 15, off)
        if col[1] != 'f':
            col = t.to_float_norm(col, otype, True)
        t.emit(f'outColor = {col[0]};')
    else:
        v = g.vary
        vo1, vo2 = v['vo1'], v['vo2']
        num = 0
        def o_load(n, cnt):
            o = Op(0); o.bank = OUTPUT; o.num = n; o.type = F32
            return t.load(o, (1 << cnt) - 1)
        order = [('pos', None)]
        if vo1 & 0x800: order.append(('col0', LOC_COLOR0))
        if vo1 & 0x400: order.append(('col1', LOC_COLOR1))
        if vo1 & 0x200: order.append(('fog', LOC_FOG))
        for i in range(10):
            ti = (vo2 >> (3 * i)) & 7
            if ti: order.append((f'tex{i}', LOC_TEX0 + i, ti))
        if vo1 & 0x100: order.append(('psize', None))
        if vo1 & 0xFF: raise Unsupported('clip distances')
        t.emit('// vertex outputs')
        for ent in order:
            name = ent[0]
            if name == 'pos':
                val = o_load(num, 4); num += 4
                t.emit(f'vec4 pos = {val[0]};')
                t.emit('gl_Position = vec4(pos.xy, (pc.zv.x + pc.zv.y * (pos.z / pos.w)) * pos.w, pos.w);')
            elif name in ('col0', 'col1'):
                val = o_load(num, 4); num += 4
                t.emit(f'out_{name} = clamp({val[0]}, 0.0, 1.0);')
                outs.append(dict(name={'col0': 'COLOR0', 'col1': 'COLOR1'}[name], location=ent[1], components=4))
            elif name == 'fog':
                val = o_load(num, 4); num += 2
                t.emit(f'out_fog = {val[0]};')
                outs.append(dict(name='FOG', location=ent[1], components=2))
            elif name == 'psize':
                val = o_load(num, 1); num += 1
                t.emit(f'gl_PointSize = {val[0]};')
            else:
                ti = ent[2]
                ncomp = (2 if ti & 1 else 0) + (1 if ti & 2 else 0) + (1 if ti & 4 else 0)
                val = o_load(num, 4); num += ncomp
                t.emit(f'out_{name} = {val[0]};')
                outs.append(dict(name=f'TEXCOORD{name[3:]}', location=ent[1], components=ncomp))
        refl['varyings_out'] = outs
    # ---------------- assemble GLSL
    L = []
    L.append('#version 450')
    L.append(f'// generated by shadertool from GXP ({stage}); do not edit')
    for unit, cube in sorted(t.sampler_uses.items()):
        samplers[unit] = cube
    if ub_info:
        L.append('layout(std430, set = 0, binding = 0) readonly buffer GxmRing { uvec4 ring[]; };')
    L.append('layout(push_constant) uniform GxmPC { uint ub_base[16]; vec4 fb; vec4 zv;' + (' vec4 yv;' if frag and fc_used else '') + ' } pc;')   # yv (fragpos shaders only) = HUD y offset / y-scale correction for narrower-than-16:9 aspects (0 = stock)
    for unit, cube in sorted(samplers.items()):
        b = unit if frag else 16 + unit
        L.append(f'layout(set = 1, binding = {b}) uniform {"samplerCube" if cube else "sampler2D"} tex{unit};')
    if frag:
        if fb_fetch:
            L.append(f'layout(input_attachment_index = 0, set = 1, binding = {FB_BINDING}) uniform subpassInput fb_in;')
        L.append('layout(location = 0) out vec4 outColor;')
        names = {'v_Color0': 'COLOR0', 'v_Color1': 'COLOR1', 'v_Fog': 'FOG'}
        for nm, loc in sorted(need_in.items(), key=lambda x: x[1]):
            L.append(f'layout(location = {loc}) in vec4 {nm};')
            frag_in.append(dict(name=names.get(nm, nm.replace('v_TexCoord', 'TEXCOORD')), location=loc, components=4))
    else:
        L += in_decl
        for o in outs:
            nm = {'COLOR0': 'out_col0', 'COLOR1': 'out_col1', 'FOG': 'out_fog'}.get(o['name'], 'out_tex' + o['name'][8:])
            L.append(f'layout(location = {o["location"]}) out vec4 {nm};')
    if 'ubload' in t.need:
        L.append('uint ubload(int addr) {')
        L.append('    int slot = addr >> 28; uint a = uint(addr) & 0x0FFFFFFFu; uint w = a >> 2; uint r = a & 3u;')
        L.append('    uint b = 0u;')
        L.append('    switch (slot) {')
        for sl in sorted(mem_slots):
            L.append(f'    case {sl}: b = pc.ub_base[{OFF + sl}]; break;')
        L.append('    default: return 0u;')
        L.append('    }')
        L.append('    uint lo = ring[b + (w >> 2)][w & 3u];')
        L.append('    if (r == 0u) return lo;')
        L.append('    uint w1 = w + 1u;')
        L.append('    uint hi = ring[b + (w1 >> 2)][w1 & 3u];')
        L.append('    return (lo >> (8u * r)) | (hi << (32u - 8u * r));')
        L.append('}')
    if 'vpck_pack_half' in t.need:
        # Some Turnip drivers flush half subnormals in packHalf2x16. Round
        # small values in FP32 and insert their bits without an FP16 conversion.
        L.extend([
            'uint vpckPackHalf(vec2 value) {',
            '    const uint minNormal = 0x38800000u;',  # FP32 bits of 2^-14
            '    uvec2 bits = floatBitsToUint(value);',
            '    uvec2 magnitude = bits & 0x7FFFFFFFu;',
            '    uint packed = packHalf2x16(value);',
            '    uvec2 lanes = uvec2(packed & 0xFFFFu, packed >> 16);',
            # Clamp before converting to uint so Inf and NaN never reach it.
            '    uvec2 small = uvec2(roundEven(uintBitsToFloat(min(magnitude, uvec2(minNormal))) * 16777216.0));',
            '    small |= (bits >> 16) & 0x8000u;',
            '    lanes = mix(lanes, small, lessThan(magnitude, uvec2(minNormal)));',
            '    return lanes.x | (lanes.y << 16);',
            '}',
        ])
    L.append('void main() {')
    if frag and fc_used:
        L.append('    vec4 fragpos = vec4((gl_FragCoord.x - pc.zv.z) * pc.fb.y * (1.0 + pc.zv.w), (gl_FragCoord.y - pc.yv.x) * pc.fb.y * (1.0 + pc.yv.y), gl_FragCoord.z, gl_FragCoord.w);')   # zv.zw = widescreen x offset / x-scale correction (0 = stock)
    for name, expr in ub_decl:
        L.append(f'    uint {name} = {expr};')
    for bank in (TEMP, PRIMATTR, OUTPUT, SECATTR, FPINTERNAL):
        u = sorted(t.used[bank])
        if u:
            L.append('    uint ' + ', '.join(f'{BANK_NAME[bank]}{i} = 0u' for i in u) + ';')
    for pn in sorted(t.uses_pred):
        L.append(f'    bool pr{pn} = false;')
    if 'idx' in t.need:
        L.append('    int IDX0 = 0, IDX1 = 0;')
    for d in sorted(flags1 | flags2):
        L.append(f'    bool J{d} = false;')
    L += pro
    if sec_lines:
        L.append('    // ---- secondary program')
        for d in sorted(flags1): L.append(f'    J{d} = false;')
        L += sec_lines
    L.append('    // ---- primary program')
    for d in sorted(flags2): L.append(f'    J{d} = false;')
    L += pri_lines
    L += epi
    L.append('}')
    # ---------------- reflection
    refl['uniform_buffers'] = [dict(index=i['index'], words=i['words'], slot=i['slot'], memory_read=i['memory_read'],
                                    is_default=(i['index'] == 14)) for i in sorted(ub_info.values(), key=lambda x: x['index'])]
    refl['samplers'] = [dict(unit=u, dim='cube' if c else '2d', binding=(u if frag else 16 + u), name=param_name_of(g, u))
                        for u, c in sorted(samplers.items())]
    if frag: refl['varyings_in'] = sorted(frag_in, key=lambda x: x['location'])
    refl['fb_fetch'] = bool(fb_fetch)
    refl['discard'] = bool(t.discard)
    refl['depth_write'] = bool(getattr(t, 'depth', False))
    refl['uses_fragpos'] = bool(fc_used)
    refl['flags'] = g.flags
    refl['pa_regs'] = g.h['pa_regs']; refl['sa_regs'] = g.h['sa_regs']
    refl['params'] = [dict(name=p.name, category=p.category, type=p.ptype, components=p.ncomp, container=p.container,
                           semantic=p.semantic, semantic_index=p.sem_index, array_size=p.array_size, resource_index=p.res_index)
                      for p in g.params]
    refl['containers'] = {str(k): dict(sa_base=v[0], size_words=v[1]) for k, v in g.containers.items()}
    refl['smp_log'] = t.smp_log
    return '\n'.join(L) + '\n', refl
