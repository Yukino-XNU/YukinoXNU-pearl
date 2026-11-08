/*
 * PEARL internal UFS root device.
 *
 * The Qualcomm UFS host (UFSHCI 2.1) is left enabled with the link up by the
 * bootloader, which loaded our boot image from it. This driver reuses that
 * state: it points the transfer request list at its own memory (verifying the
 * host took it before ringing any doorbell) and issues polled SCSI commands,
 * one at a time, to LUN 0. It finds one GPT partition by name (boot-arg
 * ufsroot=, default "userdata") and exposes it as the BSD disk ufsroot0
 * (rufsroot0), with 512-byte logical sectors over the device's 4 KiB blocks.
 * Root on it with rd=ufsroot0.
 *
 * All DMA goes through one physically contiguous allocation (descriptors and
 * a 1 MiB bounce buffer); the host is not cache coherent, so caches are
 * cleaned/invalidated around each command.
 *
 * Writes are refused unless boot-arg ufsrw=1 is set. Every write is checked
 * against the partition bounds again right before it is issued, so nothing
 * outside the named partition can be written.
 */
#if defined(ARM64_BOARD_CONFIG_PEARL) || defined(ARM64_BOARD_CONFIG_VMAPPLE)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/buf.h>
#include <sys/conf.h>
#include <sys/msgbuf.h>
#include <sys/disk.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/proc_internal.h>	/* debug: p_comm/p_stat in the watchdog dump */
#include <sys/resourcevar.h>	/* debug: p_stats->p_ru CPU time */
#include <sys/signalvar.h>	/* debug: kill a stuck mount helper */
#include <sys/uio.h>
#include <miscfs/devfs/devfs.h>
#include <kern/locks.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <machine/machine_routines.h>
#include <arm/caches_internal.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <libkern/libkern.h>
#include <machine/atomic.h>

extern ppnum_t pmap_find_phys(pmap_t pmap, addr64_t va);
/* osfmk/arm/machine_routines.h, not exported to the BSD layer */
extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size);
/* osfmk/arm/cpu_data.h, not exported to the BSD layer */
extern int get_preemption_level(void);
extern kern_return_t kernel_thread_start(thread_continue_t, void *, thread_t *);
extern void thread_deallocate(thread_t);
extern int hz;
static void pearl_log_start(void);
void pearl_log_flush_now(void);
void pearl_wdt_start(void);
extern void pearl_sample_start(void);
extern void pearl_keys_init(void);
extern void pearl_touch_init(void);
extern void pearl_usb_probe(void);
extern void yukino_ui_wifi(const char *);
extern int pearl_spmi_init(void);
extern int pearl_spmi_read(unsigned sid, unsigned addr, uint8_t *out);

#define REG_CAP         0x00
#define REG_IS          0x20
#define REG_IE          0x24
#define REG_INT_AGG     0x4c
#define REG_HCS         0x30
#define REG_HCE         0x34
#define REG_UTRLBA      0x50
#define REG_UTRLBAU     0x54
#define REG_UTRLDBR     0x58
#define REG_UTRLCLR     0x5c
#define REG_UTRLRSR     0x60
#define REG_UTMRLBA     0x70
#define REG_UTMRLBAU    0x74
#define REG_UTMRLRSR    0x80
#define REG_AHIT        0x18
#define REG_UECPA       0x38            /* UIC PHY adapter error */
#define REG_UECDL       0x3c            /* UIC data link error */
#define REG_UECN        0x40            /* UIC network error */
#define REG_UECT        0x44            /* UIC transport error */
#define REG_UECDME      0x48            /* UIC DME error */
#define REG_MTK_IP_VER  0x2240          /* MTK controller version */
#define REG_XOUFS       0x140
#define REG_REFCLK      0x144
#define REFCLK_REQUEST  0x1
#define REFCLK_ACK      0x2
#define REG_UIC_CMD     0x90
#define REG_UIC_ARG1    0x94
#define REG_UIC_ARG2    0x98
#define REG_UIC_ARG3    0x9c
#define IS_UE           (1u << 2)       /* UIC error */
#define IS_UCCS         (1u << 10)      /* UIC command completion */
#define UIC_CMD_DME_GET 0x01
#define UIC_CMD_DME_SET 0x02
#define UIC_CMD_DME_ENABLE 0x12
#define UIC_CMD_DME_RESET  0x14
#define UIC_CMD_DME_LINK_STARTUP 0x16
#define UIC_CMD_DME_HIBER_EXIT 0x18
#define UIC_ARG_MIB(mib)        ((uint32_t)(mib) << 16)
#define MIB_VS_UNIPROPOWERDOWNCONTROL 0xD0A8
#define MIB_PA_LOCAL_TX_LCC_ENABLE    0x155E
#define MIB_VS_SAVEPOWERCONTROL       0xD0A6
#define MIB_VS_DEBUGCLOCKENABLE       0xD0A1
#define MIB_PA_CONNECTEDTXDATALANES   0x1561
#define MIB_PA_ACTIVETXDATALANES      0x1560
#define MIB_PA_TXGEAR                 0x1568
#define MIB_PA_CONNECTEDRXDATALANES   0x1581
#define MIB_PA_ACTIVERXDATALANES      0x1580
#define MIB_PA_RXGEAR                 0x1583

#define HCS_DP          (1u << 0)
#define HCS_UTRLRDY     (1u << 1)
#define HCS_UTMRLRDY    (1u << 2)
#define HCS_UCRDY       (1u << 3)       /* UIC command ready */
#define CAP_64AS        (1u << 24)              /* 64-bit DMA addressing */

#define UFS_BLOCK       4096u
#define BOUNCE_SIZE     (1u << 20)
#define PRDT_CHUNK      (256u << 10)            /* PRDT byte count field: 18 bits */
#define PRDT_MAX        (BOUNCE_SIZE / PRDT_CHUNK)
#define CMD_TIMEOUT_NS  (2ull * NSEC_PER_SEC)
#define UIC_TIMEOUT_MS  1000            /* link startup can take ~1 s */
#define CMD_SPIN_NS     (50ull * NSEC_PER_USEC)
#define CMD_SLEEP_NS    (200ull * NSEC_PER_USEC)

struct utrd {
	uint32_t dw0, dw1, dw2, dw3;
	uint32_t ucdba, ucdbau;
	uint32_t resp;          /* [31:16] response UPIU offset, [15:0] length, DWORDs */
	uint32_t prdt;          /* [31:16] PRDT offset (DWORDs), [15:0] entries */
};

struct ucd {
	/* MTK's UFSHCI layout reserves a full 512-byte slot for each UPIU
	 * (ALIGNED_UPIU_SIZE), unlike the minimal 32+32+PRDT layout in the
	 * generic spec. The controller writes the response at UCD+512 and
	 * fetches the PRDT at UCD+1024; matching that layout is what makes
	 * completions work here. */
	uint8_t cmd[512];                       /* UTP Command UPIU */
	uint8_t resp[512];                      /* UTP Response UPIU */
	struct {
		uint32_t addr_lo, addr_hi, rsvd, dbc;
	} prdt[PRDT_MAX];
} __attribute__((aligned(128)));

/* Layout of the contiguous DMA allocation. */
#define DMA_UTRL        0x0000                  /* 1 KiB aligned */
#define DMA_UCD         0x1000                  /* 128 byte aligned */
#define DMA_UTMR        0x2000                  /* task management list */
#define DMA_BOUNCE      0x4000
#define DMA_SIZE        (DMA_BOUNCE + BOUNCE_SIZE)

static struct {
	vm_offset_t regs;
	vm_offset_t utrd;                       /* bootloader's UTRL slot 0 (mapped) */
	uint64_t utrd_pa;
	vm_offset_t dma;                        /* kernel VA of the DMA allocation */
	uint64_t dma_pa;
	uint8_t lun;
	uint8_t tag;
	uint64_t first_block, nblocks;          /* partition, in 4 KiB device blocks */
	uint32_t secsize;                       /* logical sector size for the BSD layer */
	uint32_t block;                         /* device logical block size in bytes */
	bool writable;                          /* boot-arg ufsrw=1 */
	bool uncached;                          /* DMA alias is non-cacheable */
	bool host_up;                           /* UTP lists programmed */
	bool cache;                             /* boot-arg ufscache=1 */
	bool wait;                              /* boot-arg ufswait=1 */
	int bmajor, cmajor;
	dev_t bdev;
	bool ready;
} su;

/* Last failure, included in the root-mount panic so one photo is enough. */
char pearl_ufs_detail[160];
/* Debug: syscall activity per small pid (launchd/mount progress). */
uint64_t pearl_syscalls[16];
/* Debug: the last few syscall numbers of each small pid. */
uint32_t pearl_syscall_ring[16][4];
uint32_t pearl_syscall_pos[16];

static LCK_GRP_DECLARE(pearl_ufs_grp, "pearl_ufs");
static LCK_MTX_DECLARE(pearl_ufs_lock, &pearl_ufs_grp);

static inline uint32_t
ufs_rd(uint32_t off)
{
	return *(volatile uint32_t *)(su.regs + off);
}

static inline void
ufs_wr(uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(su.regs + off) = v;
}

static void
dma_sync(uint32_t off, uint32_t len)
{
	if (su.uncached) {
		__builtin_arm_dsb(0xf);
		return;
	}
	flush_dcache64((addr64_t)(su.dma_pa + off), len, TRUE);
}

static void
dma_clean(uint32_t off, uint32_t len)
{
	if (su.uncached) {
		__builtin_arm_dsb(0xf);
		return;
	}
	clean_dcache64((addr64_t)(su.dma_pa + off), len, TRUE);
}

/*
 * One SCSI command in slot 0, data (if any) to/from the bounce buffer
 * (to the device when write is set). Returns 0 or an errno.
 */
