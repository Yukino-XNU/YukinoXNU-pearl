/* SPDX-License-Identifier: MIT */
/* Mali CSF section format and 4-KiB ARM LPAE tables, following Panthor and
 * the stock kbase/X9 reference. No protected sections or host imports. */
#include <lk/pearl_csf.h>
#if defined(KERNEL)
#include <libkern/libkern.h>
#else
#include <string.h>
#endif

static lk_u32 word(const unsigned char *p)
{
    return (lk_u32)p[0] | (lk_u32)p[1] << 8 | (lk_u32)p[2] << 16 | (lk_u32)p[3] << 24;
}

static int allocate(struct pearl_csf_plan *p, unsigned bytes, unsigned align,
                    unsigned *offset)
{
    unsigned at = (p->used + align - 1) & ~(align - 1);
    if (at > p->bytes || bytes > p->bytes - at) return 0;
    *offset = at;
    p->used = at + bytes;
    memset(p->pool + at, 0, bytes);
    return 1;
}

static int table(struct pearl_csf_plan *p)
{
    unsigned at;
    if (p->tables == PEARL_CSF_MAX_TABLES || !allocate(p, 4096, 4096, &at)) return -1;
    unsigned n = p->tables++;
    p->table_offsets[n] = at;
    return (int)n;
}

static int map_page(struct pearl_csf_plan *p, unsigned va, lk_u64 pa, unsigned flags)
{
    unsigned n = 0;
    for (unsigned level = 0; level < 3; ++level) {
        lk_u64 *entries = (lk_u64 *)(p->pool + p->table_offsets[n]);
        unsigned slot = ((lk_u64)va >> (39 - level * 9)) & 511;
        lk_u64 entry = entries[slot];
        if (!entry) {
            int next = table(p);
            if (next < 0) return 0;
            entries[slot] = (p->pa + p->table_offsets[next]) | 3;
            n = (unsigned)next;
        } else {
            if ((entry & 3) != 3) return 0;
            lk_u64 address = entry & 0x000000fffffff000ULL;
            for (n = 0; n < p->tables; ++n)
                if (p->pa + p->table_offsets[n] == address) break;
            if (n == p->tables) return 0;
        }
    }
    lk_u64 *entries = (lk_u64 *)(p->pool + p->table_offsets[n]);
    unsigned slot = (va >> 12) & 511;
    if (entries[slot]) return 0;
    /* Index0 is Normal-NC in this probe, NS shareability, AF=1.
     * AP[2:1]=01 for RW,11 for RO; set XN on non-executable sections. */
    entries[slot] = pa | 0x403ULL | ((flags & 2) ? 0x40ULL : 0xc0ULL) |
        ((flags & 4) ? 0 : 1ULL << 54);
    ++p->pages;
    return 1;
}

static int region(struct pearl_csf_plan *p, unsigned start, unsigned end,
                  unsigned flags, const unsigned char *data, unsigned length)
{
    unsigned at, bytes = end - start;
    if (start >= end || ((start | end) & 4095) || !(flags & 1) ||
        length > bytes || p->regions == PEARL_CSF_MAX_REGIONS) return 0;
    for (unsigned i = 0; i < p->regions; ++i)
        if (start < p->region[i].end && p->region[i].start < end) return 0;
    if (!allocate(p, bytes, 16384, &at)) return 0;
    if (length) memcpy(p->pool + at, data, length);
    for (unsigned off = 0; off < bytes; off += 4096)
        if (!map_page(p, start + off, p->pa + at + off, flags)) return 0;
    p->region[p->regions++] = (struct pearl_csf_region){start, end, flags, at};
    return 1;
}

void *pearl_csf_address(const struct pearl_csf_plan *p, lk_u32 va, unsigned bytes, int write)
{
    if (!bytes || (lk_u64)va + bytes > 0x100000000ULL) return NULL;
    for (unsigned i = 0; i < p->regions; ++i) {
        const struct pearl_csf_region *r = &p->region[i];
        if (va >= r->start && (lk_u64)va + bytes <= r->end && (!write || (r->flags & 2)))
            return p->pool + r->offset + (va - r->start);
    }
    return NULL;
}

static int set_word(struct pearl_csf_plan *p, unsigned va, unsigned value)
{
    /* Pearl trace fixups live in its read-only 4-KiB config region. The
     * host initializes it before publication; GPU permissions remain RO. */
    unsigned char *out = pearl_csf_address(p, va, 4, 0);
    if (!out || va > 4092 || (va & 3)) return 0;
    memcpy(out, &value, 4);
    return 1;
}

