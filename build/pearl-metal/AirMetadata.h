// SPDX-License-Identifier: MIT
// AIR reflection extraction on top of AirReflection.h bitstream layer.
// One metallib shared module: module records (value counter + strtab refs),
// METADATA_BLOCK (MDStrings blob + nodes, unified id space), air.ci assembly.
#pragma once
#include "AirReflection.h"
#include <string.h>
#include <stdio.h>

namespace pearl_air {

static const unsigned kMaxMd = 4096;
static const unsigned kMaxNamed = 64;
static const unsigned kMaxText = 96;
static const unsigned kMaxValues = 1024;
static const unsigned kMaxStrtab = 16384;
static const unsigned kMaxArgs = 12;

struct MdEntry {
    enum Kind { Str, Val, Node } kind;
    char text[kMaxText];
    uint64_t val;
    unsigned refs[10];
    unsigned nrefs;
};

struct NamedNode { char name[kMaxText]; unsigned refs[256]; unsigned nrefs; };

struct AirArg { unsigned index; char kind[40]; char type[64]; char name[64]; };

struct AirFunc {
    char name[kMaxText];
    char ret[64];
    bool has_ret;
    AirArg args[kMaxArgs];
    unsigned nargs;
};

struct MdState {
    MdEntry md[kMaxMd]; unsigned nmd = 0;
    NamedNode named[kMaxNamed]; unsigned nnamed = 0;
    unsigned nstrings = 0;
    char strtab[kMaxStrtab]; unsigned strtab_bytes = 0;
    unsigned nvalues = 0;
    char value_name[kMaxValues][kMaxText];
    unsigned value_named = 0;

    bool push_md(const MdEntry &e) { if (nmd >= kMaxMd) return false; md[nmd++] = e; return true; }
};

static void copy_text(char *dst, unsigned cap, const uint64_t *vals, unsigned n) {
    unsigned j = 0;
    for (unsigned i = 0; i < n && j + 1 < cap; ++i) dst[j++] = (char)(vals[i] & 0xff);
    dst[j] = 0;
}

static void decode_strings_blob(MdState &st, const unsigned char *data, size_t dbytes,
                                unsigned count, unsigned choff) {
    unsigned bit = 0, p = 0;
    for (unsigned s = 0; s < count; ++s) {
        unsigned len = 0, sh = 0;
        while (true) {
            unsigned bi = bit / 8, bo = bit % 8;
            if (bi >= dbytes) return;
            unsigned c = data[bi];
            unsigned nxt = (bi + 1 < dbytes) ? data[bi + 1] : 0;
            unsigned b6 = bo ? (((c >> bo) | (nxt << (8 - bo))) & 0x3f) : (c & 0x3f);
            bit += 6;
            len |= (b6 & 0x1f) << sh;
            if (!(b6 & 0x20)) break;
            sh += 5;
            if (sh > 30) return;
        }
        if ((size_t)choff + p + len > dbytes) return;
        MdEntry e; e.kind = MdEntry::Str; e.val = 0; e.nrefs = 0;
        unsigned keep = len < kMaxText - 1 ? len : kMaxText - 1;
        for (unsigned i = 0; i < keep; ++i) e.text[i] = (char)data[choff + p + i];
        e.text[keep] = 0;
        if (!st.push_md(e)) return;
        p += len;
    }
}

struct Walk {
    Reader r;
    MdState *st;
    AbbrevSet binf[8]; unsigned binf_bid[8]; unsigned nbinf = 0;   // blockinfo sets
    unsigned pending_setbid = 0; bool have_setbid = false;
    char strtab[kMaxStrtab];
    unsigned strtab_bytes = 0;
    const unsigned char *blob_data = 0; size_t blob_bytes = 0; size_t blob_off = 0;
    uint64_t value_refs[kMaxValues][2]; bool have_ref[kMaxValues] = {0};