static int
ufs_scsi(const uint8_t *cdb, unsigned cdb_len, uint32_t len, bool write)
{
	struct utrd *utrd = (struct utrd *)su.utrd;
	if (utrd == NULL || su.regs == 0 || su.dma == 0) {
		printf("PEARL UFS: command with unset pointers (utrd=%p regs=%p dma=%p)\n",
		    (void *)su.utrd, (void *)su.regs, (void *)su.dma);
		return ENXIO;
	}
	struct ucd *ucd = (struct ucd *)(su.dma + DMA_UCD);
	uint64_t ucd_pa = su.dma_pa + DMA_UCD, bounce_pa = su.dma_pa + DMA_BOUNCE;

	assert(len <= BOUNCE_SIZE);
	bzero(utrd, sizeof(*utrd));
	bzero(ucd, sizeof(*ucd));

	ucd->cmd[0] = 0x01;                     /* COMMAND UPIU */
	ucd->cmd[1] = len ? (write ? 0x20 : 0x40) : 0x00;      /* W: data out, R: data in */
	ucd->cmd[2] = su.lun;
	ucd->cmd[3] = 0;                 /* slot 0 */
	ucd->cmd[12] = (uint8_t)(len >> 24);
	ucd->cmd[13] = (uint8_t)(len >> 16);
	ucd->cmd[14] = (uint8_t)(len >> 8);
	ucd->cmd[15] = (uint8_t)len;
	memcpy(&ucd->cmd[16], cdb, cdb_len);

	/* The UTRD command type is UFS storage (bit 28), not legacy SCSI.
	 * Linux ufshcd uses UTP_CMD_TYPE_UFS_STORAGE for normal queuecommands;
	 * leaving it zero makes the controller complete with OCS_FATAL_ERROR. */
	utrd->dw0 = (1u << 28) | ((len ? (write ? 1u : 2u) : 0u) << 25) | (1u << 24);
	utrd->dw2 = 0x0f;                       /* OCS invalid until updated */
	utrd->ucdba = (uint32_t)ucd_pa;
	utrd->ucdbau = (uint32_t)(ucd_pa >> 32);
	utrd->resp = (512u / 4u) << 16 | (512u / 4u);
	/* Program the PRDT offset even when there are no entries. */
	utrd->prdt = (1024u / 4u) << 16;
	if (len) {
		uint32_t n = 0;
		for (uint32_t done = 0; done < len; done += PRDT_CHUNK, n++) {
			uint32_t chunk = MIN(PRDT_CHUNK, len - done);
			ucd->prdt[n].addr_lo = (uint32_t)(bounce_pa + done);
			ucd->prdt[n].addr_hi = (uint32_t)((bounce_pa + done) >> 32);
			ucd->prdt[n].dbc = chunk - 1;
		}
		utrd->prdt |= n;
	}

	if (su.cache) {
		dma_clean(DMA_UCD, 512);
		dma_sync(DMA_UCD + offsetof(struct ucd, resp), sizeof(ucd->resp));
		if (len) {
			dma_clean(DMA_UCD + offsetof(struct ucd, prdt),
			    (utrd->prdt & 0xffff) * sizeof(ucd->prdt[0]));
		}
	} else {
		dma_sync(DMA_UCD, sizeof(*ucd));
	}
	/* The UTRD itself is cached kernel memory: push it out before the host
	 * reads it, pull the completion status back after the doorbell. */
	dma_clean(DMA_UTRL, sizeof(*utrd));
	if (len) {
		if (su.cache && write) {
			dma_clean(DMA_BOUNCE, len);
		} else {
			dma_sync(DMA_BOUNCE, len);
		}
	}
	{
		static int once;
		if (!once) {
			once = 1;
			volatile uint32_t *w = (volatile uint32_t *)utrd;
			printf("PEARL UFS: our utrd %08x %08x %08x %08x %08x %08x %08x %08x\n",
			    w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
			printf("PEARL UFS: our ucd cmd 0x%02x len %u cdb 0x%02x resp 0x%02x\n",
			    ucd->cmd[0], len, cdb[0], ucd->resp[0]);
		}
	}
	__builtin_arm_dsb(0xf);

	ufs_wr(REG_UTRLDBR, 1);
	uint32_t db = ufs_rd(REG_UTRLDBR);
	if (!(db & 1)) {
		static int once;
		if (!once) {
			once = 1;
			printf("PEARL UFS: doorbell dropped db=0x%x rsr=0x%x hcs=0x%x ba=0x%x is=0x%x\n",
			    db, ufs_rd(REG_UTRLRSR), ufs_rd(REG_HCS),
			    ufs_rd(REG_UTRLBA), ufs_rd(REG_IS));
		}
	}
	uint64_t deadline;
	nanoseconds_to_absolutetime(CMD_TIMEOUT_NS, &deadline);
	deadline += mach_absolute_time();
	bool sleepable = su.wait && su.ready && ml_get_interrupts_enabled() &&
	    !ml_at_interrupt_context() && get_preemption_level() == 0;
	uint64_t spin_until = 0, sleep_interval = 0;
	if (sleepable) {
		nanoseconds_to_absolutetime(CMD_SPIN_NS, &spin_until);
		spin_until += mach_absolute_time();
		nanoseconds_to_absolutetime(CMD_SLEEP_NS, &sleep_interval);
	}
	while (ufs_rd(REG_UTRLDBR) & 1) {
		uint64_t now = mach_absolute_time();
		if (now > deadline) {
			ufs_wr(REG_UTRLCLR, 0xffffffffu);
			printf("PEARL UFS: command 0x%02x timed out\n", cdb[0]);
			snprintf(pearl_ufs_detail, sizeof(pearl_ufs_detail),
			    "cmd 0x%02x timeout len %u dbr 0x%x", cdb[0], len,
			    ufs_rd(REG_UTRLDBR));
			return ETIMEDOUT;
		}
		if (sleepable && now >= spin_until) {
			uint64_t wake = now + MIN(sleep_interval, deadline - now);
			/* Keep the mutex: slot 0 and the bounce buffer are still owned. */
			if (assert_wait_deadline_with_leeway((event_t)&su.wait, THREAD_UNINT,
			    TIMEOUT_URGENCY_SYS_CRITICAL, wake, 0) == THREAD_WAITING) {
				thread_block(THREAD_CONTINUE_NULL);
			}
		} else {
			delay(1);
		}
	}
	__builtin_arm_dsb(0xf);
	uint32_t is_after = ufs_rd(REG_IS);
	ufs_wr(REG_IS, is_after);               /* acknowledge completion status */

	dma_sync(DMA_UTRL, sizeof(*utrd));
	if (su.cache) {
		dma_sync(DMA_UCD + offsetof(struct ucd, resp), sizeof(ucd->resp));
	} else {
		dma_sync(DMA_UCD, sizeof(*ucd));
	}
	if (len && !(su.cache && write)) {
		dma_sync(DMA_BOUNCE, len);
	}

	uint32_t ocs = utrd->dw2 & 0xff;
	if (ocs == 0 && ucd->resp[0] == 0x21 && ucd->resp[6] == 1) {
		/* CHECK CONDITION: the device reports a unit attention after the
		 * reset (and once per LUN). Reporting it clears it, so retry. */
		printf("PEARL UFS: unit attention (cmd 0x%02x resp 0x%x)\n",
		    cdb[0], ucd->resp[7]);
		return EAGAIN;
	}
	if (ocs || ucd->resp[0] != 0x21 || ucd->resp[6] || ucd->resp[7]) {
		printf("PEARL UFS: command 0x%02x failed: ocs 0x%x upiu 0x%x response 0x%x status 0x%x is 0x%x ba 0x%x/0x%x rsr 0x%x dbr 0x%x hcs 0x%x uec 0x%x/0x%x/0x%x/0x%x/0x%x\n",
		    cdb[0], ocs, ucd->resp[0], ucd->resp[6], ucd->resp[7], is_after,
		    ufs_rd(REG_UTRLBA), ufs_rd(REG_UTRLBAU), ufs_rd(REG_UTRLRSR),
		    ufs_rd(REG_UTRLDBR), ufs_rd(REG_HCS), ufs_rd(REG_UECPA),
		    ufs_rd(REG_UECDL), ufs_rd(REG_UECN), ufs_rd(REG_UECT), ufs_rd(REG_UECDME));
		snprintf(pearl_ufs_detail, sizeof(pearl_ufs_detail),
		    "cmd 0x%02x ocs 0x%x upiu 0x%x status 0x%x len %u", cdb[0], ocs,
		    ucd->resp[0], ucd->resp[7], len);
		return EIO;
	}
	return 0;
}

/* READ(10) of count device blocks at lba into the bounce buffer. */
static int
ufs_read_blocks(uint64_t lba, uint32_t count)
{
	if (lba > UINT32_MAX || count > BOUNCE_SIZE / su.block) {
		return EINVAL;
	}
	uint8_t cdb[10] = {
		0x28, 0,
		(uint8_t)(lba >> 24), (uint8_t)(lba >> 16), (uint8_t)(lba >> 8), (uint8_t)lba,
		0, (uint8_t)(count >> 8), (uint8_t)count, 0
	};
	return ufs_scsi(cdb, sizeof(cdb), count * su.block, false);
}

/*
 * WRITE(10) of count device blocks from the bounce buffer to lba. The range
 * must lie inside the partition: this is the only place data goes out.
 */
static int
ufs_write_blocks(uint64_t lba, uint32_t count)
{
	if (!su.writable || !su.nblocks || count == 0 || count > BOUNCE_SIZE / su.block ||
	    lba < su.first_block || lba - su.first_block >= su.nblocks ||
	    count > su.nblocks - (lba - su.first_block) || lba + count - 1 > UINT32_MAX) {
		printf("PEARL UFS: refusing write of %u blocks at 0x%llx\n", count, lba);
		return EPERM;
	}
	uint8_t cdb[10] = {
		0x2a, 0,
		(uint8_t)(lba >> 24), (uint8_t)(lba >> 16), (uint8_t)(lba >> 8), (uint8_t)lba,
		0, (uint8_t)(count >> 8), (uint8_t)count, 0
	};
	return ufs_scsi(cdb, sizeof(cdb), count * su.block, true);
}

static int
ufs_sync_cache(void)
{
	static const uint8_t cdb[10] = { 0x35 };       /* SYNCHRONIZE CACHE(10), whole LUN */
	return ufs_scsi(cdb, sizeof(cdb), 0, false);
}

static int
ufs_find_partition(const char *want)
{
	const uint8_t *b = (const uint8_t *)(su.dma + DMA_BOUNCE);
	const uint8_t *gpt = NULL;
	int error;
	for (int i = 0; i < 4; i++) {
		error = ufs_read_blocks(0, 2);
		if (error != EAGAIN) {
			break;
		}
	}
	if (error) {
		return error;
	}
	if (memcmp(b, "EFI PART", 8) == 0) {
		gpt = b;                                /* block-aligned GPT */
	} else if (memcmp(b + 512, "EFI PART", 8) == 0) {
		gpt = b + 512;                          /* LBA1 = byte 512 */
	} else if (su.block >= 4096 && memcmp(b + su.block, "EFI PART", 8) == 0) {
		gpt = b + su.block;                     /* 4K-native LBA1 */
	}
	if (gpt == NULL) {
		printf("PEARL UFS: LUN %u has no GPT (0:%02x%02x 512:%02x%02x +%u:%02x%02x)\n",
		    su.lun, b[0], b[1], b[512], b[513], su.block, b[su.block], b[su.block + 1]);
		return ENXIO;
	}
	if (gpt != b) {
		memmove((void *)b, gpt, 92);
	}
	/* Re-read the header at offset 0 for the common code below. */
	memcpy((void *)(su.dma + DMA_BOUNCE), gpt, 92);
	uint64_t entry_lba;
	uint32_t nent, esz;
	memcpy(&entry_lba, (const uint8_t *)(su.dma + DMA_BOUNCE) + 72, 8);
	memcpy(&nent, (const uint8_t *)(su.dma + DMA_BOUNCE) + 80, 4);
	memcpy(&esz, (const uint8_t *)(su.dma + DMA_BOUNCE) + 84, 4);
	if (esz != 128 || nent == 0 || nent * esz > BOUNCE_SIZE) {
		printf("PEARL UFS: unsupported GPT entries %u x %u\n", nent, esz);
		return ENXIO;
	}
	error = ufs_read_blocks(entry_lba, (nent * esz + su.block - 1) / su.block);
	if (error) {
		return error;
	}
	char names[120];
	unsigned names_len = 0;

	names[0] = 0;
	for (uint32_t i = 0; i < nent; i++) {
		const uint8_t *e = b + i * esz;
		char name[37];
		unsigned c;
		for (c = 0; c < 36; c++) {
			uint16_t ch = (uint16_t)(e[56 + 2 * c] | e[57 + 2 * c] << 8);
			if (ch == 0 || ch > 0x7f) {
				break;
			}
			name[c] = (char)ch;
		}
		name[c] = 0;
		if (name[0] && names_len + c + 2 < sizeof(names)) {
			if (names_len != 0) {
				names[names_len++] = ',';
			}
			memcpy(names + names_len, name, c);
			names_len += c;
			names[names_len] = 0;
		}
		if (strcmp(name, want) != 0) {
			continue;
		}
		uint64_t first, last;
		memcpy(&first, e + 32, 8);
		memcpy(&last, e + 40, 8);
		if (last < first) {
			return ENXIO;
		}
		su.first_block = first;
		su.nblocks = last - first + 1;
		return 0;
	}
	printf("PEARL UFS: LUN %u GPT has [%s], no \"%s\"\n", su.lun, names, want);
	snprintf(pearl_ufs_detail, sizeof(pearl_ufs_detail), "LUN %u GPT [%s]", su.lun, names);
	return ENOENT;
}



/* MTK SIP call (arm_smccc); used for the UFS device reset. */
static uint64_t
pearl_smc(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3)
{
	register uint64_t x0 __asm__("x0") = a0;
	register uint64_t x1 __asm__("x1") = a1;
	register uint64_t x2 __asm__("x2") = a2;
	register uint64_t x3 __asm__("x3") = a3;
	__asm__ volatile("smc #0"
	    : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
	    :
	    : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
	      "x12", "x13", "x14", "x15", "x16", "x17", "memory");
	return x0;
}

#define MTK_SIP_UFS_CONTROL        0xC2000276ULL
#define UFS_MTK_SIP_DEVICE_RESET   0x2ULL
#define UFS_MTK_SIP_REF_CLK_NOTIFICATION 0x8ULL
#define UFS_MTK_SIP_VA09_PWR_CTRL   0x1ULL
#define UFS_MTK_SIP_DEVICE_PWR_CTRL 0x80ULL


static int
ufs_uic_cmd_ex(uint32_t cmd, uint32_t arg1, uint32_t arg2, uint32_t arg3,
    uint32_t *out2, uint32_t *out3)
{
	uint32_t is;

	delay(1);
	is = ufs_rd(REG_IS);
	if (is & IS_UCCS) {
		ufs_wr(REG_IS, is);
	}
	ufs_wr(REG_UIC_ARG1, arg1);
	ufs_wr(REG_UIC_ARG2, arg2);
	ufs_wr(REG_UIC_ARG3, arg3);
	ufs_wr(REG_UIC_CMD, cmd);
	for (int i = 0; i < UIC_TIMEOUT_MS; i++) {
		is = ufs_rd(REG_IS);
		if (is & IS_UCCS) {
			/* silent unless the caller asks for the result */
			ufs_wr(REG_IS, is);
			if ((is & IS_UE) && !out2) {
				printf("PEARL UFS: uic cmd 0x%x error, result 0x%x\n",
				    cmd, ufs_rd(REG_UIC_ARG2));
			}
			if (out2) *out2 = ufs_rd(REG_UIC_ARG2);
			if (out3) *out3 = ufs_rd(REG_UIC_ARG3);
			return (is & IS_UE) ? EIO : 0;
		}
		delay(1);
	}
	printf("PEARL UFS: uic cmd 0x%x timed out (is 0x%x hcs 0x%x arg2 0x%x)\n",
	    cmd, ufs_rd(REG_IS), ufs_rd(REG_HCS), ufs_rd(REG_UIC_ARG2));
	return ETIMEDOUT;
}

static int
ufs_uic_cmd(uint32_t cmd, uint32_t arg1, uint32_t arg2, uint32_t arg3)
{
	return ufs_uic_cmd_ex(cmd, arg1, arg2, arg3, NULL, NULL);
}
/*
 * Host bring-up.
 *
 * The bootloader leaves the controller running, but its state is not always
 * usable: on some boots it is fine, on others every request fails with
 * OCS_PEER_COMM_FAILURE because the link was left hibernated or in a
 * half-finished power mode change, and on yet others the link cannot be
 * brought back at all. Nothing about the device tells these apart up front,
 * so try the options from least to most invasive and check each one with a
 * real command:
 *
 *   0. keep the bootloader's host as is, just program our lists (the
 *      original working path);
 *   1. reset the host controller (HCE 0->1) and run UniPro link startup,
 *      the Linux ufs-mediatek/ufshcd probe sequence;
 *   2. reset the device through the SIP call (ufs_mtk_device_reset) first,
 *      then do (1).
 *
 * Every failed attempt leaves the UIC error registers behind; they are
 * printed so a photo of the screen explains the failure.
 */

#define HCE_READY_MS    1000            /* ufshcd: 1000 ms for HCE to settle */
#define LINK_ATTEMPTS   10              /* this controller often needs many */

static void
ufs_delay_us(uint32_t us)
{
	uint64_t deadline;

	nanoseconds_to_absolutetime((uint64_t)us * 1000ull, &deadline);
	deadline += mach_absolute_time();
	while (mach_absolute_time() < deadline) {
		;
	}
}

static void
ufs_clear_status(void)
{
	ufs_wr(REG_IE, 0);                      /* polled operation */
	ufs_wr(REG_IS, ufs_rd(REG_IS));
	/* The UIC error registers latch per-layer failures (UECPA in particular
	 * blocks the next link startup), so clear them with the interrupt
	 * status. Mainline's ufshcd_clear_uic_err() does the same. */
	ufs_wr(REG_UECPA, 0xffffffffU);
	ufs_wr(REG_UECDL, 0xffffffffU);
	ufs_wr(REG_UECN,  0xffffffffU);
	ufs_wr(REG_UECT,  0xffffffffU);
	ufs_wr(REG_UECDME, 0xffffffffU);
}

static int
ufs_hce_stop(void)
{
	ufs_wr(REG_HCE, 0);
	for (int i = 0; i < 20; i++) {
		if (!(ufs_rd(REG_HCE) & 1)) {
			return 0;
		}
		delay(1);
	}
	return ETIMEDOUT;
}

/*
 * MT6895 UFS reset domains (vendor DTS):
 *   ufsaocfg  @ 0x112b8000 : unipro_rst -> assert 0x44 bit1, deassert 0x48 bit1
 *   ufspdncfg @ 0x112bc000 : crypto_rst -> bit0, hci_rst -> bit1
 * Mainline asserts all three, waits ~100us and releases them before every HCE
 * enable (ufs_mtk_host_reset()). Without it UniPro never leaves reset and the
 * link stays down (hcs 0x0, UECPA latched).
 */
#define PEARL_UFS_AOCFG_PA   0x112b8000ULL
#define PEARL_UFS_PDNCFG_PA  0x112bc000ULL
#define PEARL_UFS_RST_SET    0x44
#define PEARL_UFS_RST_CLR    0x48

static volatile uint32_t *pearl_aocfg;
static volatile uint32_t *pearl_pdncfg;

static void
pearl_ufs_host_reset(void)
{
	extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
	if (!pearl_aocfg) {
		pearl_aocfg = (volatile uint32_t *)ml_io_map(PEARL_UFS_AOCFG_PA, 0x1000);
		pearl_pdncfg = (volatile uint32_t *)ml_io_map(PEARL_UFS_PDNCFG_PA, 0x1000);
	}
	if (!pearl_aocfg || !pearl_pdncfg) {
		return;
	}
	/* NOTE: writing the clock-gate set registers here hangs the bus while the
	 * UFS power domain is not confirmed on, so the ungating is attempted only
	 * after the reset domains have been released (see pearl_ufs_ungate). */
	printf("PEARL UFS: host_reset before aocfg 0x%x/0x%x pdncfg 0x%x/0x%x\n",
	    pearl_aocfg[PEARL_UFS_RST_SET / 4], pearl_aocfg[PEARL_UFS_RST_CLR / 4],
	    pearl_pdncfg[PEARL_UFS_RST_SET / 4], pearl_pdncfg[PEARL_UFS_RST_CLR / 4]);
	/* assert: hci (bit1), crypto (bit0), unipro (bit1) */
	pearl_pdncfg[PEARL_UFS_RST_SET / 4] = (1u << 1) | (1u << 0);
	pearl_aocfg[PEARL_UFS_RST_SET / 4]  = (1u << 1);
	ufs_delay_us(120);
	printf("PEARL UFS: host_reset assert aocfg 0x%x pdncfg 0x%x\n",
	    pearl_aocfg[PEARL_UFS_RST_SET / 4], pearl_pdncfg[PEARL_UFS_RST_SET / 4]);
	/* deassert in the same order mainline does: unipro, crypto, hci */
	pearl_aocfg[PEARL_UFS_RST_CLR / 4]  = (1u << 1);
	pearl_pdncfg[PEARL_UFS_RST_CLR / 4] = (1u << 0) | (1u << 1);
	ufs_delay_us(50);
	/* Do NOT touch the clock-gate set registers here: with the UFS0 power
	 * domain not confirmed on the write stalls the bus. Android boots from
	 * this controller, so ABL/LK left the clocks running; the reset domains
	 * above are all this driver needs. */
	printf("PEARL UFS: host_reset released aocfg 0x%x pdncfg 0x%x\n",
	    pearl_aocfg[PEARL_UFS_RST_CLR / 4], pearl_pdncfg[PEARL_UFS_RST_CLR / 4]);
}

static int
ufs_hce_start(void)
{
	ufs_clear_status();
	/* MTK: turn on the UFS clock gate early, otherwise the controller can
	 * hang on the ERR_CHK signal (ufs_mtk_hce_enable_notify). */
	/* Release the UniPro/HCI/crypto reset domains first. */
	pearl_ufs_host_reset();
	ufs_wr(REG_XOUFS, ufs_rd(REG_XOUFS) | 0x80);
	ufs_wr(REG_AHIT, 0);                    /* no auto-hibernate for now */
	ufs_wr(REG_HCE, 1);
	delay(50);                              /* longer than MTK's 600us */
	for (int i = 0; i < HCE_READY_MS; i++) {
		if (ufs_rd(REG_HCE) & 1) {
			ufs_delay_us(600);      /* mainline hba_enable_delay_us */
			printf("PEARL UFS: hce up hcs 0x%x is 0x%x\n",
			    ufs_rd(REG_HCS), ufs_rd(REG_IS));
			return 0;
		}
		delay(1);
	}
	return ETIMEDOUT;
}

static int
ufs_hce_restart(void)
{
	/* Toggle only the host controller: the UniPro/PHY link is left intact.
	 * A bootloader that finished mid-transfer can leave the UTP engine
	 * holding stale state even though HCS looks ready; this clears it
	 * without the full aocfg/pdncfg reset that tears the link down. */
	ufs_wr(REG_HCE, 0);
	for (int i = 0; i < 100; i++) {
		if (!(ufs_rd(REG_HCE) & 1)) {
			break;
		}
		delay(1);
	}
	if (ufs_rd(REG_HCE) & 1) {
		return ETIMEDOUT;
	}
	ufs_clear_status();
	ufs_wr(REG_XOUFS, ufs_rd(REG_XOUFS) | 0x80);
	ufs_wr(REG_AHIT, 0);
	ufs_wr(REG_HCE, 1);
	delay(20);
	for (int i = 0; i < HCE_READY_MS; i++) {
		if (ufs_rd(REG_HCE) & 1) {
			return 0;
		}
		delay(1);
	}
	return ETIMEDOUT;
}

static int
ufs_wait_uic_ready(void)
{
	for (int i = 0; i < 100; i++) {
		if (ufs_rd(REG_HCS) & HCS_UCRDY) {
			return 0;
		}
		delay(1);
	}
	return ETIMEDOUT;
}

static void
ufs_log_errors(const char *tag)
{
	printf("PEARL UFS: %s hcs 0x%x is 0x%x uec[pa 0x%x dl 0x%x n 0x%x t 0x%x dme 0x%x]\n",
	    tag, ufs_rd(REG_HCS), ufs_rd(REG_IS),
	    ufs_rd(REG_UECPA), ufs_rd(REG_UECDL), ufs_rd(REG_UECN),
	    ufs_rd(REG_UECT), ufs_rd(REG_UECDME));
}

/* The local UniPro's view of the lanes: 0 lanes or gear 0 means the PHY
 * side never came up, no matter what the link startup result code says. */
static void
ufs_log_lanes(const char *tag)
{
	uint32_t arg2 = 0, tc = 0, ta = 0, tg = 0, rc = 0, ra = 0, rg = 0;

	(void)ufs_uic_cmd_ex(UIC_CMD_DME_GET, UIC_ARG_MIB(MIB_PA_CONNECTEDTXDATALANES), 0, 0, &arg2, &tc);
	(void)ufs_uic_cmd_ex(UIC_CMD_DME_GET, UIC_ARG_MIB(MIB_PA_ACTIVETXDATALANES), 0, 0, &arg2, &ta);
	(void)ufs_uic_cmd_ex(UIC_CMD_DME_GET, UIC_ARG_MIB(MIB_PA_TXGEAR), 0, 0, &arg2, &tg);
	(void)ufs_uic_cmd_ex(UIC_CMD_DME_GET, UIC_ARG_MIB(MIB_PA_CONNECTEDRXDATALANES), 0, 0, &arg2, &rc);
	(void)ufs_uic_cmd_ex(UIC_CMD_DME_GET, UIC_ARG_MIB(MIB_PA_ACTIVERXDATALANES), 0, 0, &arg2, &ra);
	(void)ufs_uic_cmd_ex(UIC_CMD_DME_GET, UIC_ARG_MIB(MIB_PA_RXGEAR), 0, 0, &arg2, &rg);
	printf("PEARL UFS: %s lanes tx[c%u a%u g%u] rx[c%u a%u g%u]\n",
	    tag, tc & 0xff, ta & 0xff, tg & 0xff, rc & 0xff, ra & 0xff, rg & 0xff);
}

/* ufs_mtk_pre_link(): leave UniPro LPM, disable host TX LCC, clear the
 * "deep stall" bit. Sent once per strategy: repeating it between link
 * startup attempts aborts the link training that is still in progress. */
static void
ufs_pre_link(void)
{
	uint32_t arg2 = 0, value = 0;

	(void)ufs_uic_cmd(UIC_CMD_DME_SET, UIC_ARG_MIB(MIB_VS_UNIPROPOWERDOWNCONTROL), 0, 0);
	(void)ufs_uic_cmd(UIC_CMD_DME_SET, UIC_ARG_MIB(MIB_PA_LOCAL_TX_LCC_ENABLE), 0, 0);
	if (ufs_uic_cmd_ex(UIC_CMD_DME_GET, UIC_ARG_MIB(MIB_VS_SAVEPOWERCONTROL),
	    0, 0, &arg2, &value) == 0) {
		(void)ufs_uic_cmd(UIC_CMD_DME_SET, UIC_ARG_MIB(MIB_VS_SAVEPOWERCONTROL),
		    0, value & ~(1u << 6));
	}
}

/*
 * One UniPro link startup. The UIC command completing does not mean the
 * data path is up: DP can take a few milliseconds to appear, and issuing
 * another link startup before that would tear it down again. Poll for it.
 */
static int
ufs_link_startup_once(int attempt)
{
	uint32_t res = 0, hcs = 0;
	int error;

	error = ufs_uic_cmd_ex(UIC_CMD_DME_LINK_STARTUP, 0, 0, 0, &res, NULL);
	if (error) {
		printf("PEARL UFS: link %d uic error %d\n", attempt, error);
		return error;
	}
	for (int i = 0; i < 300; i++) {
		hcs = ufs_rd(REG_HCS);
		if (hcs & HCS_DP) {
			printf("PEARL UFS: link %d up after %d ms res 0x%x hcs 0x%x\n",
			    attempt, i, res & 0xff, hcs);
			return 0;
		}
		delay(1);
	}
	printf("PEARL UFS: link %d res 0x%x no dp hcs 0x%x\n",
	    attempt, res & 0xff, ufs_rd(REG_HCS));
	return ENXIO;
}

static int
ufs_link_attempts(int count)
{
	for (int i = 1; i <= count; i++) {
		if (ufs_link_startup_once(i) == 0) {
			return 0;
		}
		delay(10);
	}
	return ENXIO;
}

/*
 * ufs_mtk_post_link() + ufshcd_make_hba_operational(): enable UniPro clock
 * gating, program the transfer/task lists and only then start them.
 */
static int
ufs_make_operational(void)
{
	uint32_t arg2 = 0, value = 0, hcs;
	uint64_t list = su.dma_pa + DMA_UTRL;
	uint64_t tmr = su.dma_pa + DMA_UTMR;

	if (ufs_uic_cmd_ex(UIC_CMD_DME_GET, UIC_ARG_MIB(MIB_VS_SAVEPOWERCONTROL),
	    0, 0, &arg2, &value) == 0) {
		(void)ufs_uic_cmd(UIC_CMD_DME_SET, UIC_ARG_MIB(MIB_VS_SAVEPOWERCONTROL),
		    0, value | (1u << 0) | (1u << 2) | (1u << 3));
	}
	if (ufs_uic_cmd_ex(UIC_CMD_DME_GET, UIC_ARG_MIB(MIB_VS_DEBUGCLOCKENABLE),
	    0, 0, &arg2, &value) == 0) {
		(void)ufs_uic_cmd(UIC_CMD_DME_SET, UIC_ARG_MIB(MIB_VS_DEBUGCLOCKENABLE),
		    0, value & ~(1u << 5));
	}

	ufs_wr(REG_IE, 0);
	ufs_wr(REG_INT_AGG, 0);
	ufs_wr(REG_UTRLRSR, 0);
	ufs_wr(REG_UTMRLRSR, 0);
	/* The list base registers are only accepted once both run/stop bits
	 * have actually dropped; writing them while the queues are still
	 * running silently leaves the old base address in place. */
	for (int i = 0; i < 100; i++) {
		if (!(ufs_rd(REG_UTRLRSR) & 1) && !(ufs_rd(REG_UTMRLRSR) & 1)) {
			break;
		}
		delay(1);
	}
	if ((ufs_rd(REG_UTRLRSR) | ufs_rd(REG_UTMRLRSR)) & 1) {
		printf("PEARL UFS: lists refuse to stop (rsr 0x%x/0x%x)\n",
		    ufs_rd(REG_UTRLRSR), ufs_rd(REG_UTMRLRSR));
		return EBUSY;
	}
	if (ufs_rd(REG_UTRLDBR)) {
		printf("PEARL UFS: bootloader request still pending (dbr 0x%x)\n",
		    ufs_rd(REG_UTRLDBR));
		return EBUSY;
	}
	if (((su.dma_pa + DMA_SIZE - 1) >> 32) && !(ufs_rd(REG_CAP) & CAP_64AS)) {
		printf("PEARL UFS: DMA above 4G without 64AS\n");
		return ENXIO;
	}

	ufs_clear_status();
	ufs_wr(REG_UTRLBA, (uint32_t)list);
	ufs_wr(REG_UTRLBAU, (uint32_t)(list >> 32));
	ufs_wr(REG_UTMRLBA, (uint32_t)tmr);
	ufs_wr(REG_UTMRLBAU, (uint32_t)(tmr >> 32));
	for (int i = 0; i < 100; i++) {
		hcs = ufs_rd(REG_HCS);
		if ((hcs & (HCS_UTRLRDY | HCS_UTMRLRDY)) ==
		    (HCS_UTRLRDY | HCS_UTMRLRDY)) {
			break;
		}
		delay(1);
	}
	hcs = ufs_rd(REG_HCS);
	if ((hcs & (HCS_UTRLRDY | HCS_UTMRLRDY)) != (HCS_UTRLRDY | HCS_UTMRLRDY)) {
		printf("PEARL UFS: lists not ready, hcs 0x%x\n", hcs);
		return EIO;
	}
	/* Start the task list first, then the transfer list, matching the
	 * inherited single-doorbell driver that this controller was brought up
	 * with. */
	ufs_wr(REG_UTMRLRSR, 1);
	ufs_wr(REG_UTRLRSR, 1);
	delay(10);
	if (ufs_rd(REG_UTRLBA) != (uint32_t)list ||
	    ufs_rd(REG_UTRLBAU) != (uint32_t)(list >> 32) ||
	    !(ufs_rd(REG_UTRLRSR) & 1)) {
		printf("PEARL UFS: host did not take our list (ba 0x%x/0x%x rsr 0x%x)\n",
		    ufs_rd(REG_UTRLBA), ufs_rd(REG_UTRLBAU), ufs_rd(REG_UTRLRSR));
		return EIO;
	}
	su.utrd = su.dma + DMA_UTRL;
	su.utrd_pa = list;
	su.host_up = true;
	return 0;
}

/* A real request is the only proof that the link and the UTP layer work. */
static int
ufs_probe_device(void)
{
	static const uint8_t tur[6] = { 0x00 };
	int error = EIO;

	for (int i = 0; i < 2; i++) {
		error = ufs_scsi(tur, sizeof(tur), 0, false);
		if (error == 0) {
			return 0;
		}
		delay(10);
	}
	return error;
}

static int
ufs_try_strategy(int strategy)
{
	uint64_t before, after;

	if (strategy == 8) {
		int e = ufs_hce_restart();
		printf("PEARL UFS: strategy 8: hce restart %d hce 0x%x hcs 0x%x\n",
		    e, ufs_rd(REG_HCE), ufs_rd(REG_HCS));
		return e;
	}
	if (strategy == 7) {
		/* Mu-Silicium's MT6895 order (also used by the early pearl bring-up
		 * reference): CLK_CG -> REFCLK -> SiP device reset -> HCE 0->1 ->
		 * AHIT -> UniPro pre-link DME sets -> two link startups. No host
		 * reset and no clock-gate syscon writes, so the bus never stalls. */
		ufs_wr(REG_XOUFS, ufs_rd(REG_XOUFS) | 0x80);
		(void)pearl_smc(MTK_SIP_UFS_CONTROL, UFS_MTK_SIP_DEVICE_RESET, 0, 0);
		ufs_wr(REG_HCE, 0);
		for (int i = 0; i < 100; i++) {
			if ((ufs_rd(REG_HCE) & 1u) == 0) {
				break;
			}
			delay(1);
		}
		ufs_delay_us(20);
		(void)pearl_smc(MTK_SIP_UFS_CONTROL, UFS_MTK_SIP_DEVICE_RESET, 1, 0);
		delay(15);
		ufs_wr(REG_AHIT, 0);
		ufs_wr(REG_HCE, 1);
		delay(1);
		printf("PEARL UFS: mtk probe hce 0x%x hcs 0x%x\n",
		    ufs_rd(REG_HCE), ufs_rd(REG_HCS));
		(void)ufs_uic_cmd(UIC_CMD_DME_SET, UIC_ARG_MIB(MIB_VS_UNIPROPOWERDOWNCONTROL), 0, 0);
		(void)ufs_uic_cmd(UIC_CMD_DME_SET, UIC_ARG_MIB(MIB_PA_LOCAL_TX_LCC_ENABLE), 0, 0);
		uint32_t sp = 0, res = 0;
		if (ufs_uic_cmd_ex(UIC_CMD_DME_GET, UIC_ARG_MIB(MIB_VS_SAVEPOWERCONTROL), 0, 0, &res, &sp) == 0) {
			sp &= ~(1u << 6);               /* clear deep stall */
			(void)ufs_uic_cmd(UIC_CMD_DME_SET, UIC_ARG_MIB(MIB_VS_SAVEPOWERCONTROL), 0, sp);
		}
		for (int i = 0; i < 2; i++) {
			int e = ufs_uic_cmd(UIC_CMD_DME_LINK_STARTUP, 0, 0, 0);
			printf("PEARL UFS: mtk link startup %d -> %d hcs 0x%x\n",
			    i + 1, e, ufs_rd(REG_HCS));
			delay(5);
		}
		return 0;
	}
	if (strategy == 5) {
		uint64_t va09 = pearl_smc(MTK_SIP_UFS_CONTROL, UFS_MTK_SIP_VA09_PWR_CTRL, 1, 0);
		uint64_t pwr = pearl_smc(MTK_SIP_UFS_CONTROL, UFS_MTK_SIP_DEVICE_PWR_CTRL, 1, 0);
		delay(20);
		printf("PEARL UFS: power on va09 0x%llx dev 0x%llx\n",
		    (unsigned long long)va09, (unsigned long long)pwr);
	}
	if (strategy == 6) {
		(void)ufs_hce_stop();
		before = pearl_smc(MTK_SIP_UFS_CONTROL, UFS_MTK_SIP_DEVICE_PWR_CTRL, 0, 0);
		delay(20);
		after = pearl_smc(MTK_SIP_UFS_CONTROL, UFS_MTK_SIP_DEVICE_PWR_CTRL, 1, 0);
		delay(50);
		printf("PEARL UFS: power cycle 0/1 -> 0x%llx/0x%llx\n",
		    (unsigned long long)before, (unsigned long long)after);
	}
	if (strategy == 3 || strategy == 4) {
		int low = (strategy == 3) ? 0 : 1;      /* which level is asserted? */
		before = pearl_smc(MTK_SIP_UFS_CONTROL, UFS_MTK_SIP_DEVICE_RESET, low, 0);
		(void)ufs_hce_stop();
		ufs_delay_us(20);
		after = pearl_smc(MTK_SIP_UFS_CONTROL, UFS_MTK_SIP_DEVICE_RESET, !low, 0);
		delay(20);
		printf("PEARL UFS: sip reset %d/%d -> 0x%llx/0x%llx\n",
		    low, !low, (unsigned long long)before, (unsigned long long)after);
	}

	if (strategy <= 1) {
		printf("PEARL UFS: strategy %d: bootloader host hce 0x%x hcs 0x%x\n",
		    strategy, ufs_rd(REG_HCE), ufs_rd(REG_HCS));
		if (strategy == 1 && (ufs_rd(REG_HCS) & HCS_DP)) {
			/* Link is present but the UniPro may be in hibern8, which
			 * makes the first UTP request fail with PEER_COMM_FAILURE. */
			(void)ufs_uic_cmd(UIC_CMD_DME_HIBER_EXIT, 0, 0, 0);
			delay(20);
			printf("PEARL UFS: hibernate exit hcs 0x%x\n", ufs_rd(REG_HCS));
		}
		return 0;
	}

	(void)ufs_hce_stop();
	if (ufs_hce_start()) {
		printf("PEARL UFS: strategy %d: HCE did not come up (0x%x)\n",
		    strategy, ufs_rd(REG_HCE));
		return EIO;
	}
	printf("PEARL UFS: strategy %d: hce 0x%x hcs 0x%x refclk 0x%x\n",
	    strategy, ufs_rd(REG_HCE), ufs_rd(REG_HCS), ufs_rd(REG_REFCLK));
	/* Old bring-up waited for the UTP lists here; they appear with the link,
	 * so this mostly settles the UniPro before the first link startup. */
	for (int i = 0; i < 1000; i++) {
		uint32_t v = ufs_rd(REG_HCS);
		if ((v & (HCS_UTRLRDY | HCS_UTMRLRDY)) ==
		    (HCS_UTRLRDY | HCS_UTMRLRDY)) {
			break;
		}
		delay(1);
	}
	if (ufs_wait_uic_ready()) {
		printf("PEARL UFS: strategy %d: UIC not ready hcs 0x%x\n",
		    strategy, ufs_rd(REG_HCS));
		return EIO;
	}
	/* If the bootloader left the UniPro in hibern8, wake it before any
	 * link startup; otherwise the device never answers the LSS. */
	(void)ufs_uic_cmd(UIC_CMD_DME_HIBER_EXIT, 0, 0, 0);
	delay(5);
	/* Match the sequence that used to work on this board: program the
	 * auto-hibernate timer before link startup. */
	ufs_wr(REG_AHIT, 0x17ff);
	ufs_pre_link();
	ufs_log_lanes("after hce");
	if (ufs_link_attempts(LINK_ATTEMPTS)) {
		ufs_log_errors("no link");
		ufs_log_lanes("no link");
		return ENXIO;
	}
	return 0;
}

static int
ufs_take_over_host(void)
{
	uint64_t ref_pre, ref_post;

	if (su.host_up) {
		return 0;
	}

	printf("PEARL UFS: cap 0x%x ip 0x%x hce 0x%x hcs 0x%x refclk 0x%x\n",
	    ufs_rd(REG_CAP), ufs_rd(REG_MTK_IP_VER), ufs_rd(REG_HCE),
	    ufs_rd(REG_HCS), ufs_rd(REG_REFCLK));
	{
		/* Record exactly what the bootloader left behind. If its UTRL is
		 * already populated with a completed command, the controller's DMA
		 * view is proven and we can compare its address with ours. */
		uint64_t bu = ((uint64_t)ufs_rd(REG_UTRLBAU) << 32) | ufs_rd(REG_UTRLBA);
		uint64_t bm = ((uint64_t)ufs_rd(REG_UTMRLBAU) << 32) | ufs_rd(REG_UTMRLBA);
		printf("PEARL UFS: boot utrl 0x%llx utmrl 0x%llx rsr 0x%x/0x%x dbr 0x%x ie 0x%x agg 0x%x\n",
		    (unsigned long long)bu, (unsigned long long)bm,
		    ufs_rd(REG_UTRLRSR), ufs_rd(REG_UTMRLRSR), ufs_rd(REG_UTRLDBR),
		    ufs_rd(REG_IE), ufs_rd(REG_INT_AGG));
		if (bu && bu != ~0ULL && bu < 0x100000000ULL) {
			volatile uint32_t *p = (volatile uint32_t *)ml_io_map((vm_offset_t)bu, 0x1000);
			if (p) {
				printf("PEARL UFS: boot utrd0 %08x %08x %08x %08x | %08x %08x %08x %08x\n",
				    p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7]);
			}
		}
	}

	/* The bootloader loaded this kernel from UFS, so it normally leaves the
	 * controller enabled with the UniPro data path up (HCE=1, HCS.DP=1).
	 * Resetting that state kills the only working link on this board, so
	 * take the live host over first and only reset if it refuses our lists. */
	if ((ufs_rd(REG_HCE) & 1) && (ufs_rd(REG_HCS) & HCS_DP)) {
		printf("PEARL UFS: bootloader host is live, taking it over\n");
		if (ufs_make_operational() == 0 && ufs_probe_device() == 0) {
			printf("PEARL UFS: host up (bootloader handover) hcs 0x%x\n",
			    ufs_rd(REG_HCS));
			return 0;
		}
		su.host_up = false;
		printf("PEARL UFS: bootloader handover failed, resetting host\n");
	}

	/* Ask the firmware for the reference clock the same way the Linux
	 * driver does (ufs_mtk_setup_ref_clk). Harmless if unimplemented:
	 * the return value tells us. */
	ref_pre = pearl_smc(MTK_SIP_UFS_CONTROL, UFS_MTK_SIP_REF_CLK_NOTIFICATION, 1, 0);
	ufs_wr(REG_REFCLK, REFCLK_REQUEST);
	for (int i = 0; i < 30; i++) {
		uint32_t v = ufs_rd(REG_REFCLK);
		if (((v & REFCLK_ACK) >> 1) == (v & REFCLK_REQUEST)) {
			break;
		}
		delay(1);
	}
	ref_post = pearl_smc(MTK_SIP_UFS_CONTROL, UFS_MTK_SIP_REF_CLK_NOTIFICATION, 1, 1);
	printf("PEARL UFS: refclk smc 0x%llx/0x%llx reg 0x%x\n",
	    (unsigned long long)ref_pre, (unsigned long long)ref_post, ufs_rd(REG_REFCLK));

	/* Option B: LK leaves every UFS clock running before the handoff, so the
	 * kernel only resets the domains and restarts the host. */
	static const int strategy_order[] = { 8, 0, 1, 7, 3, 2 };
	for (unsigned int si = 0; si < sizeof(strategy_order) / sizeof(strategy_order[0]); si++) {
		int strategy = strategy_order[si];
		su.host_up = false;
		if (ufs_try_strategy(strategy)) {
			continue;
		}
		if (ufs_make_operational()) {
			continue;
		}
		if (ufs_probe_device() == 0) {
			printf("PEARL UFS: host up (strategy %d) hcs 0x%x\n",
			    strategy, ufs_rd(REG_HCS));
			return 0;
		}
		su.host_up = false;
		printf("PEARL UFS: strategy %d: link up but commands fail\n", strategy);
	}
	return EIO;
}

