/*
 * Pearl MT6895 USB serial console.
 *
 * The bootloader leaves USB0 (MTU3) and the USB2 T-PHY powered from the
 * fastboot session.  This driver takes the controller back into peripheral
 * mode, enumerates as a CDC-ACM device, and streams the kernel console ring
 * (pearl_log_copy()) to the host.  It deliberately does not depend on the
 * Apple USB stack, which is not part of this bring-up kernel.
 *
 * Hardware reference: MT6895-Mainline 7.2-mt6895-xiaomi-pearl
 *   arch/arm64/boot/dts/mediatek/mt6895-xiaomi-pearl.dts
 *   drivers/usb/mtu3/
 *   drivers/phy/mediatek/phy-mtk-tphy.c
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/proc.h>
#include <sys/errno.h>
#include <sys/types.h>
#include <sys/fcntl.h>
#include <sys/uio.h>
#include <sys/uio_internal.h>
#include <sys/vnode.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <mach/mach_time.h>
#include <vm/vm_kern.h>
#include <vm/pmap.h>
#include <machine/machine_routines.h>
#include <arm/caches_internal.h>
#include <arm/memory_types.h>
#include <lk/xnu_irq.h>
#include <pexpert/pexpert.h>

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, unsigned int);
extern void thread_terminate_self(void);
extern ppnum_t pmap_find_phys(pmap_t, addr64_t);
#define USB_CONSOLE_RING_SIZE (4U << 20)
#define USB_RAW_LOG_AREA       (200U << 20)
#define USB_RAW_TEXT_SIZE      (USB_RAW_LOG_AREA - 0x1000U)
#define USB_RAW_LOG_MAGIC      "YUKILOG1"
#define USB_EP0_DIAG_LIMIT       24U
#define USB_EP0_ACTIVE_POLL_US   125U
#define USB_EP0_IDLE_POLL_US     1000U

struct usb_raw_log_header {
	char magic[8];
	uint32_t version;
	uint32_t size;
	uint64_t committed;
	uint64_t write_pos;
};
static char usb_console_ring[USB_CONSOLE_RING_SIZE];
static uint64_t usb_console_total;
static uint64_t usb_console_committed;

void
pearl_usb_console_write(const char *c, int size)
{
	if (!c || size <= 0)
		return;
	uint64_t at = __atomic_fetch_add(&usb_console_total, (uint64_t)size,
	    __ATOMIC_RELAXED);
	for (int i = 0; i < size; i++)
		usb_console_ring[(at + (uint64_t)i) % USB_CONSOLE_RING_SIZE] = c[i];
	__atomic_store_n(&usb_console_committed, at + (uint64_t)size,
	    __ATOMIC_RELEASE);
}

static uint32_t
usb_console_copy(uint64_t *pos, char *out, uint32_t max)
{
	uint64_t total = __atomic_load_n(&usb_console_committed, __ATOMIC_ACQUIRE);
	uint64_t avail;
	if (*pos > total)
		*pos = total;
	if (total - *pos > USB_CONSOLE_RING_SIZE)
		*pos = total - USB_CONSOLE_RING_SIZE;
	avail = total - *pos;
	if (avail > max)
		avail = max;
	for (uint64_t i = 0; i < avail; i++)
		out[i] = usb_console_ring[(*pos + i) % USB_CONSOLE_RING_SIZE];
	*pos += avail;
	return (uint32_t)avail;
}

/* Newest complete console line, for the on-screen HUD.  Every kernel printf
 * reaches usb_console_ring through pearl_usb_console_write(), so this is the
 * same text that would otherwise need a TWRP/ramoops round trip. */
unsigned
pearl_console_last_line(char *out, unsigned size)
{
	uint64_t total = __atomic_load_n(&usb_console_committed, __ATOMIC_ACQUIRE);
	uint64_t end, begin;
	unsigned n;

	if (!out || size < 2)
		return 0;
	out[0] = 0;
	if (!total)
		return 0;

	/* Drop trailing CR/LF so the newest complete line is visible. */
	end = total;
	while (end > 0) {
		char c = usb_console_ring[(end - 1) % USB_CONSOLE_RING_SIZE];
		if (c != '\n' && c != '\r')
			break;
		end--;
	}
	if (!end)
		return 0;

	begin = end;
	while (begin > 0 && (end - begin) < 160) {
		if (usb_console_ring[(begin - 1) % USB_CONSOLE_RING_SIZE] == '\n')
			break;
		begin--;
	}
	n = (unsigned)(end - begin);
	if (n > size - 1)
		n = size - 1;
	for (unsigned i = 0; i < n; ++i)
		out[i] = usb_console_ring[(begin + i) % USB_CONSOLE_RING_SIZE];
	out[n] = 0;
	return n;
}
/* Copy the newest tail of the console ring starting on a line boundary, so
 * the framebuffer console panel never starts with half a line. */
unsigned
pearl_console_tail(char *out, unsigned size, unsigned max_bytes)
{
	uint64_t total = __atomic_load_n(&usb_console_committed, __ATOMIC_ACQUIRE);
	uint64_t begin;
	unsigned n;

	if (!out || size < 2)
		return 0;
	out[0] = 0;
	if (!total)
		return 0;
	if (max_bytes > size - 1)
		max_bytes = size - 1;
	if (max_bytes > total)
		max_bytes = (unsigned)total;

	begin = total - max_bytes;
	while (begin < total &&
	    usb_console_ring[begin % USB_CONSOLE_RING_SIZE] != '\n')
		begin++;
	if (begin < total)
		begin++;

	n = (unsigned)(total - begin);
	if (n >= size)
		n = size - 1;
	for (unsigned i = 0; i < n; ++i)
		out[i] = usb_console_ring[(begin + i) % USB_CONSOLE_RING_SIZE];
	out[n] = 0;
	return n;
}

extern void yukino_ui_wifi(const char *);
extern int yukino_storage_capacity(uint64_t *);
extern int yukino_storage_raw_read(uint64_t, void *, uint32_t);
extern int yukino_storage_raw_write(uint64_t, const void *, uint32_t);

/* ------------------------------------------------------------------ */
/* MTU3 / IPPC / T-PHY registers                                       */

#define USB_MAC_PA      0x11201000UL
#define USB_MAC_SIZE    0x2e00UL
#define USB_IPPC_PA     0x11203e00UL
#define USB_IPPC_SIZE   0x100UL
#define USB_MMIO_PAGE_PA   0x11200000UL
#define USB_MMIO_PAGE_SIZE 0x4000UL
#define USB_GIC_INTID      160U /* MT6895 DTS GIC_SPI 128, plus the 32 SGI/PPI IDs. */
#define USB_POLL_LV1_MASK  ((1U << 5) | (1U << 4) | (1U << 1) | (1U << 0))
#define USB_PHY_PA      0x11e40000UL
#define USB_PHY_SIZE    0x1000UL

/* USB device MAC (SSUSB_DEV_BASE = 0) */
#define U3D_LV1ISR              0x0000
#define U3D_LV1IER              0x0004
#define U3D_LV1IESR             0x0008
#define U3D_LV1IECR             0x000c
#define U3D_EPISR               0x0080
#define U3D_EPIER               0x0084
#define U3D_EPIESR              0x0088
#define U3D_EPIECR              0x008c
#define U3D_EP0CSR              0x0100
#define U3D_RXCOUNT0            0x0108
#define U3D_TX1CSR0             0x0110
#define U3D_TX1CSR1             0x0114
#define U3D_TX1CSR2             0x0118
#define U3D_RX1CSR0             0x0210
#define U3D_RX1CSR1             0x0214
#define U3D_RX1CSR2             0x0218
#define U3D_FIFO0               0x0300
#define U3D_QCR1                0x0404
#define U3D_QCR3                0x040c
#define U3D_TXQHIAR1            0x0484
#define U3D_RXQHIAR1            0x04c4
#define U3D_TXQCSR1             0x0510
#define U3D_TXQSAR1             0x0514
#define U3D_TXQCPR1             0x0518
#define U3D_RXQCSR1             0x0610
#define U3D_RXQSAR1             0x0614
#define U3D_RXQCPR1             0x0618
#define U3D_TXQHIAR(n)          (U3D_TXQHIAR1 + ((n) - 1) * 4)
#define U3D_TXQCSR(n)           (U3D_TXQCSR1 + ((n) - 1) * 0x10)
#define U3D_TXQSAR(n)           (U3D_TXQSAR1 + ((n) - 1) * 0x10)
#define U3D_TXQCPR(n)           (U3D_TXQCPR1 + ((n) - 1) * 0x10)
#define U3D_QISAR0              0x0700
#define U3D_QIER0               0x0704
#define U3D_QIESR0              0x0708
#define U3D_QIECR0              0x070c
#define U3D_QISAR1              0x0710
#define U3D_QIER1               0x0714
#define U3D_TQERRIR0            0x0780
#define U3D_TQERRIESR0          0x0788
#define U3D_RQERRIR0            0x07c0
#define U3D_CAP_EP0FFSZ         0x0c04
#define U3D_CAP_EPNTXFFSZ       0x0c08
#define U3D_CAP_EPNRXFFSZ       0x0c0c
#define U3D_CAP_EPINFO          0x0c10
#define U3D_MISC_CTRL           0x0c84
#define U3D_QFCR                0x0428

/* EPCTL block */
#define U3D_DEVICE_CONF         0x0800
#define U3D_EP_RST              0x0804
#define U3D_DEV_LINK_INTR_ENABLE 0x0850
#define U3D_DEV_LINK_INTR       0x0854

/* USB2 block */
#define U3D_POWER_MANAGEMENT    0x2404
#define U3D_DEVICE_CONTROL      0x240c
#define U3D_USB2_TEST_MODE      0x2414
#define U3D_COMMON_USB_INTR_ENABLE 0x2418
#define U3D_COMMON_USB_INTR      0x241c
#define U3D_LINK_RESET_INFO     0x2424

/* USB3 block (we only use USB2, but the register is in the MAC map) */
#define U3D_USB3_CONFIG         0x141c

/* IPPC */
#define IPPC_PW_CTRL0           0x00
#define IPPC_PW_CTRL2           0x08
#define IPPC_PW_STS1            0x10
#define IPPC_PW_STS2            0x14
#define IPPC_DEV_CAP            0x28
#define IPPC_U2_CTRL0           0x50
#define IPPC_DEV_RST_CTRL       0x98
#define IPPC_HW_SUB_ID          0xa4

/* IPPC fields */
#define IPPC_IP_SW_RST          (1U << 0)
#define IPPC_DEV_PDN            (1U << 0)
#define IPPC_U2_DIS             (1U << 0)
#define IPPC_U2_PDN             (1U << 1)
#define IPPC_U2_HOST            (1U << 2)
#define IPPC_U2_OTG_SEL         (1U << 7)
#define IPPC_U2_VBUSVALID       (1U << 9)
#define IPPC_U2_FORCE_IDDIG     (1U << 11)
#define IPPC_U2_RG_IDDIG        (1U << 12)
#define IPPC_DEV_SW_RST         (1U << 0)
#define IPPC_STS1_USB_CLOCKS    ((1U << 10) | (1U << 8) | 1U)
#define IPPC_STS2_USB2_MAC      1U

/* MISC_CTRL */
#define MISC_VBUS_ON            (1U << 1)
#define MISC_VBUS_FRC_EN        (1U << 0)

