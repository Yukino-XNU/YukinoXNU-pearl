// SPDX-License-Identifier: MIT
// Bounded LLVM bitstream reader for AIR metadata extraction from a metallib
// shared module.  Semantics validated against llvm-dis ground truth for
// ci_stdlib/ci_filters (LLVM 23 writer, Apple metal frontend layout):
//   - ENTER_SUBBLOCK: [aid, bid vbr8, newwidth vbr4, align32, blocklen word32]
//   - abbrev width is the raw vbr4 value (no +2)
//   - DEFINE_ABBREV(2): nops vbr5, then per op: literal(1)|vbr8 else
//     encoding(3 bits, Fixed=1/VBR=2/Array=3/Char6=4/Blob=5); Fixed/VBR carry
//     width as vbr5 (no +1); Array's element is the NEXT sibling op
//   - UNABBREV_RECORD(3): code vbr6, nops vbr6, ops vbr6
//   - END_BLOCK(0): skip to word boundary, return to parent
//   - BLOCKINFO(0): SETBID(1) then DEFINE_ABBREV targets that block id;
//     blockinfo abbrevs occupy lower abbrev ids than block-local defines
//   - Blob operand: len vbr6, word align, bytes, tail padded to word
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <new>

namespace pearl_air {

static const char kChar6[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._";

struct Reader {
    const unsigned char *d; size_t words; size_t wi; unsigned bt;
    void init(const unsigned char *p, size_t n) { d = p; words = n / 4; wi = 0; bt = 0; }
    bool at_end() const { return wi >= words; }
    void align() { if (bt) { bt = 0; wi += 1; } }
    unsigned read(unsigned n) {
        unsigned v = 0, got = 0;
        while (got < n) {
            if (wi >= words) return v;                       /* bounded: truncation reads zeros */
            unsigned w = (unsigned)d[wi*4] | ((unsigned)d[wi*4+1] << 8) |
                         ((unsigned)d[wi*4+2] << 16) | ((unsigned)d[wi*4+3] << 24);
            unsigned take = 32 - bt; if (take > n - got) take = n - got;
            v |= ((w >> bt) & ((1u << take) - 1)) << got;
            got += take; bt += take;
            if (bt == 32) { bt = 0; wi += 1; }
        }
        return v;
    }
    uint64_t vbr(unsigned w) {
        uint64_t out = 0; unsigned sh = 0;
        while (true) {
            unsigned b = read(w);
            out |= (uint64_t)(b & ((1u << (w - 1)) - 1)) << sh;
            if (!(b & (1u << (w - 1)))) return out;
            sh += w - 1;
            if (sh > 64) return out;
        }
    }
};

struct AbbrevOp {
    enum Kind { Lit, Fixed, Vbr, Char6, Blob, Array } kind;
    uint64_t lit;          /* Lit: value */
    unsigned width;        /* Fixed/Vbr: bits */
    unsigned elt;          /* Array: element encoding (Fixed/Vbr) + width in width */
};

struct Abbrev {
    static const unsigned kMax = 24;
    AbbrevOp ops[kMax]; unsigned nops = 0;
    bool add(const AbbrevOp &o) { if (nops >= kMax) return false; ops[nops++] = o; return true; }
};

struct AbbrevSet {
    static const unsigned kMax = 40;
    Abbrev list[kMax]; unsigned n = 0;
    bool add(const Abbrev &a) { if (n >= kMax) return false; list[n++] = a; return true; }
    const Abbrev *get(unsigned id, unsigned nlocal) const {
        if (id < nlocal) return 0;                    /* caller resolves local first */
        unsigned j = id - nlocal;
        return j < n ? &list[j] : 0;
    }
};

struct Blob { size_t off; size_t bytes; };

/* Decode one abbreviated record body; returns false on malformed input. */
static bool decode_abbrev(const Abbrev &a, Reader &r, uint64_t *vals, unsigned maxvals,
                          unsigned &nvals, Blob *blob) {
    nvals = 0;
    for (unsigned i = 0; i < a.nops; ++i) {
        const AbbrevOp &op = a.ops[i];
        if (op.kind == AbbrevOp::Lit) {
            if (nvals < maxvals) vals[nvals++] = op.lit;
            continue;
        }
        if (op.kind == AbbrevOp::Array) {
            unsigned n = r.vbr(6);
            unsigned ekind = op.elt;                   /* element encoding embedded in op */
            unsigned ewidth = op.width;
            if (ekind == AbbrevOp::Lit) { continue; }
            if (ekind == AbbrevOp::Char6) {
                for (unsigned k = 0; k < n; ++k) {
                    unsigned c = r.read(6);
                    if (nvals < maxvals) vals[nvals++] = (unsigned char)kChar6[c & 63];
                }
                continue;
            }
            if (ekind == AbbrevOp::Fixed || ekind == AbbrevOp::Vbr) {
                for (unsigned k = 0; k < n; ++k) {
                    uint64_t v = (ekind == AbbrevOp::Fixed) ? r.read(ewidth) : r.vbr(ewidth);
                    if (nvals < maxvals) vals[nvals++] = v;
                }
                continue;
            }
            if (ekind == AbbrevOp::Blob) {
                unsigned bn = r.vbr(6); r.align();
                if (nvals + 1 <= maxvals) { vals[nvals++] = bn; }
                for (unsigned k = 0; k < bn; ++k)
                    if (nvals < maxvals) vals[nvals++] = r.read(8);
                continue;
            }
            return false;
        }
        if (op.kind == AbbrevOp::Char6) {
            unsigned c = r.read(6);
            if (nvals < maxvals) vals[nvals++] = (unsigned char)kChar6[c & 63];
            continue;
        }
        if (op.kind == AbbrevOp::Blob) {
            unsigned bn = r.vbr(6); r.align();
            size_t off = (size_t)r.wi * 4;
            r.wi += (bn + 3) / 4; r.bt = 0;            /* writer tail-pads */
            if (blob && !blob->bytes) { blob->off = off; blob->bytes = bn; }
            continue;
        }
        uint64_t v = (op.kind == AbbrevOp::Fixed) ? r.read(op.width) : r.vbr(op.width);
        if (nvals < maxvals) vals[nvals++] = v;
    }
    return true;
}

static bool parse_abbrev_body(Reader &r, Abbrev &out) {
    unsigned n = (unsigned)r.vbr(5);
    if (n == 0 || n > 16) return false;
    struct Raw { unsigned kind; uint64_t lit; unsigned enc; unsigned width; };
    Raw raw[24];
    for (unsigned i = 0; i < n && i < 24; ++i) {
        if (r.read(1)) { raw[i].kind = 0; raw[i].lit = r.vbr(8); }
        else {
            unsigned enc = r.read(3);
            raw[i].enc = enc;
            raw[i].width = (enc == 1 || enc == 2) ? (unsigned)r.vbr(5) : 0;
            raw[i].kind = 1;
        }
    }
    out.nops = 0;
    for (unsigned i = 0; i < n; ++i) {
        if (raw[i].kind == 0) { AbbrevOp o; o.kind = AbbrevOp::Lit; o.lit = raw[i].lit; out.add(o); continue; }
        unsigned enc = raw[i].enc;
        if (enc == 1) { AbbrevOp o; o.kind = AbbrevOp::Fixed; o.width = raw[i].width; out.add(o); }
        else if (enc == 2) { AbbrevOp o; o.kind = AbbrevOp::Vbr; o.width = raw[i].width; out.add(o); }
        else if (enc == 4) { AbbrevOp o; o.kind = AbbrevOp::Char6; out.add(o); }
        else if (enc == 5) { AbbrevOp o; o.kind = AbbrevOp::Blob; out.add(o); }
        else if (enc == 3) {
            if (i + 1 >= n) return false;              /* element is next sibling */
            ++i;
            if (raw[i].kind == 0) return false;        /* literal element invalid */
            unsigned e2 = raw[i].enc;
            AbbrevOp o; o.kind = AbbrevOp::Array;
            if (e2 == 1) { o.elt = AbbrevOp::Fixed; o.width = raw[i].width; }
            else if (e2 == 2) { o.elt = AbbrevOp::Vbr; o.width = raw[i].width; }
            else if (e2 == 4) { o.elt = AbbrevOp::Char6; o.width = 0; }
            else if (e2 == 5) { o.elt = AbbrevOp::Blob; o.width = 0; }
            else return false;
            out.add(o);
        }
        else return false;
    }
    return true;
}

/* per-block scope during walk */
struct Scope { unsigned width; unsigned end; AbbrevSet local; };

} // namespace pearl_air