static void
pearl_ufs_strategy(buf_t bp)
{
	int error = 0;
	caddr_t vaddr = NULL;
	bool mapped = false;
	uint64_t off = (uint64_t)buf_blkno(bp) * su.secsize;
	uint32_t count = buf_count(bp);
	uint64_t part_bytes = su.nblocks * (uint64_t)su.block;
	bool rd = (buf_flags(bp) & B_READ) != 0;

	buf_setresid(bp, count);
	if (!rd && !su.writable) {
		error = EROFS;
		goto done;
	}
	if (off > part_bytes || count > part_bytes - off) {
		error = EINVAL;
		goto done;
	}
	if (count == 0) {
		goto done;
	}
	/* File reads (exec, UBC) arrive as cluster iobufs, whose b_datap is
	 * NULL until the buffer is mapped; buf_map() handles both kinds. */
	if (buf_map(bp, &vaddr) != 0 || vaddr == NULL) {
		error = EIO;
		goto done;
	}
	mapped = true;

	lck_mtx_lock(&pearl_ufs_lock);
	for (uint32_t done = 0; done < count;) {
		uint64_t pos = off + done;
		uint64_t lba = pos / su.block;
		uint32_t skip = (uint32_t)(pos % su.block);
		uint32_t want = MIN(count - done, BOUNCE_SIZE - skip);
		uint32_t blocks = (skip + want + su.block - 1) / su.block;
		void *bounce = (void *)(su.dma + DMA_BOUNCE);

		if (rd) {
			error = ufs_read_blocks(su.first_block + lba, blocks);
			if (!error) {
				memcpy(vaddr + done, (const char *)bounce + skip, want);
			}
		} else {
			if (skip || (want % su.block)) {
				error = ufs_read_blocks(su.first_block + lba, blocks);
			}
			if (!error) {
				memcpy((char *)bounce + skip, vaddr + done, want);
				error = ufs_write_blocks(su.first_block + lba, blocks);
			}
		}
		if (error) {
			break;
		}
		done += want;
		buf_setresid(bp, count - done);
	}
	lck_mtx_unlock(&pearl_ufs_lock);

done:
	if (mapped) {
		buf_unmap(bp);
	}
	if (error) {
		buf_seterror(bp, error);
	}
	buf_biodone(bp);
}