/* EP0CSR */
#define EP0_SENDSTALL           (1U << 25)
#define EP0_FIFOFULL            (1U << 23)
#define EP0_SENTSTALL           (1U << 22)
#define EP0_DPHTX               (1U << 20)
#define EP0_DATAEND             (1U << 19)
#define EP0_TXPKTRDY            (1U << 18)
#define EP0_SETUPPKTRDY         (1U << 17)
#define EP0_RXPKTRDY            (1U << 16)
#define EP0ISR                  (1U << 0)
#define SETUPENDISR             (1U << 16)
#define EP0_MAXPKTSZ_MSK        0x3ffU
#define EP0_W1C_BITS            (~(EP0_RXPKTRDY | EP0_SETUPPKTRDY | EP0_SENTSTALL))

/* TX CSR0 */
#define TX_DMAREQEN             (1U << 29)
#define TX_FIFOFULL             (1U << 25)
#define TX_FLUSHFIFO            (1U << 20)
#define TX_TXPKTRDY             (1U << 16)
#define TX_SENDSTALL            (1U << 21)
#define TX_SENTSTALL            (1U << 22)
#define TX_TXMAXPKTSZ(x)        ((x) & 0x7ffU)
#define TX_W1C_BITS             (~(TX_SENTSTALL))

/* RX CSR0 */
#define RX_DMAREQEN             (1U << 29)
#define RX_RXPKTRDY             (1U << 16)
#define RX_SENDSTALL            (1U << 21)
#define RX_SENTSTALL            (1U << 22)
#define RX_RXMAXPKTSZ(x)        ((x) & 0x7ffU)
#define RX_W1C_BITS             (~(RX_SENTSTALL | RX_RXPKTRDY))

/* endpoint CSR1/2 */
#define TX_TYPE(x)              (((x) & 0x3U) << 4)
#define TX_SLOT(x)              (((x) & 0x3fU) << 8)
#define TX_MAX_PKT_OG(x)        (((x) & 0x3fU) << 16)
#define TX_MULT_OG(x)           (((x) & 0x3U) << 22)
#define TX_FIFOSEGSIZE(x)       (((x) & 0xfU) << 16)
#define TX_FIFOADDR(x)          (((x) & 0x1fffU) << 0)
#define TX_BINTERVAL(x)         (((x) & 0xffU) << 24)

#define RX_TYPE(x)              (((x) & 0x3U) << 4)
#define RX_SLOT(x)              (((x) & 0x3fU) << 8)
#define RX_MAX_PKT_OG(x)        (((x) & 0x3fU) << 16)
#define RX_MULT_OG(x)           (((x) & 0x3U) << 22)
#define RX_FIFOSEGSIZE(x)       (((x) & 0xfU) << 16)
#define RX_FIFOADDR(x)          (((x) & 0x1fffU) << 0)
#define RX_BINTERVAL(x)         (((x) & 0xffU) << 24)

#define TYPE_BULK               0U
#define TYPE_INT                1U
#define TYPE_ISO                2U

/* QMU */
#define QMU_Q_ACTIVE            (1U << 15)
#define QMU_Q_RESUME            (1U << 1)
#define QMU_Q_START             (1U << 0)
#define QMU_Q_STOP              (1U << 2)
#define QMU_TX_DONE_INT(x)      (1U << (x))
#define QMU_RX_DONE_INT(x)      (1U << (16 + (x)))
#define QMU_TX_ZLP(x)           (1U << (x))
#define QMU_RX_COZ(x)           (1U << (16 + (x)))
#define QMU_TX_LEN_ERR(x)       (1U << (16 + (x)))
#define QMU_TX_CS_ERR(x)        (1U << (x))

#define GPD_HWO                 (1U << 0)
#define GPD_ZLP                 (1U << 6)
#define GPD_IOC                 (1U << 7)
#define GPD_OLD_ZLP             (1U << 29)

/* T-PHY */
/* mt6785-tphy falls back to generic-tphy-v2: U2PHY_COM is at +0x300. */
#define PHY_V2_COM              0x300
#define PHY_USBPHYACR0          (PHY_V2_COM + 0x000)
#define PHY_USBPHYACR1          (PHY_V2_COM + 0x004)
#define PHY_USBPHYACR5          (PHY_V2_COM + 0x014)
#define PHY_USBPHYACR6          (PHY_V2_COM + 0x018)
#define PHY_U2PHYACR4           (PHY_V2_COM + 0x020)
#define PHY_U2PHYDTM0           (PHY_V2_COM + 0x068)
#define PHY_U2PHYDTM1           (PHY_V2_COM + 0x06c)
#define PHY_DTM0_FORCE_UART     (1U << 26)
#define PHY_DTM0_FORCE_DATAIN   (1U << 23)
#define PHY_DTM0_FORCE_DM_PD    (1U << 21)
#define PHY_DTM0_FORCE_DP_PD    (1U << 20)
#define PHY_DTM0_FORCE_XCVRSEL  (1U << 19)
#define PHY_DTM0_FORCE_SUSPEND  (1U << 18)
#define PHY_DTM0_FORCE_TERMSEL  (1U << 17)
#define PHY_DTM0_DATAIN         (0xfU << 10)
#define PHY_DTM0_DM_PD          (1U << 7)
#define PHY_DTM0_DP_PD          (1U << 6)
#define PHY_DTM0_XCVRSEL        (3U << 4)
#define PHY_DTM0_TERMSEL        (1U << 2)
#define PHY_DTM1_FORCE_IDDIG    (1U << 9)
#define PHY_DTM1_RG_IDDIG       (1U << 1)
#define PHY_DTM1_VBUSVALID      (1U << 5)
#define PHY_DTM1_AVALID         (1U << 2)
#define PHY_DTM1_SESSEND        (1U << 4)

/* endpoints */
#define USB_EP0                 0
#define USB_EP_INT_IN           1
#define USB_EP_BULK_OUT         2
#define USB_EP_BULK_IN_NUM      3

#define CFG_TOTAL               67
#define DMA_SIZE                0x4000
#define GPD_COUNT               8
#define GPD_SIZE                16
#define GPD_STRIDE              64
#define TX_BUF_SIZE             1024
#define USB_EP0_MAX_PACKET      64
#define USB_FIFO_UNIT           512

struct qmu_gpd {
	uint32_t dw0_info;
	uint32_t next_gpd;
	uint32_t buffer;
	uint32_t dw3_info;
} __attribute__((packed));

struct usb_softc {
	volatile uint32_t *mac;
	volatile uint32_t *ippc;
	volatile uint32_t *phy;
	uint32_t mmio_posted;

	uint8_t *dma;
	uint64_t dma_pa;
	struct qmu_gpd *gpd;
	uint64_t gpd_pa;
	uint8_t *txbuf;
	uint64_t txbuf_pa;

	uint32_t hw_version;
	uint32_t epinfo;
	uint32_t gen2cp;
	uint32_t u3_ip;
	uint32_t configured;
	uint32_t dtr;
	uint32_t pending_dtr;
	uint32_t dtr_pending;
	uint32_t connected;
	uint32_t tx_busy;
	uint32_t tx_enq;
	uint32_t tx_ready;
	uint32_t ep0_state;
	uint32_t ep0_len;
	uint32_t ep0_sent;
	const uint8_t *ep0_ptr;
	uint8_t ep0_buf[256];
	uint8_t line_coding[7];
	uint32_t line_coding_valid;
	uint64_t log_pos;
	uint64_t log_file_pos;
	uint64_t raw_committed;
	uint64_t raw_write_pos;
	uint32_t raw_valid;
	uint32_t raw_header_loaded;
	vnode_t log_vp;
	uint32_t log_started;
	uint32_t ui_stage;
	uint32_t last_common;
	uint32_t last_link;
	uint32_t last_devconf;
	uint32_t lv1_status;
	uint32_t lv1_events;
	uint32_t setup_count;
	uint32_t device_desc_done;
	uint32_t config_desc_done;
	uint8_t last_setup[8];
	uint32_t last_rxcount;
	uint32_t tx_packets;
	uint32_t tx_errors;
	uint32_t tx_wait;
	uint32_t tx_diag;
	uint32_t tx_index;
	uint32_t ep0_wait;
	uint32_t ep0_zlp;
	uint32_t ep0_diag;
	uint32_t ep0_tx_armed;
	uint32_t ep0_status_wait;
	uint32_t ep0_status_done;
};

static struct usb_softc usb;
static boolean_t usb_started;
static LCK_GRP_DECLARE(usb_control_group, "pearl_usb_control");
static LCK_MTX_DECLARE(usb_control_lock, &usb_control_group);

/* standard/class requests */
#define USB_REQ_GET_STATUS        0
#define USB_REQ_CLEAR_FEATURE     1
#define USB_REQ_SET_FEATURE       3
#define USB_REQ_SET_ADDRESS       5
#define USB_REQ_GET_DESCRIPTOR    6
#define USB_REQ_SET_DESCRIPTOR    7
#define USB_REQ_GET_CONFIGURATION 8
#define USB_REQ_SET_CONFIGURATION 9
#define USB_REQ_GET_INTERFACE     10
#define USB_REQ_SET_INTERFACE     11

#define USB_DT_DEVICE             1
#define USB_DT_CONFIG             2
#define USB_DT_STRING             3
#define USB_DT_DEVICE_QUALIFIER   6
#define USB_DT_OTHER_SPEED_CONFIG 7
#define USB_DT_INTERFACE          4
#define USB_DT_ENDPOINT           5

#define USB_DIR_IN                0x80
#define USB_TYPE_MASK             0x60
#define USB_TYPE_STANDARD         0x00
#define USB_RECIP_MASK            0x1f
#define USB_RECIP_DEVICE          0
#define USB_RECIP_INTERFACE       1
#define USB_RECIP_ENDPOINT        2

/* EP0 states */
#define EP0_SETUP                 0
#define EP0_TX                    1
#define EP0_RX                    2
#define EP0_TX_END                3
#define EP0_STATUS                4

static inline uint32_t rd(volatile uint32_t *base, uint32_t off)
{
	uint32_t value = base[off >> 2];
	__asm__ volatile("dmb oshld" ::: "memory");
	return value;
}

/* Linux ioread32_rep()/iowrite32_rep() use raw accesses to the same FIFO
 * address. They do not interleave register reads, delays or readl()/writel()
 * barriers between FIFO words. Keep these separate from ordered MMIO. */
static inline uint32_t fifo_rd32(void)
{
	return usb.mac[U3D_FIFO0 >> 2];
}

static inline void fifo_wr32(uint32_t value)
{
	usb.mac[U3D_FIFO0 >> 2] = value;
}

static inline void wr(volatile uint32_t *base, uint32_t off, uint32_t value)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	base[off >> 2] = value;
}

static inline void wr16(volatile uint32_t *base, uint32_t off, uint16_t value)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint16_t *)((volatile uint8_t *)base + off) = value;
}

static inline void wr8(volatile uint32_t *base, uint32_t off, uint8_t value)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint8_t *)((volatile uint8_t *)base + off) = value;
}

static inline void usb_setbits(volatile uint32_t *base, uint32_t off, uint32_t bits)
{
	wr(base, off, rd(base, off) | bits);
}

static inline void usb_clrbits(volatile uint32_t *base, uint32_t off, uint32_t bits)
{
	wr(base, off, rd(base, off) & ~bits);
}

