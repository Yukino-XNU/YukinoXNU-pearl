/* SPDX-License-Identifier: MIT */
/* MT6895 GCE-D (0x1e980000) CMDQ instruction encoder & dual-pipe flip packet
 * builder, matching Linux mainline mt6895 (mtk-cmdq-mailbox-ext / helper-ext). */
#pragma once
#include <lk/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/* GCE-D (display) MMIO base and MT6895 platform parameters (gce_plat_v5). */
#define PEARL_GCE_D_BASE            0x1e980000ULL
#define PEARL_GCE_MMINFRA_CFG_BASE  0x1e800000ULL
#define PEARL_GCE_DISP_IOMMU_BASE   0x1e802000ULL
#define PEARL_GCE_MDP_IOMMU_BASE    0x1e810000ULL

#define PEARL_GCE_SHIFT             3U
#define PEARL_GCE_MMINFRA_DEFAULT   0x40000000ULL
#define PEARL_GCE_DISP_THR          0U
#define PEARL_GCE_DISP_PRIO         4U
#define PEARL_GCE_INST_SIZE         8U

/* Global GCE-D register offsets (all within the first 4 KiB page). */
#define PEARL_GCE_CURR_IRQ_STATUS   0x010U
#define PEARL_GCE_THR_SLOT_CYCLES   0x030U
#define PEARL_GCE_BUS_GCTL          0x040U
#define PEARL_GCE_GCTL_VALUE        0x048U
#define PEARL_GCE_OUTPIN_EVENT      0x04cU
#define PEARL_GCE_SYNC_TOKEN_ID     0x060U
#define PEARL_GCE_SYNC_TOKEN_VAL    0x064U
#define PEARL_GCE_SYNC_TOKEN_UPD    0x068U
#define PEARL_GCE_TPR_MASK          0x0d0U

/* Global GCE-D control values (mtk-cmdq-mailbox-ext.c). */
#define PEARL_GCE_SLOT_CYCLES_VAL   0x3200U
#define PEARL_GCE_ULTRA_EN          0x00000001U
#define PEARL_GCE_GCTL_DDR_SW       0x00070007U
#define PEARL_GCE_TPR_EN            0x80000000U

/* Per-thread register block: base + 0x100 + 0x80 * t (t = 0..14 fit in 4 KiB). */
#define PEARL_GCE_THR_OFF(t)        (0x100U + 0x80U * (t))
#define PEARL_GCE_THR_WARM_RESET    0x00U
#define PEARL_GCE_THR_ENABLE_TASK   0x04U
#define PEARL_GCE_THR_SUSPEND_TASK  0x08U
#define PEARL_GCE_THR_CURR_STATUS   0x0cU
#define PEARL_GCE_THR_IRQ_STATUS    0x10U
#define PEARL_GCE_THR_IRQ_ENABLE    0x14U
#define PEARL_GCE_THR_SECURITY      0x18U
#define PEARL_GCE_THR_CURR_ADDR     0x20U
#define PEARL_GCE_THR_END_ADDR      0x24U
#define PEARL_GCE_THR_WAIT_TOKEN    0x30U
#define PEARL_GCE_THR_CFG           0x40U
#define PEARL_GCE_THR_INST_CYCLES   0x50U

/* Thread status / IRQ / control bits. */
#define PEARL_GCE_THR_DO_WARM_RESET 0x1U
#define PEARL_GCE_THR_ENABLED       0x1U
#define PEARL_GCE_THR_DISABLED      0x0U
#define PEARL_GCE_THR_SUSPEND       0x1U
#define PEARL_GCE_THR_RESUME        0x0U
#define PEARL_GCE_THR_SUSPENDED     0x2U
#define PEARL_GCE_IRQ_DONE          0x01U
#define PEARL_GCE_IRQ_ERROR         0x12U
#define PEARL_GCE_IRQ_EN            (PEARL_GCE_IRQ_DONE | PEARL_GCE_IRQ_ERROR)
#define PEARL_GCE_THR_IS_WAITING    0x80000000U

/* MT6895 display hardware GCE event IDs (mt6895.dtsi). */
#define PEARL_GCE_EVENT_DSI0_SOF0   0x116U
#define PEARL_GCE_EVENT_DSI0_EOF    0x139U
#define PEARL_GCE_EVENT_MUTEX0_EOF  0x156U
#define PEARL_GCE_EVENT_MAX         0x3ffU