static int
pearl_ufs_open(dev_t dev, int flags, int devtype, struct proc *p)
{
	if (!su.ready) {
		return ENXIO;
	}
	if ((flags & FWRITE) && !su.writable) {
		return EROFS;
	}
	return 0;
}

static int
pearl_ufs_close(dev_t dev, int flags, int devtype, struct proc *p)
{
	return 0;
}

static int
pearl_ufs_read(dev_t dev, struct uio *uio, int flags)
{
	if (!su.ready) {
		return ENXIO;
	}
	return physio(pearl_ufs_strategy, NULL, dev, B_READ, minphys, uio,
	    (int)su.secsize);
}

static int
pearl_ufs_write(dev_t dev, struct uio *uio, int flags)
{
	if (!su.ready) {
		return ENXIO;
	}
	if (!su.writable) {
		return EROFS;
	}
	return physio(pearl_ufs_strategy, NULL, dev, B_WRITE, minphys, uio,
	    (int)su.secsize);
}

static int
pearl_ufs_cioctl(dev_t dev, u_long cmd, caddr_t data, int flag, struct proc *p)
{
	switch (cmd) {
	case DKIOCGETBLOCKSIZE:
		*(uint32_t *)data = su.secsize;
		return 0;
	case DKIOCSETBLOCKSIZE:
		*(uint32_t *)data = su.secsize;
		return 0;
	case DKIOCGETBLOCKCOUNT:
		*(uint64_t *)data = su.nblocks * (uint64_t)su.block / su.secsize;
		return 0;
	case DKIOCGETMAXBLOCKCOUNTREAD:
		*(uint64_t *)data = BOUNCE_SIZE / su.secsize;
		return 0;
	case DKIOCGETMAXBLOCKCOUNTWRITE:
		*(uint64_t *)data = su.writable ? (BOUNCE_SIZE / su.secsize) : 0;
		return 0;
	case DKIOCGETMAXBYTECOUNTREAD:
		*(uint64_t *)data = BOUNCE_SIZE;
		return 0;
	case DKIOCGETMAXBYTECOUNTWRITE:
		*(uint64_t *)data = su.writable ? BOUNCE_SIZE : 0;
		return 0;
	case DKIOCISWRITABLE:
		*(uint32_t *)data = su.writable ? 1 : 0;
		return 0;
	case DKIOCSYNCHRONIZE:
	case DKIOCSYNCHRONIZECACHE: {
		/* The HFS journal flushes through this; ENOTTY here made the
		 * read-write root mount hang right after "creating hotfile btree". */
		int error;

		lck_mtx_lock(&pearl_ufs_lock);
		error = ufs_sync_cache();
		lck_mtx_unlock(&pearl_ufs_lock);
		return error;
	}
	case DKIOCGETPHYSICALBLOCKSIZE:
		*(uint32_t *)data = su.block;
		return 0;
	case DKIOCISSOLIDSTATE:
		*(uint32_t *)data = 1;
		return 0;
	case DKIOCGETTHROTTLEMASK:
		*(uint64_t *)data = 0;
		return 0;
	case DKIOCGETMAXSEGMENTCOUNTREAD:
	case DKIOCGETMAXSEGMENTCOUNTWRITE:
		*(uint64_t *)data = PRDT_MAX;
		return 0;
	}
	return ENOTTY;
}