static void usb_cache_clean(const void *address, uint32_t len)
{
	/* This kernel uses the Apple coherent-I/O profile, where clean_dcache64
	 * is only a barrier. MTU3 QMU needs the bytes written back to PoC. */
	CleanPoC_DcacheRegion_Force((vm_offset_t)address, len);
}

/* ------------------------------------------------------------------ */
/* descriptors                                                         */

static const uint8_t usb_device_desc[18] = {
	18, USB_DT_DEVICE,
	0x00, 0x02,             /* USB 2.0 */
	0x00, 0x00, 0x00,       /* class/subclass/protocol: per-interface */
	USB_EP0_MAX_PACKET,      /* full/high-speed EP0, matching MTU3 */
	0x6b, 0x1d,             /* idVendor 0x1d6b */
	0x04, 0x01,             /* idProduct 0x0104 */
	0x00, 0x01,             /* bcdDevice */
	1, 2, 3,                /* strings */
	1,                      /* configurations */
};

static const uint8_t usb_config_desc[CFG_TOTAL] = {
	/* configuration */
	9, USB_DT_CONFIG, CFG_TOTAL & 0xff, CFG_TOTAL >> 8,
	2,                      /* interfaces */
	1,                      /* configuration value */
	0,                      /* iConfiguration */
	0x80, 0x32,             /* bus powered, 100 mA */

	/* CDC control interface 0 */
	9, USB_DT_INTERFACE, 0, 0, 1, 0x02, 0x02, 0x01, 0,
	/* CDC header functional */
	5, 0x24, 0x00, 0x10, 0x01,
	/* call management functional */
	5, 0x24, 0x01, 0x00, 0x01,
	/* ACM functional */
	4, 0x24, 0x02, 0x02,
	/* union functional */
	5, 0x24, 0x06, 0x00, 0x01,
	/* notification EP1 IN, interrupt, 16 bytes, 10 ms */
	7, USB_DT_ENDPOINT, 0x81, 0x03, 0x10, 0x00, 0x0a,

	/* CDC data interface 1 */
	9, USB_DT_INTERFACE, 1, 0, 2, 0x0a, 0x00, 0x00, 0,
	/* EP2 OUT, bulk, 64 */
	7, USB_DT_ENDPOINT, 0x02, 0x02, 0x40, 0x00, 0x00,
	/* EP3 IN, bulk, 64 */
	7, USB_DT_ENDPOINT, 0x83, 0x02, 0x40, 0x00, 0x00,
};

static const uint8_t usb_qualifier_desc[10] = {
	10, USB_DT_DEVICE_QUALIFIER,
	0x00, 0x02, 0x00, 0x00, 0x00, 0x40, 1, 0,
};

static uint8_t usb_string_buf[64];
static uint8_t usb_string_len;

static uint8_t *
usb_make_string(const char *s, uint8_t *out, uint8_t max)
{
	unsigned n = 0;
	while (s[n] && n < (unsigned)((max - 2) / 2)) {
		n++;
	}
	out[0] = (uint8_t)(2 + n * 2);
	out[1] = USB_DT_STRING;
	for (unsigned i = 0; i < n; i++) {
		out[2 + i * 2] = (uint8_t)s[i];
		out[3 + i * 2] = 0;
	}
	usb_string_len = out[0];
	return out;
}

static const uint8_t usb_lang_desc[4] = {4, USB_DT_STRING, 0x09, 0x04};

/* ------------------------------------------------------------------ */
/* GPD/endpoint helpers                                                */

static void
usb_ui_status(void)
{
	char b[112];

	if (!usb.mac)
		return;
	snprintf(b, sizeof(b),
	    "USB st=%u cfg=%u tx=%u q=%04x qi=%08x n=%u pa=%llx",
	    usb.ui_stage, usb.configured, usb.tx_ready,
	    rd(usb.mac, U3D_TXQCSR(USB_EP_BULK_IN_NUM)) & 0xffffU,
	    rd(usb.mac, U3D_QISAR0), usb.tx_packets,
	    (unsigned long long)usb.gpd_pa);
	yukino_ui_wifi(b);
}

/* TX GPD address extension bits.  The QMU only sees 32-bit buffer and
 * next_gpd fields; the upper address nibbles live in dw0_info (bits 27:24 and
 * 31:28 in the gen2/"EL" format, 19:16 and 23:20 in the old format).  A
 * 36-bit DMA address above 4 GiB is silently truncated without these. */
static uint32_t
usb_gpd_tx_ext(uint64_t buf_pa, uint64_t next_pa)
{
	uint32_t buf_hi = (uint32_t)((buf_pa >> 32) & 0xf);
	uint32_t next_hi = (uint32_t)((next_pa >> 32) & 0xf);

	if (usb.gen2cp)
		return (buf_hi << 24) | (next_hi << 28);
	return (buf_hi << 16) | (next_hi << 20);
}

static struct qmu_gpd *
usb_gpd_at(unsigned index)
{
	return (struct qmu_gpd *)((uint8_t *)usb.gpd + index * GPD_STRIDE);
}

/* Each hardware descriptor is still 16 bytes; its linked address uses an
 * isolated 64-byte cache line so cleaning the next SW-owned sentinel cannot
 * overwrite a neighbouring descriptor whose HWO was changed by the QMU. */
static void
usb_gpd_invalidate(unsigned index)
{
	uintptr_t line = (uintptr_t)usb_gpd_at(index);
	__asm__ volatile("dc ivac, %0\n\tdsb sy" :: "r"(line) : "memory");
}

static uint64_t
usb_tx_current(void)
{
	uint32_t low = rd(usb.mac, U3D_TXQCPR(USB_EP_BULK_IN_NUM));
	uint32_t high = rd(usb.mac, U3D_TXQHIAR(USB_EP_BULK_IN_NUM));
	return (uint64_t)low | ((uint64_t)((high >> 8) & 0xfU) << 32);
}

static void
usb_gpd_init_ring(void)
{
	bzero(usb.gpd, GPD_COUNT * GPD_STRIDE);
	for (unsigned i = 0; i < GPD_COUNT; i++) {
		uint64_t buf = usb.txbuf_pa + (uint64_t)i * TX_BUF_SIZE;
		uint64_t next = usb.gpd_pa +
		    (uint64_t)((i + 1) % GPD_COUNT) * GPD_STRIDE;
		struct qmu_gpd *g = usb_gpd_at(i);

		g->dw0_info = usb_gpd_tx_ext(buf, next);
		g->next_gpd = (uint32_t)next;
		g->buffer = (uint32_t)buf;
	}
	usb_cache_clean(usb.gpd, GPD_COUNT * GPD_STRIDE);
}

static void
usb_tx_resume(void)
{
	wr(usb.mac, U3D_TXQCSR(USB_EP_BULK_IN_NUM), QMU_Q_RESUME);
	if (!(rd(usb.mac, U3D_TXQCSR(USB_EP_BULK_IN_NUM)) & QMU_Q_ACTIVE))
		wr(usb.mac, U3D_TXQCSR(USB_EP_BULK_IN_NUM), QMU_Q_RESUME);
}

/* Called under usb_control_lock, before reusing the ring on reset/reconfigure.
 * Keep the ring unavailable if hardware did not acknowledge STOP. */
static int
usb_tx_stop(void)
{
	usb.configured = 0;
	usb.dtr = 0;
	usb.tx_ready = 0;
	if (rd(usb.mac, U3D_TXQCSR(USB_EP_BULK_IN_NUM)) & QMU_Q_ACTIVE) {
		wr(usb.mac, U3D_TXQCSR(USB_EP_BULK_IN_NUM), QMU_Q_STOP);
		usb_setbits(usb.mac, U3D_TX1CSR0 +
		    (USB_EP_BULK_IN_NUM - 1) * 0x10, TX_FLUSHFIFO);
		unsigned spin;
		for (spin = 0; spin < 1000; ++spin) {
			if (!(rd(usb.mac, U3D_TXQCSR(USB_EP_BULK_IN_NUM)) & QMU_Q_ACTIVE))
				break;
			delay(1);
		}
		if (spin == 1000) {
			printf("PEARL USB: QMU STOP timeout; ring remains unavailable\n");
			return -1;
		}
	}
	usb_setbits(usb.mac, U3D_TX1CSR0 +
	    (USB_EP_BULK_IN_NUM - 1) * 0x10, TX_FLUSHFIFO);
	wr(usb.mac, U3D_QISAR0, QMU_TX_DONE_INT(USB_EP_BULK_IN_NUM));
	usb.tx_busy = 0;
	usb.tx_enq = 0;
	usb.tx_index = 0;
	usb.tx_wait = 0;
	return 0;
}

static int
usb_tx_start(void)
{
	if (rd(usb.mac, U3D_TXQCSR(USB_EP_BULK_IN_NUM)) & QMU_Q_ACTIVE)
		return -1;
	usb_gpd_init_ring();
	wr(usb.mac, U3D_TXQSAR(USB_EP_BULK_IN_NUM), (uint32_t)usb.gpd_pa);
	uint32_t high = rd(usb.mac, U3D_TXQHIAR(USB_EP_BULK_IN_NUM));
	high = (high & ~0xfU) | (uint32_t)((usb.gpd_pa >> 32) & 0xfU);
	wr(usb.mac, U3D_TXQHIAR(USB_EP_BULK_IN_NUM), high);
	usb_setbits(usb.mac, U3D_QCR1, QMU_TX_ZLP(USB_EP_BULK_IN_NUM));
	wr(usb.mac, U3D_QISAR0, QMU_TX_DONE_INT(USB_EP_BULK_IN_NUM));
	wr(usb.mac, U3D_QIESR0, QMU_TX_DONE_INT(USB_EP_BULK_IN_NUM));
	wr(usb.mac, U3D_TQERRIESR0, QMU_TX_LEN_ERR(USB_EP_BULK_IN_NUM) |
	    QMU_TX_CS_ERR(USB_EP_BULK_IN_NUM));
	wr(usb.mac, U3D_TXQCSR(USB_EP_BULK_IN_NUM), QMU_Q_START);
	usb.tx_enq = 0;
	usb.tx_busy = 0;
	usb.tx_index = 0;
	usb.tx_packets = 0;
	usb.tx_errors = 0;
	usb.tx_wait = 0;
	usb.tx_diag = 0;
	usb.tx_ready = 1;
	printf("PEARL USB: tx start gpd=%llx buf=%llx stride=%u q=%04x\n",
	    (unsigned long long)usb.gpd_pa, (unsigned long long)usb.txbuf_pa,
	    GPD_STRIDE, rd(usb.mac, U3D_TXQCSR(USB_EP_BULK_IN_NUM)) & 0xffffU);
	return 0;
}

void
pearl_usb_status_line(char *out, unsigned size)
{
	if (!out || !size)
		return;
	if (!usb_started) {
		snprintf(out, size, "USB probe not called");
		return;
	}
	if (!usb.mac) {
		snprintf(out, size, "USB map not ready");
		return;
	}
	snprintf(out, size,
	    "USB st=%u cfg=%u tx=%u q=%04x qi=%08x n=%u e=%u pa=%llx",
	    usb.ui_stage, usb.configured, usb.tx_ready,
	    rd(usb.mac, U3D_TXQCSR(USB_EP_BULK_IN_NUM)) & 0xffffU,
	    rd(usb.mac, U3D_QISAR0), usb.tx_packets, usb.tx_errors,
	    (unsigned long long)usb.gpd_pa);
}

