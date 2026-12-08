#!/usr/bin/env python3
"""Final AIR reflection extractor: metallib shared module -> name -> (ret, args).
Linear parse for module records + metadata; direct-jump VST read."""
import struct, sys, importlib.util
from pathlib import Path
spec = importlib.util.spec_from_file_location('bt', '/tmp/bt.py')
bt = importlib.util.module_from_spec(spec); spec.loader.exec_module(bt)

MODULE_VALUE_CODES = {7, 8, 14}      # GLOBALVAR, FUNCTION, ALIAS (LLVM 23)
VST_ID, METADATA_ID = 14, 15
MD_STRING, MD_VALUE, MD_NODE, MD_NAME = 1, 2, 3, 4
MD_DISTINCT, MD_NAMED_NODE = 5, 10

def unwrap(data):
    if data[:4] == bytes((0xde, 0xc0, 0x17, 0x0b)):
        off, size = struct.unpack_from('<II', data, 8)
        data = data[off:off + size]
    assert data[:4] == bytes((0x42, 0x43, 0xc0, 0xde))
    return data[4:]

def extract(data):
    """Linear pass for module records + metadata; tail scan for the module VST
    (bid 14, entered at the module's width) and the STRTAB (bid 23)."""
    data = unwrap(data)
    r = bt.Reader(data)
    info = {}
    pend_setbid = [None]
    pend_name = [None]
    vst = {}
    md = []
    named = []
    nvalues = [0]
    vstoff = [None]
    strtab_blob = [b'']
    vst_probe = [0]

    MODULE_VALUE_CODES = {7, 8, 14}

    def flatten(ops):
        out = []
        for v in ops:
            if isinstance(v, list): out.extend(flatten(v))
            else: out.append(v)
        return out

    def record(bid, code, ops):
        ops = flatten(ops)
        if bid == 8:
            if code in MODULE_VALUE_CODES:
                nvalues[0] += 1
                if code in (7, 8) and len(ops) >= 2:
                    vst[nvalues[0] - 1] = (ops[0], ops[1])   # raw strtab ref
            if code == 13: vstoff[0] = ops[0] if ops else None
        elif bid == VST_ID:
            if code == 1 and len(ops) >= 2 and vst_probe[0] < 8:
                vst_probe[0] += 1
                print('DBG VST ENTRY ops=%s' % (str(ops)[:100]))
            if code == 1 and len(ops) >= 3:
                vst[ops[0]] = (ops[1], ops[2])          # [valueid, strtab off, size]
            elif code == 1 and len(ops) >= 2:
                vst[ops[0]] = ''.join(chr(c) for c in ops[1:] if isinstance(c, int))
        elif bid == METADATA_ID:
            if code == 35:
                md.append(('strtab', ops[0] if ops else 0))
                # METADATA_STRINGS: [count, char-offset] blob([vbr6 lengths][chars])
                if len(ops) >= 3 and isinstance(ops[2], tuple):
                    count = ops[0]; choff = ops[1]
                    blob = data[ops[2][1]:ops[2][1] + ops[2][2]]
                    bit = 0
                    lens = []
                    for _ in range(count):
                        v = 0; sh = 0
                        while True:
                            bi = bit // 8; bi_off = bit % 8
                            if bi >= len(blob): break
                            chunk = (blob[bi] >> bi_off) | ((blob[bi + 1] << (8 - bi_off)) if bi + 1 < len(blob) and bi_off else 0)
                            b6 = chunk & 0x3f
                            bit += 6
                            v |= (b6 & 0x1f) << sh
                            if not (b6 & 0x20): break
                            sh += 5
                        lens.append(v)
                    base = int(choff)
                    p = 0
                    for ln in lens:
                        md.append(('str', blob[base + p:base + p + ln].decode('utf-8', 'replace')))
                        p += ln
            elif code == MD_STRING:
                md.append(('str', ''.join(chr(c) for c in ops if isinstance(c, int))))
            elif code == MD_VALUE:
                md.append(('val', ops[1] if len(ops) > 1 else None))
            elif code in (MD_NODE, MD_DISTINCT):
                md.append(('node', list(ops)))
            elif code == MD_NAME:
                pend_name[0] = ''.join(chr(c) for c in ops if isinstance(c, int))
            elif code == MD_NAMED_NODE:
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

    try:
        walk(2, r.words, -1, 0)
    except Exception:
        pass

    # pass 2: the module-level VST (bid 14; VSTOFFSET points at its blen word)
    # and the STRTAB (bid 23, top level) — both near the file tail.
    words = len(data) // 4
    vst_pos = strtab_pos = None
    for w in range(words - 1, max(0, words - 16000), -1):
        try:
            for aw in (2, 3):
                r2 = bt.Reader(data); r2.i = w
                if r2.read(aw) != 1: continue
                b = r2.vbr(8)
                w2 = r2.vbr(4)
                if w2 < 2 or w2 > 10: continue
                r2.skip_to_word()
                blen = struct.unpack_from('<I', data, r2.i * 4)[0]; r2.i += 1
                if r2.i + blen > words or blen < 8: continue
                if b == 23 and strtab_pos is None and blen > 100:
                    strtab_pos = (w2, r2.i, blen)
                if b == VST_ID and vst_pos is None and 50 <= blen <= 2000:
                    vst_pos = (w2, r2.i, blen)
        except Exception:
            continue

    def parse_block(w2, start, blen, bid, collect_blob):
        r2 = bt.Reader(data); r2.i = start
        end = start + blen
        local = []
        while r2.i < end:
            a = r2.read(w2)
            if a == 0: r2.skip_to_word(); return
            if a == 2:
                n = r2.vbr(5); raw = []
                for i in range(n):
                    lit = r2.read(1)
                    if lit: raw.append(('lit', r2.vbr(8)))
                    else:
                        enc = r2.read(3); d = r2.vbr(5) if enc in (1, 2) else None
                        raw.append((enc, d))
                ab = build_ops(raw)
                if bid == 0: local.append(ab)
                else: local.append(ab)
                continue
            if a == 3:
                code = r2.vbr(6); n = r2.vbr(6)
                ops = [r2.vbr(6) for _ in range(n)]
                if collect_blob:
                    for v in ops:
                        if isinstance(v, tuple) and not strtab_blob[0]:
                            strtab_blob[0] = data[v[1]:v[1] + v[2]]
                elif bid == VST_ID: record(bid, code, ops)
                continue
            idx = a - 4
            binf = info.get(bid, [])
            ab = binf[idx] if idx < len(binf) else local[idx - len(binf)]
            vals = ab.decode(r2)
            if collect_blob:
                for v in vals:
                    if isinstance(v, tuple) and not strtab_blob[0]:
                        strtab_blob[0] = data[v[1]:v[1] + v[2]]
            elif bid == VST_ID: record(bid, vals[0], vals[1:])

    if strtab_pos: parse_block(strtab_pos[0], strtab_pos[1], strtab_pos[2], 23, True)
    if vst_pos: parse_block(vst_pos[0], vst_pos[1], vst_pos[2], VST_ID, False)
    vst_found = bool(vst_pos)

    # resolve VST names through the strtab blob
    for vid, ref in list(vst.items()):
        if isinstance(ref, tuple) and len(ref) == 2 and strtab_blob[0]:
            off, size = ref
            try: vst[vid] = strtab_blob[0][int(off):int(off) + int(size)].decode('utf-8', 'replace')
            except Exception: pass

    # assemble air.ci — unified metadata id space: strings occupy [0, nstrings),
    # records after the METADATA_STRINGS record fill ids from nstrings upward.
    k = next((i for i, e in enumerate(md) if e[0] == 'strtab'), None)
    nstrings = md[k][1] if k is not None else 0
    strings = md[k + 1:k + 1 + nstrings] if k is not None else []
    post = md[k + 1 + nstrings:] if k is not None else md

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
            if fe and fe[0] == 'val': fname = vst.get(fe[1])
            if not fname: continue
            ret = None; args = []
            re_ = resolve(rref) if isinstance(rref, int) else None
            if re_ and re_[0] == 'node' and re_[1]:
                ie = resolve(re_[1][0]) if isinstance(re_[1][0], int) else None
                if ie and ie[0] == 'node':
                    texts = texts_of(ie[1])
                    for i, t in enumerate(texts):
                        if t == 'air.arg_type_name' and i + 1 < len(texts): ret = texts[i + 1]
            ae = resolve(aref) if isinstance(aref, int) else None
            if ae and ae[0] == 'node':
                for argref in ae[1]:
                    a2 = resolve(argref) if isinstance(argref, int) else None
                    if not a2 or a2[0] != 'node': continue
                    texts = []; idx = None
                    for x in a2[1]:
                        e2 = resolve(x) if isinstance(x, int) else None
                        if e2 and e2[0] == 'str': texts.append(e2[1])
                        elif e2 and e2[0] == 'val' and idx is None: idx = e2[1]
                    typ = name_ = kind = None
                    for i, t in enumerate(texts):
                        if t == 'air.arg_type_name' and i + 1 < len(texts): typ = texts[i + 1]
                        if t == 'air.arg_name' and i + 1 < len(texts): name_ = texts[i + 1]
                    if texts: kind = texts[0]
                    args.append((idx, kind, typ, name_))
            out[fname] = {'ret': ret, 'args': args}
    return out, vst_found, nvalues[0]

