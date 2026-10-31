/*
 * MediaTek MT6895 UFS host probe for the pearl boot shim.
 *
 * The Qualcomm nabu shim poked its own UFS controller; pearl has a MediaTek
 * UFSHCI at 0x112b0000 whose reference clock, device reset and UniPro quirks
 * live behind the MediaTek SiP service. This is the platform part of
 * Mu-Silicium's MtkUfsDxe (ufs_mtk_* in mainline ufs-mediatek):
 *
 *   REFCLK request -> device reset (SiP 0xC2000276 cmd 2) -> CLK_CG ->
 *   HCE 0 -> HCE 1 (controller runs its own UniPro init) -> AHIT ->
 *   DME_SET(UNIPROPOWERDOWNCONTROL=0) -> DME_SET(PA_LOCAL_TX_LCC_ENABLE=0) ->
 *   clear deep stall in VS_SAVEPOWERCONTROL -> LINK_STARTUP twice
 *
 * The boot flow only uses it as a diagnostic and as the future source of the
 * NABUXNU payload when the boot ramdisk path is unavailable: LK already read
 * the boot image from this controller, so its clocks are up.
 */
#include "console.h"

#define UFS_BASE		0x112b0000UL
#define REG_AHIT		0x18
#define REG_IS			0x20
#define REG_HCS			0x30
#define REG_HCE			0x34
#define REG_UIC_CMD		0x90
#define REG_UIC_ARG1		0x94
#define REG_UIC_ARG2		0x98
#define REG_UIC_ARG3		0x9C
#define REG_XOUFS_CTRL		0x140
#define REG_REFCLK_CTRL		0x144

#define XOUFS_CTRL_CLK_CG	(1u << 7)
#define REFCLK_REQUEST		1u
#define REFCLK_ACK		2u
#define IS_UCCS			(1u << 10)

#define UIC_DME_GET		0x01
#define UIC_DME_SET		0x02
#define UIC_DME_LINK_STARTUP	0x16

#define MIB_ATTR(mib)		((uint32_t)(mib) << 16)
#define MIB_UNIPROPOWERDOWN	0xD0A8
#define MIB_SAVEPOWER		0xD0A6
#define MIB_LOCAL_TX_LCC	0x155E

#define MTK_SIP_UFS_CONTROL	0xC2000276ULL
#define UFS_SIP_DEVICE_RESET	2ULL

static inline uint32_t ufs_rd(uint32_t off)
{
	return *(volatile uint32_t *)(UFS_BASE + off);
}

static inline void ufs_wr(uint32_t off, uint32_t value)
{
	*(volatile uint32_t *)(UFS_BASE + off) = value;
}

static inline uint64_t shim_cntpct(void)
{
	uint64_t v;
	__asm__ volatile("mrs %0, cntpct_el0" : "=r"(v));
	return v;
}

static inline uint64_t shim_cntfrq(void)
{
	uint64_t v;
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
	return v;
}

static void shim_udelay(uint32_t us)
{
	uint64_t end = shim_cntpct() + (shim_cntfrq() / 1000000) * us;
	while (shim_cntpct() < end) {
		__asm__ volatile("yield");
	}
}

static void shim_mdelay(uint32_t ms)
{
	shim_udelay(ms * 1000);
}

static uint64_t mtk_sip_ufs(uint64_t arg1, uint64_t arg2)
{
	register uint64_t x0 __asm__("x0") = MTK_SIP_UFS_CONTROL;
	register uint64_t x1 __asm__("x1") = arg1;
	register uint64_t x2 __asm__("x2") = arg2;
	__asm__ volatile("smc #0" : "+r"(x0) : "r"(x1), "r"(x2)
			 : "x3", "x4", "x5", "x6", "x7", "memory");
	return x0;
}

/* One UIC command; returns the DME_GET value and the result code via *ok. */
static uint32_t ufs_uic(uint32_t opcode, uint32_t arg1, uint32_t arg2, uint32_t arg3, uint32_t *ok)
{
	uint32_t value;

	/* Consecutive DME commands need a gap (ufshcd_add_delay_before_dme_cmd). */
	shim_mdelay(1);
	value = ufs_rd(REG_IS);
	if (value & IS_UCCS) {
		ufs_wr(REG_IS, value);
	}
	ufs_wr(REG_UIC_ARG1, arg1);
	ufs_wr(REG_UIC_ARG2, arg2);
	ufs_wr(REG_UIC_ARG3, arg3);
	ufs_wr(REG_UIC_CMD, opcode);

	for (int i = 0; i < 1000; i++) {
		if (ufs_rd(REG_IS) & IS_UCCS) {
			break;
		}
		shim_mdelay(1);
	}
	if (ok != 0) {
		*ok = (ufs_rd(REG_UIC_ARG2) & 0xffu) == 0;
	}
	return ufs_rd(REG_UIC_ARG3);
}