static int
usb_ep_config(unsigned epnum, int in, unsigned type, unsigned maxp,
    unsigned interval, unsigned fifo, unsigned segsz, unsigned slot)
{
	uint32_t csr0, csr1, csr2;
	unsigned idx = epnum - 1;

	if (in) {
		csr0 = TX_TXMAXPKTSZ(maxp) | TX_DMAREQEN;
		csr1 = TX_TYPE(type) | TX_SLOT(slot) | TX_MAX_PKT_OG(0);
		csr2 = TX_FIFOADDR(fifo >> 4) | TX_FIFOSEGSIZE(segsz);
		if (type == TYPE_INT)
			csr2 |= TX_BINTERVAL(interval);
		wr(usb.mac, U3D_TX1CSR0 + idx * 0x10, csr0);
		wr(usb.mac, U3D_TX1CSR1 + idx * 0x10, csr1);
		wr(usb.mac, U3D_TX1CSR2 + idx * 0x10, csr2);
	} else {
		csr0 = RX_RXMAXPKTSZ(maxp) | RX_DMAREQEN;
		csr1 = RX_TYPE(type) | RX_SLOT(slot) | RX_MAX_PKT_OG(0);
		csr2 = RX_FIFOADDR(fifo >> 4) | RX_FIFOSEGSIZE(segsz);
		wr(usb.mac, U3D_RX1CSR0 + idx * 0x10, csr0);
		wr(usb.mac, U3D_RX1CSR1 + idx * 0x10, csr1);
		wr(usb.mac, U3D_RX1CSR2 + idx * 0x10, csr2);
	}
	return 0;
}

struct usb_fifo_layout {
	uint32_t interrupt_in;
	uint32_t bulk_in;
	uint32_t bulk_out;
};

/* MTU3 reserves slot+1 segments, and has independent EP0/TX/RX memories
 * when the device IP is USB3-capable, even if this connection uses USB2. */
static int
usb_fifo_layout(uint32_t tx_bytes, uint32_t rx_bytes, int separate,
    struct usb_fifo_layout *layout)
{
	uint32_t tx_units = tx_bytes / USB_FIFO_UNIT;
	uint32_t rx_units = rx_bytes / USB_FIFO_UNIT;
	uint32_t tx_base = 0, rx_base = 0;
	if (!separate) {
		tx_units >>= 1;
		rx_units = tx_units;
		tx_base = USB_EP0_MAX_PACKET;
		rx_base = tx_base + tx_units * USB_FIFO_UNIT;
	}
	/* Interrupt slot=0 consumes one segment; bulk slot=1 consumes two. */
	if (!layout || tx_units < 3 || rx_units < 2 ||
	    tx_bytes > 0x20000U || rx_bytes > 0x20000U)
		return -1;
	layout->interrupt_in = tx_base;
	layout->bulk_in = tx_base + USB_FIFO_UNIT;
	layout->bulk_out = rx_base;
	return 0;
}

static int
usb_ep_configure_all(void)
{
	struct usb_fifo_layout layout;
	if (usb_fifo_layout(rd(usb.mac, U3D_CAP_EPNTXFFSZ),
	    rd(usb.mac, U3D_CAP_EPNRXFFSZ), usb.u3_ip, &layout)) {
		printf("PEARL USB: insufficient endpoint FIFO capacity\n");
		return -1;
	}
	if (usb_tx_stop())
		return -1;
	usb_ep_config(USB_EP_INT_IN, 1, TYPE_INT, 16, 10,
	    layout.interrupt_in, 9, 0);
	usb_ep_config(USB_EP_BULK_OUT, 0, TYPE_BULK, 64, 0,
	    layout.bulk_out, 9, 1);
	usb_ep_config(USB_EP_BULK_IN_NUM, 1, TYPE_BULK, 64, 0,
	    layout.bulk_in, 9, 1);
	if (usb_tx_start())
		return -1;
	printf("PEARL USB: FIFO separate=%u int=%x/512 in=%x/1024 out=%x/1024\n",
	    usb.u3_ip, layout.interrupt_in, layout.bulk_in, layout.bulk_out);
	/* EP1 has no notification pending; EP2 stays NAKing without an RX GPD. */
	usb.configured = 1;
	return 0;
}

/* ------------------------------------------------------------------ */
/* EP0                                                                 */

static void
usb_ep0_fifo_write(const uint8_t *src, unsigned len)
{
	unsigned i = 0;

	while (i + 4 <= len) {
		uint32_t w = (uint32_t)src[i] | ((uint32_t)src[i + 1] << 8) |
		    ((uint32_t)src[i + 2] << 16) | ((uint32_t)src[i + 3] << 24);
		fifo_wr32(w);
		i += 4;
	}
	/* The hardware derives the packet length from the access width, so the
	 * tail must use exact-width writes or EP0 sends 4 bytes for a 2-byte
	 * tail and the host rejects the control transfer. */
	if (len - i >= 2) {
		wr16(usb.mac, U3D_FIFO0,
		    (uint16_t)(src[i] | (src[i + 1] << 8)));
		i += 2;
	}
	if (i < len)
		wr8(usb.mac, U3D_FIFO0, src[i]);
}

static void
usb_ep0_fifo_read(uint8_t *dst, unsigned len)
{
	unsigned i = 0;

	while (i + 4 <= len) {
		uint32_t w = fifo_rd32();
		dst[i] = (uint8_t)w;
		dst[i + 1] = (uint8_t)(w >> 8);
		dst[i + 2] = (uint8_t)(w >> 16);
		dst[i + 3] = (uint8_t)(w >> 24);
		i += 4;
	}
	if (i < len) {
		uint32_t w = rd(usb.mac, U3D_FIFO0);
		for (unsigned j = 0; i + j < len; j++)
			dst[i + j] = (uint8_t)(w >> (8 * j));
	}
}


static void usb_ep0_poll_tx(void);

static void
usb_ep0_abort(void)
{
	usb.ep0_state = EP0_SETUP;
	usb.ep0_len = 0;
	usb.ep0_sent = 0;
	usb.ep0_ptr = NULL;
	usb.ep0_wait = 0;
	usb.ep0_zlp = 0;
	usb.ep0_tx_armed = 0;
	usb.dtr_pending = 0;
}

/* Capture control-register state without consuming FIFO data or clearing an
 * interrupt. The per-boot budget survives bus resets so host retry loops
 * cannot flood the console. Avoid LV1ISR here: the controller marks it RU. */
static void
usb_ep0_snapshot(const char *phase)
{
	if (usb.ep0_diag >= USB_EP0_DIAG_LIMIT)
		return;
	usb.ep0_diag++;
	uint32_t csr = rd(usb.mac, U3D_EP0CSR);
	uint32_t ep = rd(usb.mac, U3D_EPISR);
	uint32_t ie = rd(usb.mac, U3D_EPIER);
	uint32_t lv1ie = rd(usb.mac, U3D_LV1IER);
	uint32_t commonie = rd(usb.mac, U3D_COMMON_USB_INTR_ENABLE);
	uint32_t linkie = rd(usb.mac, U3D_DEV_LINK_INTR_ENABLE);
	uint32_t conf = rd(usb.mac, U3D_DEVICE_CONF);
	printf("PEARL USB: EP0 snapshot %s state=%u wait=%u csr=%08x ep=%08x ie=%08x lv1ie=%08x commonie=%08x linkie=%08x conf=%08x lv1=%08x/%08x\n",
	    phase, usb.ep0_state, usb.ep0_wait, csr, ep, ie,
	    lv1ie, commonie, linkie, conf, usb.lv1_status, usb.lv1_events);
}

static void
usb_ep0_send(const uint8_t *data, unsigned len, unsigned wlength)
{
	if (!data)
		len = 0;
	if (len > wlength)
		len = wlength;
	usb.ep0_ptr = data;
	usb.ep0_len = len;
	usb.ep0_sent = 0;
	usb.ep0_state = EP0_TX;
	usb.ep0_wait = 0;
	usb.ep0_zlp = len < wlength && len % USB_EP0_MAX_PACKET == 0;
	if (usb.setup_count <= 12)
		printf("PEARL USB: EP0 send len=%u wl=%u\n", len, wlength);

	/* Queue the first packet immediately, as mainline ep0_queue() does. */
	usb_ep0_poll_tx();
}

static void
usb_ep0_stall(uint32_t pktrdy)
{
	uint32_t csr = rd(usb.mac, U3D_EP0CSR) & EP0_W1C_BITS;
	wr(usb.mac, U3D_EP0CSR,
	    csr | EP0_SENDSTALL | pktrdy);
	usb_ep0_abort();
}

static void
usb_ep0_start_status(uint32_t csr)
{
	usb.ep0_wait = 0;
	usb.ep0_state = EP0_STATUS;
	wr(usb.mac, U3D_EP0CSR, csr | EP0_DATAEND);
}

static void
usb_ep0_status(void)
{
	uint32_t csr = rd(usb.mac, U3D_EP0CSR) & EP0_W1C_BITS;
	/* MTU3 generates the no-data status packet when SETUP is acknowledged
	 * with DATAEND. Track the pending phase through the next poll. */
	usb_ep0_start_status(csr | EP0_SETUPPKTRDY);
}

static void
usb_get_descriptor(uint16_t wvalue, uint16_t wlength)
{
	unsigned type = (wvalue >> 8) & 0xff;
	unsigned index = wvalue & 0xff;
	const uint8_t *data = NULL;
	unsigned len = 0;

	switch (type) {
	case USB_DT_DEVICE:
		data = usb_device_desc;
		len = sizeof(usb_device_desc);
		break;
	case USB_DT_CONFIG:
		data = usb_config_desc;
		len = sizeof(usb_config_desc);
		break;
	case USB_DT_DEVICE_QUALIFIER:
		data = usb_qualifier_desc;
		len = sizeof(usb_qualifier_desc);
		break;
	case USB_DT_OTHER_SPEED_CONFIG:
		data = usb_config_desc;
		len = sizeof(usb_config_desc);
		break;
	case USB_DT_STRING:
		if (index == 0) {
			data = usb_lang_desc;
			len = sizeof(usb_lang_desc);
		} else if (index == 1) {
			data = usb_make_string("MediaTek", usb_string_buf,
			    sizeof(usb_string_buf));
			len = usb_string_len;
		} else if (index == 2) {
			data = usb_make_string("Pearl XNU Serial", usb_string_buf,
			    sizeof(usb_string_buf));
			len = usb_string_len;
		} else if (index == 3) {
			data = usb_make_string("0001", usb_string_buf,
			    sizeof(usb_string_buf));
			len = usb_string_len;
		}
		break;
	default:
		break;
	}

	if (!data) {
		usb_ep0_stall(0);
		return;
	}
	usb_ep0_send(data, len, wlength);
}

