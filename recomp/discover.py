"""Function discovery: entry points + exidx + BL/BLX closure + data pointer scan + Ghidra metadata merge."""
import json, os, struct
from cfg import Decoder, CFGBuilder

META = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'meta')


def load_json(name, meta_dir):
    p = os.path.join(meta_dir, name)
    if not os.path.exists(p):
        return None
    try:
        with open(p) as fh:
            return json.load(fh)
    except Exception as e:
        print('warning: cannot read', p, e)
        return None


def _int(x):
    return int(x, 0) if isinstance(x, str) else int(x)


def load_imports(im, meta_dir=META):
    """stub_addr -> dict(nid, library, name, var). ELF module_info is authoritative; ghidra adds names."""
    imps = {}
    for e in im.imports:
        if not e['var']:
            imps[e['stub_addr']] = dict(e)
    names = {}
    for fn in ('imports.json', 'imports_raw.json'):
        j = load_json(fn, meta_dir)
        if not j:
            continue
        for e in j:
            try:
                nid = _int(e['nid'])
                if e.get('name'):
                    names[nid] = e['name']
            except Exception:
                pass
    for v in imps.values():
        v['name'] = names.get(v['nid'])
    return imps


def load_jumptables(meta_dir):
    j = load_json('jumptables.json', meta_dir)
    out = {}
    if not j:
        return out
    for t in j.get('tables', []):
        try:
            out[_int(t['insn_addr'])] = [_int(x) & ~1 if t.get('kind') in ('tbb', 'tbh') else _int(x)
                                         for x in t['targets']]
        except Exception:
            pass
    return out


class Discovery:
    def __init__(self, im, verbose=True, *, meta_dir=META):
        self.im = im
        self.verbose = verbose
        self.dec = Decoder(im)
        self.meta_dir = meta_dir
        self.imports = load_imports(im, meta_dir)
        self.jt = load_jumptables(meta_dir)
        self.stub_lo = min(self.imports) if self.imports else 0
        self.stub_hi = max(self.imports) + 16 if self.imports else 0
        # game code ends where the import stubs begin (.sceFStub follows .text)
        self.code_end = self.stub_lo if self.imports else im.text_end
        self.funcs = {}     # addr -> thumb
        self.source = {}    # addr -> set of sources
        self.weak = set()

    def is_stub(self, a):
        return a in self.imports or (self.stub_lo <= a < self.stub_hi)

    def add(self, a_with_bit, src, weak=False, thumb=None):
        if thumb is None:
            thumb = bool(a_with_bit & 1)
        a = a_with_bit & ~1
        if not (self.im.text_start <= a < self.code_end) or self.is_stub(a):
            return False
        if a in self.funcs:
            self.source[a].add(src)
            if not weak:
                self.weak.discard(a)
            return False
        self.funcs[a] = thumb
        self.source[a] = {src}
        if weak:
            self.weak.add(a)
        return True

    def _plausible(self, a, thumb, maxn=48):
        """first straight-line run decodes without errors and contains no odd stuff"""
        self.dec.trim_cache()
        n = 0
        while n < maxn:
            ins = self.dec.decode(a, thumb)
            if ins is None:
                return False
            nm = ins.name
            if nm in ('udf', 'bkpt', 'svc', 'hlt') or nm.startswith('cdp') or nm in ('mrrc', 'mcrr', 'ldc', 'stc'):
                return False
            if nm in ('b', 'bx', 'pop', 'tbb', 'tbh') and ins.cond == 14 and not ins.in_it:
                return True
            if nm == 'ldm' and ins.cond == 14:
                return True
            a = ins.next
            n += 1
        return True

    def seeds(self):
        im = self.im
        if im.module_start:
            self.add(im.module_start | 1 if im.module_start & 1 == 0 and self._plausible(im.module_start, True)
                     else im.module_start, 'module_start')
        for e in im.exports:
            if not e['var']:
                self.add(e['addr'], 'export')
        for a in im.exidx_functions():
            self.add(a, 'exidx')
        gh = load_json('functions.json', self.meta_dir)
        if gh:
            for e in gh:
                try:
                    a = _int(e['addr'])
                    self.add(a | (1 if e.get('thumb', True) else 0), 'ghidra')
                except Exception:
                    pass
            if self.verbose:
                print('ghidra functions.json:', len(gh))

    def scan_data(self):
        im = self.im
        cnt = 0
        for s in im.segs:
            d = s.data
            for o in range(0, len(d) - 3, 4):
                w = struct.unpack_from('<I', d, o)[0]
                if (w & 1) and im.text_start <= w < self.code_end:
                    a = w & ~1
                    if a in self.funcs or self.is_stub(a):
                        if a in self.funcs:
                            self.source[a].add('data')
                        continue
                    if self._plausible(a, True):
                        if self.add(w, 'data', weak=True):
                            cnt += 1
        return cnt

    def closure(self):
        cb = CFGBuilder(self.im, self.dec, self.imports, self.jt)
        cb.strong = {a: t for a, t in self.funcs.items() if a not in self.weak}
        done = set()
        rounds = 0
        while True:
            todo = [a for a in self.funcs if a not in done]
            if not todo:
                break
            rounds += 1
            for a in todo:
                done.add(a)
                f = cb.build(a, self.funcs[a])
                for t in f.calls | f.tailcalls:
                    if self.is_stub(t & ~1):
                        continue
                    if self.add(t, 'call'):
                        cb.strong[t & ~1] = bool(t & 1)
                    elif (t & ~1) in self.weak:
                        self.weak.discard(t & ~1)
                        cb.strong[t & ~1] = self.funcs[t & ~1]
        return rounds

    def run(self):
        self.seeds()
        n0 = len(self.funcs)
        r1 = self.closure()
        nd = self.scan_data()
        r2 = self.closure()
        if self.verbose:
            print('discovery: seeds %d, after closure %d, data-scan +%d, final %d (weak %d)' %
                  (n0, n0, nd, len(self.funcs), len(self.weak)))
        return self.funcs

    def builder(self):
        cb = CFGBuilder(self.im, self.dec, self.imports, self.jt)
        cb.strong = {a: t for a, t in self.funcs.items() if a not in self.weak}
        return cb


if __name__ == '__main__':
    import time, collections
    from elfload import Image
    t = time.time()
    im = Image()
    d = Discovery(im)
    d.run()
    print('time', time.time() - t)
    cb = d.builder()
    nins = 0
    unres = collections.Counter()
    bad = 0
    sw = 0
    for a, th in sorted(d.funcs.items()):
        f = cb.build(a, th)
        nins += len(f.insns)
        bad += len(f.bad)
        sw += len(f.switches)
        for u in f.unresolved:
            i = f.insns[u]
            unres[i.cs.mnemonic + ' ' + i.cs.op_str.split(',')[0]] += 1
    print('insns', nins, 'bad', bad, 'switches', sw, 'time', time.time() - t)
    print('arm funcs', sum(1 for v in d.funcs.values() if not v))
    print(unres.most_common(30))