static int
pearl_ufs_psize(dev_t dev)
{
	return su.secsize ? (int)su.secsize : DEV_BSIZE;
}

static const struct bdevsw pearl_ufs_bdevsw = {
	.d_open       = pearl_ufs_open,
	.d_close      = pearl_ufs_close,
	.d_strategy   = pearl_ufs_strategy,
	.d_ioctl      = pearl_ufs_cioctl,
	.d_dump       = eno_dump,
	.d_psize      = pearl_ufs_psize,
	.d_type       = D_DISK,
};

static const struct cdevsw pearl_ufs_cdevsw = {
	.d_open       = pearl_ufs_open,
	.d_close      = pearl_ufs_close,
	.d_read       = pearl_ufs_read,
	.d_write      = pearl_ufs_write,
	.d_ioctl      = pearl_ufs_cioctl,
	.d_stop       = eno_stop,
	.d_reset      = eno_reset,
	.d_ttys       = NULL,
	.d_select     = eno_select,
	.d_mmap       = eno_mmap,
	.d_strategy   = eno_strat,
	.d_reserved_1 = eno_getc,
	.d_reserved_2 = eno_putc,
	.d_type       = D_DISK,
};

static int
pearl_ufs_init(void)
{
	DTEntry node;
	uintptr_t const *reg = NULL;
	unsigned int size = 0;
	char want[64] = "userdata";
	uint32_t rw = 0, cache = 0, wait = 0;
	int error;

	printf("PEARL BUILD\n");
	printf("PEARL UFS: init entry\n");
	/* IOFindBSDRoot may be reached more than once: keep the live host. */
	if (su.ready) {
		return 0;
	}
	if (SecureDTLookupEntry(NULL, "/arm-io/pearl-ufs", &node) != kSuccess ||
	    SecureDTGetProperty(node, "reg", (void const **)&reg, &size) != kSuccess ||
	    size < 2 * sizeof(uintptr_t)) {
		printf("PEARL UFS: no /pearl-ufs node in the device tree\n");
		return ENXIO;
	}
	PE_parse_boot_argn("ufsroot", want, sizeof(want));
	if (!want[0]) {
		strlcpy(want, "rootfs", sizeof(want));
	}
	PE_parse_boot_argn("ufsrw", &rw, sizeof(rw));
	PE_parse_boot_argn("ufscache", &cache, sizeof(cache));
	PE_parse_boot_argn("ufswait", &wait, sizeof(wait));
	su.writable = (rw != 0);
	su.cache = (cache == 1);
	su.wait = (wait == 1);

	su.regs = ml_io_map(reg[0], reg[1]);
	if (su.regs == 0) {
		printf("PEARL UFS: register map failed\n");
		return ENXIO;
	}
	if (kmem_alloc_contig(kernel_map, &su.dma, DMA_SIZE, PAGE_MASK, 0, 0,
	    KMA_DATA | KMA_ZERO | KMA_PERMANENT, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		printf("PEARL UFS: no contiguous DMA memory\n");
		return ENOMEM;
	}
	ppnum_t pn = pmap_find_phys(kernel_pmap, (addr64_t)su.dma);
	if (!pn) {
		return ENOMEM;
	}
	su.dma_pa = ptoa_64(pn);
	printf("PEARL UFS: dma 0x%llx\n", (unsigned long long)su.dma_pa);
	/* KMA_ZERO dirtied the cacheable owner mapping. Write those lines back
	 * once before any alias write; otherwise a later dma_clean() of the
	 * owner can overwrite the UTRD/UCD with stale zeroes. */
	clean_dcache64((addr64_t)su.dma_pa, DMA_SIZE, TRUE);
	__builtin_arm_dsb(0xf);
	/* dma_alloc_coherent() in the OSS driver returns uncached memory. The
	 * cacheable kmem_alloc buffer plus flush_dcache64() is not reaching the
	 * controller here: it raises a completion interrupt (IS=UTRCS) but the
	 * UTRD/OCS it writes back is never visible, which is exactly what a
	 * stale/zeroed UTRD fetch looks like. Map the same pages a second time
	 * as normal non-cacheable (write-combining) memory and use that alias for
	 * every DMA structure. Device-nGnRnE is wrong here: bzero() emits dc zva,
	 * which faults on Device memory (Unaligned kernel data abort). */
	{
		vm_offset_t owner = su.dma;
		vm_offset_t uncached = ml_io_map_wcomb(su.dma_pa, DMA_SIZE);
		if (!uncached) {
			printf("PEARL UFS: uncached DMA alias failed\n");
			return ENOMEM;
		}
		printf("PEARL UFS: dma uncached 0x%llx owner 0x%llx\n",
		    (unsigned long long)uncached, (unsigned long long)owner);
		su.dma = uncached;
		su.uncached = true;
	}
	su.secsize = DEV_BSIZE;
	su.block = UFS_BLOCK;

	su.bmajor = bdevsw_add(-1, &pearl_ufs_bdevsw);
	if (su.bmajor < 0) {
		printf("PEARL UFS: bdevsw_add failed\n");
		return ENXIO;
	}
	su.cmajor = cdevsw_add_with_bdev(-1, &pearl_ufs_cdevsw, su.bmajor);
	if (su.cmajor < 0) {
		printf("PEARL UFS: cdevsw_add_with_bdev failed\n");
	}
	su.bdev = makedev(su.bmajor, 0);

	lck_mtx_lock(&pearl_ufs_lock);
	error = ufs_take_over_host();
	if (error) {
		lck_mtx_unlock(&pearl_ufs_lock);
		printf("PEARL UFS: host not available (%d)\n", error);
		snprintf(pearl_ufs_detail, sizeof(pearl_ufs_detail),
		    "host bring-up error %d (hcs 0x%x)", error, ufs_rd(REG_HCS));
		return error;
	}

	error = ENOENT;
	for (uint8_t lun = 0; lun < 8; lun++) {
		static const uint8_t tur[6] = { 0x00 };
		static const uint8_t cap[10] = { 0x25 };
		const uint8_t *b = (const uint8_t *)(su.dma + DMA_BOUNCE);
		int terr = 0;

		su.lun = lun;
		for (int i = 0; i < 3 && (terr = ufs_scsi(tur, sizeof(tur), 0, false)); i++) {
		}
		if (terr) {
			continue;
		}
		if (ufs_scsi(cap, sizeof(cap), 8, false)) {
			continue;
		}
		uint32_t last = ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) |
		    ((uint32_t)b[2] << 8) | b[3];
		uint32_t blk = ((uint32_t)b[4] << 24) | ((uint32_t)b[5] << 16) |
		    ((uint32_t)b[6] << 8) | b[7];
		printf("PEARL UFS: LUN %u last_lba=0x%x block=%u\n", lun, last, blk);
		if (last == 0 || (blk != 512 && blk != 4096)) {
			continue;
		}
		su.block = blk;
		if (ufs_find_partition(want) == 0) {
			error = 0;
			break;
		}
	}
	if (error) {
		lck_mtx_unlock(&pearl_ufs_lock);
		if (pearl_ufs_detail[0] == 0) {
			snprintf(pearl_ufs_detail, sizeof(pearl_ufs_detail),
			    "no SCSI LUN answered (last hcs 0x%x)", ufs_rd(REG_HCS));
		}
		return error;
	}
	if (ufs_read_blocks(su.first_block, 1) == 0) {
		const uint8_t *b = (const uint8_t *)(su.dma + DMA_BOUNCE);
		uint32_t bs = ((uint32_t)b[1064] << 24) | ((uint32_t)b[1065] << 16) |
		    ((uint32_t)b[1066] << 8) | b[1067];
		printf("PEARL UFS: %s head=%02x%02x%02x%02x hfs_sig=%02x%02x ver=%02x%02x bs=%u\n",
		    want, b[0], b[1], b[2], b[3], b[1024], b[1025], b[1026], b[1027], bs);
	}
	su.ready = true;
	lck_mtx_unlock(&pearl_ufs_lock);
	printf("PEARL UFS: \"%s\" on LUN %u: first block 0x%llx, %llu MiB, %s, DMA at 0x%llx\n",
	    want, su.lun, (unsigned long long)su.first_block,
	    (unsigned long long)(su.nblocks * su.block / (1024 * 1024)),
	    su.writable ? "read-write" : "read-only",
	    (unsigned long long)su.dma_pa);
	pearl_log_start();
	yukino_ui_wifi("USB probe called");
	pearl_usb_probe();
	return 0;
}