/* 64-bit CMDQ v3 opcodes and field flags (mtk-cmdq-mailbox-ext.h). */
#define PEARL_GCE_OP_JUMP           0x10U
#define PEARL_GCE_OP_WFE            0x20U
#define PEARL_GCE_OP_EOC            0x40U
#define PEARL_GCE_OP_WRITE_S        0x90U
#define PEARL_GCE_OP_LOGIC          0xa0U

#define PEARL_GCE_WFE_UPDATE        0x80000000U
#define PEARL_GCE_WFE_WAIT          0x00008000U
#define PEARL_GCE_WFE_WAIT_VAL      0x00000001U
#define PEARL_GCE_EOC_IRQ_EN        0x00000001U
#define PEARL_GCE_ADDR_LOW_BIT      0x0002U
#define PEARL_GCE_SPR_TEMP          0U
#define PEARL_GCE_LOGIC_ASSIGN      0U

#define PEARL_GCE_NOOP_INSTS        2U
#define PEARL_GCE_EOF_PROBE_INSTS   4U
#define PEARL_GCE_DUAL_FLIP_INSTS   10U

/* Convert physical/DMA address to GCE shifted register value: (pa + mminfra) >> 3. */
static inline int pearl_gce_encode_addr(lk_u64 pa, lk_u64 mminfra, lk_u32 *out)
{
    if (!out || (pa & 7ULL) != 0ULL || (mminfra & 7ULL) != 0ULL) return -1;
    if (pa > ~mminfra) return -1;
    lk_u64 sum = pa + mminfra;
    lk_u64 shifted = sum >> PEARL_GCE_SHIFT;
    if (shifted > 0xffffffffULL) return -1;
    *out = (lk_u32)shifted;
    return 0;
}

/* Little-endian 64-bit CMDQ instruction word (struct cmdq_instruction). */
static inline lk_u64 pearl_gce_inst(unsigned op, unsigned a_t, unsigned b_t,
    unsigned c_t, unsigned s_op, lk_u16 arg_a, lk_u16 arg_b, lk_u16 arg_c)
{
    return ((lk_u64)(op & 0xffU) << 56) |
           ((lk_u64)(a_t & 1U) << 55) |
           ((lk_u64)(b_t & 1U) << 54) |
           ((lk_u64)(c_t & 1U) << 53) |
           ((lk_u64)(s_op & 0x1fU) << 48) |
           ((lk_u64)arg_a << 32) |
           ((lk_u64)arg_b << 16) |
           ((lk_u64)arg_c);
}

static inline lk_u64 pearl_gce_clear_event(lk_u16 event)
{
    const lk_u32 opt = PEARL_GCE_WFE_UPDATE;
    return pearl_gce_inst(PEARL_GCE_OP_WFE, 0U, 0U, 0U, 0U,
        event, (lk_u16)(opt >> 16), (lk_u16)(opt & 0xffffU));
}

static inline lk_u64 pearl_gce_wfe(lk_u16 event)
{
    const lk_u32 opt = PEARL_GCE_WFE_UPDATE | PEARL_GCE_WFE_WAIT |
        PEARL_GCE_WFE_WAIT_VAL;
    return pearl_gce_inst(PEARL_GCE_OP_WFE, 0U, 0U, 0U, 0U,
        event, (lk_u16)(opt >> 16), (lk_u16)(opt & 0xffffU));
}

static inline lk_u64 pearl_gce_assign_spr0(lk_u32 value)
{
    return pearl_gce_inst(PEARL_GCE_OP_LOGIC, 1U, 0U, 0U,
        PEARL_GCE_LOGIC_ASSIGN, PEARL_GCE_SPR_TEMP,
        (lk_u16)(value >> 16), (lk_u16)(value & 0xffffU));
}

static inline lk_u64 pearl_gce_write_s_spr0(lk_u16 reg_low, lk_u32 value)
{
    return pearl_gce_inst(PEARL_GCE_OP_WRITE_S, 0U, 0U, 0U,
        PEARL_GCE_SPR_TEMP, (lk_u16)(reg_low | PEARL_GCE_ADDR_LOW_BIT),
        (lk_u16)(value >> 16), (lk_u16)(value & 0xffffU));
}