def truth_from_ll(text):
    import re
    nodes = {}
    for m in re.finditer(r'^!(\d+) = (?:distinct )?\!{(.*)}$', text, re.M):
        body = m.group(2); items = []; cur = ''; instr = False
        for ch in body:
            if ch == '"': instr = not instr; cur += ch; continue
            if ch == ',' and not instr: items.append(cur.strip()); cur = ''
            else: cur += ch
        if cur.strip(): items.append(cur.strip())
        nodes[int(m.group(1))] = items
    out = {}
    for m in re.finditer(r'^!air\.ci = !\{([!\d, ]*)\}$', text, re.M):
        for ref in [int(x.strip()[1:]) for x in m.group(1).split(',') if x.strip()]:
            e = nodes.get(ref)
            if not e or len(e) < 3: continue
            fref, rref, aref = e[0].strip(), int(e[1][1:]), int(e[2][1:])
            fm = re.match(r'ptr @([\w.$]+)$', fref)
            if not fm: continue
            fname = fm.group(1)
            ret = None; args = []
            rn = nodes.get(rref, [])
            if rn:
                inner = int(rn[0][1:]); iv = nodes.get(inner, [])
                for i, it in enumerate(iv):
                    s = it.strip()
                    if s == '!"air.arg_type_name"' and i + 1 < len(iv):
                        ret = iv[i + 1].strip().strip('"')
            for ar in nodes.get(aref, []):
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
            out[fname] = {'ret': ret, 'args': args}
    return out