/* ---- kernel log: serial_console() feeds it, and a thread mirrors it to
 * the last 4 MiB + 4 KiB of the rootfs partition (far past the HFS volume,
 * which only uses the first 16 GiB). Block 0 holds a header, the rest is a
 * copy of the ring. Pull it from a recovery with tools/xaga-log-pull.sh.
 * Disable with boot-arg pearllog=0. ---- */
#define PEARL_LOG_SIZE   (4u << 20)
#define PEARL_LOG_BLOCKS (1 + PEARL_LOG_SIZE / UFS_BLOCK)

static LCK_GRP_DECLARE(pearl_log_lck_grp, "xaga-log");
static LCK_SPIN_DECLARE(pearl_log_lock, &pearl_log_lck_grp);
static char pearl_log_ring[PEARL_LOG_SIZE];
static uint64_t pearl_log_total;
static uint64_t pearl_log_committed;
static uint64_t pearl_log_flushed;
static uint64_t pearl_log_seq;
static int pearl_log_chan;
static bool pearl_log_running;

struct pearl_log_header {
	char magic[8];
	uint32_t version;
	uint32_t size;
	uint64_t total;
	uint64_t seq;
};

/* Called for every character the console prints, in any context: lock-free. */
void
pearl_log_append(const char *c, int size)
{
	uint64_t at;

	if (size <= 0) {
		return;
	}
	/*
	 * The spin lock is only initialized at the startup LOCKS stage, but
	 * printf() starts much earlier (arm_init/PE_init_platform). Skip the
	 * mirror until then; the ring is only read after UFS is up anyway.
	 */
	/*
	 * Lock-free ring: reserve a range atomically, write it, then publish.
	 * This runs before any lock exists in early boot, so it must not take
	 * one.  A torn interleaving between CPUs only garbles some log bytes.
	 */
	at = __atomic_fetch_add(&pearl_log_total, (uint64_t)size, __ATOMIC_RELAXED);
	for (int i = 0; i < size; i++) {
		pearl_log_ring[(at + (uint64_t)i) % PEARL_LOG_SIZE] = c[i];
	}
	__atomic_store_n(&pearl_log_committed, at + (uint64_t)size, __ATOMIC_RELEASE);
}

