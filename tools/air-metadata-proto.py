#!/usr/bin/env python3
"""FINAL validated AIR reflection extractor: metallib module -> name -> (ret, args).

Two-pass structure:
  pass A (linear over the whole bitcode):
    - module value counter (GLOBALVAR=7/FUNCTION=8/ALIAS=14), each value's
      [strtab_off, strtab_size] from its own record
    - STRTAB blob (bid 23, one record with a blob operand)
    - METADATA block (bid 15): METADATA_STRINGS blob -> md strings; NODE/VALUE
      records in encounter order
  pass B: resolve names (strtab) + assemble air.ci with the unified id space
  (ids [0, nstrings) = MDStrings; ids [nstrings, ...) = the records after the
  METADATA_STRINGS record).
"""
import struct, importlib.util
from pathlib import Path

def load_bt():
    spec = importlib.util.spec_from_file_location('bt', '/tmp/bt.py')
    bt = importlib.util.module_from_spec(spec); spec.loader.exec_module(bt)
    return bt

def unwrap(data):
    if data[:4] == bytes((0xde, 0xc0, 0x17, 0x0b)):
        off, size = struct.unpack_from('<II', data, 8)
        data = data[off:off + size]
    assert data[:4] == bytes((0x42, 0x43, 0xc0, 0xde))
    return data[4:]

