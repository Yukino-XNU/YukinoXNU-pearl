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
#include <vm/vm_kern.h>
#include <vm/pmap.h>
#include <machine/machine_routines.h>
#include <arm/caches_internal.h>
#include <pexpert/pexpert.h>

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern ppnum_t pmap_find_phys(pmap_t, addr64_t);
extern int hz;
#define USB_CONSOLE_RING_SIZE (4U << 20)
#define USB_RAW_LOG_AREA       (200U << 20)
#define USB_RAW_TEXT_SIZE      (USB_RAW_LOG_AREA - 0x1000U)
#define USB_RAW_LOG_MAGIC      "YUKILOG1"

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
#define U3D_QISAR0              0x0700
#define U3D_QIER0               0x0704
#define U3D_QIESR0              0x0708
#define U3D_QIECR0              0x070c
#define U3D_QISAR1              0x0710
#define U3D_QIER1               0x0714
#define U3D_TQERRIR0            0x0780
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
#define U3D_COMMON_USB_INTR      0x241c
#define U3D_LINK_RESET_INFO     0x2424

/* USB3 block (we only use USB2, but the register is in the MAC map) */
#define U3D_USB3_CONFIG         0x141c

/* IPPC */
#define IPPC_PW_CTRL0           0x00
#define IPPC_PW_CTRL2           0x08
#define IPPC_PW_STS1            0x10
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
#define QMU_TX_DONE_INT(x)      (1U << (x))
#define QMU_RX_DONE_INT(x)      (1U << (16 + (x)))
#define QMU_TX_ZLP(x)           (1U << (x))
#define QMU_RX_COZ(x)           (1U << (16 + (x)))
#define QMU_TX_LEN_ERR(x)       (1U << (16 + (x)))
#define QMU_TX_CS_ERR(x)        (1U << (x))

#define GPD_HWO                 (1U << 0)
#define GPD_IOC                 (1U << 7)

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
#define TX_BUF_SIZE             1024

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
	uint32_t setup_count;
	uint32_t device_desc_done;
	uint32_t config_desc_done;
	uint8_t last_setup[8];
	uint32_t last_rxcount;
	uint32_t tx_packets;
	uint32_t tx_errors;
};

static struct usb_softc usb;
static boolean_t usb_started;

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

static inline uint32_t rd(volatile uint32_t *base, uint32_t off)
{
	return base[off >> 2];
}

static inline uint8_t rd8(volatile uint32_t *base, uint32_t off)
{
	return *(volatile uint8_t *)((volatile uint8_t *)base + off);
}

static inline void wr(volatile uint32_t *base, uint32_t off, uint32_t value)
{
	base[off >> 2] = value;
	__asm__ volatile("dmb oshst" ::: "memory");
}

static inline void wr16(volatile uint32_t *base, uint32_t off, uint16_t value)
{
	*(volatile uint16_t *)((volatile uint8_t *)base + off) = value;
	__asm__ volatile("dmb oshst" ::: "memory");
}

static inline void wr8(volatile uint32_t *base, uint32_t off, uint8_t value)
{
	*(volatile uint8_t *)((volatile uint8_t *)base + off) = value;
	__asm__ volatile("dmb oshst" ::: "memory");
}

static inline void usb_setbits(volatile uint32_t *base, uint32_t off, uint32_t bits)
{
	wr(base, off, rd(base, off) | bits);
}

static inline void usb_clrbits(volatile uint32_t *base, uint32_t off, uint32_t bits)
{
	wr(base, off, rd(base, off) & ~bits);
}

static void usb_cache_clean(uint64_t pa, uint32_t len)
{
	clean_dcache64((addr64_t)pa, len, TRUE);
	__asm__ volatile("dsb sy" ::: "memory");
}

/* ------------------------------------------------------------------ */
/* descriptors                                                         */

