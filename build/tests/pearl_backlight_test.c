/* SPDX-License-Identifier: MIT */
#include <lk/pearl_backlight.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
struct chip {
    unsigned char regs[256], original[256];
    unsigned calls, writes, fail, ignore;
};
static int bus(void *context, unsigned address, const unsigned char *tx, unsigned nt,
               unsigned char *rx, unsigned nr)
{
    struct chip *c = context;
    assert(address == 0x11 && tx);
    ++c->calls;
    if (c->fail == c->calls) return -1;
    if (nt == 1 && nr == 1) { *rx = c->regs[*tx]; return 0; }
    assert(nt == 2 && nr == 0 && (tx[0] == 4 || tx[0] == 5));
    if (tx[0] == 4) assert((tx[1] & 0xf8) == (c->original[4] & 0xf8));
    ++c->writes;
    if (!c->ignore) c->regs[tx[0]] = tx[1];
    return 0;
}
static void setup(struct chip *c, struct pearl_backlight *s)
{
    memset(c, 0, sizeof(*c));
    for (unsigned i = 0; i < 256; ++i) c->regs[i] = (unsigned char)(i ^ 0xa5);
    c->regs[1] = 0x32; c->regs[2] = 0x30; c->regs[3] = 0xcd;
    c->regs[8] = 0x17; c->regs[4] = 0xa8; c->regs[5] = 0;
    memcpy(c->original, c->regs, 256);
    struct lk_power_bus b = {c, bus};
    assert(pearl_bl_init(s, &b) == 0 && s->ready && !s->failed);
    assert(c->calls == 6 && c->writes == 0 && s->level == 0 && s->code == 0);
    c->calls = 0;
}
static void unchanged(struct chip *c)
{
    for (unsigned i = 0; i < 256; ++i)
        if (i != 4 && i != 5) assert(c->regs[i] == c->original[i]);
}
int main(int argc, char **argv)
{
    struct chip c;
    struct pearl_backlight s;
    setup(&c, &s);
    FILE *out = argc == 2 ? fopen(argv[1], "wb") : NULL;
    assert(argc != 2 || out);
    unsigned previous = 0;
    for (unsigned i = 0; i <= PEARL_BL_MAX; ++i) {
        unsigned code = pearl_bl_code(i);
        assert(code >= previous && code <= 2047);
        previous = code;
        assert(pearl_bl_set(&s, i) == 0 && s.level == i && s.code == code);
        assert((((unsigned)c.regs[5] << 3) | (c.regs[4] & 7)) == code);
        assert(pearl_bl_code(pearl_bl_inverse(code)) == code);
        unchanged(&c);
        if (out) fprintf(out, "%u\n", code);
    }
    if (out) assert(fclose(out) == 0);
    for (int i = PEARL_BL_MAX; i >= 0; --i) assert(pearl_bl_set(&s, (unsigned)i) == 0);
    assert(s.level == 0 && s.code == 0);
    assert(pearl_bl_set(&s, 2000) == 0); /* wake after true zero */
    unsigned calls = c.calls;
    assert(pearl_bl_set(&s, 4096) != 0 && c.calls == calls && !s.failed);
    assert(pearl_bl_set(NULL, 1) != 0);
    for (unsigned fail = 1; fail <= 6; ++fail) {
        setup(&c, &s); c.fail = fail;
        assert(pearl_bl_set(&s, 4095) != 0 && s.failed && s.level == 0);
        calls = c.calls;
        assert(pearl_bl_set(&s, 100) != 0 && calls == c.calls);
        unchanged(&c);
    }
    setup(&c, &s); c.ignore = 1;
    assert(pearl_bl_set(&s, 4095) != 0 && s.failed); /* ACK without effect */
    for (unsigned fail = 1; fail <= 8; ++fail) {
        setup(&c, &s);
        struct lk_power_bus b = {&c, bus};
        memset(&s, 0x5a, sizeof(s));
        struct pearl_backlight before = s;
        if (fail <= 6) c.fail = fail;
        else if (fail == 7) c.regs[2] = 0x31;
        else c.regs[8] = 0;
        assert(pearl_bl_init(&s, &b) != 0 && !memcmp(&before, &s, sizeof(s)) && !c.writes);
    }
    for (unsigned t = 0; t <= 1200; ++t) {
        unsigned up = pearl_bl_fade(0, 4095, t, 1000);
        unsigned down = pearl_bl_fade(4095, 0, t, 1000);
        assert(up <= 4095 && down <= 4095 && up + down == 4095);
        if (t) assert(up >= pearl_bl_fade(0, 4095, t - 1, 1000));
        if (t >= 1000) assert(up == 4095 && down == 0);
    }
    assert(pearl_bl_fade(1000, 20, 1, 0) == 20);
    assert(pearl_bl_fade(0, 4095, 5000, 999999) == 4095);
    assert(pearl_bl_fade(0, 99999, 0, 0) == 4095);
    assert(pearl_bl_inverse(99999) <= 4095 && pearl_bl_code(99999) == pearl_bl_code(4095));
    puts("PASS: all4096 levels in both directions, zero/wake, reserved/config/bias preservation, 6 I/O faults, readback mismatch, read-only probe failures, bounded fades");
}