uint64_t
pearl_log_position(void)
{
	return __atomic_load_n(&pearl_log_committed, __ATOMIC_ACQUIRE);
}

uint32_t
pearl_log_copy(uint64_t *pos, char *out, uint32_t max)
{
	uint64_t total = pearl_log_position();
	uint64_t avail;

	if (*pos > total) {
		*pos = total;
	}
	avail = total - *pos;
	if (avail > max) {
		avail = max;
	}
	for (uint64_t i = 0; i < avail; i++) {
		out[i] = pearl_log_ring[(*pos + i) % PEARL_LOG_SIZE];
	}
	*pos += avail;
	return (uint32_t)avail;
}

static int
pearl_log_flush_once(void)
{
	uint64_t base, total, pos;
	void *bounce = (void *)(su.dma + DMA_BOUNCE);
	int error = 0;

	if (!su.writable || su.nblocks < 2 * PEARL_LOG_BLOCKS || su.dma == 0) {
		return ENXIO;
	}
	base = su.first_block + su.nblocks - PEARL_LOG_BLOCKS;
	total = pearl_log_position();
	if (total == pearl_log_flushed) {
		return 0;
	}

	lck_mtx_lock(&pearl_ufs_lock);
	pos = (total - pearl_log_flushed >= PEARL_LOG_SIZE) ?
	    total - PEARL_LOG_SIZE : pearl_log_flushed;
	while (pos < total && !error) {
		uint32_t off = (uint32_t)(pos % PEARL_LOG_SIZE);
		uint32_t blk = off / UFS_BLOCK;
		uint64_t need = ((uint64_t)(off % UFS_BLOCK) + (total - pos) + UFS_BLOCK - 1) / UFS_BLOCK;
		uint32_t n = (uint32_t)MIN(MIN(need, (uint64_t)(PEARL_LOG_SIZE / UFS_BLOCK - blk)),
		    (uint64_t)(BOUNCE_SIZE / UFS_BLOCK));

		lck_spin_lock(&pearl_log_lock);
		memcpy(bounce, pearl_log_ring + (uint64_t)blk * UFS_BLOCK, (size_t)n * UFS_BLOCK);
		lck_spin_unlock(&pearl_log_lock);
		error = ufs_write_blocks(base + 1 + blk, n);
		pos += (uint64_t)(blk + n) * UFS_BLOCK - off;
	}
	if (!error) {
		struct pearl_log_header h = {
			.magic = { 'P', 'E', 'A', 'R', 'L', 'L', 'O', 'G' },
			.version = 1, .size = PEARL_LOG_SIZE,
			.total = total, .seq = ++pearl_log_seq,
		};

		bzero(bounce, UFS_BLOCK);
		memcpy(bounce, &h, sizeof(h));
		error = ufs_write_blocks(base, 1);
	}
	if (!error) {
		error = ufs_sync_cache();
	}
	lck_mtx_unlock(&pearl_ufs_lock);
	if (!error) {
		pearl_log_flushed = total;
	}
	return error;
}