static const uint8_t usb_device_desc[18] = {
	18, USB_DT_DEVICE,
	0x00, 0x02,             /* USB 2.0 */
	0x00, 0x00, 0x00,       /* class/subclass/protocol: per-interface */
	0x08,                   /* EP0 max packet (full speed) */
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

static void
usb_gpd_init_ring(void)
{
	for (unsigned i = 0; i < GPD_COUNT; i++) {
		uint64_t buf = usb.txbuf_pa + (uint64_t)i * TX_BUF_SIZE;
		uint64_t next = usb.gpd_pa +
		    (uint64_t)((i + 1) % GPD_COUNT) * GPD_SIZE;

		usb.gpd[i].dw0_info = usb_gpd_tx_ext(buf, next);
		usb.gpd[i].next_gpd = (uint32_t)next;
		usb.gpd[i].buffer = (uint32_t)buf;
		usb.gpd[i].dw3_info = 0;
	}
	usb_cache_clean(usb.gpd_pa, GPD_COUNT * GPD_SIZE);
}

/* Endpoint FIFO layout.  The u5 layout is kept here because it is the one
 * that enumerated successfully; the vendor-style sizing depends on
 * IPPC_DEV_CAP, which is not reliably readable before the IPPC block is
 * powered in usb_hw_start().  The caps are printed so the next iteration can
 * switch layouts with real values instead of a guess. */

static void
usb_tx_start(unsigned fifo, unsigned segsz, unsigned slot)
{
	uint32_t csr0, csr1, csr2;

	usb_gpd_init_ring();
	csr0 = 64 | TX_DMAREQEN;
	csr1 = TX_TYPE(TYPE_BULK) | TX_SLOT(slot) | TX_MAX_PKT_OG(0);
	csr2 = TX_FIFOADDR(fifo >> 4) | TX_FIFOSEGSIZE(segsz);
	wr(usb.mac, U3D_TX1CSR0 + (USB_EP_BULK_IN_NUM - 1) * 0x10, csr0);
	wr(usb.mac, U3D_TX1CSR1 + (USB_EP_BULK_IN_NUM - 1) * 0x10, csr1);
	wr(usb.mac, U3D_TX1CSR2 + (USB_EP_BULK_IN_NUM - 1) * 0x10, csr2);

	wr(usb.mac, U3D_TXQSAR(USB_EP_BULK_IN_NUM), (uint32_t)usb.gpd_pa);
	wr(usb.mac, U3D_TXQHIAR(USB_EP_BULK_IN_NUM), (uint32_t)(usb.gpd_pa >> 32));
	usb_setbits(usb.mac, U3D_QCR1, QMU_TX_ZLP(USB_EP_BULK_IN_NUM));
	usb_setbits(usb.mac, U3D_QIESR0, QMU_TX_DONE_INT(USB_EP_BULK_IN_NUM));
	wr(usb.mac, U3D_TXQCSR(USB_EP_BULK_IN_NUM), QMU_Q_START);
	usb.tx_enq = 0;
	usb.tx_busy = 0;
	usb.tx_packets = 0;
	usb.tx_errors = 0;
	usb.tx_ready = 1;
	printf("PEARL USB: tx start gpd=%llx buf=%llx fifo=%x seg=%u slot=%u q=%04x\n",
	    (unsigned long long)usb.gpd_pa, (unsigned long long)usb.txbuf_pa,
	    fifo, segsz, slot,
	    rd(usb.mac, U3D_TXQCSR(USB_EP_BULK_IN_NUM)) & 0xffffU);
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

static void
usb_ep_configure_all(void)
{
	uint32_t cap = rd(usb.mac, U3D_CAP_EPNTXFFSZ);
	if (!cap)
		cap = 0x1000;
	uint32_t tx_limit = (cap / 512) >> 1;
	if (!tx_limit)
		tx_limit = 4;
	uint32_t rx_base = 64 + tx_limit * 512;

	/* EP1 IN interrupt, 16 bytes; first TX FIFO segment after EP0. */
	usb_ep_config(1, 1, TYPE_INT, 16, 10, 64, 9, 1);
	/* EP2 OUT bulk; first RX FIFO segment. */
	usb_ep_config(2, 0, TYPE_BULK, 64, 0, rx_base, 9, 1);
	/* EP3 IN bulk, 64 bytes; second TX FIFO segment. */
	usb_tx_start(64 + 512, 9, 1);
	/* EP1 has no QMU transfer pending; EP2 is left NAKing until used. */
	usb.configured = 1;
}

/* ------------------------------------------------------------------ */
/* EP0                                                                 */

/*
 * EP0 FIFO access.
 *
 * The MTU3 EP0 FIFO auto-increments on every 32-bit access at U3D_FIFO0,
 * exactly like the vendor driver's readl()/writel() loop.  Linux's readl()
 * issues dma_rmb() (dmb oshld) after the load and writel() issues dma_wmb()
 * (dmb oshst) before the store; the FIFO needs those, but a full dsb sy
 * between words is too strong and was observed to leave the read pointer on
 * the first word instead of advancing.
 */
#define USB_FIFO_READ_BARRIER() __asm__ volatile("dmb oshld" ::: "memory")

static void
usb_ep0_fifo_write(const uint8_t *src, unsigned len)
{
	unsigned i = 0;

	while (i + 4 <= len) {
		uint32_t w = (uint32_t)src[i] | ((uint32_t)src[i + 1] << 8) |
		    ((uint32_t)src[i + 2] << 16) | ((uint32_t)src[i + 3] << 24);
		wr(usb.mac, U3D_FIFO0, w);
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

	/* The controller may still be loading the second FIFO word when the
	 * polling thread first sees SETUPPKTRDY. Give it time and touch EP0CSR
	 * between words, matching the delay the vendor ISR gets for free. */
	delay(1);
	while (i + 4 <= len) {
		uint32_t w = rd(usb.mac, U3D_FIFO0);
		USB_FIFO_READ_BARRIER();
		dst[i] = (uint8_t)w;
		dst[i + 1] = (uint8_t)(w >> 8);
		dst[i + 2] = (uint8_t)(w >> 16);
		dst[i + 3] = (uint8_t)(w >> 24);
		i += 4;
		if (i + 4 <= len) {
			(void)rd(usb.mac, U3D_EP0CSR);
			delay(1);
		}
	}
	if (i < len) {
		uint32_t w = rd(usb.mac, U3D_FIFO0);
		USB_FIFO_READ_BARRIER();
		for (unsigned j = 0; i + j < len; j++)
			dst[i + j] = (uint8_t)(w >> (8 * j));
	}
}


static void
usb_ep0_send(const uint8_t *data, unsigned len, unsigned wlength)
{
	if (!data)
		len = 0;
	/* If a host really sends wLength=0, do not invent a 256-byte transfer;
	 * that overruns the control-IN requested length.  The FIFO access fix
	 * above preserves the real wLength, so use the descriptor size only as
	 * a last-resort fallback. */
	if (wlength == 0 && data && len)
		wlength = len;
	if (len > wlength)
		len = wlength;
	usb.ep0_ptr = data;
	usb.ep0_len = len;
	usb.ep0_sent = 0;
	usb.ep0_state = EP0_TX;
	if (usb.setup_count <= 12)
		printf("PEARL USB: EP0 send len=%u wl=%u\n", len, wlength);

	/* first packet is loaded by usb_ep0_poll_tx() */
}

static void
usb_ep0_stall(void)
{
	uint32_t csr = rd(usb.mac, U3D_EP0CSR) & EP0_W1C_BITS;
	wr(usb.mac, U3D_EP0CSR,
	    (csr & ~EP0_DPHTX) | EP0_SENDSTALL | EP0_SETUPPKTRDY);
	usb.ep0_state = EP0_SETUP;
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
			data = usb_make_string("Pearl", usb_string_buf,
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
		usb_ep0_stall();
		return;
	}
	/* The setup packet is decoded correctly now, so honour the host's
	 * wLength: clamp it to the descriptor size and let the standard short
	 * packet rule complete the transfer.  The old "force 8 bytes / 9 bytes
	 * on the first request" workaround existed only because wLength used to
	 * read as zero. */
	if (wlength == 0 || wlength > len)
		wlength = len;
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
	uint32_t status_csr = csr & ~EP0_DPHTX;

	if ((bmRequestType & USB_TYPE_MASK) == USB_TYPE_STANDARD) {
		switch (bRequest) {
		case USB_REQ_GET_DESCRIPTOR:
			/* clear SETUP, then send the IN data */
			wr(usb.mac, U3D_EP0CSR, csr | EP0_SETUPPKTRDY | EP0_DPHTX);
			usb_get_descriptor(wValue, wLength);
			return;
		case USB_REQ_SET_ADDRESS: {
			uint32_t conf = rd(usb.mac, U3D_DEVICE_CONF);
			conf &= ~(0x7fU << 24);
			conf |= ((uint32_t)(wValue & 0x7f) << 24);
			wr(usb.mac, U3D_DEVICE_CONF, conf);
			wr(usb.mac, U3D_EP0CSR,
			    status_csr | EP0_SETUPPKTRDY | EP0_DATAEND);
			usb.ep0_state = EP0_SETUP;
			return;
		}
		case USB_REQ_SET_CONFIGURATION:
			wr(usb.mac, U3D_EP0CSR,
			    status_csr | EP0_SETUPPKTRDY | EP0_DATAEND);
			if (wValue == 1)
				usb_ep_configure_all();
			else
				usb.configured = 0;
			usb.ep0_state = EP0_SETUP;
			return;
		case USB_REQ_GET_CONFIGURATION: {
			static const uint8_t one = 1;
			wr(usb.mac, U3D_EP0CSR, csr | EP0_SETUPPKTRDY | EP0_DPHTX);
			usb_ep0_send(&one, 1, wLength);
			return;
		}
		case USB_REQ_GET_STATUS: {
			static const uint8_t zero[2] = {0, 0};
			wr(usb.mac, U3D_EP0CSR, csr | EP0_SETUPPKTRDY | EP0_DPHTX);
			usb_ep0_send(zero, 2, wLength);
			return;
		}
		case USB_REQ_SET_FEATURE:
		case USB_REQ_CLEAR_FEATURE:
			wr(usb.mac, U3D_EP0CSR,
			    status_csr | EP0_SETUPPKTRDY | EP0_DATAEND);
			usb.ep0_state = EP0_SETUP;
			return;
		case USB_REQ_SET_INTERFACE:
			wr(usb.mac, U3D_EP0CSR,
			    status_csr | EP0_SETUPPKTRDY | EP0_DATAEND);
			usb.ep0_state = EP0_SETUP;
			return;
		case USB_REQ_GET_INTERFACE: {
			static const uint8_t zero = 0;
			wr(usb.mac, U3D_EP0CSR, csr | EP0_SETUPPKTRDY | EP0_DPHTX);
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
			wr(usb.mac, U3D_EP0CSR,
			    status_csr | EP0_SETUPPKTRDY);
			usb.ep0_state = EP0_RX;
			usb.ep0_len = (wLength < sizeof(usb.ep0_buf)) ?
			    wLength : sizeof(usb.ep0_buf);
			usb.ep0_sent = 0;
			return;
		case 0x21: { /* GET_LINE_CODING */
			static const uint8_t lc[7] = {0x80, 0x25, 0, 0, 0, 0, 8};
			wr(usb.mac, U3D_EP0CSR, csr | EP0_SETUPPKTRDY | EP0_DPHTX);
			usb_ep0_send(lc, sizeof(lc), wLength);
			return;
		}
		case 0x22: /* SET_CONTROL_LINE_STATE */
		case 0x23: /* SEND_BREAK */
			wr(usb.mac, U3D_EP0CSR,
			    status_csr | EP0_SETUPPKTRDY | EP0_DATAEND);
			usb.ep0_state = EP0_SETUP;
			return;
		default:
			break;
		}
	}

	(void)wIndex;
	usb_ep0_stall();
}

static void
usb_ep0_poll_tx(void)
{
	uint32_t csr;

	if (usb.ep0_state != EP0_TX)
		return;

	/* Send the complete control data stage in one poll.  Waiting for the
	 * next 10 ms timer tick between 8-byte packets makes xHCI abort the
	 * control transfer between the second and third packet. */
	for (;;) {
		csr = rd(usb.mac, U3D_EP0CSR);
		if (csr & EP0_TXPKTRDY) {
			unsigned spin;
			for (spin = 0; (csr & EP0_TXPKTRDY) && spin < 2000; spin++) {
				delay(1);
				csr = rd(usb.mac, U3D_EP0CSR);
			}
			if (csr & EP0_TXPKTRDY) {
				if (usb.setup_count <= 12)
					printf("PEARL USB: EP0 TX wait len=%u sent=%u csr=%04x\n",
					    usb.ep0_len, usb.ep0_sent, csr & 0xffffU);
				return;
			}
		}

		if (csr & EP0_FIFOFULL) {
			unsigned spin;
			for (spin = 0; (csr & EP0_FIFOFULL) && spin < 2000; spin++) {
				delay(1);
				csr = rd(usb.mac, U3D_EP0CSR);
			}
			if (csr & EP0_FIFOFULL) {
				if (usb.setup_count <= 12)
					printf("PEARL USB: EP0 FIFO full len=%u sent=%u\n",
					    usb.ep0_len, usb.ep0_sent);
				return;
			}
		}

		if (usb.ep0_sent < usb.ep0_len) {
			unsigned n = usb.ep0_len - usb.ep0_sent;
			if (n > 8)
				n = 8;
			usb_ep0_fifo_write(usb.ep0_ptr + usb.ep0_sent, n);
			usb.ep0_sent += n;
			csr = rd(usb.mac, U3D_EP0CSR) & EP0_W1C_BITS;
			wr(usb.mac, U3D_EP0CSR, csr | EP0_TXPKTRDY);
			if (usb.setup_count <= 12)
				printf("PEARL USB: EP0 TX n=%u sent=%u csr=%04x\n",
				    n, usb.ep0_sent, csr & 0xffffU);
			continue;
		}

		csr = rd(usb.mac, U3D_EP0CSR) & EP0_W1C_BITS;
		wr(usb.mac, U3D_EP0CSR, (csr & ~EP0_DPHTX) | EP0_DATAEND);
		if (usb.setup_count <= 12)
			printf("PEARL USB: EP0 IN done sent=%u csr=%04x\n",
			    usb.ep0_sent, csr & 0xffffU);
		usb.ep0_state = EP0_SETUP;
		return;
	}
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
	if (count < 64 || usb.ep0_sent >= usb.ep0_len) {
		csr |= EP0_DATAEND;
		if (usb.ep0_sent >= 7) {
			for (unsigned i = 0; i < 7; i++)
				usb.line_coding[i] = usb.ep0_buf[i];
			usb.line_coding_valid = 1;
		}
		usb.ep0_state = EP0_SETUP;
	}
	wr(usb.mac, U3D_EP0CSR, csr);
}

static void
usb_ep0_poll(void)
{
	uint32_t csr = rd(usb.mac, U3D_EP0CSR);

	if (csr & EP0_SENTSTALL) {
		uint32_t c = csr & EP0_W1C_BITS;
		wr(usb.mac, U3D_EP0CSR, c | EP0_SENTSTALL);
		usb.ep0_state = EP0_SETUP;
	}

	if (usb.ep0_state == EP0_TX) {
		usb_ep0_poll_tx();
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
		if (count != 8) {
			usb_ep0_stall();
			return;
		}
		usb_ep0_fifo_read(setup, 8);
		uint8_t tail[4], win[8];
		for (unsigned k = 0; k < 4; ++k) {
			tail[k] = rd8(usb.mac, U3D_FIFO0);
			USB_FIFO_READ_BARRIER();
		}
		for (unsigned k = 0; k < 8; ++k)
			win[k] = rd8(usb.mac, U3D_FIFO0 + k);
		for (unsigned k = 0; k < 8; ++k)
			usb.last_setup[k] = setup[k];
		/* The FIFO fix above makes the second setup word real; the old
		 * duplicate-word workaround that zeroed wIndex/wLength is gone. */
		if (usb.setup_count++ < 16)
			printf("PEARL USB: setup %02x.%02x v=%04x i=%04x l=%04x raw=%02x%02x%02x%02x%02x%02x%02x%02x tail8=%02x%02x%02x%02x win=%02x%02x%02x%02x%02x%02x%02x%02x\n",
			    setup[0], setup[1],
			    (uint32_t)setup[2] | ((uint32_t)setup[3] << 8),
			    (uint32_t)setup[4] | ((uint32_t)setup[5] << 8),
			    (uint32_t)setup[6] | ((uint32_t)setup[7] << 8),
			    setup[0], setup[1], setup[2], setup[3],
			    setup[4], setup[5], setup[6], setup[7],
			    tail[0], tail[1], tail[2], tail[3],
			    win[0], win[1], win[2], win[3],
			    win[4], win[5], win[6], win[7]);
		usb_handle_setup(setup);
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
	status = rd(usb.mac, U3D_QISAR0);
	if (status & QMU_TX_DONE_INT(USB_EP_BULK_IN_NUM)) {
		wr(usb.mac, U3D_QISAR0, status);
		usb.tx_busy = 0;
		usb.tx_packets++;
	}
	err = rd(usb.mac, U3D_TQERRIR0);
	err &= QMU_TX_LEN_ERR(USB_EP_BULK_IN_NUM) |
	    QMU_TX_CS_ERR(USB_EP_BULK_IN_NUM);
	if (err) {
		wr(usb.mac, U3D_TQERRIR0, err);
		if (!usb.tx_errors)
			printf("PEARL USB: tx err=%08x q=%04x qi=%08x q1=%08x\n",
			    err, rd(usb.mac, U3D_TXQCSR(USB_EP_BULK_IN_NUM)),
			    rd(usb.mac, U3D_QISAR0), rd(usb.mac, U3D_QISAR1));
		usb.tx_errors++;
	}
}

static int
usb_tx_queue(const uint8_t *data, unsigned len)
{
	uint32_t idx;
	uint64_t pa;
	struct qmu_gpd *g;

	if (!usb.tx_ready || usb.tx_busy || !len)
		return 0;
	if (len > TX_BUF_SIZE)
		len = TX_BUF_SIZE;

	idx = usb.tx_enq;
	g = &usb.gpd[idx];
	pa = usb.txbuf_pa + (uint64_t)idx * TX_BUF_SIZE;
	memcpy(usb.txbuf + idx * TX_BUF_SIZE, data, len);
	usb_cache_clean(pa, TX_BUF_SIZE);

	uint64_t next = usb.gpd_pa +
	    (uint64_t)((idx + 1) % GPD_COUNT) * GPD_SIZE;
	g->dw0_info = 0;
	g->next_gpd = (uint32_t)next;
	g->buffer = (uint32_t)pa;
	g->dw3_info = len;
	usb_cache_clean(usb.gpd_pa + idx * GPD_SIZE, GPD_SIZE);
	g->dw0_info = usb_gpd_tx_ext(pa, next) | GPD_HWO | GPD_IOC;
	usb_cache_clean(usb.gpd_pa + idx * GPD_SIZE, GPD_SIZE);

	usb.tx_enq = (idx + 1) % GPD_COUNT;
	usb.tx_busy = 1;
	wr(usb.mac, U3D_TXQCSR(USB_EP_BULK_IN_NUM), QMU_Q_RESUME);
	/* Vendor mtu3_qmu_resume(): the doorbell can be lost if the queue was
	 * not yet active, so check and re-issue it once. */
	if (!(rd(usb.mac, U3D_TXQCSR(USB_EP_BULK_IN_NUM)) & QMU_Q_ACTIVE))
		wr(usb.mac, U3D_TXQCSR(USB_EP_BULK_IN_NUM), QMU_Q_RESUME);
	if (usb.tx_packets == 0 && usb.tx_errors == 0)
		printf("PEARL USB: tx0 gpd=%llx buf=%llx len=%u q=%04x\n",
		    (unsigned long long)usb.gpd_pa, (unsigned long long)pa, len,
		    rd(usb.mac, U3D_TXQCSR(USB_EP_BULK_IN_NUM)) & 0xffffU);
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
    if(!line)return -1;
    while(n<256 && line[n])++n;
    if(!n || n==256)return -1;
    pearl_usb_console_write(line,(int)n);
    return pearl_usb_log_checkpoint();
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

	usb.log_pos = __atomic_load_n(&usb_console_committed, __ATOMIC_ACQUIRE);
	if (usb.log_pos > 4096)
		usb.log_pos -= 4096;
	else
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
		if (usb.configured && usb.tx_ready) {
			usb_tx_poll();
			if (!usb.tx_busy) {
				uint32_t n = usb_console_copy(&usb.log_pos,
				    chunk, sizeof(chunk));
				if (n)
					(void)usb_tx_queue((const uint8_t *)chunk, n);
			}
		}
		tsleep(&usb_started, PZERO, "pearlusb", 1);
	}
}

/* ------------------------------------------------------------------ */
/* controller init                                                     */

static void
usb_ep0_arm(void)
{
	uint32_t csr = rd(usb.mac, U3D_EP0CSR) & EP0_W1C_BITS;
	csr &= ~(EP0_MAXPKTSZ_MSK | EP0_DPHTX);
	csr |= 8;
	wr(usb.mac, U3D_EP0CSR, csr);
	wr(usb.mac, U3D_EPIESR, EP0ISR | SETUPENDISR);
	printf("PEARL USB: EP0 armed csr=%04x\n",
	    rd(usb.mac, U3D_EP0CSR) & 0xffffU);
	usb.ep0_state = EP0_SETUP;
	usb.ep0_len = 0;
	usb.ep0_sent = 0;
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
	if (intr & 0x4) { /* RESET_INTR */
		wr(usb.mac, U3D_COMMON_USB_INTR, intr);
		usb.configured = 0;
		wr(usb.mac, U3D_DEVICE_CONF, 0);
		/* A bus reset can drop the HS/soft-connect and PHY device strap.
		 * Re-apply them before re-arming EP0, so the host's reset/address
		 * sequence sees a high-speed peripheral again. */
		usb_clrbits(usb.mac, U3D_POWER_MANAGEMENT, (1U << 5));
		/* Full write, not setbits: the bootloader may have left the
		 * FIFO_ACCESS test bit set, which stops the EP0 FIFO pointer from
		 * advancing. Clear every test bit except FORCE_FS. */
		wr(usb.mac, U3D_USB2_TEST_MODE, (1U << 5));
		usb_setbits(usb.mac, U3D_POWER_MANAGEMENT,
		    (1U << 6) | (1U << 0));
		{
			uint32_t u2 = rd(usb.ippc, IPPC_U2_CTRL0);
			u2 &= ~IPPC_U2_OTG_SEL;
			u2 |= IPPC_U2_FORCE_IDDIG | IPPC_U2_RG_IDDIG;
			wr(usb.ippc, IPPC_U2_CTRL0, u2);
			uint32_t misc = rd(usb.mac, U3D_MISC_CTRL);
			misc |= MISC_VBUS_FRC_EN | MISC_VBUS_ON;
			wr(usb.mac, U3D_MISC_CTRL, misc);
			uint32_t dtm1 = rd(usb.phy, PHY_U2PHYDTM1);
			dtm1 |= PHY_DTM1_FORCE_IDDIG | PHY_DTM1_RG_IDDIG |
			    PHY_DTM1_VBUSVALID | PHY_DTM1_AVALID;
			dtm1 &= ~PHY_DTM1_SESSEND;
			wr(usb.phy, PHY_U2PHYDTM1, dtm1);
		}
		usb_ep0_arm();
	}
}

static void
usb_hw_start(void)
{
	uint32_t u2, misc;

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
	uint32_t dtm0 = rd(usb.phy, PHY_U2PHYDTM0);
	dtm0 &= ~((1U << 26) | (1U << 18) | 0x3f000U | 0xccU);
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
	acr6 &= ~(0xfU << 4);
	acr6 |= (0xbU << 4);
	wr(usb.phy, PHY_USBPHYACR6, acr6 & ~(1U << 23));
	/* Force device IDDIG and VBUS/AVALID, release SESSEND. */
	dtm1 = rd(usb.phy, PHY_U2PHYDTM1);
	dtm1 |= PHY_DTM1_FORCE_IDDIG | PHY_DTM1_RG_IDDIG |
	    PHY_DTM1_VBUSVALID | PHY_DTM1_AVALID;
	dtm1 &= ~PHY_DTM1_SESSEND;
	wr(usb.phy, PHY_U2PHYDTM1, dtm1);
	/* Keep the PHY VBUS comparator enabled. */
	wr(usb.phy, PHY_USBPHYACR6, rd(usb.phy, PHY_USBPHYACR6) | (1U << 20));

	/* Wait for the USB reference/PLL state left by the bootloader. */
	for (unsigned i = 0; i < 1000; i++) {
		uint32_t sts = rd(usb.ippc, IPPC_PW_STS1);
		if ((sts & ((1U << 10) | (1U << 8) | 1U)) ==
		    ((1U << 10) | (1U << 8) | 1U))
			break;
		delay(100);
	}

	/* MAC reset/init for high-speed device. */
	wr(usb.mac, U3D_LV1IECR, ~0U);
	wr(usb.mac, U3D_EPIECR, ~0U);
	wr(usb.mac, U3D_EPISR, ~0U);
	wr(usb.mac, U3D_COMMON_USB_INTR, ~0U);
	wr(usb.mac, U3D_DEV_LINK_INTR, ~0U);
	wr(usb.mac, U3D_QISAR0, ~0U);
	wr(usb.mac, U3D_DEVICE_CONF, 0);
	/* Vendor mtu3_regs_init: new QMU format for HW >= 0x1003. Missing this
	 * leaves the FIFO/QMU in the old format and can stall EP0 FIFO reads. */
	if (usb.gen2cp)
		wr(usb.mac, U3D_QFCR, ~0U);
	usb_clrbits(usb.mac, U3D_MISC_CTRL, MISC_VBUS_ON | MISC_VBUS_FRC_EN);
	usb_clrbits(usb.mac, U3D_USB3_CONFIG, 1);
	usb_clrbits(usb.mac, U3D_POWER_MANAGEMENT, (1U << 5)); /* HS_ENABLE */
	/* Full write to clear an inherited FIFO_ACCESS (bit 6), which keeps the
	 * EP0 FIFO returning the first word instead of advancing. */
	wr(usb.mac, U3D_USB2_TEST_MODE, (1U << 5)); /* FORCE_FS */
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

	/* EP1 TX FIFO allocation must be visible before EP3 uses its slot. */
	usb_ep_config(1, 1, TYPE_INT, 16, 10, 64, 9, 1);

	/* Force VBUS valid. */
	u2 = rd(usb.ippc, IPPC_U2_CTRL0);
	u2 &= ~IPPC_U2_OTG_SEL;
	wr(usb.ippc, IPPC_U2_CTRL0, u2);
	misc = rd(usb.mac, U3D_MISC_CTRL);
	misc |= MISC_VBUS_FRC_EN | MISC_VBUS_ON;
	wr(usb.mac, U3D_MISC_CTRL, misc);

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
}

static void
usb_poll_thread(__unused void *arg, __unused wait_result_t wr)
{
	usb_hw_start();
	usb.ui_stage = 2;
	usb_ui_status();
	printf("PEARL USB: MTU3 device initialized (trunk 0x%x, epinfo 0x%x)\n",
	    usb.hw_version, usb.epinfo);

	for (;;) {
		usb_poll_link();
		usb_ep0_poll();
		usb.ui_stage = 3;
		usb_ui_status();
		tsleep(&usb_started, PZERO, "pearlusbpoll", 1);
	}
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

	usb.mac = (volatile uint32_t *)ml_io_map(USB_MAC_PA, USB_MAC_SIZE);
	usb.ippc = (volatile uint32_t *)ml_io_map(USB_IPPC_PA, USB_IPPC_SIZE);
	usb.phy = (volatile uint32_t *)ml_io_map(USB_PHY_PA, USB_PHY_SIZE);
	if (!usb.mac || !usb.ippc || !usb.phy) {
		printf("PEARL USB: register map failed\n");
		usb.ui_stage = 10;
		yukino_ui_wifi("USB map failed");
		return;
	}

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
	usb.gpd = (struct qmu_gpd *)usb.dma;
	usb.gpd_pa = usb.dma_pa;
	usb.txbuf = usb.dma + 0x1000;
	usb.txbuf_pa = usb.dma_pa + 0x1000;
	usb_gpd_init_ring();

	usb.ui_stage = 1;
	usb.hw_version = (rd(usb.ippc, IPPC_HW_SUB_ID) >> 16) & 0xffff;
	usb.epinfo = rd(usb.mac, U3D_CAP_EPINFO);
	usb.gen2cp = usb.hw_version >= 0x1003;
	usb.ep0_len = 0;
	usb.ep0_sent = 0;
	usb.ep0_state = EP0_SETUP;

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