static void
usb_handle_setup(const uint8_t *s)
{
	uint8_t bmRequestType = s[0];
	uint8_t bRequest = s[1];
	uint16_t wValue = (uint16_t)(s[2] | (s[3] << 8));
	uint16_t wIndex = (uint16_t)(s[4] | (s[5] << 8));
	uint16_t wLength = (uint16_t)(s[6] | (s[7] << 8));
	uint32_t csr = rd(usb.mac, U3D_EP0CSR) & EP0_W1C_BITS;

	/* Read the complete SETUP once, then select its data direction. Never
	 * infer missing wIndex/wLength from the first word of a damaged packet. */
	if (wLength) {
		uint32_t direction = (bmRequestType & USB_DIR_IN) ? EP0_DPHTX : 0;
		wr(usb.mac, U3D_EP0CSR,
		    (csr & ~EP0_DPHTX) | EP0_SETUPPKTRDY | direction);
	}

	if ((bmRequestType & USB_TYPE_MASK) == USB_TYPE_STANDARD) {
		switch (bRequest) {
		case USB_REQ_GET_DESCRIPTOR:
			if (!wLength)
				usb_ep0_status();
			else
				usb_get_descriptor(wValue, wLength);
			return;
		case USB_REQ_SET_ADDRESS: {
			if (bmRequestType != 0 || wIndex || wLength || wValue > 127) {
				usb_ep0_stall(wLength ? 0 : EP0_SETUPPKTRDY);
				return;
			}
			uint32_t conf = rd(usb.mac, U3D_DEVICE_CONF);
			conf &= ~(0x7fU << 24);
			conf |= ((uint32_t)(wValue & 0x7f) << 24);
			wr(usb.mac, U3D_DEVICE_CONF, conf);
			usb_ep0_status();
			usb_ep0_snapshot("set-address-status");
			return;
		}
		case USB_REQ_SET_CONFIGURATION:
			if (bmRequestType != 0 || wIndex || wLength || wValue > 1) {
				usb_ep0_stall(wLength ? 0 : EP0_SETUPPKTRDY);
				return;
			}
			if ((wValue == 1 && usb_ep_configure_all()) ||
			    (wValue == 0 && usb_tx_stop())) {
				usb_ep0_stall(EP0_SETUPPKTRDY);
				return;
			}
			usb_ep0_status();
			return;
		case USB_REQ_GET_CONFIGURATION: {
			static const uint8_t configuration[2] = {0, 1};
			usb_ep0_send(&configuration[!!usb.configured], 1, wLength);
			return;
		}
		case USB_REQ_GET_STATUS: {
			static const uint8_t zero[2] = {0, 0};
			usb_ep0_send(zero, 2, wLength);
			return;
		}
		case USB_REQ_SET_FEATURE:
		case USB_REQ_CLEAR_FEATURE:
			usb_ep0_status();
			return;
		case USB_REQ_SET_INTERFACE:
			usb_ep0_status();
			return;
		case USB_REQ_GET_INTERFACE: {
			static const uint8_t zero = 0;
			usb_ep0_send(&zero, 1, wLength);
			return;
		}
		default:
			break;
		}
	}

	/* CDC ACM class requests on interface 0 */
	if ((bmRequestType & USB_TYPE_MASK) == 0x20 &&
	    (bmRequestType & USB_RECIP_MASK) == USB_RECIP_INTERFACE) {
		switch (bRequest) {
		case 0x20: /* SET_LINE_CODING */
			if (bmRequestType != 0x21 || wIndex || wValue || wLength != 7) {
				usb_ep0_stall(wLength ? 0 : EP0_SETUPPKTRDY);
				return;
			}
			usb.ep0_state = EP0_RX;
			usb.ep0_len = (wLength < sizeof(usb.ep0_buf)) ?
			    wLength : sizeof(usb.ep0_buf);
			usb.ep0_sent = 0;
			return;
		case 0x21: { /* GET_LINE_CODING */
			static const uint8_t lc[7] = {0x80, 0x25, 0, 0, 0, 0, 8};
			if (bmRequestType != 0xa1 || wIndex || wValue || !wLength) {
				usb_ep0_stall(wLength ? 0 : EP0_SETUPPKTRDY);
				return;
			}
			usb_ep0_send(usb.line_coding_valid ? usb.line_coding : lc,
			    sizeof(lc), wLength);
			return;
		}
		case 0x22: /* SET_CONTROL_LINE_STATE */
		case 0x23: /* SEND_BREAK */
			if (bmRequestType != 0x21 || wIndex || wLength) {
				usb_ep0_stall(wLength ? 0 : EP0_SETUPPKTRDY);
				return;
			}
			if (bRequest == 0x22) {
				usb.pending_dtr = wValue & 1U;
				usb.dtr_pending = 1;
			}
			usb_ep0_status();
			return;
		default:
			break;
		}
	}

	(void)wIndex;
	usb_ep0_stall(wLength ? 0 : EP0_SETUPPKTRDY);
}

static void
usb_ep0_poll_tx(void)
{
	uint32_t csr;
	unsigned n;

	if (usb.ep0_state != EP0_TX)
		return;
	csr = rd(usb.mac, U3D_EP0CSR);
	if (csr & (EP0_TXPKTRDY | EP0_FIFOFULL))
		return;
	n = usb.ep0_len - usb.ep0_sent;
	if (n > USB_EP0_MAX_PACKET)
		n = USB_EP0_MAX_PACKET;
	if (n)
		usb_ep0_fifo_write(usb.ep0_ptr + usb.ep0_sent, n);
	usb.ep0_sent += n;
	usb.ep0_wait = 0;
	if (n < USB_EP0_MAX_PACKET ||
	    (usb.ep0_sent == usb.ep0_len && !usb.ep0_zlp))
		usb.ep0_state = EP0_TX_END;

	/* TX_END is a separate phase: DATAEND belongs to the event after the
	 * final packet was consumed, not the event that queued that packet. */
	csr = rd(usb.mac, U3D_EP0CSR) & EP0_W1C_BITS;
	wr(usb.mac, U3D_EP0CSR, csr | EP0_TXPKTRDY);
	/* A latched FIFO bit proves the BMU took the packet.  TX_END may then
	 * use the drained state when EP0ISR never becomes visible to this
	 * poll loop (0 EP0ISR in every capture, see specs/usb). */
	usb.ep0_tx_armed = !!(rd(usb.mac, U3D_EP0CSR) & EP0_FIFOFULL);
	usb_ep0_snapshot("tx-doorbell");
	if (usb.setup_count <= 12)
		printf("PEARL USB: EP0 TX n=%u sent=%u state=%u csr=%08x\n",
		    n, usb.ep0_sent, usb.ep0_state, csr);
}

static void
usb_ep0_poll_rx(void)
{
	uint32_t csr = rd(usb.mac, U3D_EP0CSR);

	if (usb.ep0_state != EP0_RX || !(csr & EP0_RXPKTRDY))
		return;
	uint32_t count = rd(usb.mac, U3D_RXCOUNT0);
	if (count > usb.ep0_len - usb.ep0_sent)
		count = usb.ep0_len - usb.ep0_sent;
	usb_ep0_fifo_read(usb.ep0_buf + usb.ep0_sent, count);
	usb.ep0_sent += count;

	csr &= EP0_W1C_BITS & ~EP0_DPHTX;
	csr |= EP0_RXPKTRDY;
	if (count < USB_EP0_MAX_PACKET || usb.ep0_sent >= usb.ep0_len) {
		if (usb.ep0_sent >= 7) {
			for (unsigned i = 0; i < 7; i++)
				usb.line_coding[i] = usb.ep0_buf[i];
			usb.line_coding_valid = 1;
		}
		usb_ep0_start_status(csr);
		return;
	}
	wr(usb.mac, U3D_EP0CSR, csr);
}

static void
usb_ep0_complete_status(uint32_t csr)
{
	if (usb.dtr_pending) {
		usb.dtr = usb.pending_dtr;
		printf("PEARL USB: CDC DTR=%u\n", usb.dtr);
	}
	if (usb.ep0_status_done++ < 4)
		printf("PEARL USB: status complete csr=%08x\n", csr);
	usb_ep0_abort();
}

static void
usb_ep0_poll(void)
{
	uint32_t events = rd(usb.mac, U3D_EPISR) & rd(usb.mac, U3D_EPIER);
	events &= EP0ISR | SETUPENDISR;
	if (events)
		wr(usb.mac, U3D_EPISR, events);
	uint32_t csr = rd(usb.mac, U3D_EP0CSR);
	if (usb.ep0_state == EP0_STATUS && !(events & SETUPENDISR) &&
	    !(csr & (EP0_DATAEND | EP0_SENTSTALL)))
		usb_ep0_complete_status(csr);

	/* A new SETUP terminates the previous transfer even when the polling
	 * thread still had an IN/OUT phase pending. Mainline uses SETUPENDISR. */
	if ((events & SETUPENDISR) ||
	    ((csr & EP0_SETUPPKTRDY) && usb.ep0_state != EP0_SETUP))
		usb_ep0_abort();
	if (csr & EP0_SENTSTALL) {
		uint32_t c = csr & EP0_W1C_BITS;
		c = (c & ~EP0_SENDSTALL) | EP0_SENTSTALL;
		wr(usb.mac, U3D_EP0CSR, c);
		usb_ep0_abort();
		csr = rd(usb.mac, U3D_EP0CSR);
	}

	int drained = usb.ep0_tx_armed && !(csr & (EP0_TXPKTRDY | EP0_FIFOFULL));
	if (usb.ep0_state == EP0_TX) {
		if ((events & EP0ISR) || drained)
			usb_ep0_poll_tx();
		return;
	}
	if (usb.ep0_state == EP0_TX_END) {
		/* EP0ISR is not retained for this polled consumer (a SETUP can
		 * arrive with EPISR=0 while the BMU is pending).  Accept either
		 * the latched event or the state the event leaves behind: the
		 * BMU clears TXPKTRDY/FIFOFULL only after the packet left the
		 * FIFO.  A bus reset or a new SETUP aborts first. */
		if (!(events & EP0ISR) && !drained) {
			unsigned wait = ++usb.ep0_wait;
			if (wait == 2 || wait == 10)
				usb_ep0_snapshot("tx-end-no-irq");
			return;
		}
		/* Mainline handles TX_END directly on the completion event. Do not
		 * ACK that event and then wait for a second one because a status-bit
		 * read still looks busy; that would strand the control transfer. */
		usb_ep0_start_status(csr & EP0_W1C_BITS & ~EP0_TXPKTRDY);
		if (!(events & EP0ISR) && usb.ep0_diag < USB_EP0_DIAG_LIMIT)
			printf("PEARL USB: EP0 IN done by drain csr=%08x\n", csr);
		if (usb.setup_count <= 12)
			printf("PEARL USB: EP0 IN done sent=%u csr=%08x\n",
			    usb.ep0_sent, csr);
		return;
	}
	if (usb.ep0_state == EP0_STATUS) {
		if (++usb.ep0_wait == 16 && usb.ep0_status_wait++ < 4)
			usb_ep0_snapshot("status-pending");
		return;
	}
	if (usb.ep0_state == EP0_RX) {
		usb_ep0_poll_rx();
		return;
	}

	if (csr & EP0_SETUPPKTRDY) {
		uint8_t setup[8];
		unsigned count = rd(usb.mac, U3D_RXCOUNT0);
		usb.last_rxcount = count;
		if (count != sizeof(setup)) {
			if (usb.setup_count < 16)
				printf("PEARL USB: invalid SETUP count=%u csr=%08x\n", count, csr);
			return;
		}
		usb_ep0_fifo_read(setup, sizeof(setup));
		memcpy(usb.last_setup, setup, sizeof(setup));
		usb_ep0_abort();
		usb_handle_setup(setup);
		/* Print only after the reply is armed: printf may block on the
		 * console and must not delay the SETUP acknowledgement. */
		if (usb.setup_count++ < 16)
			printf("PEARL USB: setup %02x.%02x v=%04x i=%04x l=%04x raw=%02x%02x%02x%02x%02x%02x%02x%02x irq=%08x\n",
			    setup[0], setup[1],
			    (uint32_t)setup[2] | ((uint32_t)setup[3] << 8),
			    (uint32_t)setup[4] | ((uint32_t)setup[5] << 8),
			    (uint32_t)setup[6] | ((uint32_t)setup[7] << 8),
			    setup[0], setup[1], setup[2], setup[3],
			    setup[4], setup[5], setup[6], setup[7], events);
	}
}