void mtkufs_probe(void)
{
	uint32_t value, ok = 0;

	con_str("UFS", "MT6895 host @0x112b0000");
	ufs_wr(REG_XOUFS_CTRL, ufs_rd(REG_XOUFS_CTRL) | XOUFS_CTRL_CLK_CG);

	/* Reference clock request, then wait for the acknowledge bit. */
	value = ufs_rd(REG_REFCLK_CTRL);
	ufs_wr(REG_REFCLK_CTRL, value | REFCLK_REQUEST);
	for (int i = 0; i < 300; i++) {
		value = ufs_rd(REG_REFCLK_CTRL);
		if (((value & REFCLK_ACK) >> 1) == (value & REFCLK_REQUEST)) {
			break;
		}
		shim_mdelay(1);
	}
	con_hex("UFS REFCLK", ufs_rd(REG_REFCLK_CTRL));

	/* Device reset behind the MediaTek SiP service. */
	con_hex("UFS RST a", mtk_sip_ufs(UFS_SIP_DEVICE_RESET, 0));
	ufs_wr(REG_HCE, 0);
	for (int i = 0; i < 100; i++) {
		if ((ufs_rd(REG_HCE) & 1u) == 0) {
			break;
		}
		shim_mdelay(1);
	}
	shim_udelay(20);
	con_hex("UFS RST d", mtk_sip_ufs(UFS_SIP_DEVICE_RESET, 1));
	shim_mdelay(15);

	/* HCE cycle: the controller runs its own UniPro reset and enable. */
	ufs_wr(REG_HCE, 0);
	for (int i = 0; i < 100; i++) {
		if ((ufs_rd(REG_HCE) & 1u) == 0) {
			break;
		}
		shim_mdelay(1);
	}
	ufs_wr(REG_HCE, 1);
	shim_mdelay(2);
	for (int i = 0; i < 500; i++) {
		if (ufs_rd(REG_HCE) & 1u) {
			break;
		}
		shim_mdelay(1);
	}
	con_hex2("UFS HCE", "hce=", ufs_rd(REG_HCE), "hcs=", ufs_rd(REG_HCS));
	ufs_wr(REG_AHIT, 0x17FF);

	/* ufs_mtk_pre_link. */
	ok = 0;
	ufs_uic(UIC_DME_SET, MIB_ATTR(MIB_UNIPROPOWERDOWN), 0, 0, &ok);
	con_hex("UFS DME pwr", ok);
	ok = 0;
	ufs_uic(UIC_DME_SET, MIB_ATTR(MIB_LOCAL_TX_LCC), 0, 0, &ok);
	con_hex("UFS DME lcc", ok);
	ok = 0;
	value = ufs_uic(UIC_DME_GET, MIB_ATTR(MIB_SAVEPOWER), 0, 0, &ok);
	con_hex2("UFS DME save", "val=", value, "ok=", ok);
	if (ok) {
		ufs_uic(UIC_DME_SET, MIB_ATTR(MIB_SAVEPOWER), 0, value & ~(1u << 6), &ok);
		con_hex("UFS DME set", ok);
	}

	/* The generic driver (and the kernel) start the link twice. */
	ok = 0;
	ufs_uic(UIC_DME_LINK_STARTUP, 0, 0, 0, &ok);
	con_hex("UFS LINK 1", ok);
	shim_mdelay(1);
	ok = 0;
	ufs_uic(UIC_DME_LINK_STARTUP, 0, 0, 0, &ok);
	con_hex("UFS LINK 2", ok);
	con_hex2("UFS final", "hcs=", ufs_rd(REG_HCS), "hce=", ufs_rd(REG_HCE));
}

/*
 * The MediaTek top-rgu watchdog. LK arms it while loading the boot image and
 * nothing petted it after we jumped into XNU, so long boots were reset from
 * under us. Restart it once, then disable it (key 0x22 in the top byte) and
 * hold the counter in reset.
 */
#define TOPRGU_BASE   0x10007000UL
#define TOPRGU_WDT_MODE    0x00
#define TOPRGU_WDT_RESTART 0x08
#define TOPRGU_WDT_SWRST   0x14
#define TOPRGU_WDT_KEY     0x22000000UL

void
mtk_wdt_pet(void)
{
	volatile uint32_t *w = (volatile uint32_t *)TOPRGU_BASE;
	/* Only reload the counter: writing MODE/SWRST with a guessed layout on
	 * MT6895 proved unsafe (SError later in boot). */
	w[TOPRGU_WDT_RESTART / 4] = 1;
	__asm__ volatile("dsb sy" ::: "memory");
}