static inline lk_u64 pearl_gce_eoc(void)
{
    return pearl_gce_inst(PEARL_GCE_OP_EOC, 0U, 0U, 0U, 0U,
        0U, 0U, PEARL_GCE_EOC_IRQ_EN);
}

static inline lk_u64 pearl_gce_jump_pass(void)
{
    const lk_u32 off = PEARL_GCE_INST_SIZE >> PEARL_GCE_SHIFT;
    return pearl_gce_inst(PEARL_GCE_OP_JUMP, 0U, 0U, 0U, 0U,
        0U, (lk_u16)(off >> 16), (lk_u16)(off & 0xffffU));
}

/* Self-Test 1 packet: [EOC, JUMP(+8)] — zero display register writes. */
static inline unsigned pearl_gce_build_noop(lk_u64 *out, unsigned cap)
{
    if (!out || cap < PEARL_GCE_NOOP_INSTS) return 0U;
    out[0] = pearl_gce_eoc();
    out[1] = pearl_gce_jump_pass();
    return PEARL_GCE_NOOP_INSTS;
}

/* Self-Test 2 packet: [CLEAR_EVENT, WFE, EOC, JUMP(+8)] — zero display writes. */
static inline unsigned pearl_gce_build_eof_probe(lk_u64 *out, unsigned cap,
    lk_u16 event)
{
    if (!out || cap < PEARL_GCE_EOF_PROBE_INSTS || event > PEARL_GCE_EVENT_MAX)
        return 0U;
    out[0] = pearl_gce_clear_event(event);
    out[1] = pearl_gce_wfe(event);
    out[2] = pearl_gce_eoc();
    out[3] = pearl_gce_jump_pass();
    return PEARL_GCE_EOF_PROBE_INSTS;
}

/* Atomic hardware-timed dual-pipe OVL flip packet (10 instructions = 80 bytes):
 * waits for hardware DSI0_EOF (0x139), then writes both left and right OVL
 * ADDR + ADDR_MSB back-to-back within < 0.5 us of VFP entry. */
static inline unsigned pearl_gce_build_dual_flip(lk_u64 *out, unsigned cap,
    lk_u16 event,
    lk_u32 left_addr_reg, lk_u32 left_msb_reg, lk_u64 left_phys,
    lk_u32 right_addr_reg, lk_u32 right_msb_reg, lk_u64 right_phys)
{
    if (!out || cap < PEARL_GCE_DUAL_FLIP_INSTS || event > PEARL_GCE_EVENT_MAX)
        return 0U;
    if ((left_addr_reg & 3U) || (left_msb_reg & 3U) ||
        (right_addr_reg & 3U) || (right_msb_reg & 3U))
        return 0U;
    if ((left_addr_reg >> 16) != (left_msb_reg >> 16) ||
        (right_addr_reg >> 16) != (right_msb_reg >> 16))
        return 0U;
    if (left_phys >= (1ULL << 36) || right_phys >= (1ULL << 36))
        return 0U;

    out[0] = pearl_gce_clear_event(event);
    out[1] = pearl_gce_wfe(event);
    out[2] = pearl_gce_assign_spr0(left_addr_reg >> 16);
    out[3] = pearl_gce_write_s_spr0((lk_u16)(left_addr_reg & 0xffffU),
        (lk_u32)(left_phys & 0xffffffffULL));
    out[4] = pearl_gce_write_s_spr0((lk_u16)(left_msb_reg & 0xffffU),
        (lk_u32)((left_phys >> 32) & 0xfULL));
    out[5] = pearl_gce_assign_spr0(right_addr_reg >> 16);
    out[6] = pearl_gce_write_s_spr0((lk_u16)(right_addr_reg & 0xffffU),
        (lk_u32)(right_phys & 0xffffffffULL));
    out[7] = pearl_gce_write_s_spr0((lk_u16)(right_msb_reg & 0xffffU),
        (lk_u32)((right_phys >> 32) & 0xfULL));
    out[8] = pearl_gce_eoc();
    out[9] = pearl_gce_jump_pass();
    return PEARL_GCE_DUAL_FLIP_INSTS;
}

#ifdef __cplusplus
}
#endif