void
pearl_log_flush_now(void)
{
	if (pearl_log_running) {
		(void)pearl_log_flush_once();
	}
}

static void
pearl_log_thread(__unused void *arg, __unused wait_result_t wr)
{
	for (;;) {
		(void)tsleep(&pearl_log_chan, PZERO, "pearllog", MAX(1, hz / 2));
		if (su.ready) {
			(void)pearl_log_flush_once();
		}
	}
}

/*
 * Print the tail of the previous boot's mirrored log before this boot starts
 * overwriting it. This is the TWRP-free way to see where the last run hung.
 */
static void
pearl_log_dump_previous(void)
{
	uint64_t base;
	struct pearl_log_header h;
	char *bounce = (char *)(su.dma + DMA_BOUNCE);
	/* Static: a 16 KiB local would overflow the 16 KiB kernel stack. */
	static char buf[16384];
	uint64_t total, size, n, from, off_in __unused;
	uint32_t out;
	uint32_t dump = 1;

	PE_parse_boot_argn("pearllog_dump", &dump, sizeof(dump));
	if (!dump || !su.writable || su.nblocks < 2 * PEARL_LOG_BLOCKS || su.dma == 0) {
		return;
	}
	base = su.first_block + su.nblocks - PEARL_LOG_BLOCKS;
	if (ufs_read_blocks(base, 1) != 0) {
		return;
	}
	memcpy(&h, bounce, sizeof(h));
	if (memcmp(h.magic, "PEARLLOG", 8) != 0 || h.size == 0) {
		printf("PEARL LOG: no previous boot log on disk\n");
		return;
	}
	total = h.total;
	size = h.size;
	n = MIN(total, (uint64_t)sizeof(buf));
	from = total - n;
	out = 0;
	for (uint64_t i = 0; i < n; ) {
		uint64_t pos = from + i;
		uint32_t blk = (uint32_t)((pos % size) / UFS_BLOCK);
		uint32_t inblk = (uint32_t)((pos % size) % UFS_BLOCK);
		uint32_t chunk = (uint32_t)MIN((uint64_t)(UFS_BLOCK - inblk), n - i);
		char *src;

		if (ufs_read_blocks(base + 1 + blk, 1) != 0) {
			break;
		}
		src = bounce + inblk;
		for (uint32_t k = 0; k < chunk; k++) {
			char c = src[k];
			if (c == '\n' || c == '\t' || (c >= 0x20 && c < 0x7f)) {
				buf[out++] = c;
			}
		}
		i += chunk;
	}
	printf("PEARL LOG: ---- previous boot, last %u bytes (total %llu) ----\n",
	    out, (unsigned long long)total);
	if (out != 0) {
		/* Filter out the periodic debug lines so the events that matter
		 * (exec, kill, mount, errors) survive in the visible window. */
		uint32_t w = 0, line = 0;
		while (line < out) {
			uint32_t e = line;
			while (e < out && buf[e] != '\n') {
				e++;
			}
			uint32_t len = e - line;
			bool skip = (len >= 11 && memcmp(buf + line, "PEARL PROC:", 11) == 0) ||
			    (len >= 18 && memcmp(buf + line, "skip attaching fsw", 18) == 0) ||
			    (len >= 12 && memcmp(buf + line, "lifnet_attach", 12) == 0);
			if (!skip && w + len + 1 < sizeof(buf)) {
				memmove(buf + w, buf + line, len);
				w += len;
				buf[w++] = '\n';
			}
			line = e + 1;
		}
		buf[MIN(w, (uint32_t)sizeof(buf) - 1)] = 0;
		printf("%s", buf);
	}
	printf("PEARL LOG: ---- end of previous log ----\n");
}

static void
pearl_log_start(void)
{
	uint32_t on = 1;
	thread_t thread;

	PE_parse_boot_argn("pearllog", &on, sizeof(on));
	if (!on || pearl_log_running || !su.writable ||
	    su.nblocks < 2 * PEARL_LOG_BLOCKS) {
		return;
	}
	pearl_log_dump_previous();
	pearl_log_running = true;
	if (kernel_thread_start(pearl_log_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
		printf("PEARL LOG: mirroring the console to the last %u KiB of the partition\n",
		    PEARL_LOG_BLOCKS * UFS_BLOCK >> 10);
	}
}

/* ---- MediaTek watchdog (0x1c007000): disable + keep petting ---- */
#define WDT_PA          0x1c007000UL
#define WDT_SIZE        0x1000UL
#define WDT_MODE        0x00
#define WDT_RESTART     0x08
#define WDT_STATUS      0x0c

static vm_offset_t pearl_wdt_base;
extern int hz;

static void
pearl_wdt_thread(__unused void *arg, __unused wait_result_t wr)
{
	int ticks = 0;
	int mount_stuck = 0;

	for (;;) {
		if (pearl_wdt_base != 0) {
			*(volatile uint32_t *)(pearl_wdt_base + WDT_RESTART) = 1;
		}
		if (su.ready) {
			/* launchd blocks in wait4 on /sbin/mount, which spins in
			 * userspace looking for an APFS data volume we do not have.
			 * Kill it once so launchd gets its wait result and moves on. */
			proc_t mp = proc_find(2);
			if (mp != NULL) {
				if (++mount_stuck == 150) {
					printf("PEARL: mount stuck for 15 s, dumping checkalias ring\n");
#if defined(ARM64_BOARD_CONFIG_NABU)
					{
						extern void pearl_ca_dump(void);
						extern void pearl_spec_dump(uint32_t rdev);
						pearl_ca_dump();
						pearl_spec_dump(0x500001a);
					}
#endif
					psignal(mp, SIGKILL);
					/* A blocked kernel wait ignores the signal; tear the
					 * task down directly so launchd's wait4 returns. */
					{
						extern kern_return_t task_terminate(task_t);
						extern void task_reference(task_t);
						extern void task_deallocate(task_t);
						extern task_t proc_task(proc_t);
						task_t mt = proc_task(mp);
						if (mt != TASK_NULL) {
							task_reference(mt);
							printf("PEARL: terminating mount task %p\n", (void *)mt);
							(void)task_terminate(mt);
							task_deallocate(mt);
						}
					}
				}
				proc_rele(mp);
			}
		}
		if (++ticks >= 100 && su.ready) {
			/* Debug: what is userland doing? pid 1 is launchd. */
			ticks = 0;
			for (int pid = 1; pid <= 16; pid++) {
				proc_t p = proc_find(pid);
				if (p == NULL) {
					continue;
				}
				if (0) printf("PEARL PROC: %d %s stat %d utime %ld.%06d stime %ld.%06d syscalls %llu last %u %u %u %u\n",
				    p->p_pid, p->p_comm, p->p_stat,
				    (long)p->p_stats->p_ru.ru_utime.tv_sec,
				    (int)p->p_stats->p_ru.ru_utime.tv_usec,
				    (long)p->p_stats->p_ru.ru_stime.tv_sec,
				    (int)p->p_stats->p_ru.ru_stime.tv_usec,
				    (unsigned long long)(p->p_pid < 16 ? pearl_syscalls[p->p_pid] : 0),
				    p->p_pid < 16 ? pearl_syscall_ring[p->p_pid][(pearl_syscall_pos[p->p_pid] + 0) & 3] : 0,
				    p->p_pid < 16 ? pearl_syscall_ring[p->p_pid][(pearl_syscall_pos[p->p_pid] + 1) & 3] : 0,
				    p->p_pid < 16 ? pearl_syscall_ring[p->p_pid][(pearl_syscall_pos[p->p_pid] + 2) & 3] : 0,
				    p->p_pid < 16 ? pearl_syscall_ring[p->p_pid][(pearl_syscall_pos[p->p_pid] + 3) & 3] : 0);
				proc_rele(p);
			}
		}
		(void)tsleep(&pearl_wdt_base, PZERO, "xagawdt", MAX(1, hz / 10));
	}
}

void
pearl_wdt_start(void)
{
	thread_t thread;

	if (pearl_wdt_base != 0) {
		return;
	}
	pearl_wdt_base = ml_io_map(WDT_PA, WDT_SIZE);
	if (pearl_wdt_base == 0) {
		printf("PEARL WDT: map failed\n");
		return;
	}
	printf("PEARL WDT: MTK mode=0x%x sts=0x%x\n",
	    *(volatile uint32_t *)(pearl_wdt_base + WDT_MODE),
	    *(volatile uint32_t *)(pearl_wdt_base + WDT_STATUS));
	*(volatile uint32_t *)(pearl_wdt_base + WDT_MODE) = 0x22000000u;
	printf("PEARL WDT: after disable mode=0x%x sts=0x%x\n",
	    *(volatile uint32_t *)(pearl_wdt_base + WDT_MODE),
	    *(volatile uint32_t *)(pearl_wdt_base + WDT_STATUS));
	*(volatile uint32_t *)(pearl_wdt_base + WDT_RESTART) = 1;
	if (kernel_thread_start(pearl_wdt_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
		printf("PEARL WDT: pet thread started (1 s)\n");
	}
}

/* ---- diagnostic record written on a failed root mount ---- */
int
pearl_ufs_diag(uint32_t code)
{
	uint8_t *b = (uint8_t *)(su.dma + DMA_BOUNCE);
	uint64_t lba;

	if (!su.ready || !su.writable || su.nblocks < 2) {
		return ENXIO;
	}
	lba = su.first_block + su.nblocks - 1;
	memset(b, 0, su.block);
	memcpy(b, "PDIA", 4);
	*(uint32_t *)(b + 4) = code;
	*(uint64_t *)(b + 8) = su.first_block;
	*(uint64_t *)(b + 16) = su.nblocks;
	return ufs_write_blocks(lba, 1);
}

/* Root device for rd=ufsroot0 (IOFindBSDRoot). */
int pearl_ufs_rootdev(dev_t *dev);

int
pearl_ufs_rootdev(dev_t *dev)
{
	if (!su.ready) {
		int error = pearl_ufs_init();
		if (error) {
			/* Bring-up: stop here instead of taking a panic dump, so
			 * the whole bring-up log stays on screen for a photo. */
			printf("PEARL UFS: root unavailable %d [%s]\n", error, pearl_ufs_detail);
			printf("PEARL UFS: ---------------- end of log ----------------\n");
			for (;;) {
				delay(1000);
			}
		}
	}
	*dev = su.bdev;
	return 0;
}
#endif /* ARM64_BOARD_CONFIG_NABU || ARM64_BOARD_CONFIG_NABU */