/* ------------------------------------------------------------------ */
/* bulk IN log stream                                                  */

static void
usb_tx_poll(void)
{
	uint32_t status, err;

	if (!usb.tx_ready)
		return;
	status = rd(usb.mac, U3D_QISAR0) & QMU_TX_DONE_INT(USB_EP_BULK_IN_NUM);
	if (status)
		wr(usb.mac, U3D_QISAR0, status);

	err = rd(usb.mac, U3D_TQERRIR0) &
	    (QMU_TX_LEN_ERR(USB_EP_BULK_IN_NUM) | QMU_TX_CS_ERR(USB_EP_BULK_IN_NUM));
	if (err) {
		wr(usb.mac, U3D_TQERRIR0, err);
		if (!usb.tx_errors)
			printf("PEARL USB: tx err=%08x q=%04x cpr=%llx\n",
			    err, rd(usb.mac, U3D_TXQCSR(USB_EP_BULK_IN_NUM)),
			    (unsigned long long)usb_tx_current());
		usb.tx_errors++;
	}
	if (!usb.tx_busy)
		return;

	uint64_t current = usb_tx_current();
	uint64_t next = usb.gpd_pa +
	    (uint64_t)((usb.tx_index + 1) % GPD_COUNT) * GPD_STRIDE;
	usb_gpd_invalidate(usb.tx_index);
	uint32_t info = ((volatile struct qmu_gpd *)usb_gpd_at(usb.tx_index))->dw0_info;
	/* IRQ may be coalesced or stale: only retire this transfer after both
	 * descriptor ownership and the hardware current pointer have advanced. */
	if (!(info & GPD_HWO) && current == next) {
		usb.tx_busy = 0;
		usb.tx_packets++;
		usb.tx_wait = 0;
		return;
	}
	if (++usb.tx_wait == 3 && usb.tx_diag < 2) {
		usb.tx_diag++;
		printf("PEARL USB: tx busy q=%04x cpr=%llx hwo=%u qi=%08x err=%08x\n",
		    rd(usb.mac, U3D_TXQCSR(USB_EP_BULK_IN_NUM)) & 0xffffU,
		    (unsigned long long)current, !!(info & GPD_HWO), status, err);
	}
	if (usb.tx_wait == 6 && usb.tx_diag < 2) {
		usb.tx_diag++;
		/* Mainline retries RESUME; START would rewind to the initial GPD. */
		usb_tx_resume();
	}
}

static int
usb_tx_queue(const uint8_t *data, unsigned len)
{
	uint32_t idx;
	uint64_t pa;
	struct qmu_gpd *g;

	if (!usb.tx_ready || usb.tx_busy || !data || !len)
		return 0;
	if (len > TX_BUF_SIZE)
		len = TX_BUF_SIZE;

	idx = usb.tx_enq;
	g = usb_gpd_at(idx);
	pa = usb.txbuf_pa + (uint64_t)idx * TX_BUF_SIZE;
	uint8_t *buffer = usb.txbuf + idx * TX_BUF_SIZE;
	memcpy(buffer, data, len);
	usb_cache_clean(buffer, len);

	unsigned next_index = (idx + 1) % GPD_COUNT;
	uint64_t next = usb.gpd_pa + (uint64_t)next_index * GPD_STRIDE;
	struct qmu_gpd *sentinel = usb_gpd_at(next_index);
	sentinel->dw0_info &= ~GPD_HWO;
	usb_cache_clean(sentinel, GPD_STRIDE);
	g->dw0_info = usb_gpd_tx_ext(pa, next);
	g->next_gpd = (uint32_t)next;
	g->buffer = (uint32_t)pa;
	g->dw3_info = len;
	/* A complete log chunk ending on a full USB packet needs a ZLP so a
	 * larger host receive request can complete without waiting for new logs. */
	if (len % 64 == 0) {
		if (usb.gen2cp)
			g->dw0_info |= GPD_ZLP;
		else
			g->dw3_info |= GPD_OLD_ZLP;
	}
	usb_cache_clean(g, GPD_STRIDE);
	__asm__ volatile("dmb sy" ::: "memory");
	g->dw0_info |= GPD_HWO | GPD_IOC;
	usb_cache_clean(g, GPD_STRIDE);

	usb.tx_index = idx;
	usb.tx_enq = next_index;
	usb.tx_busy = 1;
	usb.tx_wait = 0;
	usb_tx_resume();
	if (usb.tx_packets == 0 && usb.tx_errors == 0)
		printf("PEARL USB: tx0 gpd=%llx buf=%llx len=%u q=%04x cpr=%llx\n",
		    (unsigned long long)usb.gpd_pa, (unsigned long long)pa, len,
		    rd(usb.mac, U3D_TXQCSR(USB_EP_BULK_IN_NUM)) & 0xffffU,
		    (unsigned long long)usb_tx_current());
	return 1;
}

/* Serialize periodic logging and explicit diagnostic checkpoints. A Wi-Fi
 * checkpoint writes the raw console ring only, without waiting for the
 * /var/log vnode or a USB connection. No caller holds a VFS/hardware lock. */
static LCK_GRP_DECLARE(usb_raw_log_group, "pearl-raw-log");
static LCK_MTX_DECLARE(usb_raw_log_lock, &usb_raw_log_group);
int pearl_usb_log_checkpoint(void);
int pearl_usb_log_checkpoint_line(const char *);
static int
usb_log_raw_sync_locked(void)
{
	char chunk[4096];
	unsigned char header[4096];
	uint64_t capacity = 0;
	uint64_t base;
	uint64_t committed;
	uint64_t pos, write_start;
	struct usb_raw_log_header h;

	committed = __atomic_load_n(&usb_console_committed, __ATOMIC_ACQUIRE);
	if (yukino_storage_capacity(&capacity) ||
	    capacity < USB_RAW_LOG_AREA)
		return -1;
	base = capacity - USB_RAW_LOG_AREA;
	if (!usb.raw_header_loaded) {
		bzero(&h, sizeof(h));
		if (yukino_storage_raw_read(base, &h, sizeof(h)) == 0 &&
		    !memcmp(h.magic, USB_RAW_LOG_MAGIC, 8) &&
		    h.version == 1 && h.size == USB_RAW_TEXT_SIZE) {
			usb.raw_write_pos = h.write_pos % USB_RAW_TEXT_SIZE;
		} else {
			usb.raw_write_pos = 0;
		}
		usb.raw_header_loaded = 1;
	}
	if (usb.raw_valid && usb.raw_committed == committed)
		return 0;

	/* Consume only the current boot's console ring, appending into the
	 * persistent 200 MiB circular area.  If the memory ring wrapped, keep
	 * the last ring-sized portion. */
	write_start = usb.raw_write_pos;
	pos = usb.raw_committed;
	if (pos > committed)
		pos = 0;
	if (committed - pos > USB_CONSOLE_RING_SIZE)
		pos = committed - USB_CONSOLE_RING_SIZE;
	while (pos < committed) {
		uint32_t off = (uint32_t)(usb.raw_write_pos % USB_RAW_TEXT_SIZE);
		uint32_t n = (uint32_t)(committed - pos);
		if (n > sizeof(chunk))
			n = sizeof(chunk);
		if (n > USB_RAW_TEXT_SIZE - off)
			n = USB_RAW_TEXT_SIZE - off;
		for (uint32_t i = 0; i < n; ++i)
			chunk[i] = usb_console_ring[(pos + i) % USB_CONSOLE_RING_SIZE];
		if (yukino_storage_raw_write(base + 0x1000 + off, chunk, n)) {
			usb.raw_write_pos = write_start;
			return -1;
		}
		usb.raw_write_pos += n;
		pos += n;
	}

	bzero(&h, sizeof(h));
	memcpy(h.magic, USB_RAW_LOG_MAGIC, 8);
	h.version = 1;
	h.size = USB_RAW_TEXT_SIZE;
	h.committed = committed;
	h.write_pos = usb.raw_write_pos % USB_RAW_TEXT_SIZE;
	bzero(header, sizeof(header));
	memcpy(header, &h, sizeof(h));
	if (yukino_storage_raw_write(base, header, sizeof(header)) != 0) {
		usb.raw_write_pos = write_start;
		return -1;
	}
	usb.raw_committed = committed;
	usb.raw_valid = 1;
	return 0;
}
int
pearl_usb_log_checkpoint(void)
{
    int result;
    lck_mtx_lock(&usb_raw_log_lock);
    result = usb_log_raw_sync_locked();
    lck_mtx_unlock(&usb_raw_log_lock);
    return result;
}

int
pearl_usb_log_checkpoint_line(const char *line)
{
    unsigned n=0;
    if(!line)return 0;
    while(n<256 && line[n])++n;
    if(!n || n==256)return 0;
    /* Diagnostic mirror only.  The synchronous UFS raw-log flush is not safe
     * from the Wi-Fi probe: it can stall behind storage I/O and the last
     * screen checkpoint is then mistaken for a probe hang.  The console ring
     * already carries this line for the normal periodic raw-log sync. */
    pearl_usb_console_write(line,(int)n);
    return 0;
}

static void
usb_log_raw_sync(void)
{
    (void)pearl_usb_log_checkpoint();
}

static void
usb_log_file_open(void)
{
	static const char *paths[] = {
		"/private/var/logs/yukino-boot.log",
		"/Library/Logs/yukino-boot.log",
	};
	vfs_context_t ctx = vfs_context_current();

	for (unsigned i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
		vnode_t vp = NULL;
		errno_t error = vnode_open(paths[i], O_WRONLY | O_APPEND | O_CREAT,
		    0644, 0, &vp, ctx);
		if (error == 0 && vp) {
			usb.log_vp = vp;
			printf("PEARL USB: persistent console log at %s\n", paths[i]);
			return;
		}
	}
	printf("PEARL USB: persistent console log open failed\n");
}

static void
usb_log_file_write(const char *data, uint32_t len)
{
	uio_t uio;
	vfs_context_t ctx;
	user_ssize_t resid;

	if (!usb.log_vp || !len)
		return;
	uio = uio_create(1, usb.log_file_pos, UIO_SYSSPACE, UIO_WRITE);
	if (!uio)
		return;
	if (uio_addiov(uio, (user_addr_t)(uintptr_t)data, len) != 0) {
		uio_free(uio);
		return;
	}
	ctx = vfs_context_current();
	if (VNOP_WRITE(usb.log_vp, uio, 0, ctx) == 0) {
		resid = uio_resid(uio);
		usb.log_file_pos += len - (uint32_t)resid;
	}
	uio_free(uio);
}

