"""Collect GXP shader blobs.
  scan.py [Gravite.psarc] eboot.bin.elf
Scans the decrypted eboot ELF and optionally every decompressed PSARC member for 'GXP\0' blobs.
Unique blobs are stored in corpus/<hash>.gxp and listed in corpus/index.json.
Game data itself is never copied (only the shader blobs, which are also not to be committed)."""
import argparse, struct, json, os
import gxp as G
from psarc import Psarc


def fnv1a64(b):
    """hash used by runtime/gxm (SHADER_ABI.md): FNV-1a 64 over bytes [0, header.size)"""
    h = 0xcbf29ce484222325
    for x in b:
        h ^= x; h = (h * 0x100000001b3) & 0xFFFFFFFFFFFFFFFF
    return f'{h:016x}'


def blobs(data):
    pos = 0
    while True:
        i = data.find(b'GXP\x00', pos)
        if i < 0: return
        pos = i + 4
        if i + 0x100 > len(data): continue
        ver, = struct.unpack_from('<I', data, i + 4)
        size, = struct.unpack_from('<I', data, i + 8)
        if ver & 0xFFFF != 0x0401 and (data[i + 4], data[i + 5]) < (1, 4): continue   # major.minor >= 1.4
        if size < 0x98 or size > 0x100000 or i + size > len(data): continue
        try:
            G.parse(data[i:i + size])
        except Exception:
            continue
        yield i, size


def elf_vaddr(elf, off):
    phoff, = struct.unpack_from('<I', elf, 0x1c); phsz, phn = struct.unpack_from('<HH', elf, 0x2a)
    for k in range(phn):
        t, o, va, pa, fs, ms, fl, al = struct.unpack_from('<8I', elf, phoff + k * phsz)
        if t == 1 and o <= off < o + fs: return va + off - o
    return None


def main(psarc_path, elf_path, out='corpus'):
    os.makedirs(out, exist_ok=True)
    seen = {}
    def add(b, src, va=None):
        h = fnv1a64(b)
        if h not in seen:
            open(f'{out}/{h}.gxp', 'wb').write(b)
            g = G.parse(b)
            seen[h] = dict(hash=h, stage='frag' if g.is_fragment else 'vert', size=len(b), ver=list(g.h['ver'][:2]),
                           n_instr=g.h['n_instr'], sec_instr=g.h['sec_n'], params=len(g.params), sources=[], vaddrs=[],
                           flags=g.flags, pa=g.h['pa_regs'], sa=g.h['sa_regs'], temp=g.h['temp1'], phases=g.h['phases'])
        seen[h]['sources'].append(src)
        if va is not None: seen[h]['vaddrs'].append(va)
    if psarc_path is not None:
        p = Psarc(psarc_path)
        for i, n in enumerate(p.names, 1):
            d = p.read(i)
            for o, s in blobs(d): add(d[o:o + s], f'{os.path.basename(psarc_path)}:{n}@{o:#x}')
    e = open(elf_path, 'rb').read()
    for o, s in blobs(e): add(e[o:o + s], f'eboot@{o:#x}', elf_vaddr(e, o))
    json.dump(sorted(seen.values(), key=lambda x: x['hash']), open(f'{out}/index.json', 'w'), indent=1)
    from collections import Counter
    print(len(seen), 'unique shaders', Counter(v['stage'] for v in seen.values()))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description="Extract GXP shaders from a Vita game dump.")
    parser.add_argument("psarc", nargs="?", help="optional game archive to scan")
    parser.add_argument("elf", help="decrypted eboot ELF")
    args = parser.parse_args()
    main(args.psarc, args.elf)