    const AbbrevSet *binf_for(unsigned bid) const {
        for (unsigned i = 0; i < nbinf; ++i) if (binf_bid[i] == bid) return &binf[i];
        return 0;
    }
    void blockinfo_define(const Abbrev &a) {
        if (have_setbid && nbinf < 8) {
            for (unsigned i = 0; i < nbinf; ++i)
                if (binf_bid[i] == pending_setbid) { binf[i].add(a); return; }
            binf_bid[nbinf] = pending_setbid; binf[nbinf] = AbbrevSet(); binf[nbinf].add(a); nbinf++;
        }
    }
};

static void handle_record(Walk &w, unsigned bid, unsigned code, const uint64_t *vals, unsigned nvals) {
    MdState &st = *w.st;
    if (bid == 8) {                                          // MODULE_BLOCK
        if (code == 7 || code == 8 || code == 14) {
            unsigned vid = st.nvalues++;
            if (vid >= kMaxValues) return;
            if ((code == 7 || code == 8) && nvals >= 2 && !w.have_ref[vid]) {
                w.value_refs[vid][0] = vals[0] & 0xffffffff;
                w.value_refs[vid][1] = vals[1] & 0xffffffff;
                w.have_ref[vid] = true;
            }
        }
        return;
    }
    if (bid != 15 && bid != 23) return;
    if (code == 35) {                                        // METADATA_STRINGS
        st.nstrings = nvals > 0 ? (unsigned)vals[0] : 0;
        unsigned choff = nvals > 1 ? (unsigned)vals[1] : 0;
        if (w.blob_bytes)
            decode_strings_blob(st, w.blob_data, w.blob_bytes, st.nstrings, choff);
        return;
    }
    if (code == 1) { MdEntry e; e.kind = MdEntry::Str; e.val = 0; e.nrefs = 0;
        copy_text(e.text, kMaxText, vals, nvals); st.push_md(e); return; }
    if (code == 2) { MdEntry e; e.kind = MdEntry::Val;
        e.val = nvals > 1 ? vals[1] : 0; e.nrefs = 0; st.push_md(e); return; }
    if (code == 3 || code == 5) { MdEntry e; e.kind = MdEntry::Node; e.val = 0;
        e.nrefs = nvals < 10 ? nvals : 10;
        for (unsigned i = 0; i < e.nrefs; ++i) e.refs[i] = (unsigned)vals[i];
        st.push_md(e); return; }
    if (code == 4) { if (st.nnamed) copy_text(st.named[st.nnamed - 1].name, kMaxText, vals, nvals);
        return; }
    if (code == 10) {
        if (st.nnamed < kMaxNamed) { NamedNode &n = st.named[st.nnamed++];
            n.name[0] = 0; n.nrefs = nvals < 256 ? nvals : 256;
            for (unsigned i = 0; i < n.nrefs; ++i) n.refs[i] = (unsigned)vals[i]; }
        return;
    }
}

static unsigned g_trace = 0;
static void walk_blocks(Walk &w, unsigned width, size_t end, unsigned bid, unsigned depth) {
    AbbrevSet local;
    const AbbrevSet *binf = w.binf_for(bid);
    Reader &r = w.r;
    fprintf(stderr, "DBG enter bid=%u w=%u end=%zu depth=%u\n", bid, width, end, depth);
    while (r.wi < end) {
        unsigned aid = r.read(width);
        if (g_trace < 400) { fprintf(stderr, "  d%u b%u aid=%u@%zu\n", depth, bid, aid, r.wi); g_trace++; }
        if (aid == 0) { r.align(); return; }                 // END_BLOCK + align
        if (aid == 1) {                                      // ENTER_SUBBLOCK
            unsigned b = (unsigned)r.vbr(8), w2 = (unsigned)r.vbr(4);
            r.align();
            if (r.wi >= r.words) return;
            unsigned blen = (unsigned)r.d[r.wi*4] | ((unsigned)r.d[r.wi*4+1] << 8) |
                            ((unsigned)r.d[r.wi*4+2] << 16) | ((unsigned)r.d[r.wi*4+3] << 24);
            r.wi += 1;
            if (blen == 0 || r.wi + blen > r.words) return;
            if (depth < 12) walk_blocks(w, w2, r.wi + blen, b, depth + 1);
            continue;
        }
        if (aid == 2) {                                      // DEFINE_ABBREV
            Abbrev a;
            if (parse_abbrev_body(r, a)) {
                if (bid == 0) w.blockinfo_define(a);
                else local.add(a);
            }
            continue;
        }
        if (aid == 3) {                                      // UNABBREV_RECORD
            unsigned code = (unsigned)r.vbr(6), n = (unsigned)r.vbr(6);
            uint64_t vals[64]; unsigned got = 0;
            for (unsigned i = 0; i < n && i < 64; ++i) vals[got++] = r.vbr(6);
            for (unsigned i = got; i < 64; ++i) vals[i] = 0;
            if (bid == 0 && code == 1 && got) {              // SETBID
                w.pending_setbid = (unsigned)vals[0]; w.have_setbid = true;
            }
            handle_record(w, bid, code, vals, got);
            continue;
        }
        unsigned idx = aid - 4;
        const Abbrev *ab = 0;
        /* BLOCKINFO abbrevs occupy the lower ids for their target block;
         * block-local DEFINE_ABBREV entries follow them. */
        if (binf && idx < binf->n) ab = &binf->list[idx];
        else {
            unsigned local_idx = idx - (binf ? binf->n : 0);
            if (local_idx < local.n) ab = &local.list[local_idx];
        }
        if (!ab) return;                                     // unknown abbrev: stop block
        uint64_t vals[64]; unsigned got = 0; Blob blob; blob.off = 0; blob.bytes = 0;
        if (!decode_abbrev(*ab, r, vals, 64, got, &blob)) return;
        if (blob.bytes) {
            w.blob_data = r.d + blob.off; w.blob_bytes = blob.bytes; w.blob_off = blob.off;
        }
        unsigned code = (unsigned)vals[0];
        handle_record(w, bid, code, vals + 1, got ? got - 1 : 0);
        w.blob_bytes = 0;                                    // blob is per-record
    }
}

// ---------------------------------------------------------------------------
// MTLB container: locate the shared module bitcode for TYPE5 entries.
// ---------------------------------------------------------------------------
struct MtlbInfo {
    bool ok;
    size_t bc_off; size_t bc_start; size_t bc_bytes;   // module bitcode slice
};

static bool u32le(const unsigned char *p, size_t at, unsigned &v) {
    if (at + 4 > 0 && at + 4 > (size_t)(-1)) return false;
    v = (unsigned)p[at] | ((unsigned)p[at+1] << 8) | ((unsigned)p[at+2] << 16) | ((unsigned)p[at+3] << 24);
    return true;
}
static bool u64le(const unsigned char *p, size_t at, uint64_t &v) {
    v = 0;
    for (unsigned i = 0; i < 8; ++i) v |= (uint64_t)p[at + i] << (8 * i);
    return true;
}

static bool mtlb_locate_module(const unsigned char *bytes, size_t length, MtlbInfo &out) {
    out.ok = false;
    if (!bytes || length < 88 || memcmp(bytes, "MTLB", 4)) return false;
    uint64_t funcs_off = 0, funcs_end = 0, bc_off = 0;
    u64le(bytes, 0x18, funcs_off); u64le(bytes, 0x20, funcs_end);
    u64le(bytes, 0x48, bc_off);
    if (funcs_off > length - 4 || funcs_end > length || funcs_off > funcs_end) return false;
    unsigned count = 0;
    if (!u32le(bytes, funcs_off, count) || count > 4096) return false;
    size_t at = funcs_off + 4;
    size_t first_bc = 0; bool have = false; unsigned bc_bytes_seen = 0;
    for (unsigned i = 0; i < count; ++i) {
        if (at > length - 4) return false;
        unsigned size = 0;
        if (!u32le(bytes, at, size) || size < 8 || size > length - at) return false;
        size_t e = at + size, t = at + 4;
        bool ended = false; bool is_ci_kernel = false;
        uint64_t offt2 = 0; unsigned mdsz = 0;
        while (t + 4 <= e) {
            if (!memcmp(bytes + t, "ENDT", 4)) { ended = true; break; }
            if (t + 6 > e) return false;
            unsigned n = bytes[t+4] | ((unsigned)bytes[t+5] << 8);
            if (n > e - t - 6) return false;
            const unsigned char *v = bytes + t + 6;
            if (!memcmp(bytes + t, "TYPE", 4) && n >= 1) is_ci_kernel = (v[0] == 5);
            else if (!memcmp(bytes + t, "OFFT", 4) && n == 24) u64le(bytes, t + 6 + 16, offt2);
            else if (!memcmp(bytes + t, "MDSZ", 4) && n == 8) {
                uint64_t tmp; u64le(bytes, t + 6, tmp); mdsz = (unsigned)tmp;
            }
            t += 6 + n;
        }
        if (!ended) return false;
        if (is_ci_kernel && mdsz) {
            if (i < 3) fprintf(stderr, "  entry[%u] type5=%d mdsz=%u offt2=%llu\n", i, is_ci_kernel, mdsz, (unsigned long long)offt2);
            if (!have) { first_bc = bc_off + offt2; have = true; }
            /* entries share one module: keep the first offset seen */
        }
        at = e;
    }
    fprintf(stderr, "DBG locate done: have=%d first_bc=%llu bc_off=%llu\n", have ? 1 : 0, (unsigned long long)first_bc, (unsigned long long)bc_off);
    if (!have) return false;
    uint64_t total = 0; u64le(bytes, 0x10, total);
    if (bc_off + first_bc > length) return false;
    out.ok = true; out.bc_off = bc_off; out.bc_start = first_bc;
    out.bc_bytes = length - (bc_off + first_bc);
    return true;
}

// ---------------------------------------------------------------------------
// Public API: extract air.ci entries from a metallib buffer.
// Returns the number of functions stored in out[] (bounded by max).
// ---------------------------------------------------------------------------
static unsigned air_reflect(const unsigned char *mtlb, size_t length,
                            AirFunc *out, unsigned max) {
    MtlbInfo mi;
    if (!mtlb_locate_module(mtlb, length, mi)) return 0;
    const unsigned char *mod = mtlb + mi.bc_start;
    size_t mlen = mi.bc_bytes;
    fprintf(stderr, "DBG pre-magic: mlen=%zu bytes=%02x %02x %02x %02x\n", mlen, mod[0], mod[1], mod[2], mod[3]);
    if (mlen >= 16 && mod[0] == 0xde && mod[1] == 0xc0 && mod[2] == 0x17 && mod[3] == 0x0b) {
        unsigned ioff = 0, isz = 0;                     /* 0x0B17C0DE wrapper */
        u32le(mod, 8, ioff); u32le(mod, 12, isz);
        fprintf(stderr, "DBG unwrap: ioff=%u isz=%u\n", ioff, isz);
        /* inner bitcode is bounded by the metallib file, not the wrapper slice */
        if ((size_t)mi.bc_start + ioff + isz > length) return 0;
        mod += ioff; mlen = isz;
    }
    if (mlen < 4 || mod[0] != 0x42 || mod[1] != 0x43 ||
        mod[2] != 0xc0 || mod[3] != 0xde) return 0;
    mod += 4; mlen -= 4;                                     // skip BC C0 DE magic

    MdState st;
    Walk w; w.st = &st; w.r.init(mod, mlen); w.strtab_bytes = 0;
    fprintf(stderr, "DBG mtlb ok bc_off=%zu bc_start=%zu bc_bytes=%zu\n", mi.bc_off, mi.bc_start, mi.bc_bytes);
    walk_blocks(w, 2, w.r.words, (unsigned)-1, 0);
    fprintf(stderr, "DBG nmd=%u nnamed=%u nstrings=%u values=%u strtab=%u\n", st.nmd, st.nnamed, st.nstrings, st.nvalues, w.strtab_bytes);
    for (unsigned i = 0; i < st.nnamed; ++i)
        fprintf(stderr, "  named[%u]=%s refs=%u\n", i, st.named[i].name, st.named[i].nrefs);

    // resolve value names via the strtab refs collected from FUNCTION records
    for (unsigned vid = 0; vid < st.nvalues && vid < kMaxValues; ++vid) {
        /* FUNCTION records already resolved names inline via strtab during walk */
    }

    // locate air.ci named node
    NamedNode *airci = 0;
    for (unsigned i = 0; i < st.nnamed; ++i)
        if (!strcmp(st.named[i].name, "air.ci")) { airci = &st.named[i]; break; }
    if (!airci) return 0;

    unsigned nstrings = st.nstrings;
    auto resolve = [&](unsigned ref) -> const MdEntry * {
        if (ref < nstrings) {
            unsigned j = 1 + ref;                            // md[0]=strtab marker slot if present
            /* md layout: [strings 0..nstrings-1][post records...] — strings were
               pushed first when METADATA_STRINGS was seen; entries before it are none */
            if (j < st.nmd) return &st.md[j];
            return 0;
        }
        unsigned j = 1 + nstrings + (ref - nstrings);
        return j < st.nmd ? &st.md[j] : 0;
    };
    auto texts_of = [&](const unsigned *refs, unsigned n, char (*out)[64], unsigned &cnt) {
        cnt = 0;
        for (unsigned i = 0; i < n && cnt < 12; ++i) {
            const MdEntry *e = resolve(refs[i]);
            if (e && e->kind == MdEntry::Str) { strncpy(out[cnt], e->text, 63); out[cnt][63] = 0; ++cnt; }
        }
    };

    unsigned stored = 0;
    for (unsigned i = 0; i < airci->nrefs && stored < max; ++i) {
        unsigned ref = airci->refs[i];
        const MdEntry *e = resolve(ref);
        if (!e || e->kind != MdEntry::Node || e->nrefs < 3) continue;
        AirFunc f; f.name[0] = 0; f.has_ret = false; f.nargs = 0;
        const MdEntry *fe = resolve(e->refs[0]);
        if (!fe || fe->kind != MdEntry::Val) continue;
        /* find name by valueid: value_name[] is indexed by valueid */
        if (fe->val >= kMaxValues) continue;
        strncpy(f.name, st.value_name[(unsigned)fe->val], kMaxText - 1);
        f.name[kMaxText - 1] = 0;
        if (!f.name[0]) continue;

        const MdEntry *re = resolve(e->refs[1]);
        if (re && re->kind == MdEntry::Node && re->nrefs) {
            const MdEntry *ie = resolve(re->refs[0]);
            if (ie && ie->kind == MdEntry::Node) {
                char tx[12][64]; unsigned cnt = 0;
                for (unsigned k = 0; k < ie->nrefs && cnt < 12; ++k) {
                    const MdEntry *s = resolve(ie->refs[k]);
                    if (s && s->kind == MdEntry::Str) { strncpy(tx[cnt], s->text, 63); tx[cnt][63] = 0; ++cnt; }
                }
                for (unsigned k = 0; k + 1 < cnt; ++k)
                    if (!strcmp(tx[k], "air.arg_type_name")) { strncpy(f.ret, tx[k+1], 63); f.ret[63] = 0; f.has_ret = true; }
            }
        }
        const MdEntry *ae = resolve(e->refs[2]);
        if (ae && ae->kind == MdEntry::Node) {
            for (unsigned k = 0; k < ae->nrefs && f.nargs < kMaxArgs; ++k) {
                const MdEntry *an = resolve(ae->refs[k]);
                if (!an || an->kind != MdEntry::Node) continue;
                AirArg &arg = f.args[f.nargs];
                arg.index = 0; arg.kind[0] = 0; arg.type[0] = 0; arg.name[0] = 0;
                char tx[12][64]; unsigned cnt = 0; unsigned idx = 0; bool have_idx = false;
                for (unsigned q = 0; q < an->nrefs && cnt < 12; ++q) {
                    const MdEntry *s = resolve(an->refs[q]);
                    if (s && s->kind == MdEntry::Val && !have_idx) { idx = (unsigned)s->val; have_idx = true; }
                    else if (s && s->kind == MdEntry::Str) { strncpy(tx[cnt], s->text, 63); tx[cnt][63] = 0; ++cnt; }
                }
                arg.index = have_idx ? idx : 0;
                if (cnt) { strncpy(arg.kind, tx[0], 39); arg.kind[39] = 0; }
                for (unsigned q = 0; q + 1 < cnt; ++q) {
                    if (!strcmp(tx[q], "air.arg_type_name")) { strncpy(arg.type, tx[q+1], 63); arg.type[63] = 0; }
                    if (!strcmp(tx[q], "air.arg_name")) { strncpy(arg.name, tx[q+1], 63); arg.name[63] = 0; }
                }
                f.nargs++;
            }
        }
        out[stored++] = f;
    }
    return stored;
}



} // namespace pearl_air