static void
usb_log_file_sync(void)
{
	char chunk[512];
	uint32_t n;

	usb_log_raw_sync();
	if (!usb.log_vp)
		return;
	while ((n = usb_console_copy(&usb.log_file_pos, chunk,
	    sizeof(chunk))) != 0)
		usb_log_file_write(chunk, n);
	if (usb.log_vp)
		(void)VNOP_FSYNC(usb.log_vp, 0, vfs_context_current());
}

static void
usb_log_thread(__unused void *arg, __unused wait_result_t wr)
{
	char chunk[TX_BUF_SIZE];

	usb.log_pos = 0;

	usb_log_raw_sync();
	usb_log_file_open();
	if (usb.log_vp) {
		static const char banner[] = "\n===== YukinoXNU boot =====\n";
		usb_log_file_write(banner, sizeof(banner) - 1);
		usb.log_file_pos = 0;
		usb_log_file_sync();
	}

	for (;;) {
		usb_log_file_sync();
		lck_mtx_lock(&usb_control_lock);
		if (usb.configured && usb.tx_ready) {
			usb_tx_poll();
			if (usb.dtr && !usb.tx_busy) {
				uint64_t next_pos = usb.log_pos;
				uint32_t n = usb_console_copy(&next_pos,
				    chunk, sizeof(chunk));
				if (n && usb_tx_queue((const uint8_t *)chunk, n))
					usb.log_pos = next_pos;
			}
		}
		lck_mtx_unlock(&usb_control_lock);
		tsleep(&usb_started, PZERO, "pearlusb", 1);
	}
}

/* ------------------------------------------------------------------ */
/* controller init                                                     */

static void
usb_ep0_arm(void)
{
	uint32_t csr = rd(usb.mac, U3D_EP0CSR) & EP0_W1C_BITS;
	csr &= ~(EP0_MAXPKTSZ_MSK | EP0_DPHTX | EP0_SENDSTALL);
	csr |= USB_EP0_MAX_PACKET;
	wr(usb.mac, U3D_EP0CSR, csr);
	wr(usb.mac, U3D_EPIESR, EP0ISR | SETUPENDISR);
	printf("PEARL USB: EP0 armed csr=%04x\n",
	    rd(usb.mac, U3D_EP0CSR) & 0xffffU);
	usb_ep0_abort();
	usb.device_desc_done = 0;
	usb.config_desc_done = 0;
}

static void
usb_poll_link(void)
{
	uint32_t intr = rd(usb.mac, U3D_COMMON_USB_INTR);
	uint32_t link = rd(usb.mac, U3D_DEV_LINK_INTR);
	uint32_t conf = rd(usb.mac, U3D_DEVICE_CONF);
	if (intr != usb.last_common || link != usb.last_link ||
	    conf != usb.last_devconf) {
		printf("PEARL USB: link common=%08x link=%08x conf=%08x csr=%04x\n",
		    intr, link, conf, rd(usb.mac, U3D_EP0CSR) & 0xffffU);
		usb.last_common = intr;
		usb.last_link = link;
		usb.last_devconf = conf;
	}
	wr(usb.mac, U3D_DEV_LINK_INTR, link);
	if (intr)
		wr(usb.mac, U3D_COMMON_USB_INTR, intr);
	if (intr & 0x4) { /* RESET_INTR */
		(void)usb_tx_stop();
		wr(usb.mac, U3D_DEVICE_CONF, 0);
		wr(usb.mac, U3D_EPISR, EP0ISR | SETUPENDISR);
		usb.line_coding_valid = 0;
		usb.setup_count = 0;
		/* A USB bus reset resets protocol state. PHY straps and test mode
		 * remain in the initialization path instead of being rewritten while
		 * the host is sending the new control-transfer sequence. */
		usb_ep0_arm();
	}
}

static void
usb_poll_events(void)
{
	/* Mainline's mtu3_irq reads LV1ISR (RU) before the leaf interrupt
	 * registers. Poll the same hierarchy while its external GIC entry stays
	 * masked. Do not acknowledge/write the RU register itself. */
	usb.lv1_status = rd(usb.mac, U3D_LV1ISR);
	usb.lv1_events = usb.lv1_status & rd(usb.mac, U3D_LV1IER);
	/* Keep the existing leaf polls: a new SETUP must not be lost solely
	 * because the aggregate sampling and the device event raced. */
	usb_poll_link();
	usb_ep0_poll();
}

/* The controller must produce completion status for polling, while its GIC
 * entry stays masked because there is no external USB IRQ consumer. */
static int
usb_interrupt_enable(void)
{
	if (yukino_gic_mask_spi(USB_GIC_INTID)) {
		printf("PEARL USB: cannot mask GIC INTID%u; no event gates or connect\n",
		    USB_GIC_INTID);
		return -1;
	}
	/* USB2 only: BMU, QMU, MAC2 and EPCTRL. Do not enable U3 LTSSM. */
	wr(usb.mac, U3D_LV1IESR, USB_POLL_LV1_MASK);
	wr(usb.mac, U3D_COMMON_USB_INTR_ENABLE, 7U);
	wr(usb.mac, U3D_DEV_LINK_INTR_ENABLE, 1U);
	if ((rd(usb.mac, U3D_LV1IER) & USB_POLL_LV1_MASK) != USB_POLL_LV1_MASK ||
	    (rd(usb.mac, U3D_COMMON_USB_INTR_ENABLE) & 7U) != 7U ||
	    (rd(usb.mac, U3D_DEV_LINK_INTR_ENABLE) & 1U) != 1U) {
		wr(usb.mac, U3D_LV1IECR, USB_POLL_LV1_MASK);
		wr(usb.mac, U3D_COMMON_USB_INTR_ENABLE, 0);
		wr(usb.mac, U3D_DEV_LINK_INTR_ENABLE, 0);
		printf("PEARL USB: event enable readback failed; no connect\n");
		return -1;
	}
	printf("PEARL USB: GIC INTID%u masked; poll lv1=%08x common=7 link=1\n",
	    USB_GIC_INTID, rd(usb.mac, U3D_LV1IER));
	return 0;
}

static int
usb_hw_start(void)
{
	uint32_t u2, misc;
	usb.connected = 0;
	/* Withdraw the inherited connection until polling gates and the GIC
	 * mask are verified. Failure must leave the device disconnected. */
	usb_clrbits(usb.mac, U3D_POWER_MANAGEMENT, 1U << 6);
	usb_clrbits(usb.mac, U3D_USB3_CONFIG, 1U);

	/* Device reset via IPPC. */
	usb_setbits(usb.ippc, IPPC_DEV_RST_CTRL, IPPC_DEV_SW_RST);
	delay(1);
	usb_clrbits(usb.ippc, IPPC_DEV_RST_CTRL, IPPC_DEV_SW_RST);

	/* Power/enable the U2 device port and select peripheral mode. */
	usb_clrbits(usb.ippc, IPPC_PW_CTRL2, IPPC_DEV_PDN);
	usb_clrbits(usb.ippc, IPPC_U2_CTRL0,
	    IPPC_U2_DIS | IPPC_U2_PDN | IPPC_U2_HOST);
	usb_setbits(usb.ippc, IPPC_U2_CTRL0,
	    IPPC_U2_OTG_SEL | IPPC_U2_FORCE_IDDIG | IPPC_U2_RG_IDDIG);

	/* Initialize/power the V2 USB2 T-PHY (mainline u2 init + power_on). */
	uint32_t inherited_dtm0 = rd(usb.phy, PHY_U2PHYDTM0);
	uint32_t dtm0 = inherited_dtm0 & ~(PHY_DTM0_FORCE_UART | PHY_DTM0_FORCE_DATAIN |
	    PHY_DTM0_FORCE_DM_PD | PHY_DTM0_FORCE_DP_PD | PHY_DTM0_FORCE_XCVRSEL |
	    PHY_DTM0_FORCE_SUSPEND | PHY_DTM0_FORCE_TERMSEL | PHY_DTM0_DATAIN |
	    PHY_DTM0_DM_PD | PHY_DTM0_DP_PD | PHY_DTM0_XCVRSEL | PHY_DTM0_TERMSEL);
	wr(usb.phy, PHY_U2PHYDTM0, dtm0);
	uint32_t dtm1 = rd(usb.phy, PHY_U2PHYDTM1);
	dtm1 &= ~(1U << 16);
	wr(usb.phy, PHY_U2PHYDTM1, dtm1);
	wr(usb.phy, PHY_USBPHYACR0, rd(usb.phy, PHY_USBPHYACR0) | (1U << 5));
	wr(usb.phy, PHY_USBPHYACR5, rd(usb.phy, PHY_USBPHYACR5) & ~(1U << 11));
	wr(usb.phy, PHY_U2PHYACR4, rd(usb.phy, PHY_U2PHYACR4) & ~0x300U);
	/* Pearl mainline u2port: eye-vrt=3, eye-term=3, discth=0xb. */
	uint32_t acr1 = rd(usb.phy, PHY_USBPHYACR1);
	acr1 &= ~((0x7U << 12) | (0x7U << 8));
	acr1 |= (3U << 12) | (3U << 8);
	wr(usb.phy, PHY_USBPHYACR1, acr1);
	uint32_t acr6 = rd(usb.phy, PHY_USBPHYACR6);
	acr6 &= ~0xffU;
	acr6 |= (0xbU << 4) | 2U; /* Board disconnect threshold, vendor squelch threshold. */
	wr(usb.phy, PHY_USBPHYACR6, acr6 & ~(1U << 23));
	/* Force device IDDIG and VBUS/AVALID, release SESSEND. */
	dtm1 = rd(usb.phy, PHY_U2PHYDTM1);
	dtm1 |= PHY_DTM1_FORCE_IDDIG | PHY_DTM1_RG_IDDIG |
	    PHY_DTM1_VBUSVALID | PHY_DTM1_AVALID;
	dtm1 &= ~PHY_DTM1_SESSEND;
	wr(usb.phy, PHY_U2PHYDTM1, dtm1);
	/* Keep the PHY VBUS comparator enabled. */
	wr(usb.phy, PHY_USBPHYACR6, rd(usb.phy, PHY_USBPHYACR6) | (1U << 20));

	/* Check both IPPC clock banks before advertising a device to the host. */
	uint32_t sts1, sts2;
	unsigned retry;
	for (retry = 0; retry < 1000; retry++) {
		sts1 = rd(usb.ippc, IPPC_PW_STS1);
		sts2 = rd(usb.ippc, IPPC_PW_STS2);
		if (sts1 != UINT32_MAX && sts2 != UINT32_MAX &&
		    (sts1 & IPPC_STS1_USB_CLOCKS) == IPPC_STS1_USB_CLOCKS &&
		    (sts2 & IPPC_STS2_USB2_MAC))
			break;
		delay(100);
	}
	printf("PEARL USB: PHY DTM0=%08x/%08x clocks=%08x/%08x ready=%u\n",
	    inherited_dtm0, rd(usb.phy, PHY_U2PHYDTM0), sts1, sts2, retry < 1000);
	if (retry == 1000)
		return -1;

	/* MAC reset/init for high-speed device. */
	wr(usb.mac, U3D_LV1IECR, ~0U);
	wr(usb.mac, U3D_EPIECR, ~0U);
	wr(usb.mac, U3D_EPISR, ~0U);
	wr(usb.mac, U3D_COMMON_USB_INTR, ~0U);
	wr(usb.mac, U3D_DEV_LINK_INTR, ~0U);
	wr(usb.mac, U3D_QISAR0, ~0U);
	wr(usb.mac, U3D_DEVICE_CONF, 0);
	/* Read the IP version after the device block is powered/reset. */
	usb.hw_version = (rd(usb.ippc, IPPC_HW_SUB_ID) >> 16) & 0xffff;
	usb.epinfo = rd(usb.mac, U3D_CAP_EPINFO);
	usb.gen2cp = usb.hw_version >= 0x1003;
	/* Mainline selects the new QMU descriptor format for HW >= 0x1003. */
	if (usb.gen2cp)
		wr(usb.mac, U3D_QFCR, ~0U);
	usb_clrbits(usb.mac, U3D_MISC_CTRL, MISC_VBUS_ON | MISC_VBUS_FRC_EN);
	usb_clrbits(usb.mac, U3D_USB3_CONFIG, 1);
	usb_clrbits(usb.mac, U3D_POWER_MANAGEMENT, (1U << 5)); /* HS_ENABLE */
	/* Select full speed through HS_ENABLE and USB3_EN, as MTU3 does. */
	wr(usb.mac, U3D_USB2_TEST_MODE, 0);
	/* Disable the bootloader's long chirp delay and enable LPM HWRW. */
	usb_clrbits(usb.mac, U3D_LINK_RESET_INFO, 0xf0000U);
	usb_setbits(usb.mac, U3D_POWER_MANAGEMENT, (1U << 10));

	/* EP0 max packet 64 and setup/complete status latches. */
	usb_ep0_arm();

	/* IPPC is powered now, so the capability registers are valid. */
	usb.u3_ip = (rd(usb.ippc, IPPC_DEV_CAP) & 0xff) != 0;
	printf("PEARL USB: caps ep0=%x tx=%x rx=%x devcap=%08x u3=%u\n",
	    rd(usb.mac, U3D_CAP_EP0FFSZ), rd(usb.mac, U3D_CAP_EPNTXFFSZ),
	    rd(usb.mac, U3D_CAP_EPNRXFFSZ),
	    rd(usb.ippc, IPPC_DEV_CAP), usb.u3_ip);

	/* Force VBUS valid. */
	u2 = rd(usb.ippc, IPPC_U2_CTRL0);
	u2 &= ~IPPC_U2_OTG_SEL;
	wr(usb.ippc, IPPC_U2_CTRL0, u2);
	misc = rd(usb.mac, U3D_MISC_CTRL);
	misc |= MISC_VBUS_FRC_EN | MISC_VBUS_ON;
	wr(usb.mac, U3D_MISC_CTRL, misc);
	if (usb_interrupt_enable())
		return -1;

	/* Full-speed soft connect after the PHY has settled. */
	usb_setbits(usb.mac, U3D_POWER_MANAGEMENT,
	    (1U << 6) | (1U << 0));

	usb.connected = 1;
	extern uint64_t gDramBase, gDramSize;
	printf("PEARL USB: dram=%llx+%llx mac_in_dram=%u\n",
	    (unsigned long long)gDramBase, (unsigned long long)gDramSize,
	    (unsigned)(((uint64_t)USB_MAC_PA - gDramBase) < gDramSize));
	printf("PEARL USB: start dev=%08x pwr=%08x misc=%08x test=%08x u2=%08x phy=%08x\n",
	    rd(usb.mac, U3D_DEVICE_CONF), rd(usb.mac, U3D_POWER_MANAGEMENT),
	    rd(usb.mac, U3D_MISC_CTRL), rd(usb.mac, U3D_USB2_TEST_MODE),
	    rd(usb.ippc, IPPC_U2_CTRL0), rd(usb.phy, PHY_U2PHYDTM1));
	return 0;
}