int pearl_csf_private_init(struct pearl_csf_plan *p, void *pool, lk_u64 pa, unsigned bytes)
{
    memset(p,0,sizeof(*p));
    if (!pool || ((lk_uptr)pool&16383) || (pa&16383) || pa<0x40000000ULL ||
        bytes<4096 || bytes>PEARL_CSF_POOL_BYTES || pa>0x100000000ULL-bytes) return 0;
    p->pool=pool;p->pa=pa;p->bytes=bytes;
    if (table(p)!=0) return 0;
    p->root=pa+p->table_offsets[0];return 1;
}

int pearl_csf_add_region(struct pearl_csf_plan *p, unsigned va, unsigned bytes, unsigned flags)
{
    if (!bytes || va>0xffffffffU-bytes) return 0;
    return region(p,va,va+bytes,flags,NULL,0);
}

int pearl_csf_prepare(struct pearl_csf_plan *p, const unsigned char *fw, unsigned length,
                      void *pool, lk_u64 pa, unsigned bytes)
{
    memset(p, 0, sizeof(*p));
    if (!fw || length < 20 || !pool || ((lk_uptr)pool & 16383) ||
        (pa & 16383) || pa < 0x40000000ULL || bytes > PEARL_CSF_POOL_BYTES ||
        bytes < 4096 || pa > 0x100000000ULL - bytes) return 0;
    if (word(fw) != 0xc3f13a6e || fw[4] != 1 || fw[5] || fw[6] || fw[7] || word(fw+12)) return 0;
    unsigned end = word(fw+16);
    if (end < 20 || (end & 3) || end > length) return 0;
    p->pool = pool; p->pa = pa; p->bytes = bytes;
    if (table(p) != 0) return 0;
    p->root = pa + p->table_offsets[0];
    unsigned executable = 0, shared = 0;
    for (unsigned at = 20; at < end;) {
        if (end - at < 4) return 0;
        unsigned header = word(fw+at), size = (header >> 8) & 255, kind = header & 255;
        if (size < 4 || (size & 3) || size > end - at) return 0;
        if (!kind) {
            if (size < 24) return 0;
            unsigned flags = word(fw+at+4), start = word(fw+at+8), stop = word(fw+at+12);
            unsigned first = word(fw+at+16), last = word(fw+at+20);
            if ((flags & ~0xc000003fU) || start >= stop || ((start | stop) & 4095) ||
                last < first || last > length || last-first > stop-start ||
                (last > first && first < end)) return 0;
            if (start == 0x04000000 && (!(flags & (1U<<30)) || (flags & 32) || last-first < 32)) return 0;
            if (!(flags & 32)) {
                if (!region(p, start, stop, flags, fw+first, last-first)) return 0;
                if (flags & 4) ++executable;
                if (start == 0x04000000) ++shared;
            }
        } else if (!(header & 0x80000000U)) return 0;
        at += size;
    }
    if (!executable || shared != 1) return 0;
    /* Optional trace metadata holds pointers in firmware-owned RW sections.
     * Supply valid owned storage, with all enable-mask words left zero. */
    unsigned cursor = 0x04100000;
    for (unsigned at = 20; at < end;) {
        unsigned header = word(fw+at), size = (header >> 8) & 255;
        if ((header & 255) == 3) {
            if (size < 36 || p->traces == 8) return 0;
            const unsigned char *e = fw+at+4;
            unsigned bits = word(e+24), slots[5];
            if (bits > 1024) return 0;
            for (unsigned i = 0; i < 5; ++i) slots[i] = word(e+4+i*4);
            if ((lk_u64)slots[4]+((bits+31)/32)*4 > 0x100000000ULL) return 0;
            if (!region(p, cursor, cursor+32768, 3, NULL, 0) ||
                !set_word(p, slots[0], 16384) || !set_word(p, slots[1], cursor+16384) ||
                !set_word(p, slots[2], cursor+16448) || !set_word(p, slots[3], cursor)) return 0;
            for (unsigned i = 0; i < (bits+31)/32; ++i)
                if (!set_word(p, slots[4]+i*4, 0)) return 0;
            cursor += 32768; ++p->traces;
        }
        at += size;
    }
    return 1;
}