def extract(bt, data):
    data = unwrap(data)
    r = bt.Reader(data)
    info = {}
    pend_setbid = [None]
    pend_name = [None]
    value_refs = {}          # valueid -> (strtab_off, strtab_size)
    nvalues = [0]
    strtab = [b'']
    md = []                  # ('strtab', n) marker; ('str', text); ('val', vid); ('node', refs)
    named = []               # (name, [refs])

    def flatten(ops):
        out = []
        for v in ops:
            if isinstance(v, list): out.extend(flatten(v))
            else: out.append(v)
        return out

    def decode_strings(ops):
        """METADATA_STRINGS: [count, char-offset] blob([vbr6 lengths][chars])"""
        if len(ops) < 3 or not isinstance(ops[2], tuple): return
        count = ops[0]; choff = int(ops[1])
        blob = data[ops[2][1]:ops[2][1] + ops[2][2]]
        bit = 0; lens = []
        for _ in range(count):
            v = 0; sh = 0
            while True:
                bi = bit // 8; bo = bit % 8
                if bi >= len(blob): return
                c = blob[bi]
                nxt = blob[bi + 1] if bi + 1 < len(blob) else 0
                b6 = ((c >> bo) | (nxt << (8 - bo))) & 0x3f if bo else (c & 0x3f)
                bit += 6
                v |= (b6 & 0x1f) << sh
                if not (b6 & 0x20): break
                sh += 5
            lens.append(v)
        p = 0
        for ln in lens:
            md.append(('str', blob[choff + p:choff + p + ln].decode('utf-8', 'replace')))
            p += ln

    def flatten(ops):
        out = []
        for v in ops:
            if isinstance(v, list): out.extend(flatten(v))
            else: out.append(v)
        return out

    def record(bid, code, ops):
        ops = flatten(ops)
        if bid == 8:
            if code in (7, 8, 14):
                nvalues[0] += 1
                if code in (7, 8) and len(ops) >= 2:
                    value_refs[nvalues[0] - 1] = (int(ops[0]), int(ops[1]))
        elif bid == 23:
            for v in ops:
                if isinstance(v, tuple) and not strtab[0]:
                    strtab[0] = data[v[1]:v[1] + v[2]]
        elif bid == 15:
            if code == 35:
                md.append(('strtab', int(ops[0]) if ops else 0))
                decode_strings(ops)
            elif code == 1:
                md.append(('str', ''.join(chr(c) for c in ops if isinstance(c, int))))
            elif code == 2:
                md.append(('val', ops[1] if len(ops) > 1 else None))
            elif code in (3, 5):
                md.append(('node', list(ops)))
            elif code == 4:
                pend_name[0] = ''.join(chr(c) for c in ops if isinstance(c, int))
            elif code == 10:
                named.append((pend_name[0], list(ops))); pend_name[0] = None

    def build_ops(raw):
        ops = []; i = 0
        while i < len(raw):
            e = raw[i]
            if e[0] == 'lit': ops.append(e); i += 1; continue
            enc, dat = e
            if enc == 1: ops.append(('fixed', dat))
            elif enc == 2: ops.append(('vbr', dat))
            elif enc == 4: ops.append(('char6',))
            elif enc == 5: ops.append(('blob',))
            elif enc == 3:
                nxt = raw[i + 1]
                if nxt[0] == 'lit' or nxt[0] not in (1, 2, 4, 5):
                    raise ValueError('elt %r' % (nxt,))
                ops.append(('array', {1: ('fixed', nxt[1]), 2: ('vbr', nxt[1]),
                                      4: ('char6',), 5: ('blob',)}[nxt[0]]))
                i += 1
            i += 1
        return bt.Abbrev(ops)

    def walk(width, end, bid, depth):
        local = []
        while r.i < end:
            aid = r.read(width)
            if aid == 0:
                r.skip_to_word(); return
            if aid == 1:
                b = r.vbr(8); w2 = r.vbr(4)
                r.skip_to_word()
                blen = struct.unpack_from('<I', data, r.i * 4)[0]; r.i += 1
                walk(w2, r.i + blen, b, depth + 1)
            elif aid == 2:
                n = r.vbr(5); raw = []
                for i in range(n):
                    lit = r.read(1)
                    if lit: raw.append(('lit', r.vbr(8)))
                    else:
                        enc = r.read(3); d = r.vbr(5) if enc in (1, 2) else None
                        raw.append((enc, d))
                ab = build_ops(raw)
                if bid == 0:
                    if pend_setbid[0] is not None: info.setdefault(pend_setbid[0], []).append(ab)
                else: local.append(ab)
            elif aid == 3:
                code = r.vbr(6); n = r.vbr(6)
                ops = [r.vbr(6) for _ in range(n)]
                record(bid, code, ops)
                if bid == 0 and code == 1: pend_setbid[0] = ops[0]
            else:
                idx = aid - 4
                binf = info.get(bid, [])
                ab = binf[idx] if idx < len(binf) else local[idx - len(binf)]
                vals = ab.decode(r)
                record(bid, vals[0], vals[1:])

    walk(2, r.words, -1, 0)

    # pass B: names + assembly
    names = {}
    for vid, (off, size) in value_refs.items():
        if strtab[0] and size:
            names[vid] = strtab[0][off:off + size].decode('utf-8', 'replace')

    k = next((i for i, e in enumerate(md) if e[0] == 'strtab'), None)
    if k is None: return {}
    nstrings = md[k][1]
    strings = md[k + 1:k + 1 + nstrings]
    post = md[k + 1 + nstrings:]

    def resolve(ref):
        if ref < nstrings:
            return strings[ref] if ref < len(strings) else None
        j = ref - nstrings
        return post[j] if 0 <= j < len(post) else None

    def texts_of(refs):
        out = []
        for x in refs:
            e = resolve(x)
            if e and e[0] == 'str': out.append(e[1])
        return out

    out = {}
    for name, refs in named:
        if name != 'air.ci': continue
        for ref in refs:
            e = resolve(ref)
            if not e or e[0] != 'node' or len(e[1]) < 3: continue
            fref, rref, aref = e[1][0], e[1][1], e[1][2]
            fname = None
            fe = resolve(fref) if isinstance(fref, int) else None
            if fe and fe[0] == 'val': fname = names.get(fe[1])
            if not fname: continue
            ret = None; args = []
            re_ = resolve(rref) if isinstance(rref, int) else None
            if re_ and re_[0] == 'node' and re_[1]:
                ie = resolve(re_[1][0]) if isinstance(re_[1][0], int) else None
                if ie and ie[0] == 'node':
                    texts = texts_of(ie[1])
                    for i, t in enumerate(texts):
                        if t == 'air.arg_type_name' and i + 1 < len(texts): ret = texts[i + 1]
            ae_ = resolve(aref) if isinstance(aref, int) else None
            if ae_ and ae_[0] == 'node':
                for argref in ae_[1]:
                    a2 = resolve(argref) if isinstance(argref, int) else None
                    if not a2 or a2[0] != 'node': continue
                    texts = []; idx = None
                    for x in a2[1]:
                        e2 = resolve(x) if isinstance(x, int) else None
                        if e2 and e2[0] == 'str': texts.append(e2[1])
                        elif e2 and e2[0] == 'val' and idx is None: idx = e2[1]
                    typ = name_ = None
                    for i, t in enumerate(texts):
                        if t == 'air.arg_type_name' and i + 1 < len(texts): typ = texts[i + 1]
                        if t == 'air.arg_name' and i + 1 < len(texts): name_ = texts[i + 1]
                    args.append((idx, texts[0] if texts else None, typ, name_))
            out[fname] = {'ret': ret, 'args': args}
    return out