static void
usb_poll_thread(__unused void *arg, __unused wait_result_t wr)
{
	if (usb_hw_start()) {
		usb.ui_stage = 14;
		yukino_ui_wifi("USB controller not ready; disconnected");
		thread_terminate_self();
		return;
	}
	usb.ui_stage = 2;
	usb_ui_status();
	printf("PEARL USB: MTU3 device initialized (trunk 0x%x, epinfo 0x%x)\n",
	    usb.hw_version, usb.epinfo);

	unsigned fast_polls = 0;
	uint32_t last_state = EP0_SETUP, last_setup = 0, last_configured = 0;
	for (;;) {
		lck_mtx_lock(&usb_control_lock);
		usb_poll_events();
		if (usb.ui_stage == 2 || usb.configured != last_configured) {
			last_configured = usb.configured;
			usb.ui_stage = 3;
			usb_ui_status();
		}
		if (usb.ep0_state != last_state || usb.setup_count != last_setup) {
			last_state = usb.ep0_state;
			last_setup = usb.setup_count;
			fast_polls = usb.ep0_state == EP0_SETUP ? 0 : 64;
		}
		lck_mtx_unlock(&usb_control_lock);
		/* Keep serving resets and late host connects after the initial boot.
		 * Shorten the wait for active EP0 phases without busy-spinning. */
		unsigned wait_us = fast_polls ? USB_EP0_ACTIVE_POLL_US : USB_EP0_IDLE_POLL_US;
		if (fast_polls) --fast_polls;
		uint64_t deadline;
		clock_interval_to_deadline(wait_us, NSEC_PER_USEC, &deadline);
		(void)assert_wait_deadline((event_t)&usb_started, THREAD_UNINT, deadline);
		thread_block(THREAD_CONTINUE_NULL);
	}
}

/* MAC and IPPC share one physical 16 KiB page on Pearl. Map that page once
 * so the two register banks cannot acquire conflicting device attributes.
 * The bootarg changes only nGnRnE versus Linux ioremap's nGnRE; PHY keeps the
 * previous mapping policy. A successful map does not establish USB operation. */
static int
usb_map_registers(void)
{
	uint32_t posted = 0;
	PE_parse_boot_argn("usb-mmio-posted", &posted, sizeof(posted));
	usb.mmio_posted = !!posted;
	vm_offset_t page = ml_io_map_unmappable(USB_MMIO_PAGE_PA,
	    USB_MMIO_PAGE_SIZE, posted ? VM_WIMG_POSTED : VM_WIMG_IO);
	if (!page)
		return -1;
	usb.mac = (volatile uint32_t *)(page + USB_MAC_PA - USB_MMIO_PAGE_PA);
	usb.ippc = (volatile uint32_t *)(page + USB_IPPC_PA - USB_MMIO_PAGE_PA);
	usb.phy = (volatile uint32_t *)ml_io_map(USB_PHY_PA, USB_PHY_SIZE);
	return usb.phy ? 0 : -1;
}

/* Query the installed translation, not just the flags passed to io_map().
 * PAR_EL1's Attr byte reports the effective memory attribute. Keep this
 * short per-CPU register query atomic and restore the previous PAR value. */
static uint64_t
usb_mmio_translation(uintptr_t address)
{
	uint64_t saved, result;
	boolean_t interrupts = ml_set_interrupts_enabled(FALSE);
	__asm__ volatile("mrs %0, par_el1\n\t"
	    "at s1e1r, %2\n\tisb\n\t"
	    "mrs %1, par_el1\n\tmsr par_el1, %0"
	    : "=&r"(saved), "=&r"(result) : "r"(address) : "memory");
	ml_set_interrupts_enabled(interrupts);
	return result;
}

static void
usb_mmio_diagnostic(void)
{
	uint64_t mair;
	__asm__ volatile("mrs %0, mair_el1" : "=r"(mair));
	uint64_t mac = usb_mmio_translation((uintptr_t)usb.mac);
	uint64_t fifo = usb_mmio_translation((uintptr_t)usb.mac + U3D_FIFO0);
	uint64_t ippc = usb_mmio_translation((uintptr_t)usb.ippc);
	uint64_t phy = usb_mmio_translation((uintptr_t)usb.phy);
	printf("PEARL USB: MMIO posted=%u mair=%016llx mac=%llx fifo=%llx ippc=%llx phy=%llx\n",
	    usb.mmio_posted, (unsigned long long)mair,
	    (unsigned long long)(uintptr_t)usb.mac,
	    (unsigned long long)((uintptr_t)usb.mac + U3D_FIFO0),
	    (unsigned long long)(uintptr_t)usb.ippc,
	    (unsigned long long)(uintptr_t)usb.phy);
	printf("PEARL USB: PAR mac=%016llx fifo=%016llx ippc=%016llx phy=%016llx attrs=%02x/%02x/%02x/%02x faults=%u/%u/%u/%u\n",
	    (unsigned long long)mac, (unsigned long long)fifo,
	    (unsigned long long)ippc, (unsigned long long)phy,
	    (unsigned)(mac >> 56), (unsigned)(fifo >> 56),
	    (unsigned)(ippc >> 56), (unsigned)(phy >> 56),
	    (unsigned)(mac & 1), (unsigned)(fifo & 1),
	    (unsigned)(ippc & 1), (unsigned)(phy & 1));
}

void
pearl_usb_probe(void)
{
	uint32_t on = 1;
	thread_t thread;

	if (usb_started)
		return;
	usb_started = TRUE;
	yukino_ui_wifi("USB probe enter");
	PE_parse_boot_argn("yukino-usb", &on, sizeof(on));
	if (!on) {
		yukino_ui_wifi("USB disabled by boot-arg");
		return;
	}

	if (usb_map_registers()) {
		printf("PEARL USB: register map failed\n");
		usb.ui_stage = 10;
		yukino_ui_wifi("USB map failed");
		return;
	}
	usb_mmio_diagnostic();

	if (kmem_alloc_contig(kernel_map, (vm_offset_t *)&usb.dma, DMA_SIZE,
	    PAGE_MASK, 0, 0, KMA_DATA | KMA_ZERO | KMA_PERMANENT,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		printf("PEARL USB: no DMA memory\n");
		usb.ui_stage = 11;
		yukino_ui_wifi("USB DMA alloc failed");
		return;
	}
	ppnum_t pn = pmap_find_phys(kernel_pmap, (addr64_t)usb.dma);
	if (!pn) {
		printf("PEARL USB: no DMA physical address\n");
		usb.ui_stage = 12;
		yukino_ui_wifi("USB DMA phys failed");
		return;
	}
	usb.dma_pa = ptoa_64(pn);
	if (usb.dma_pa >= (1ULL << 36) || DMA_SIZE > (1ULL << 36) - usb.dma_pa) {
		printf("PEARL USB: DMA address exceeds QMU 36-bit aperture\n");
		usb.ui_stage = 12;
		return;
	}
	usb.gpd = (struct qmu_gpd *)usb.dma;
	usb.gpd_pa = usb.dma_pa;
	usb.txbuf = usb.dma + 0x1000;
	usb.txbuf_pa = usb.dma_pa + 0x1000;

	usb.ui_stage = 1;
	usb_ep0_abort();

	usb_ui_status();
	if (kernel_thread_start(usb_log_thread, NULL, &thread) == KERN_SUCCESS)
		thread_deallocate(thread);
	if (kernel_thread_start(usb_poll_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		usb.ui_stage = 13;
		yukino_ui_wifi("USB poll thread failed");
	}
}

