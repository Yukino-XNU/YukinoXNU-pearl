/* SPDX-License-Identifier: MIT */
/* Host unit test verifying MT6895 GCE-D CMDQ 64-bit instruction encodings
 * and dual-pipe flip packet generation against mainline mtk-cmdq-helper-ext. */
#include <lk/pearl_gce_cmdq.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

/* Exact Linux mainline struct cmdq_instruction layout (little-endian). */
struct mainline_cmdq_inst {
    lk_u16 arg_c;
    lk_u16 arg_b;
    lk_u16 arg_a;
    unsigned char s_op : 5;
    unsigned char arg_c_type : 1;
    unsigned char arg_b_type : 1;
    unsigned char arg_a_type : 1;
    unsigned char op;
};

static struct mainline_cmdq_inst unpack(lk_u64 word)
{
    struct mainline_cmdq_inst inst;
    assert(sizeof(inst) == 8);
    memcpy(&inst, &word, sizeof(inst));
    return inst;
}

int main(void)
{
    /* 1. Address shift + mminfra offset conversion. */
    lk_u32 enc = 0;
    assert(pearl_gce_encode_addr(0x54000000ULL, PEARL_GCE_MMINFRA_DEFAULT, &enc) == 0);
    assert(enc == (0x94000000U >> 3));
    assert(pearl_gce_encode_addr(0x54000000ULL, 0ULL, &enc) == 0);
    assert(enc == (0x54000000U >> 3));
    assert(pearl_gce_encode_addr(0x54000004ULL, 0ULL, &enc) != 0); /* unaligned */
    assert(pearl_gce_encode_addr(1ULL << 35, 0ULL, &enc) != 0);    /* > 35-bit */
    assert(pearl_gce_encode_addr(0x54000000ULL, 0ULL, NULL) != 0);

    /* 2. Exact 64-bit encodings for every primitive instruction. */
    assert(pearl_gce_clear_event(0x139U) == 0x2000013980000000ULL);
    assert(pearl_gce_wfe(0x139U) == 0x2000013980008001ULL);
    assert(pearl_gce_assign_spr0(0x1400U) == 0xa080000000001400ULL);
    assert(pearl_gce_assign_spr0(0x1440U) == 0xa080000000001440ULL);
    assert(pearl_gce_write_s_spr0(0x4f40U, 0x53c58000U) == 0x90004f4253c58000ULL);
    assert(pearl_gce_write_s_spr0(0x4f4cU, 0x00000001U) == 0x90004f4e00000001ULL);
    assert(pearl_gce_eoc() == 0x4000000000000001ULL);
    assert(pearl_gce_jump_pass() == 0x1000000000000001ULL);

    /* Verify unpacked mainline bitfields for ASSIGN and WRITE_S. */
    struct mainline_cmdq_inst a = unpack(pearl_gce_assign_spr0(0x1400U));
    assert(a.op == 0xa0 && a.arg_a_type == 1 && a.arg_b_type == 0 && a.arg_c_type == 0);
    assert(a.s_op == 0 && a.arg_a == 0 && a.arg_b == 0 && a.arg_c == 0x1400);

    struct mainline_cmdq_inst w = unpack(pearl_gce_write_s_spr0(0x4f40U, 0x53c58870U));
    assert(w.op == 0x90 && w.arg_a_type == 0 && w.arg_b_type == 0 && w.arg_c_type == 0);
    assert(w.s_op == 0 && w.arg_a == 0x4f42 && w.arg_b == 0x53c5 && w.arg_c == 0x8870);

    /* 3. Packet builders: noop, eof_probe, dual_flip. */
    lk_u64 buf[16];
    assert(pearl_gce_build_noop(buf, 2) == 0);
    assert(pearl_gce_build_noop(buf, 16) == PEARL_GCE_NOOP_INSTS);
    assert(buf[0] == pearl_gce_clear_event(PEARL_GCE_EVENT_DSI0_EOF) &&
           buf[1] == pearl_gce_eoc() && buf[2] == pearl_gce_jump_pass());

    assert(pearl_gce_build_eof_probe(buf, 3, PEARL_GCE_EVENT_DSI0_EOF) == 0);
    assert(pearl_gce_build_eof_probe(buf, 16, 0x400U) == 0);
    assert(pearl_gce_build_eof_probe(buf, 16, PEARL_GCE_EVENT_DSI0_EOF) == PEARL_GCE_EOF_PROBE_INSTS);
    assert(buf[0] == 0x2000013980000000ULL);
    assert(buf[1] == 0x2000013980008001ULL);
    assert(buf[2] == 0x4000000000000001ULL);
    assert(buf[3] == 0x1000000000000001ULL);

    /* Dual-pipe flip packet with 36-bit physical address (tests ADDR + ADDR_MSB). */
    const lk_u64 left_pa = 0x153c58000ULL;
    const lk_u64 right_pa = left_pa + 0x870ULL;
    assert(pearl_gce_build_dual_flip(buf, 9, PEARL_GCE_EVENT_DSI0_EOF,
        0x14004f40U, 0x14004f4cU, left_pa, 0x14404f40U, 0x14404f4cU, right_pa) == 0);
    assert(pearl_gce_build_dual_flip(buf, 16, PEARL_GCE_EVENT_DSI0_EOF,
        0x14004f40U, 0x14014f4cU, left_pa, 0x14404f40U, 0x14404f4cU, right_pa) == 0);
    assert(pearl_gce_build_dual_flip(buf, 16, PEARL_GCE_EVENT_DSI0_EOF,
        0x14004f40U, 0x14004f4cU, 1ULL << 36, 0x14404f40U, 0x14404f4cU, right_pa) == 0);

    unsigned n = pearl_gce_build_dual_flip(buf, 16, PEARL_GCE_EVENT_DSI0_EOF,
        0x14004f40U, 0x14004f4cU, left_pa,
        0x14404f40U, 0x14404f4cU, right_pa);
    assert(n == PEARL_GCE_DUAL_FLIP_INSTS);
    assert(buf[0] == 0x2000013980000000ULL);
    assert(buf[1] == 0x2000013980008001ULL);
    assert(buf[2] == 0xa080000000001400ULL);
    assert(buf[3] == 0x90004f4253c58000ULL);
    assert(buf[4] == 0x90004f4e00000001ULL);
    assert(buf[5] == 0xa080000000001440ULL);
    assert(buf[6] == 0x90004f4253c58870ULL);
    assert(buf[7] == 0x90004f4e00000001ULL);
    assert(buf[8] == 0x4000000000000001ULL);
    assert(buf[9] == 0x1000000000000001ULL);

    /* 4. MT6895 MDP IOMMU ARMv7s MTK_EXT 1 MiB L1 section PTE encoding. */
    assert(pearl_gce_iommu_section_pte(0x54888000ULL) == 0x548b1002U);
    assert(pearl_gce_iommu_section_pte(0x154888000ULL) == (0x548b1002U | (1U << 9)));
    assert(pearl_gce_iommu_section_pte(0x254888000ULL) == (0x548b1002U | (1U << 4)));
    assert(pearl_gce_iommu_section_pte(0x454888000ULL) == (0x548b1002U | (1U << 5)));

    puts("MT6895 GCE-D CMDQ instruction encoding & dual-pipe flip packet tests PASS");
    return 0;
}