def main():
    import sys
    mlib, ll = sys.argv[1], sys.argv[2]
    bt = load_bt()
    spec2 = importlib.util.spec_from_file_location('mlib', str(Path(__file__).with_name('metallib.py')))
    m = importlib.util.module_from_spec(spec2); spec2.loader.exec_module(m)
    b, h, fs = m.parse(mlib)
    bc, _ = m.bitcode_of(b, h, fs[0])
    mine = extract(bt, bc)
    import re
    text = open(ll).read()
    nodes = {}
    for mm in re.finditer(r'^!(\d+) = (?:distinct )?\!{(.*)}$', text, re.M):
        body = mm.group(2); items = []; cur = ''; instr = False
        for ch in body:
            if ch == '"': instr = not instr; cur += ch; continue
            if ch == ',' and not instr: items.append(cur.strip()); cur = ''
            else: cur += ch
        if cur.strip(): items.append(cur.strip())
        nodes[int(mm.group(1))] = items
    truth = {}
    for mm in re.finditer(r'^!air\.ci = !\{([!\d, ]*)\}$', text, re.M):
        for ref in [int(x.strip()[1:]) for x in mm.group(1).split(',') if x.strip()]:
            e = nodes.get(ref)
            if not e or len(e) < 3: continue
            fm = re.match(r'ptr @([\w.$]+)$', e[0].strip())
            if not fm: continue
            fname = fm.group(1)
            rn = nodes.get(int(e[1][1:]), [])
            ret = None
            if rn:
                inner = int(rn[0][1:]); iv = nodes.get(inner, [])
                for i, it in enumerate(iv):
                    s = it.strip()
                    if s == '!"air.arg_type_name"' and i + 1 < len(iv):
                        ret = iv[i + 1].strip().strip('"').lstrip('!')
            args = []
            for ar in nodes.get(int(e[2][1:]), []):
                av = nodes.get(int(ar[1:]), [])
                idx = None; texts = []
                for it in av:
                    s = it.strip()
                    if s.startswith('i32 '): idx = int(s[4:])
                    elif s.startswith('!"'): texts.append(s[2:-1])
                typ = name_ = None
                for i, t in enumerate(texts):
                    if t == 'air.arg_type_name' and i + 1 < len(texts): typ = texts[i + 1]
                    if t == 'air.arg_name' and i + 1 < len(texts): name_ = texts[i + 1]
                args.append((idx, texts[0] if texts else None, typ, name_))
            truth[fname] = {'ret': ret, 'args': args}
    ok = bad = 0
    for name in sorted(truth):
        t = truth[name]; g = mine.get(name)
        if g is None: print('MISSING', name); bad += 1; continue
        same = (t['ret'] == g['ret'] and [(a[0], a[2], a[3]) for a in t['args']] == [(a[0], a[2], a[3]) for a in g['args']])
        if same: ok += 1
        else:
            bad += 1
            if bad <= 4:
                print('DIFF', name, 'ret', t['ret'], 'vs', g['ret'])
                print('  truth:', [(a[0], a[2], a[3]) for a in t['args']][:4])
                print('  mine :', [(a[0], a[2], a[3]) for a in g['args']][:4])
    print('%s: truth=%d mine=%d match=%d bad=%d' % (mlib.rsplit('/', 1)[-1], len(truth), len(mine), ok, bad))

if __name__ == '__main__':
    main()