def main():
    mlib, ll = sys.argv[1], sys.argv[2]
    spec2 = importlib.util.spec_from_file_location('mlib', str(Path(__file__).with_name('metallib.py')))
    m = importlib.util.module_from_spec(spec2); spec2.loader.exec_module(m)
    b, h, fs = m.parse(mlib)
    bc, _ = m.bitcode_of(b, h, fs[0])
    mine, vst_ok, nval = extract(bc)
    truth = truth_from_ll(open(ll).read())
    ok = bad = 0
    for name in sorted(truth):
        t = truth[name]; g = mine.get(name)
        if g is None: print('MISSING', name); bad += 1; continue
        same = (t['ret'] == g['ret'] and [(a[0], a[2], a[3]) for a in t['args']] == [(a[0], a[2], a[3]) for a in g['args']])
        if same: ok += 1
        else:
            bad += 1
            if bad <= 6:
                print('DIFF', name, 'ret', t['ret'], 'vs', g['ret'])
                print('   truth args:', [(a[0], a[2], a[3]) for a in t['args']][:4])
                print('   mine  args:', [(a[0], a[2], a[3]) for a in g['args']][:4])
    print('%s: truth=%d mine=%d match=%d bad=%d vst=%s values=%d' %
          (mlib.rsplit('/', 1)[-1], len(truth), len(mine), ok, bad, vst_ok, nval))

if __name__ == '__main__':
    main()
