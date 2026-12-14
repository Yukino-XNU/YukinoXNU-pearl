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
#include <stdarg.h>
#include <sys/kernel.h>
#include <sys/proc.h>
#include <sys/errno.h>
#include <sys/types.h>
#include <sys/fcntl.h>
#include <sys/uio.h>
#include <sys/uio_internal.h>
#include <sys/vnode.h>
#include <sys/namei.h>
#include <sys/vnode_if.h>
#include <sys/mount.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <kern/debug.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <mach/mach_time.h>
#include <vm/vm_kern.h>
#include <vm/pmap.h>
#include <machine/machine_routines.h>
#include <arm/caches_internal.h>
#include <arm/memory_types.h>
#include <lk/xnu_irq.h>
#include <lk/pearl_cdc_control.h>
#include <lk/xnu_power.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#if MACH_KDP && CONFIG_KDP_INTERACTIVE_DEBUGGING
#include <kdp/kdp_en_debugger.h>
#include "../../osfmk/kdp/kdp_protocol.h"
#include <libkern/zlib.h>
extern void kdp_reset(void);
extern void yukino_pstore_append(const char *, unsigned);
#endif

bool pearl_usb_kdp_active(void);
bool pearl_usb_kdp_expired(void);

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, unsigned int);
extern vnode_t vfs_rootvnode(void);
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
#define U3D_RXQHIAR(n)          (U3D_RXQHIAR1 + ((n) - 1) * 4)
#define U3D_RXQCSR(n)           (U3D_RXQCSR1 + ((n) - 1) * 0x10)
#define U3D_RXQSAR(n)           (U3D_RXQSAR1 + ((n) - 1) * 0x10)
#define U3D_RXQCPR(n)           (U3D_RXQCPR1 + ((n) - 1) * 0x10)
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
#define PHY_V2_U2FREQ           0x100
#define PHY_U2FREQ_FMCR0        (PHY_V2_U2FREQ + 0x00)
#define PHY_U2FREQ_VALUE        (PHY_V2_U2FREQ + 0x0c)
#define PHY_U2FREQ_FMMONR1      (PHY_V2_U2FREQ + 0x10)
#define PHY_PA5_HSTX_SRCAL_EN   (1U << 15)
#define PHY_PA5_HSTX_SRCTRL     (0x7U << 12)
#define PHY_FM_FRCK_EN          (1U << 8)
#define PHY_FM_FREQDET_EN       (1U << 24)
#define PHY_FM_VALID            (1U << 0)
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
#define USB_EP_CDC_OUT          4
#define USB_EP_CDC_IN           5

#define CFG_TOTAL               67
#define CFG_TOTAL_BOTH          98
#define DMA_SIZE                0x40000
#define GPD_COUNT               8
#define GPD_SIZE                16
#define GPD_STRIDE              64
#define TX_BUF_SIZE             1024
/* CDC has one in-flight TX descriptor. Reuse its existing DMA window for
 * a full file chunk once the descriptor and QMU current pointer advance. */
#define CDC_TX_BUF_SIZE         (GPD_COUNT * TX_BUF_SIZE)
#define CDC_TX_POLL_US          125U
#define CDC_TX_TIMEOUT_SEC      5U
#define USB_EP0_MAX_PACKET      64
#define USB_FS_BULK_MAX_PACKET  64
#define USB_HS_BULK_MAX_PACKET  512
#define USB_CDC_NOTIFY_PACKET   16
#define USB_FS_NOTIFY_INTERVAL  10
#define USB_HS_NOTIFY_INTERVAL  7  /* 2^(7-1) microframes = 8 ms */
#define USB_LINK_SPEED_MASK     7U
#define USB_LINK_HIGH_SPEED     3U
#define USB_FIFO_UNIT           512
#define RX_GPD_COUNT            16
#define RX_BUF_SIZE             8192
#define CDC_RX_GPD_COUNT        8
#define CDC_RX_BUF_SIZE         4096
#define SHELL_RX_SIZE           0x20000
#define SHELL_LINE_SIZE         256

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
	uint32_t config_generation;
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
	uint32_t ep0_control; /* 1=control reply, 2=control request */
	const uint8_t *ep0_ptr;
	uint8_t ep0_buf[256];
	uint8_t line_coding[7];
	uint32_t line_coding_valid;
	uint64_t log_pos;
	uint64_t log_file_pos;   /* console ring cursor */
	uint64_t log_file_off;   /* append offset in the HFS file */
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
	uint32_t phy_in_acr0, phy_in_acr1, phy_in_acr5, phy_in_acr6;
	uint32_t phy_in_dtm0, phy_in_dtm1, phy_in_fm;
	uint32_t phy_out_acr0, phy_out_acr5, phy_out_dtm0, phy_out_dtm1;
	int hs_fm, hs_calib;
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
static struct qmu_gpd *rx_gpd;
static uint64_t rx_gpd_pa;
static uint8_t *rxbuf;
static uint64_t rxbuf_pa;
static struct qmu_gpd *cdc_tx_gpd;
static uint64_t cdc_tx_gpd_pa;
static uint8_t *cdc_txbuf;
static uint64_t cdc_txbuf_pa;
static uint32_t cdc_tx_busy, cdc_tx_enq, cdc_tx_index, cdc_tx_ready;
static uint32_t cdc_tx_wait, cdc_tx_diag, cdc_tx_packets, cdc_tx_errors;
static struct qmu_gpd *cdc_rx_gpd;
static uint64_t cdc_rx_gpd_pa;
static uint8_t *cdc_rxbuf;
static uint64_t cdc_rxbuf_pa;
static uint32_t cdc_rx_index, cdc_rx_ready;
static uint32_t rx_index;
static uint32_t rx_ready;
static uint8_t shell_rx[SHELL_RX_SIZE];
static volatile uint32_t shell_rx_head;
static volatile uint32_t shell_rx_tail;
static char shell_line[SHELL_LINE_SIZE];
static unsigned shell_line_len;
static int shell_started;
static int shell_dtr;
static int shell_quiet;
static int shell_trace_on;
static int usb_apple_mode;
static int usb_composite_mode;
static int usb_cdc_mode;
static int usb_high_speed;
static uint8_t apple_rx_buf[512];
static unsigned apple_rx_len;
static int apple_version_done;
#define APPLE_CONN_MAX 8
#define APPLE_TX_PENDING_SLOTS 8
#define APPLE_LOCKDOWN_PORT 62078
#define APPLE_AFC_PORT 62079
#define APPLE_AFC2_PORT 62080
#define APPLE_SSH_PORT 22
#define APPLE_SSH_BANNER "SSH-2.0-PearlUSB\r\n"
#define AFC_MARKER_PATH "/iTunes_Control/iTunes/i4tools2.acc"
static const char afc_marker_data[] = "i4tools\n";
#define AFC_HEADER_SIZE 40
#define AFC_RX_BUF_SIZE 512
struct apple_conn {
    uint16_t sport;
    uint16_t dport;
    uint16_t mux_tx;
    uint32_t host_seq;
    uint32_t dev_seq;
    uint16_t synack_muxrx;
    uint8_t active;
    uint8_t synack_wait;
    uint8_t ssh_banner_sent;
    uint8_t afc_rx[AFC_RX_BUF_SIZE];
    uint32_t afc_rx_len;
};
static struct apple_conn apple_conns[APPLE_CONN_MAX];
static uint8_t apple_tx_pending[APPLE_TX_PENDING_SLOTS][1024];
static unsigned apple_tx_pending_len[APPLE_TX_PENDING_SLOTS];
static unsigned apple_tx_pending_head;
static unsigned apple_tx_pending_tail;
static unsigned apple_tx_pending_count;
static uint32_t apple_session_seq;
static unsigned apple_tcp_logged;
static unsigned apple_afc_logged;
static unsigned apple_pkt_logged;
static unsigned apple_gpd_logged;

static int usb_rx_start(void);
static void usb_rx_poll(void);
static int usb_cdc_tx_start(void);
static int usb_cdc_rx_start(void);
static void usb_cdc_tx_poll(void);
static void usb_cdc_rx_poll(void);
static int usb_cdc_tx_queue(const uint8_t *, unsigned);
static void pearlsh_poll(void);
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
#define USB_ENDPOINT_XFER_MASK    3U
#define USB_ENDPOINT_XFER_BULK    2U
#define USB_ENDPOINT_XFER_INT     3U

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

static const uint8_t usb_device_desc_apple[18] = {
	18, USB_DT_DEVICE,
	0x00, 0x02,
	0x00, 0x00, 0x00,
	USB_EP0_MAX_PACKET,
	0xac, 0x05,             /* idVendor 0x05ac (Apple) */
	0xa8, 0x12,             /* idProduct 0x12a8 (iPhone) */
	0x00, 0x01,
	1, 2, 3,
	1,
};

static const uint8_t usb_config_desc_apple[32] = {
	/* configuration */
	9, USB_DT_CONFIG, 32, 0,
	1,                      /* interfaces */
	1,                      /* configuration value */
	0,
	0x80, 0x32,

	/* Apple Mobile Device interface */
	9, USB_DT_INTERFACE, 0, 0, 2, 0xff, 0xfe, 0x02, 0,
	/* EP2 OUT, bulk, 64 */
	7, USB_DT_ENDPOINT, 0x02, 0x02, 0x40, 0x00, 0x00,
	/* EP3 IN, bulk, 64 */
	7, USB_DT_ENDPOINT, 0x83, 0x02, 0x40, 0x00, 0x00,
};

static const uint8_t usb_config_desc_both[CFG_TOTAL_BOTH] = {
	/* configuration */
	9, USB_DT_CONFIG, CFG_TOTAL_BOTH & 0xff, CFG_TOTAL_BOTH >> 8,
	3,                      /* interfaces */
	1,                      /* configuration value */
	0,
	0x80, 0x32,

	/* Apple Mobile Device interface 0: EP2 OUT / EP3 IN */
	9, USB_DT_INTERFACE, 0, 0, 2, 0xff, 0xfe, 0x02, 0,
	7, USB_DT_ENDPOINT, 0x02, 0x02, 0x40, 0x00, 0x00,
	7, USB_DT_ENDPOINT, 0x83, 0x02, 0x40, 0x00, 0x00,

	/* CDC IAD: interfaces 1 and 2 */
	8, 0x0b, 1, 2, 0x02, 0x02, 0x01, 0,

	/* CDC control interface 1 */
	9, USB_DT_INTERFACE, 1, 0, 1, 0x02, 0x02, 0x01, 0,
	5, 0x24, 0x00, 0x10, 0x01,
	5, 0x24, 0x01, 0x00, 0x02,
	4, 0x24, 0x02, 0x02,
	5, 0x24, 0x06, 0x01, 0x02,
	7, USB_DT_ENDPOINT, 0x81, 0x03, 0x10, 0x00, 0x0a,

	/* CDC data interface 2: EP4 OUT / EP5 IN */
	9, USB_DT_INTERFACE, 2, 0, 2, 0x0a, 0x00, 0x00, 0,
	7, USB_DT_ENDPOINT, 0x04, 0x02, 0x40, 0x00, 0x00,
	7, USB_DT_ENDPOINT, 0x85, 0x02, 0x40, 0x00, 0x00,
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

static uint8_t usb_string_buf[128];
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
		uint64_t buf = usb.txbuf_pa + (usb_apple_mode ? i * TX_BUF_SIZE : 0);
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

static struct qmu_gpd *
usb_cdc_gpd_at(unsigned index)
{
    return (struct qmu_gpd *)((uint8_t *)cdc_tx_gpd + index * GPD_STRIDE);
}

static uint64_t
usb_cdc_tx_current(void)
{
    uint32_t low = rd(usb.mac, U3D_TXQCPR(USB_EP_CDC_IN));
    uint32_t high = rd(usb.mac, U3D_TXQHIAR(USB_EP_CDC_IN));
    return (uint64_t)low | ((uint64_t)((high >> 8) & 0xfU) << 32);
}

static void
usb_cdc_gpd_init_ring(void)
{
    bzero(cdc_tx_gpd, GPD_COUNT * GPD_STRIDE);
    for (unsigned i = 0; i < GPD_COUNT; i++) {
        uint64_t next = cdc_tx_gpd_pa +
            (uint64_t)((i + 1) % GPD_COUNT) * GPD_STRIDE;
        struct qmu_gpd *g = usb_cdc_gpd_at(i);
        g->dw0_info = usb_gpd_tx_ext(cdc_txbuf_pa, next);
        g->next_gpd = (uint32_t)next;
        g->buffer = (uint32_t)cdc_txbuf_pa;
    }
    usb_cache_clean(cdc_tx_gpd, GPD_COUNT * GPD_STRIDE);
}

static void
usb_cdc_tx_resume(void)
{
    wr(usb.mac, U3D_TXQCSR(USB_EP_CDC_IN), QMU_Q_RESUME);
    if (!(rd(usb.mac, U3D_TXQCSR(USB_EP_CDC_IN)) & QMU_Q_ACTIVE))
        wr(usb.mac, U3D_TXQCSR(USB_EP_CDC_IN), QMU_Q_RESUME);
}

static int
usb_cdc_tx_stop(void)
{
    cdc_tx_ready = 0;
    if (rd(usb.mac, U3D_TXQCSR(USB_EP_CDC_IN)) & QMU_Q_ACTIVE) {
        wr(usb.mac, U3D_TXQCSR(USB_EP_CDC_IN), QMU_Q_STOP);
        usb_setbits(usb.mac, U3D_TX1CSR0 +
            (USB_EP_CDC_IN - 1) * 0x10, TX_FLUSHFIFO);
        unsigned spin;
        for (spin = 0; spin < 1000; ++spin) {
            if (!(rd(usb.mac, U3D_TXQCSR(USB_EP_CDC_IN)) & QMU_Q_ACTIVE))
                break;
            delay(1);
        }
        if (spin == 1000) {
            printf("PEARL USB: CDC QMU STOP timeout\n");
            return -1;
        }
    }
    usb_setbits(usb.mac, U3D_TX1CSR0 +
        (USB_EP_CDC_IN - 1) * 0x10, TX_FLUSHFIFO);
    wr(usb.mac, U3D_QISAR0, QMU_TX_DONE_INT(USB_EP_CDC_IN));
    cdc_tx_busy = 0;
    cdc_tx_enq = 0;
    cdc_tx_index = 0;
    cdc_tx_wait = 0;
    return 0;
}

static int
usb_cdc_tx_start(void)
{
    if (rd(usb.mac, U3D_TXQCSR(USB_EP_CDC_IN)) & QMU_Q_ACTIVE)
        return -1;
    usb_cdc_gpd_init_ring();
    wr(usb.mac, U3D_TXQSAR(USB_EP_CDC_IN), (uint32_t)cdc_tx_gpd_pa);
    uint32_t high = rd(usb.mac, U3D_TXQHIAR(USB_EP_CDC_IN));
    high = (high & ~0xfU) | (uint32_t)((cdc_tx_gpd_pa >> 32) & 0xfU);
    wr(usb.mac, U3D_TXQHIAR(USB_EP_CDC_IN), high);
    usb_setbits(usb.mac, U3D_QCR1, QMU_TX_ZLP(USB_EP_CDC_IN));
    wr(usb.mac, U3D_QISAR0, QMU_TX_DONE_INT(USB_EP_CDC_IN));
    wr(usb.mac, U3D_QIESR0, QMU_TX_DONE_INT(USB_EP_CDC_IN));
    wr(usb.mac, U3D_TQERRIESR0, QMU_TX_LEN_ERR(USB_EP_CDC_IN) |
        QMU_TX_CS_ERR(USB_EP_CDC_IN));
    wr(usb.mac, U3D_TXQCSR(USB_EP_CDC_IN), QMU_Q_START);
    cdc_tx_enq = 0;
    cdc_tx_busy = 0;
    cdc_tx_index = 0;
    cdc_tx_packets = 0;
    cdc_tx_errors = 0;
    cdc_tx_wait = 0;
    cdc_tx_diag = 0;
    cdc_tx_ready = 1;
    printf("PEARL USB: cdc tx start gpd=%llx buf=%llx q=%04x\n",
        (unsigned long long)cdc_tx_gpd_pa,
        (unsigned long long)cdc_txbuf_pa,
        rd(usb.mac, U3D_TXQCSR(USB_EP_CDC_IN)) & 0xffffU);
    return 0;
}

static int
usb_link_is_high_speed(void)
{
	return (rd(usb.mac, U3D_DEVICE_CONF) & USB_LINK_SPEED_MASK) ==
	    USB_LINK_HIGH_SPEED;
}

static unsigned
usb_bulk_max_packet(int high_speed)
{
	return high_speed ? USB_HS_BULK_MAX_PACKET : USB_FS_BULK_MAX_PACKET;
}

static int
usb_rx_stop(unsigned endpoint)
{
	uint32_t queue = U3D_RXQCSR(endpoint);
	if (rd(usb.mac, queue) & QMU_Q_ACTIVE) {
		wr(usb.mac, queue, QMU_Q_STOP);
		for (unsigned elapsed = 0; elapsed < 1000; ++elapsed) {
			if (!(rd(usb.mac, queue) & QMU_Q_ACTIVE))
				break;
			delay(1);
		}
		if (rd(usb.mac, queue) & QMU_Q_ACTIVE) {
			printf("PEARL USB: RX EP%u QMU STOP timeout\n", endpoint);
			return -1;
		}
	}
	wr(usb.mac, U3D_QISAR0, QMU_RX_DONE_INT(endpoint));
	return 0;
}

static int
usb_stop_data_endpoints(void)
{
	usb.config_generation++;
	int failed = usb_tx_stop();
	rx_ready = 0;
	failed |= usb_rx_stop(USB_EP_BULK_OUT);
	if (usb_composite_mode) {
		failed |= usb_cdc_tx_stop();
		cdc_rx_ready = 0;
		failed |= usb_rx_stop(USB_EP_CDC_OUT);
	}
	return failed;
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

void
pearl_usb_phy_line(char *out, unsigned size)
{
	if (!out || !size)
		return;
	if (!usb.mac || !usb.phy) {
		snprintf(out, size, "USB PHY not ready");
		return;
	}
	snprintf(out, size,
	    "USB PHY spd=%u conf=%08x pm=%08x in[acr0=%08x acr1=%08x acr5=%08x acr6=%08x dtm0=%08x dtm1=%08x fm=%u] out[acr0=%08x acr5=%08x dtm0=%08x dtm1=%08x] hs_fm=%d cal=%d",
	    rd(usb.mac, U3D_DEVICE_CONF) & 0x7,
	    rd(usb.mac, U3D_DEVICE_CONF),
	    rd(usb.mac, U3D_POWER_MANAGEMENT),
	    usb.phy_in_acr0, usb.phy_in_acr1, usb.phy_in_acr5,
	    usb.phy_in_acr6, usb.phy_in_dtm0, usb.phy_in_dtm1,
	    usb.phy_in_fm, usb.phy_out_acr0, usb.phy_out_acr5,
	    usb.phy_out_dtm0, usb.phy_out_dtm1,
	    usb.hs_fm, usb.hs_calib);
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
	uint32_t bulk_in2;
	uint32_t bulk_out2;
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
	if (!layout || tx_bytes > 0x20000U || rx_bytes > 0x20000U)
		return -1;
	if (usb_composite_mode) {
		/* Slot 0: CDC notification. Slot 1: Apple bulk. Slot 2: CDC bulk. */
		if (tx_units < 5 || rx_units < 4)
			return -1;
		layout->interrupt_in = tx_base;
		layout->bulk_in = tx_base + USB_FIFO_UNIT;
		layout->bulk_in2 = tx_base + USB_FIFO_UNIT +
		    2 * USB_FIFO_UNIT;
		layout->bulk_out = rx_base;
		layout->bulk_out2 = rx_base + 2 * USB_FIFO_UNIT;
		return 0;
	}
	if (tx_units < 3 || rx_units < 2)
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
	if (usb_stop_data_endpoints())
		return -1;
	int high_speed = usb_link_is_high_speed();
	unsigned bulk_maxp = usb_bulk_max_packet(high_speed);
	unsigned notify_interval = high_speed ? USB_HS_NOTIFY_INTERVAL :
	    USB_FS_NOTIFY_INTERVAL;
	if (!usb_apple_mode || usb_composite_mode)
		usb_ep_config(USB_EP_INT_IN, 1, TYPE_INT, USB_CDC_NOTIFY_PACKET,
		    notify_interval, layout.interrupt_in, 9, 0);
	usb_ep_config(USB_EP_BULK_OUT, 0, TYPE_BULK, bulk_maxp, 0,
	    layout.bulk_out, 9, 1);
	usb_ep_config(USB_EP_BULK_IN_NUM, 1, TYPE_BULK, bulk_maxp, 0,
	    layout.bulk_in, 9, 1);
	if (usb_composite_mode) {
		usb_ep_config(USB_EP_CDC_OUT, 0, TYPE_BULK, bulk_maxp, 0,
		    layout.bulk_out2, 9, 1);
		usb_ep_config(USB_EP_CDC_IN, 1, TYPE_BULK, bulk_maxp, 0,
		    layout.bulk_in2, 9, 1);
	}
	if (usb_tx_start() || usb_rx_start() ||
	    (usb_composite_mode && (usb_cdc_tx_start() || usb_cdc_rx_start()))) {
		(void)usb_stop_data_endpoints();
		return -1;
	}
	printf("PEARL USB: shell state rx=%u tx=%u\n", rx_ready, usb.tx_ready);
	printf("PEARL USB: FIFO separate=%u int=%x/512 in=%x/1024 out=%x/1024",
	    usb.u3_ip, layout.interrupt_in, layout.bulk_in, layout.bulk_out);
	if (usb_composite_mode)
		printf(" cdc-in=%x/1024 cdc-out=%x/1024",
		    layout.bulk_in2, layout.bulk_out2);
	printf("\n");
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
	usb.ep0_control = 0;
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

static const uint8_t *
usb_config_descriptor(unsigned type, unsigned *len)
{
	const uint8_t *src;
	unsigned base_len;
	if (usb_composite_mode) {
		src = usb_config_desc_both;
		base_len = sizeof(usb_config_desc_both);
	} else if (usb_apple_mode) {
		src = usb_config_desc_apple;
		base_len = sizeof(usb_config_desc_apple);
	} else {
		src = usb_config_desc;
		base_len = sizeof(usb_config_desc);
	}
	*len = base_len;
	int high_speed = usb_link_is_high_speed();
	if (type == USB_DT_OTHER_SPEED_CONFIG)
		high_speed = !high_speed;
	if (!high_speed && type == USB_DT_CONFIG)
		return src;

	static uint8_t config[CFG_TOTAL_BOTH];
	memcpy(config, src, base_len);
	config[1] = (uint8_t)type;
	if (high_speed) {
		for (unsigned i = 0; i + 1 < base_len; i += config[i]) {
			if (config[i] < 2 || config[i] > base_len - i)
				break;
			if (config[i + 1] != USB_DT_ENDPOINT || config[i] < 7)
				continue;
			unsigned transfer = config[i + 3] & USB_ENDPOINT_XFER_MASK;
			if (transfer == USB_ENDPOINT_XFER_BULK) {
				config[i + 4] = USB_HS_BULK_MAX_PACKET & 0xff;
				config[i + 5] = USB_HS_BULK_MAX_PACKET >> 8;
			} else if (transfer == USB_ENDPOINT_XFER_INT) {
				config[i + 6] = USB_HS_NOTIFY_INTERVAL;
			}
		}
	}
	return config;
}

static void
usb_get_descriptor(uint16_t wvalue, uint16_t wlength)
{
	unsigned type = (wvalue >> 8) & 0xff;
	unsigned index = wvalue & 0xff;
	const uint8_t *data = NULL;
	unsigned len = 0;
	static unsigned speed_logged;

	if (speed_logged < 4) {
		speed_logged++;
		printf("PEARL USB: descriptor speed=%u devconf=%08x\n",
		    rd(usb.mac, U3D_DEVICE_CONF) & 0x7,
		    rd(usb.mac, U3D_DEVICE_CONF));
	}

	switch (type) {
	case USB_DT_DEVICE:
		data = usb_apple_mode ? usb_device_desc_apple : usb_device_desc;
		len = usb_apple_mode ? sizeof(usb_device_desc_apple) :
		    sizeof(usb_device_desc);
		break;
	case USB_DT_CONFIG:
	case USB_DT_OTHER_SPEED_CONFIG:
		if (index != 0 ||
		    (type == USB_DT_OTHER_SPEED_CONFIG && !usb_high_speed)) {
			usb_ep0_stall(0);
			return;
		}
		data = usb_config_descriptor(type, &len);
		break;
	case USB_DT_DEVICE_QUALIFIER:
		if (usb_high_speed && !index) {
			data = usb_qualifier_desc;
			len = sizeof(usb_qualifier_desc);
		}
		break;
	case USB_DT_STRING:
		if (index == 0) {
			data = usb_lang_desc;
			len = sizeof(usb_lang_desc);
		} else if (index == 1) {
			data = usb_make_string(usb_apple_mode ? "Apple Inc." :
			    "MediaTek", usb_string_buf, sizeof(usb_string_buf));
			len = usb_string_len;
		} else if (index == 2) {
			data = usb_make_string(usb_apple_mode ? "iPhone" :
			    "Pearl XNU Serial", usb_string_buf,
			    sizeof(usb_string_buf));
			len = usb_string_len;
		} else if (index == 3) {
			data = usb_make_string(usb_apple_mode ?
			    "0000803000000000000000000000000000000000" : "0001",
			    usb_string_buf, sizeof(usb_string_buf));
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
			    (wValue == 0 && usb_stop_data_endpoints())) {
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

	/* SXNU1 framing over vendor EP0 on the existing CDC device. Device
	 * recipient avoids detaching the active cdc_acm console interface. */
	if (usb_cdc_mode && bmRequestType == 0xc0 && bRequest == PEARL_CONTROL_SHOT_GET &&
	    wValue == PEARL_CONTROL_MAGIC && wLength == 4096) {
		unsigned bytes=0;
		const unsigned char *data=pearl_cdc_control_shot_reply(wIndex,&bytes);
		if (!data || !bytes || bytes>4096) { usb_ep0_stall(0); return; }
		usb_ep0_send(data,bytes,wLength);
		return;
	}
	if (usb_cdc_mode && bmRequestType == 0xc0 && bRequest == PEARL_CONTROL_GET &&
	    wValue == PEARL_CONTROL_MAGIC && !wIndex) {
		unsigned bytes;
		const unsigned char *reply = pearl_cdc_control_reply(&bytes);
		if (!bytes || wLength < bytes) {
			usb_ep0_stall(0);
			return;
		}
		usb.ep0_control = 1;
		usb_ep0_send(reply, bytes, wLength);
		return;
	}
	if (usb_cdc_mode && bmRequestType == 0x40 && bRequest == PEARL_CONTROL_SEND &&
	    wValue == PEARL_CONTROL_MAGIC && !wIndex && wLength && wLength <= 128) {
		usb.ep0_control = 2;
		usb.ep0_state = EP0_RX;
		usb.ep0_len = wLength;
		usb.ep0_sent = 0;
		return;
	}
	/* The composite descriptor reserves interface 0 for Apple USB. */
	if ((bmRequestType & USB_TYPE_MASK) == 0x20 &&
	    (bmRequestType & USB_RECIP_MASK) == USB_RECIP_INTERFACE) {
		unsigned cdc_interface = usb_composite_mode ? 1U : 0U;
		if (!usb_cdc_mode || wIndex != cdc_interface) {
			usb_ep0_stall(wLength ? 0 : EP0_SETUPPKTRDY);
			return;
		}
		switch (bRequest) {
		case 0x20: /* SET_LINE_CODING */
			if (bmRequestType != 0x21 || wValue || wLength != 7) {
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
			if (bmRequestType != 0xa1 || wValue || !wLength) {
				usb_ep0_stall(wLength ? 0 : EP0_SETUPPKTRDY);
				return;
			}
			usb_ep0_send(usb.line_coding_valid ? usb.line_coding : lc,
			    sizeof(lc), wLength);
			return;
		}
		case 0x22: /* SET_CONTROL_LINE_STATE */
		case 0x23: /* SEND_BREAK */
			if (bmRequestType != 0x21 || wLength) {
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
		if (usb.ep0_control == 2 && usb.ep0_sent != usb.ep0_len) {
			usb_ep0_stall(csr);
			return;
		}
		if (!usb.ep0_control && usb.ep0_sent >= 7) {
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
	if (usb.ep0_control == 2)
		(void)pearl_cdc_control_request(usb.ep0_buf, usb.ep0_sent);
	else if (usb.ep0_control == 1)
		pearl_cdc_control_reply_complete();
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
	unsigned capacity = usb_apple_mode ? TX_BUF_SIZE : CDC_TX_BUF_SIZE;
	if (len > capacity)
		len = capacity;

	idx = usb.tx_enq;
	g = usb_gpd_at(idx);
	unsigned offset = usb_apple_mode ? idx * TX_BUF_SIZE : 0;
	pa = usb.txbuf_pa + offset;
	uint8_t *buffer = usb.txbuf + offset;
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
	if (len % usb_bulk_max_packet(usb_link_is_high_speed()) == 0) {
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

static void
usb_cdc_tx_poll(void)
{
    uint32_t status, err;

    if (!cdc_tx_ready)
        return;
    status = rd(usb.mac, U3D_QISAR0) & QMU_TX_DONE_INT(USB_EP_CDC_IN);
    if (status)
        wr(usb.mac, U3D_QISAR0, status);

    err = rd(usb.mac, U3D_TQERRIR0) &
        (QMU_TX_LEN_ERR(USB_EP_CDC_IN) | QMU_TX_CS_ERR(USB_EP_CDC_IN));
    if (err) {
        wr(usb.mac, U3D_TQERRIR0, err);
        if (!cdc_tx_errors)
            printf("PEARL USB: cdc tx err=%08x q=%04x cpr=%llx\n",
                err, rd(usb.mac, U3D_TXQCSR(USB_EP_CDC_IN)),
                (unsigned long long)usb_cdc_tx_current());
        cdc_tx_errors++;
    }
    if (!cdc_tx_busy)
        return;

    uint64_t current = usb_cdc_tx_current();
    uint64_t next = cdc_tx_gpd_pa +
        (uint64_t)((cdc_tx_index + 1) % GPD_COUNT) * GPD_STRIDE;
    uintptr_t line = (uintptr_t)usb_cdc_gpd_at(cdc_tx_index);
    __asm__ volatile("dc ivac, %0\n\tdsb sy" :: "r"(line) : "memory");
    uint32_t info = ((volatile struct qmu_gpd *)
        usb_cdc_gpd_at(cdc_tx_index))->dw0_info;
    if (!(info & GPD_HWO) && current == next) {
        cdc_tx_busy = 0;
        cdc_tx_packets++;
        cdc_tx_wait = 0;
        return;
    }
    if (++cdc_tx_wait == 3 && cdc_tx_diag < 2) {
        cdc_tx_diag++;
        printf("PEARL USB: cdc tx busy q=%04x cpr=%llx hwo=%u qi=%08x err=%08x\n",
            rd(usb.mac, U3D_TXQCSR(USB_EP_CDC_IN)) & 0xffffU,
            (unsigned long long)current, !!(info & GPD_HWO), status, err);
    }
    if (cdc_tx_wait == 6 && cdc_tx_diag < 2) {
        cdc_tx_diag++;
        usb_cdc_tx_resume();
    }
}

static int
usb_cdc_tx_queue(const uint8_t *data, unsigned len)
{
    uint32_t idx;
    uint64_t pa;
    struct qmu_gpd *g;

    if (!cdc_tx_ready || cdc_tx_busy || !data || !len)
        return 0;
    if (len > CDC_TX_BUF_SIZE)
        len = CDC_TX_BUF_SIZE;

    idx = cdc_tx_enq;
    g = usb_cdc_gpd_at(idx);
    pa = cdc_txbuf_pa;
    memcpy(cdc_txbuf, data, len);
    usb_cache_clean(cdc_txbuf, len);

    unsigned next_index = (idx + 1) % GPD_COUNT;
    uint64_t next = cdc_tx_gpd_pa + (uint64_t)next_index * GPD_STRIDE;
    struct qmu_gpd *sentinel = usb_cdc_gpd_at(next_index);
    sentinel->dw0_info &= ~GPD_HWO;
    usb_cache_clean(sentinel, GPD_STRIDE);
    g->dw0_info = usb_gpd_tx_ext(pa, next);
    g->next_gpd = (uint32_t)next;
    g->buffer = (uint32_t)pa;
    g->dw3_info = len;
    if (len % usb_bulk_max_packet(usb_link_is_high_speed()) == 0) {
        if (usb.gen2cp)
            g->dw0_info |= GPD_ZLP;
        else
            g->dw3_info |= GPD_OLD_ZLP;
    }
    usb_cache_clean(g, GPD_STRIDE);
    __asm__ volatile("dmb sy" ::: "memory");
    g->dw0_info |= GPD_HWO | GPD_IOC;
    usb_cache_clean(g, GPD_STRIDE);

    cdc_tx_index = idx;
    cdc_tx_enq = next_index;
    cdc_tx_busy = 1;
    cdc_tx_wait = 0;
    usb_cdc_tx_resume();
    return 1;
}

/* ------------------------------------------------------------------ */
/* bulk OUT receive ring and pearlsh                                   */

static void
usb_cache_invalidate(const void *address, uint32_t len)
{
    uintptr_t start = (uintptr_t)address & ~(uintptr_t)63;
    uintptr_t end = ((uintptr_t)address + len + 63) & ~(uintptr_t)63;
    for (uintptr_t p = start; p < end; p += 64)
        __asm__ volatile("dc ivac, %0" :: "r"(p) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

static struct qmu_gpd *
usb_rx_gpd_at(unsigned index)
{
    return (struct qmu_gpd *)((uint8_t *)rx_gpd + index * GPD_STRIDE);
}

static uint8_t
usb_gpd_checksum(uint8_t *g)
{
    uint32_t sum = 1;
    g[1] = 0;
    __asm__ volatile("dsb sy" ::: "memory");
    for (unsigned i = 0; i < 16; i++)
        sum += g[i];
    return (uint8_t)(0xffu - (sum & 0xffu));
}

static void
usb_rx_arm(unsigned index)
{
    struct qmu_gpd *g = usb_rx_gpd_at(index);
    uint64_t next = rx_gpd_pa +
        (uint64_t)((index + 1) % RX_GPD_COUNT) * GPD_STRIDE;
    uint64_t buf = rxbuf_pa + (uint64_t)index * RX_BUF_SIZE;

    bzero(g, GPD_STRIDE);
    /* The RX GPD carries the buffer length in dw0[31:16], the IOC flag in
     * bit 7, and the 36-bit buffer/next extensions in byte 14. */
    g->dw0_info = (RX_BUF_SIZE << 16) | GPD_IOC;
    g->next_gpd = (uint32_t)next;
    g->buffer = (uint32_t)buf;
    ((uint8_t *)g)[14] = (uint8_t)(((buf >> 32) & 0xf) |
        (((next >> 32) & 0xf) << 4));
    ((uint8_t *)g)[1] = usb_gpd_checksum((uint8_t *)g);
    usb_cache_clean(g, GPD_STRIDE);
    g->dw0_info |= GPD_HWO;
    usb_cache_clean(g, GPD_STRIDE);
}

static int
usb_rx_start(void)
{
    if (!usb.mac || !rx_gpd || !rxbuf)
        return -1;
    if (rd(usb.mac, U3D_RXQCSR(USB_EP_BULK_OUT)) & QMU_Q_ACTIVE)
        return -1;
    bzero(rx_gpd, RX_GPD_COUNT * GPD_STRIDE);
    rx_index = 0;
    for (unsigned i = 0; i < RX_GPD_COUNT; i++)
        usb_rx_arm(i);
    wr(usb.mac, U3D_RXQHIAR(USB_EP_BULK_OUT),
        (uint32_t)((rx_gpd_pa >> 32) & 0xf));
    wr(usb.mac, U3D_RXQSAR(USB_EP_BULK_OUT), (uint32_t)rx_gpd_pa);
    wr(usb.mac, U3D_QISAR0, QMU_RX_DONE_INT(USB_EP_BULK_OUT));
    wr(usb.mac, U3D_QIESR0, QMU_RX_DONE_INT(USB_EP_BULK_OUT));
    wr(usb.mac, U3D_RQERRIR0, 0xffffffffU);
    wr(usb.mac, U3D_RXQCSR(USB_EP_BULK_OUT), QMU_Q_START);
    rx_ready = 1;
    printf("PEARL USB: rx start gpd=%llx buf=%llx q=%04x\n",
        (unsigned long long)rx_gpd_pa, (unsigned long long)rxbuf_pa,
        rd(usb.mac, U3D_RXQCSR(USB_EP_BULK_OUT)) & 0xffffU);
    printf("PEARL USB: rx regs q=%08x sar=%08x hi=%08x cpr=%08x\n",
        rd(usb.mac, U3D_RXQCSR(USB_EP_BULK_OUT)),
        rd(usb.mac, U3D_RXQSAR(USB_EP_BULK_OUT)),
        rd(usb.mac, U3D_RXQHIAR(USB_EP_BULK_OUT)),
        rd(usb.mac, U3D_RXQCPR(USB_EP_BULK_OUT)));
    return 0;
}

static int shell_rx_put(const uint8_t *data, uint32_t len);

static struct qmu_gpd *
usb_cdc_rx_gpd_at(unsigned index)
{
    return (struct qmu_gpd *)((uint8_t *)cdc_rx_gpd + index * GPD_STRIDE);
}

static void
usb_cdc_rx_arm(unsigned index)
{
    struct qmu_gpd *g = usb_cdc_rx_gpd_at(index);
    uint64_t next = cdc_rx_gpd_pa +
        (uint64_t)((index + 1) % CDC_RX_GPD_COUNT) * GPD_STRIDE;
    uint64_t buf = cdc_rxbuf_pa + (uint64_t)index * CDC_RX_BUF_SIZE;

    bzero(g, GPD_STRIDE);
    g->dw0_info = (CDC_RX_BUF_SIZE << 16) | GPD_IOC;
    g->next_gpd = (uint32_t)next;
    g->buffer = (uint32_t)buf;
    ((uint8_t *)g)[14] = (uint8_t)(((buf >> 32) & 0xf) |
        (((next >> 32) & 0xf) << 4));
    ((uint8_t *)g)[1] = usb_gpd_checksum((uint8_t *)g);
    usb_cache_clean(g, GPD_STRIDE);
    g->dw0_info |= GPD_HWO;
    usb_cache_clean(g, GPD_STRIDE);
}

static int
usb_cdc_rx_start(void)
{
    if (!usb.mac || !cdc_rx_gpd || !cdc_rxbuf)
        return -1;
    if (rd(usb.mac, U3D_RXQCSR(USB_EP_CDC_OUT)) & QMU_Q_ACTIVE)
        return -1;
    bzero(cdc_rx_gpd, CDC_RX_GPD_COUNT * GPD_STRIDE);
    cdc_rx_index = 0;
    for (unsigned i = 0; i < CDC_RX_GPD_COUNT; i++)
        usb_cdc_rx_arm(i);
    wr(usb.mac, U3D_RXQHIAR(USB_EP_CDC_OUT),
        (uint32_t)((cdc_rx_gpd_pa >> 32) & 0xf));
    wr(usb.mac, U3D_RXQSAR(USB_EP_CDC_OUT), (uint32_t)cdc_rx_gpd_pa);
    wr(usb.mac, U3D_QISAR0, QMU_RX_DONE_INT(USB_EP_CDC_OUT));
    wr(usb.mac, U3D_QIESR0, QMU_RX_DONE_INT(USB_EP_CDC_OUT));
    wr(usb.mac, U3D_RQERRIR0, 0xffffffffU);
    wr(usb.mac, U3D_RXQCSR(USB_EP_CDC_OUT), QMU_Q_START);
    cdc_rx_ready = 1;
    printf("PEARL USB: cdc rx start gpd=%llx buf=%llx q=%04x\n",
        (unsigned long long)cdc_rx_gpd_pa,
        (unsigned long long)cdc_rxbuf_pa,
        rd(usb.mac, U3D_RXQCSR(USB_EP_CDC_OUT)) & 0xffffU);
    return 0;
}

static void
usb_cdc_rx_poll(void)
{
    static unsigned cdc_rx_logged;
    if (!cdc_rx_ready || !usb.mac)
        return;
    uint32_t status = rd(usb.mac, U3D_QISAR0) &
        QMU_RX_DONE_INT(USB_EP_CDC_OUT);
    if (status)
        wr(usb.mac, U3D_QISAR0, status);
    uint32_t errors = rd(usb.mac, U3D_RQERRIR0);
    if (errors) {
        if (cdc_rx_logged < 8) {
            cdc_rx_logged++;
            printf("PEARL USB: cdc rx err=%08x q=%08x cpr=%08x\n", errors,
                rd(usb.mac, U3D_QISAR0),
                rd(usb.mac, U3D_RXQCPR(USB_EP_CDC_OUT)));
        }
        wr(usb.mac, U3D_RQERRIR0, errors);
    }

    for (unsigned n = 0; n < CDC_RX_GPD_COUNT; n++) {
        unsigned i = cdc_rx_index;
        volatile struct qmu_gpd *g = (volatile struct qmu_gpd *)
            usb_cdc_rx_gpd_at(i);
        usb_cache_invalidate((const void *)g, GPD_STRIDE);
        if (g->dw0_info & GPD_HWO)
            break;
        uint32_t len = g->dw3_info & 0xffff;
        if (len > CDC_RX_BUF_SIZE)
            len = CDC_RX_BUF_SIZE;
        usb_cache_invalidate(cdc_rxbuf + (uint64_t)i * CDC_RX_BUF_SIZE,
            CDC_RX_BUF_SIZE);
        if (!shell_rx_put(cdc_rxbuf + (uint64_t)i * CDC_RX_BUF_SIZE, len))
            break;
        usb_cdc_rx_arm(i);
        cdc_rx_index = (i + 1) % CDC_RX_GPD_COUNT;
    }

    wr(usb.mac, U3D_RXQCSR(USB_EP_CDC_OUT), QMU_Q_RESUME);
    if (!(rd(usb.mac, U3D_RXQCSR(USB_EP_CDC_OUT)) & QMU_Q_ACTIVE))
        wr(usb.mac, U3D_RXQCSR(USB_EP_CDC_OUT), QMU_Q_RESUME);
}

/* Leave a completed RX descriptor CPU-owned until the entire chunk fits. The
 * OUT queue then NAKs when it runs out of hardware-owned descriptors. */
static int
shell_rx_put(const uint8_t *data, uint32_t len)
{
    uint32_t head = shell_rx_head;
    uint32_t pending = head - __atomic_load_n(&shell_rx_tail, __ATOMIC_ACQUIRE);
    if (pending > SHELL_RX_SIZE || len > SHELL_RX_SIZE - pending)
        return 0;
    uint32_t offset = head % SHELL_RX_SIZE;
    uint32_t first = len < SHELL_RX_SIZE - offset ? len : SHELL_RX_SIZE - offset;
    memcpy(shell_rx + offset, data, first);
    memcpy(shell_rx, data + first, len - first);
    __atomic_store_n(&shell_rx_head, head + len, __ATOMIC_RELEASE);
    return 1;
}

static int
shell_rx_get(uint8_t *value)
{
    uint32_t tail = shell_rx_tail;
    if (tail == __atomic_load_n(&shell_rx_head, __ATOMIC_ACQUIRE))
        return 0;
    *value = shell_rx[tail % SHELL_RX_SIZE];
    __atomic_store_n(&shell_rx_tail, tail + 1, __ATOMIC_RELEASE);
    return 1;
}

static uint32_t
apple_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
        ((uint32_t)p[2] << 8) | p[3];
}

static void
apple_put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

static uint16_t
apple_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static int
apple_contains(const uint8_t *data, uint32_t len, const char *needle)
{
    uint32_t n = (uint32_t)strlen(needle);
    if (n > len)
        return 0;
    for (uint32_t i = 0; i + n <= len; i++)
        if (!memcmp(data + i, needle, n))
            return 1;
    return 0;
}

static void apple_send_tcp(uint16_t host_sport, uint16_t host_dport,
    uint16_t *mux_tx, uint8_t flags, uint32_t seq, uint32_t ack,
    const uint8_t *payload, uint32_t len, uint16_t mux_rx);

static void
apple_tx_pending_push(const uint8_t *data, uint32_t len)
{
    if (apple_tx_pending_count >= APPLE_TX_PENDING_SLOTS) {
        apple_tx_pending_head = (apple_tx_pending_head + 1) %
            APPLE_TX_PENDING_SLOTS;
        apple_tx_pending_count--;
        printf("PEARL APPLE: tx pending full, drop oldest\n");
    }
    unsigned slot = apple_tx_pending_tail;
    memcpy(apple_tx_pending[slot], data, len);
    apple_tx_pending_len[slot] = len;
    apple_tx_pending_tail = (slot + 1) % APPLE_TX_PENDING_SLOTS;
    apple_tx_pending_count++;
}

static void
apple_tx_flush(void)
{
    for (unsigned i = 0; i < APPLE_CONN_MAX; i++) {
        struct apple_conn *c = &apple_conns[i];
        if (!c->active || !c->synack_wait)
            continue;
        if (--c->synack_wait == 0) {
            apple_send_tcp(c->sport, c->dport, &c->mux_tx, 0x12, 0,
                c->host_seq + 1, NULL, 0, c->synack_muxrx);
            c->dev_seq = 1;
            printf("PEARL APPLE: tcp SYN/ACK delayed sport=%u dport=%u\n",
                c->sport, c->dport);
        }
    }
    while (apple_tx_pending_count && !usb.tx_busy) {
        unsigned slot = apple_tx_pending_head;
        if (!usb_tx_queue(apple_tx_pending[slot], apple_tx_pending_len[slot]))
            break;
        apple_tx_pending_head = (slot + 1) % APPLE_TX_PENDING_SLOTS;
        apple_tx_pending_count--;
    }
}

static void
apple_send_tcp(uint16_t host_sport, uint16_t host_dport,
    uint16_t *mux_tx, uint8_t flags, uint32_t seq, uint32_t ack,
    const uint8_t *payload, uint32_t len, uint16_t mux_rx)
{
    uint8_t buf[1024];
    uint32_t total = 16 + 20 + len;

    if (total > sizeof(buf)) {
        printf("PEARL APPLE: tcp frame too large total=%u\n", total);
        return;
    }
    apple_put_be32(buf, 6);
    apple_put_be32(buf + 4, total);
    apple_put_be32(buf + 8, 0xfeedface);
    buf[12] = (uint8_t)(*mux_tx >> 8);
    buf[13] = (uint8_t)*mux_tx;
    buf[14] = (uint8_t)(mux_rx >> 8);
    buf[15] = (uint8_t)mux_rx;
    (*mux_tx)++;
    uint8_t *t = buf + 16;
    t[0] = (uint8_t)(host_dport >> 8);
    t[1] = (uint8_t)host_dport;
    t[2] = (uint8_t)(host_sport >> 8);
    t[3] = (uint8_t)host_sport;
    apple_put_be32(t + 4, seq);
    apple_put_be32(t + 8, ack);
    t[12] = 5 << 4;
    t[13] = flags;
    t[14] = 0x10; t[15] = 0x00;
    if (len)
        memcpy(t + 20, payload, len);
    if (!usb_tx_queue(buf, total))
        apple_tx_pending_push(buf, total);
}

static void
apple_send_xml(struct apple_conn *c, const char *body, uint32_t host_seq,
    uint32_t host_len, uint16_t mux_rx)
{
    char xml[960];
    int n = snprintf(xml, sizeof(xml),
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
        "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">"
        "<plist version=\"1.0\"><dict>%s</dict></plist>", body);
    if (n <= 0 || n >= (int)sizeof(xml)) {
        printf("PEARL APPLE: xml too large n=%d\n", n);
        return;
    }
    uint8_t frame[4 + sizeof(xml)];
    apple_put_be32(frame, (uint32_t)n);
    memcpy(frame + 4, xml, (size_t)n);
    apple_send_tcp(c->sport, c->dport, &c->mux_tx, 0x10, c->dev_seq,
        host_seq + host_len, frame, 4 + (uint32_t)n, mux_rx);
    c->dev_seq += 4 + (uint32_t)n;
}

static uint64_t
apple_get_le64(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--)
        v = (v << 8) | p[i];
    return v;
}

static void
apple_put_le64(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < 8; i++) {
        p[i] = (uint8_t)v;
        v >>= 8;
    }
}

static uint32_t
afc_append_str(uint8_t *buf, uint32_t off, const char *s)
{
    size_t n = strlen(s) + 1;
    memcpy(buf + off, s, n);
    return off + (uint32_t)n;
}

static uint32_t
afc_append_kv(uint8_t *buf, uint32_t off, const char *key, const char *value)
{
    off = afc_append_str(buf, off, key);
    return afc_append_str(buf, off, value);
}

static int
apple_disk_usage(uint64_t *total, uint64_t *available)
{
    vnode_t root = vfs_rootvnode();
    if (!root)
        return -1;
    mount_t mp = vnode_mount(root);
    const struct vfsstatfs *s = vfs_statfs(mp);
    *total = (uint64_t)s->f_blocks * s->f_bsize;
    *available = (uint64_t)s->f_bavail * s->f_bsize;
    vnode_put(root);
    return 0;
}

static void
afc_send_packet(struct apple_conn *c, uint64_t packet_num, uint64_t operation,
    const uint8_t *payload, uint32_t payload_len, uint32_t host_seq,
    uint32_t host_len, uint16_t mux_rx)
{
    uint8_t pkt[1024];
    uint8_t err[8];
    uint32_t total = AFC_HEADER_SIZE + payload_len;

    if (total > 980) {
        apple_put_le64(err, 15); /* AFC_E_OP_NOT_SUPPORTED */
        payload = err;
        payload_len = sizeof(err);
        operation = 0x01; /* AFC_OP_STATUS */
        total = AFC_HEADER_SIZE + payload_len;
    }
    memcpy(pkt, "CFA6LPAA", 8);
    apple_put_le64(pkt + 8, total);
    apple_put_le64(pkt + 16, total);
    apple_put_le64(pkt + 24, packet_num);
    apple_put_le64(pkt + 32, operation);
    if (apple_afc_logged < 48) {
        apple_afc_logged++;
        printf("PEARL AFC: tx op=%llu len=%u\n",
            (unsigned long long)operation, payload_len);
    }
    if (payload_len)
        memcpy(pkt + AFC_HEADER_SIZE, payload, payload_len);
    apple_send_tcp(c->sport, c->dport, &c->mux_tx, 0x10, c->dev_seq,
        host_seq + host_len, pkt, total, mux_rx);
    c->dev_seq += total;
}

static void
afc_status(struct apple_conn *c, uint64_t packet_num, uint64_t code,
    uint32_t host_seq, uint32_t host_len, uint16_t mux_rx)
{
    uint8_t buf[8];
    apple_put_le64(buf, code);
    afc_send_packet(c, packet_num, 0x01, buf, sizeof(buf), host_seq,
        host_len, mux_rx);
}

static int
afc_is_dir(const char *path)
{
    return !strcmp(path, "/") || !strcmp(path, "/DCIM") ||
        !strcmp(path, "/DCIM/100APPLE") || !strcmp(path, "/PublicStaging") ||
        !strcmp(path, "/Books") || !strcmp(path, "/Downloads") ||
        !strcmp(path, "/iTunes_Control") ||
        !strcmp(path, "/iTunes_Control/iTunes");
}

static int
afc_is_file(const char *path)
{
    return !strcmp(path, AFC_MARKER_PATH);
}

static void
afc_handle(struct apple_conn *c, const uint8_t *payload, uint32_t len,
    uint64_t packet_num, uint64_t operation, uint32_t host_seq,
    uint32_t host_len, uint16_t mux_rx)
{
    if (operation == 0x0B) { /* AFC_OP_GET_DEVINFO */
        uint8_t buf[256];
        uint32_t off = 0;
        uint64_t total = 0, freeb = 0;
        char total_s[32], free_s[32];
        if (apple_disk_usage(&total, &freeb)) {
            total = 0;
            freeb = 0;
        }
        snprintf(total_s, sizeof(total_s), "%llu",
            (unsigned long long)total);
        snprintf(free_s, sizeof(free_s), "%llu",
            (unsigned long long)freeb);
        off = afc_append_kv(buf, off, "Model", "iPhone X");
        off = afc_append_kv(buf, off, "FSTotalBytes", total_s);
        off = afc_append_kv(buf, off, "FSFreeBytes", free_s);
        off = afc_append_kv(buf, off, "FSBlockSize", "4096");
        afc_send_packet(c, packet_num, 0x02, buf, off, host_seq, host_len,
            mux_rx);
        return;
    }
    if (operation == 0x03) { /* AFC_OP_READ_DIR */
        if (!len || payload[len - 1] != 0) {
            afc_status(c, packet_num, 7, host_seq, host_len, mux_rx);
            return;
        }
        const char *path = (const char *)payload;
        uint8_t buf[128];
        uint32_t off = 0;
        if (!strcmp(path, "/")) {
            off = afc_append_str(buf, off, "DCIM");
            off = afc_append_str(buf, off, "PublicStaging");
            off = afc_append_str(buf, off, "Books");
            off = afc_append_str(buf, off, "Downloads");
            off = afc_append_str(buf, off, "iTunes_Control");
        } else if (!strcmp(path, "/DCIM")) {
            off = afc_append_str(buf, off, "100APPLE");
        } else if (!strcmp(path, "/iTunes_Control")) {
            off = afc_append_str(buf, off, "iTunes");
        } else if (!strcmp(path, "/iTunes_Control/iTunes")) {
            off = afc_append_str(buf, off, "i4tools2.acc");
        } else if (!afc_is_dir(path)) {
            afc_status(c, packet_num, 8, host_seq, host_len, mux_rx);
            return;
        }
        afc_send_packet(c, packet_num, 0x02, buf, off, host_seq, host_len,
            mux_rx);
        return;
    }
    if (operation == 0x0A) { /* AFC_OP_GET_FILE_INFO */
        if (!len || payload[len - 1] != 0) {
            afc_status(c, packet_num, 7, host_seq, host_len, mux_rx);
            return;
        }
        const char *path = (const char *)payload;
        int is_file = afc_is_file(path);
        if (!afc_is_dir(path) && !is_file) {
            afc_status(c, packet_num, 8, host_seq, host_len, mux_rx);
            return;
        }
        uint8_t buf[256];
        uint32_t off = 0;
        char size_s[32];
        snprintf(size_s, sizeof(size_s), "%u",
            is_file ? (unsigned)(sizeof(afc_marker_data) - 1) : 0);
        off = afc_append_kv(buf, off, "st_size", size_s);
        off = afc_append_kv(buf, off, "st_blocks", "0");
        off = afc_append_kv(buf, off, "st_nlink", "1");
        off = afc_append_kv(buf, off, "st_ifmt",
            is_file ? "S_IFREG" : "S_IFDIR");
        off = afc_append_kv(buf, off, "st_mtime", "1700000000");
        off = afc_append_kv(buf, off, "st_birthtime", "1700000000");
        afc_send_packet(c, packet_num, 0x02, buf, off, host_seq, host_len,
            mux_rx);
        return;
    }
    if (operation == 0x0D) { /* AFC_OP_FILE_OPEN */
        if (len < 9 || payload[len - 1] != 0) {
            afc_status(c, packet_num, 7, host_seq, host_len, mux_rx);
            return;
        }
        const char *path = (const char *)(payload + 8);
        if (!afc_is_file(path)) {
            afc_status(c, packet_num, 8, host_seq, host_len, mux_rx);
            return;
        }
        uint8_t handle[8];
        apple_put_le64(handle, 1);
        afc_send_packet(c, packet_num, 0x0E, handle, sizeof(handle),
            host_seq, host_len, mux_rx);
        return;
    }
    if (operation == 0x0F) { /* AFC_OP_FILE_READ */
        if (len < 16) {
            afc_status(c, packet_num, 7, host_seq, host_len, mux_rx);
            return;
        }
        uint64_t handle = apple_get_le64(payload);
        uint64_t size = apple_get_le64(payload + 8);
        if (handle != 1) {
            afc_status(c, packet_num, 8, host_seq, host_len, mux_rx);
            return;
        }
        uint32_t n = (uint32_t)(sizeof(afc_marker_data) - 1);
        if (size < n)
            n = (uint32_t)size;
        afc_send_packet(c, packet_num, 0x02,
            (const uint8_t *)afc_marker_data, n, host_seq, host_len,
            mux_rx);
        return;
    }
    if (operation == 0x11) { /* AFC_OP_FILE_SEEK */
        afc_status(c, packet_num, 0, host_seq, host_len, mux_rx);
        return;
    }
    if (operation == 0x12) { /* AFC_OP_FILE_TELL */
        uint8_t pos[8];
        apple_put_le64(pos, 0);
        afc_send_packet(c, packet_num, 0x13, pos, sizeof(pos), host_seq,
            host_len, mux_rx);
        return;
    }
    if (operation == 0x16) { /* AFC_OP_GET_CON_INFO */
        uint8_t buf[64];
        uint32_t off = afc_append_kv(buf, 0, "Model", "iPhone X");
        afc_send_packet(c, packet_num, 0x02, buf, off, host_seq, host_len,
            mux_rx);
        return;
    }
    if (operation == 0x17 || operation == 0x19 || operation == 0x1A ||
        operation == 0x14) { /* SET_CON_OPTIONS, SET_*_BS, FILE_CLOSE */
        afc_status(c, packet_num, 0, host_seq, host_len, mux_rx);
        return;
    }
    afc_status(c, packet_num, 15, host_seq, host_len, mux_rx);
}

static void
afc_rx(struct apple_conn *c, const uint8_t *data, uint32_t len,
    uint32_t host_seq, uint32_t host_len, uint16_t mux_rx)
{
    if (len > sizeof(c->afc_rx) - c->afc_rx_len) {
        c->afc_rx_len = 0;
        if (len > sizeof(c->afc_rx)) {
            afc_status(c, 0, 7, host_seq, host_len, mux_rx);
            return;
        }
    }
    memcpy(c->afc_rx + c->afc_rx_len, data, len);
    c->afc_rx_len += len;
    while (c->afc_rx_len >= AFC_HEADER_SIZE) {
        uint8_t *p = c->afc_rx;
        if (memcmp(p, "CFA6LPAA", 8)) {
            c->afc_rx_len = 0;
            break;
        }
        uint64_t entire = apple_get_le64(p + 8);
        uint64_t this_len = apple_get_le64(p + 16);
        uint64_t packet_num = apple_get_le64(p + 24);
        uint64_t operation = apple_get_le64(p + 32);
        if (apple_afc_logged < 24) {
            apple_afc_logged++;
            printf("PEARL AFC: op=%llu len=%u pkt=%llu\n",
                (unsigned long long)operation,
                (uint32_t)(entire - AFC_HEADER_SIZE),
                (unsigned long long)packet_num);
        }
        if (entire < AFC_HEADER_SIZE || this_len < AFC_HEADER_SIZE ||
            this_len > entire || entire > sizeof(c->afc_rx)) {
            c->afc_rx_len = 0;
            break;
        }
        if (c->afc_rx_len < entire)
            break;
        afc_handle(c, p + AFC_HEADER_SIZE,
            (uint32_t)(entire - AFC_HEADER_SIZE), packet_num, operation,
            host_seq, host_len, mux_rx);
        if (c->afc_rx_len > entire)
            memmove(p, p + entire,
                c->afc_rx_len - (uint32_t)entire);
        c->afc_rx_len -= (uint32_t)entire;
    }
}

static int
apple_battery_sample(struct lk_battery_sample *sample)
{
    return yukino_power_last(sample);
}

static void
apple_lockdown_reply(struct apple_conn *c, const uint8_t *p, uint32_t n,
    uint32_t seq, uint32_t pl, uint16_t mux_rx)
{
    const char *body;
    char value[768];
    if (apple_contains(p, n, "QueryType")) {
        body = "<key>Type</key><string>com.apple.mobile.lockdown</string>";
    } else if (apple_contains(p, n, "GetValue")) {
        const char *v = NULL;
        if (!apple_contains(p, n, "<key>Key</key>") &&
            !apple_contains(p, n, "<key>Domain</key>")) {
            body = "<key>Request</key><string>GetValue</string>"
                "<key>Value</key><dict>"
                "<key>ActivationState</key><string>Activated</string>"
                "<key>BuildVersion</key><string>20H392</string>"
                "<key>DeviceClass</key><string>iPhone</string>"
                "<key>DeviceName</key><string>Pearl</string>"
                "<key>HardwareModel</key><string>D22AP</string>"
                "<key>ModelName</key><string>iPhone X</string>"
                "<key>ModelNumber</key><string>MQA52CH/A</string>"
                "<key>ProductType</key><string>iPhone10,3</string>"
                "<key>ProductVersion</key><string>16.7.16</string>"
                "<key>RegionInfo</key><string>CH/A</string>"
                "<key>SerialNumber</key><string>0000803000000000000000000000000000000000</string>"
                "<key>UniqueDeviceID</key><string>0000803000000000000000000000000000000000</string>"
                "<key>PasswordProtected</key><false/>"
                "</dict>";
            apple_send_xml(c, body, seq, pl, mux_rx);
            return;
        }
        if (apple_contains(p, n, "com.apple.mobile.battery")) {
            struct lk_battery_sample bs;
            if (apple_battery_sample(&bs)) {
                body = "<key>Request</key><string>GetValue</string>"
                    "<key>Error</key><string>MissingKey</string>";
                apple_send_xml(c, body, seq, pl, mux_rx);
                return;
            }
            int wrote = snprintf(value, sizeof(value),
                "<key>Request</key><string>GetValue</string>"
                "<key>Value</key><dict>"
                "<key>BatteryCurrentCapacity</key><integer>%u</integer>"
                "<key>BatteryIsCharging</key><%s/>"
                "<key>ExternalConnected</key><%s/>"
                "<key>ExternalChargeCapable</key><%s/>"
                "<key>BatteryVoltage</key><integer>%u</integer>"
                "<key>BatteryTemperature</key><integer>%d</integer>"
                "<key>BatteryCycleCount</key><integer>%u</integer>"
                "<key>BatteryCurrent</key><integer>%d</integer>"
                "<key>BatteryAverageCurrent</key><integer>%d</integer>"
                "<key>BatteryRemainingCapacity</key><integer>%u</integer>"
                "<key>BatteryFullCapacity</key><integer>%u</integer>"
                "<key>BatteryDesignCapacity</key><integer>%u</integer>"
                "</dict>",
                bs.soc, bs.charging ? "true" : "false",
                bs.external ? "true" : "false",
                (bs.external && !bs.charge_inhibit) ? "true" : "false",
                bs.voltage_mv, bs.temperature_decic, bs.cycles,
                bs.current_ma, bs.average_ma, bs.remaining_mah,
                bs.full_mah, bs.design_mah);
            if (wrote <= 0 || wrote >= (int)sizeof(value)) {
                body = "<key>Request</key><string>GetValue</string>"
                    "<key>Error</key><string>MissingKey</string>";
            } else {
                body = value;
            }
            apple_send_xml(c, body, seq, pl, mux_rx);
            return;
        }
        if (apple_contains(p, n, "com.apple.disk_usage")) {
            uint64_t total = 0, available = 0;
            if (apple_disk_usage(&total, &available)) {
                total = 0;
                available = 0;
            }
            int wrote = snprintf(value, sizeof(value),
                "<key>Request</key><string>GetValue</string>"
                "<key>Value</key><dict>"
                "<key>TotalDataCapacity</key><integer>%llu</integer>"
                "<key>TotalDataAvailable</key><integer>%llu</integer>"
                "<key>TotalDiskCapacity</key><integer>%llu</integer>"
                "<key>TotalSystemCapacity</key><integer>%llu</integer>"
                "<key>TotalSystemAvailable</key><integer>%llu</integer>"
                "</dict>",
                (unsigned long long)total,
                (unsigned long long)available,
                (unsigned long long)total,
                (unsigned long long)total,
                (unsigned long long)available);
            if (wrote <= 0 || wrote >= (int)sizeof(value)) {
                body = "<key>Request</key><string>GetValue</string>"
                    "<key>Error</key><string>MissingKey</string>";
            } else {
                body = value;
            }
            apple_send_xml(c, body, seq, pl, mux_rx);
            return;
        }
        if (apple_contains(p, n, "ProductVersion"))
            v = "16.7.16";
        else if (apple_contains(p, n, "DeviceClass"))
            v = "iPhone";
        else if (apple_contains(p, n, "ProductType"))
            v = "iPhone10,3";
        else if (apple_contains(p, n, "UniqueDeviceID") ||
                 apple_contains(p, n, "SerialNumber"))
            v = "0000803000000000000000000000000000000000";
        else if (apple_contains(p, n, "BuildVersion"))
            v = "20H392";
        else if (apple_contains(p, n, "DeviceName"))
            v = "Pearl";
        else if (apple_contains(p, n, "HardwareModel"))
            v = "D22AP";
        else if (apple_contains(p, n, "HardwarePlatform"))
            v = "t8015";
        else if (apple_contains(p, n, "CPUArchitecture"))
            v = "arm64";
        else if (apple_contains(p, n, "RegulatoryModelNumber"))
            v = "23054RA19C";
        else if (apple_contains(p, n, "ModelName"))
            v = "iPhone X";
        else if (apple_contains(p, n, "ModelNumber"))
            v = "23054RA19C";
        else if (apple_contains(p, n, "ProductName"))
            v = "iPhone10,3";
        else if (apple_contains(p, n, "ActivationState"))
            v = "Activated";
        else if (apple_contains(p, n, "RegionInfo"))
            v = "CH/A";
        if (v) {
            snprintf(value, sizeof(value),
                "<key>Request</key><string>GetValue</string>"
                "<key>Value</key><string>%s</string>", v);
            body = value;
        } else {
            body = "<key>Request</key><string>GetValue</string>"
                "<key>Error</key><string>MissingKey</string>";
        }
    } else if (apple_contains(p, n, "SetValue")) {
        body = "<key>Request</key><string>SetValue</string>";
    } else if (apple_contains(p, n, "StopSession")) {
        body = "<key>Request</key><string>StopSession</string>";
    } else if (apple_contains(p, n, "Goodbye")) {
        body = "<key>Request</key><string>Goodbye</string>";
    } else if (apple_contains(p, n, "StartService")) {
        if (apple_contains(p, n, "com.apple.afc2")) {
            snprintf(value, sizeof(value),
                "<key>Request</key><string>StartService</string>"
                "<key>Port</key><integer>%d</integer>"
                "<key>ServicePort</key><integer>%d</integer>"
                "<key>EnableServiceSSL</key><false/>",
                APPLE_AFC2_PORT, APPLE_AFC2_PORT);
            body = value;
        } else if (apple_contains(p, n, "com.apple.afc")) {
            snprintf(value, sizeof(value),
                "<key>Request</key><string>StartService</string>"
                "<key>Port</key><integer>%d</integer>"
                "<key>ServicePort</key><integer>%d</integer>"
                "<key>EnableServiceSSL</key><false/>",
                APPLE_AFC_PORT, APPLE_AFC_PORT);
            body = value;
        } else {
            body = "<key>Request</key><string>StartService</string>"
                "<key>Error</key><string>InvalidService</string>";
        }
    } else if (apple_contains(p, n, "StartSession")) {
        snprintf(value, sizeof(value),
            "<key>Request</key><string>StartSession</string>"
            "<key>SessionID</key><string>PEARL%08x</string>"
            "<key>EnableSessionSSL</key><false/>", ++apple_session_seq);
        body = value;
    } else if (apple_contains(p, n, ">Pair<") ||
               apple_contains(p, n, "ValidatePair") ||
               apple_contains(p, n, "Unpair")) {
        body = "<key>Request</key><string>Pair</string>"
            "<key>Error</key><string>InvalidHostID</string>";
    } else {
        body = "<key>Error</key><string>InvalidRequest</string>";
    }
    apple_send_xml(c, body, seq, pl, mux_rx);
}

static struct apple_conn *
apple_conn_find(uint16_t sport, uint16_t dport)
{
    for (unsigned i = 0; i < APPLE_CONN_MAX; i++) {
        struct apple_conn *c = &apple_conns[i];
        if (c->active && c->sport == sport && c->dport == dport)
            return c;
    }
    return NULL;
}

static struct apple_conn *
apple_conn_alloc(uint16_t sport, uint16_t dport)
{
    for (unsigned i = 0; i < APPLE_CONN_MAX; i++) {
        struct apple_conn *c = &apple_conns[i];
        if (!c->active) {
            memset(c, 0, sizeof(*c));
            c->sport = sport;
            c->dport = dport;
            c->active = 1;
            return c;
        }
    }
    struct apple_conn *c = &apple_conns[0];
    memset(c, 0, sizeof(*c));
    c->sport = sport;
    c->dport = dport;
    c->active = 1;
    printf("PEARL APPLE: conn table full, recycle sport=%u dport=%u\n",
        sport, dport);
    return c;
}

static void
apple_conn_reset(struct apple_conn *c)
{
    c->active = 0;
    c->synack_wait = 0;
    c->afc_rx_len = 0;
}

static void
apple_send_rst(uint16_t sport, uint16_t dport, uint32_t seq,
    uint32_t payload_len, uint16_t mux_rx)
{
    uint16_t mux_tx = 0;
    printf("PEARL APPLE: tcp RST sport=%u dport=%u\n", sport, dport);
    apple_send_tcp(sport, dport, &mux_tx, 0x14, 0,
        seq + payload_len, NULL, 0, mux_rx);
}

static int
apple_service_port(uint16_t dport)
{
    return dport == APPLE_LOCKDOWN_PORT || dport == APPLE_AFC_PORT ||
        dport == APPLE_AFC2_PORT || dport == APPLE_SSH_PORT;
}

static void
apple_rx(const uint8_t *data, uint32_t len)
{
    for (uint32_t i = 0; i < len; i++) {
        if (apple_rx_len >= sizeof(apple_rx_buf))
            apple_rx_len = 0;
        apple_rx_buf[apple_rx_len++] = data[i];
        while (apple_rx_len >= 8) {
            uint32_t proto = apple_be32(apple_rx_buf);
            uint32_t plen = apple_be32(apple_rx_buf + 4);
            if (plen < 8 || plen > sizeof(apple_rx_buf)) {
                apple_rx_len = 0;
                break;
            }
            if (apple_rx_len < plen)
                break;
            if (apple_pkt_logged < 16) {
                apple_pkt_logged++;
                printf("PEARL APPLE: pkt proto=%u plen=%u b4=%02x\n",
                    proto, plen, apple_rx_buf[4]);
            }
            if (proto == 0) {
                uint8_t reply[20];
                apple_put_be32(reply, 0);
                apple_put_be32(reply + 4, 20);
                apple_put_be32(reply + 8, 2);
                apple_put_be32(reply + 12, 0);
                apple_put_be32(reply + 16, 0);
                if (usb_tx_queue(reply, sizeof(reply))) {
                    apple_version_done = 1;
                    printf("PEARL APPLE: usbmux version reply v2.0\n");
                }
            } else if (proto == 6) {
                const uint8_t *t = apple_rx_buf + 16;
                if (plen >= 36) {
                    uint8_t flags = t[13];
                    uint16_t sport = apple_be16(t);
                    uint16_t dport = apple_be16(t + 2);
                    uint32_t seq = apple_be32(t + 4);
                    uint32_t ack = apple_be32(t + 8);
                    unsigned off = (unsigned)(t[12] >> 4) * 4;
                    const uint8_t *payload = t + off;
                    uint32_t pl = plen - 16 - off;
                    uint16_t mux_rx = apple_be16(apple_rx_buf + 12);
                    if (off < 20 || plen < 16 + off)
                        pl = 0;
                    if (apple_tcp_logged < 8) {
                        apple_tcp_logged++;
                        printf("PEARL APPLE: tcp sport=%u dport=%u flags=%02x seq=%u ack=%u len=%u\n",
                            sport, dport, flags, seq, ack, pl);
                    }
                    if (flags & 0x02) {
                        if (apple_service_port(dport)) {
                            struct apple_conn *c = apple_conn_find(sport, dport);
                            if (!c)
                                c = apple_conn_alloc(sport, dport);
                            c->host_seq = seq;
                            c->dev_seq = 0;
                            c->mux_tx = 0;
                            c->afc_rx_len = 0;
                            c->synack_muxrx = mux_rx;
                            c->synack_wait = 1;
                            printf("PEARL APPLE: tcp SYN pending sport=%u dport=%u\n",
                                sport, dport);
                        } else {
                            apple_send_rst(sport, dport, seq, 1, mux_rx);
                        }
                    } else if (flags & 0x04) {
                        struct apple_conn *c = apple_conn_find(sport, dport);
                        if (c)
                            apple_conn_reset(c);
                    } else {
                        struct apple_conn *c = apple_conn_find(sport, dport);
                        if (pl && (!c || !apple_service_port(dport))) {
                            apple_send_rst(sport, dport, seq, pl, mux_rx);
                        } else if (pl) {
                            uint32_t n = pl < 64 ? pl : 64;
                            printf("PEARL APPLE: tcp data len=%u head=%02x%02x%02x%02x\n",
                                pl, payload[0], n > 1 ? payload[1] : 0,
                                n > 2 ? payload[2] : 0, n > 3 ? payload[3] : 0);
                            if (dport == APPLE_LOCKDOWN_PORT) {
                                apple_lockdown_reply(c, payload, pl, seq, pl,
                                    mux_rx);
                            } else if (dport == APPLE_SSH_PORT) {
                                if (c) {
                                    c->host_seq = seq + pl;
                                    if (!c->ssh_banner_sent) {
                                        static const char banner[] = APPLE_SSH_BANNER;
                                        apple_send_tcp(c->sport, c->dport,
                                            &c->mux_tx, 0x18, c->dev_seq,
                                            seq + pl, (const uint8_t *)banner,
                                            sizeof(banner) - 1, mux_rx);
                                        c->dev_seq += sizeof(banner) - 1;
                                        c->ssh_banner_sent = 1;
                                        printf("PEARL APPLE: ssh banner sent sport=%u len=%u\n",
                                            c->sport, pl);
                                    }
                                }
                            } else {
                                afc_rx(c, payload, pl, seq, pl, mux_rx);
                            }
                        }
                        if ((flags & 0x01) && c) {
                            apple_send_tcp(c->sport, c->dport, &c->mux_tx,
                                0x11, c->dev_seq, seq + pl + 1, NULL, 0,
                                mux_rx);
                            if (dport != APPLE_SSH_PORT)
                                c->dev_seq++;
                            apple_conn_reset(c);
                        }
                    }
                }
            } else if (proto == 1 || proto == 2) {
                printf("PEARL APPLE: mux proto=%u len=%u\n", proto, plen);
            }
            if (apple_rx_len > plen)
                memmove(apple_rx_buf, apple_rx_buf + plen,
                    apple_rx_len - plen);
            apple_rx_len -= plen;
        }
    }
}

static void
usb_rx_poll(void)
{
    static unsigned rx_logged;
    if (!rx_ready || !usb.mac)
        return;
    uint32_t status = rd(usb.mac, U3D_QISAR0) &
        QMU_RX_DONE_INT(USB_EP_BULK_OUT);
    if (status)
        wr(usb.mac, U3D_QISAR0, status);
    uint32_t errors = rd(usb.mac, U3D_RQERRIR0);
    if (errors) {
        if (rx_logged < 8) {
            rx_logged++;
            printf("PEARL USB: rx err=%08x q=%08x cpr=%08x\n", errors,
                rd(usb.mac, U3D_QISAR0),
                rd(usb.mac, U3D_RXQCPR(USB_EP_BULK_OUT)));
        }
        wr(usb.mac, U3D_RQERRIR0, errors);
    }

    for (unsigned n = 0; n < RX_GPD_COUNT; n++) {
        unsigned i = rx_index;
        volatile struct qmu_gpd *g = (volatile struct qmu_gpd *)
            usb_rx_gpd_at(i);
        usb_cache_invalidate((const void *)g, GPD_STRIDE);
        if (g->dw0_info & GPD_HWO)
            break;
        uint32_t len = g->dw3_info & 0xffff;
        if (len > RX_BUF_SIZE)
            len = RX_BUF_SIZE;
        if (usb_apple_mode && apple_gpd_logged < 32) {
            apple_gpd_logged++;
            printf("PEARL APPLE: rx gpd i=%u len=%u\n", i, len);
        }
        if (rx_logged < 8 || (shell_trace_on && len >= 64)) {
            if (rx_logged < 8)
                rx_logged++;
            printf("PEARL USB: rx gpd i=%u len=%u\n", i, len);
        }
        usb_cache_invalidate(rxbuf + (uint64_t)i * RX_BUF_SIZE,
            RX_BUF_SIZE);
        if (usb_apple_mode)
            apple_rx(rxbuf + (uint64_t)i * RX_BUF_SIZE, len);
        else if (!shell_rx_put(rxbuf + (uint64_t)i * RX_BUF_SIZE, len))
            break;
        usb_rx_arm(i);
        rx_index = (i + 1) % RX_GPD_COUNT;
    }

    /* The QMU goes inactive between GPD batches (and after RXQ_EMPTY).
     * Resume unconditionally, exactly like ruby_ep2_rx_resume(): waiting
     * for a poll that processed a GPD leaves the remaining host packets
     * NAKed forever. */
    wr(usb.mac, U3D_RXQCSR(USB_EP_BULK_OUT), QMU_Q_RESUME);
    if (!(rd(usb.mac, U3D_RXQCSR(USB_EP_BULK_OUT)) & QMU_Q_ACTIVE))
        wr(usb.mac, U3D_RXQCSR(USB_EP_BULK_OUT), QMU_Q_RESUME);
}

static int
usb_cdc_console_ready(void)
{
    return usb_composite_mode ? (cdc_tx_ready != 0) :
        (usb.tx_ready != 0);
}

static int
usb_cdc_console_busy(void)
{
    return usb_composite_mode ? (cdc_tx_busy != 0) :
        (usb.tx_busy != 0);
}

static int
usb_cdc_console_queue(const uint8_t *data, unsigned len)
{
    return usb_composite_mode ? usb_cdc_tx_queue(data, len) :
        usb_tx_queue(data, len);
}

static void
usb_cdc_console_poll(void)
{
    if (usb_composite_mode)
        usb_cdc_tx_poll();
    else
        usb_tx_poll();
}

static int
usb_cdc_console_rx_ready(void)
{
    return usb_composite_mode ? (cdc_rx_ready != 0) :
        (rx_ready != 0);
}

static int
usb_cdc_console_pump(void)
{
    lck_mtx_lock(&usb_control_lock);
    if (!usb.configured || !usb_cdc_console_rx_ready()) {
        lck_mtx_unlock(&usb_control_lock);
        return ENOTCONN;
    }
    if (usb_composite_mode)
        usb_cdc_rx_poll();
    else
        usb_rx_poll();
    usb_cdc_console_poll();
    lck_mtx_unlock(&usb_control_lock);
    return 0;
}

static uint32_t
shell_console_generation(void)
{
    lck_mtx_lock(&usb_control_lock);
    uint32_t generation = usb.config_generation;
    lck_mtx_unlock(&usb_control_lock);
    return generation;
}

static int
shell_write(const uint8_t *data, unsigned len, uint32_t generation)
{
    uint64_t expires;
    int error = 0;
    clock_interval_to_deadline(CDC_TX_TIMEOUT_SEC, NSEC_PER_SEC, &expires);
    lck_mtx_lock(&usb_control_lock);
    while (len) {
        if (!usb.configured || !usb_cdc_console_ready() ||
            usb.config_generation != generation) {
            error = ENOTCONN;
            break;
        }
        usb_cdc_console_poll();
        if (!usb_cdc_console_busy()) {
            unsigned n = len > CDC_TX_BUF_SIZE ? CDC_TX_BUF_SIZE : len;
            if (!usb_cdc_console_queue(data, n)) {
                error = EIO;
                break;
            }
            data += n;
            len -= n;
            clock_interval_to_deadline(CDC_TX_TIMEOUT_SEC, NSEC_PER_SEC, &expires);
            continue;
        }
        if (mach_absolute_time() >= expires) {
            error = ETIMEDOUT;
            break;
        }

        /* QMU completion is polled on Pearl. Release the lock during the
         * wait so EP0 can handle control requests and bus resets. */
        lck_mtx_unlock(&usb_control_lock);
        uint64_t poll;
        clock_interval_to_deadline(CDC_TX_POLL_US, NSEC_PER_USEC, &poll);
        (void)assert_wait_deadline((event_t)&usb_started, THREAD_UNINT, poll);
        thread_block(THREAD_CONTINUE_NULL);
        lck_mtx_lock(&usb_control_lock);
    }
    lck_mtx_unlock(&usb_control_lock);
    return error;
}

static void
shell_puts(const char *text)
{
    if (text)
        (void)shell_write((const uint8_t *)text, (unsigned)strlen(text),
            shell_console_generation());
}

static void
shell_printf(const char *format, ...)
{
    char text[512];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    shell_puts(text);
}

static void usb_log_file_sync(void);
static void usb_log_file_open(void);
static void usb_log_file_write(const char *data, uint32_t len);

static void
shell_trace(const char *format, ...)
{
    char text[256];
    va_list args;
    if (!shell_trace_on)
        return;
    if (!usb.log_vp)
        usb_log_file_open();
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    printf("PEARL trace: %s\n", text);
    usb_log_file_sync();
}

static int
shell_rx_wait(unsigned ticks)
{
    for (unsigned i = 0; i < ticks; i++) {
        int error = usb_cdc_console_pump();
        if (error)
            return error;
        if (__atomic_load_n(&shell_rx_head, __ATOMIC_ACQUIRE) !=
            shell_rx_tail)
            return 0;
        tsleep(&usb_started, PZERO, "pearlsh", 1);
    }
    return ETIMEDOUT;
}

static int
shell_read_exact(uint8_t *data, uint32_t bytes)
{
    uint32_t got = 0;
    while (got < bytes) {
        int error = usb_cdc_console_pump();
        if (error)
            return error;
        uint8_t value;
        while (got < bytes && shell_rx_get(&value))
            data[got++] = value;
        if (got < bytes) {
            error = shell_rx_wait(6000);
            if (error) {
                printf("PEARL USB: read timeout got=%u/%u\n", got, bytes);
                shell_trace("read timeout %u/%u", got, bytes);
                return error;
            }
        }
    }
    return 0;
}

static int
shell_read_line(char *buffer, size_t size)
{
    size_t length = 0;
    for (;;) {
        int error = usb_cdc_console_pump();
        if (error)
            return error;
        uint8_t value;
        if (!shell_rx_get(&value)) {
            error = shell_rx_wait(6000);
            if (error)
                return error;
            continue;
        }
        if (value == 0 || value == '\r')
            continue;
        if (value == '\n')
            break;
        if (length + 1 < size)
            buffer[length++] = (char)value;
    }
    buffer[length] = 0;
    return 0;
}

static int
shell_mkdir_one(const char *path)
{
    vfs_context_t ctx = vfs_context_current();
    vnode_t vp = NULL, parent = NULL;
    if (!vnode_lookup(path, 0, &vp, ctx)) {
        int type = vnode_vtype(vp);
        vnode_put(vp);
        return type == VDIR ? 0 : ENOTDIR;
    }
    const char *slash = strrchr(path, '/');
    if (!slash || !slash[1])
        return EINVAL;
    char parent_path[256];
    size_t length = (size_t)(slash - path);
    if (!length) {
        parent_path[0] = '/';
        parent_path[1] = 0;
    } else {
        if (length >= sizeof(parent_path))
            return ENAMETOOLONG;
        memcpy(parent_path, path, length);
        parent_path[length] = 0;
    }
    int error = vnode_lookup(parent_path, 0, &parent, ctx);
    if (error)
        return error;
    struct componentname cn;
    memset(&cn, 0, sizeof(cn));
    cn.cn_nameiop = CREATE;
    cn.cn_flags = ISLASTCN;
    cn.cn_nameptr = cn.cn_pnbuf = __DECONST(char *, slash + 1);
    cn.cn_namelen = (int)strlen(slash + 1);
    cn.cn_pnlen = cn.cn_namelen + 1;
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_SET(&va, va_type, VDIR);
    VATTR_SET(&va, va_mode, 0755);
    VATTR_SET(&va, va_uid, 0);
    VATTR_SET(&va, va_gid, 0);
    error = VNOP_MKDIR(parent, &vp, &cn, &va, ctx);
    if (vp)
        vnode_put(vp);
    vnode_put(parent);
    return error;
}

static int
shell_mkdir_p(const char *path)
{
    char temp[256];
    if (!path || strlen(path) >= sizeof(temp))
        return ENAMETOOLONG;
    strlcpy(temp, path, sizeof(temp));
    for (char *p = temp + 1; *p; p++) {
        if (*p != '/')
            continue;
        *p = 0;
        int error = shell_mkdir_one(temp);
        *p = '/';
        if (error && error != EEXIST && error != ENOTDIR)
            return error;
    }
    return shell_mkdir_one(temp);
}

static int
shell_remove(const char *path)
{
    vfs_context_t ctx = vfs_context_current();
    const char *slash = strrchr(path, '/');
    if (!slash || !slash[1])
        return EINVAL;
    char parent_path[256];
    size_t length = (size_t)(slash - path);
    if (!length || length >= sizeof(parent_path))
        return EINVAL;
    memcpy(parent_path, path, length);
    parent_path[length] = 0;
    vnode_t parent = NULL, vp = NULL;
    int error = vnode_lookup(parent_path, 0, &parent, ctx);
    if (error)
        return error;
    error = vnode_lookup(path, 0, &vp, ctx);
    if (!error) {
        struct componentname cn;
        memset(&cn, 0, sizeof(cn));
        cn.cn_nameiop = DELETE;
        cn.cn_flags = ISLASTCN;
        cn.cn_nameptr = cn.cn_pnbuf = __DECONST(char *, slash + 1);
        cn.cn_namelen = (int)strlen(slash + 1);
        cn.cn_pnlen = cn.cn_namelen + 1;
        error = VNOP_REMOVE(parent, vp, &cn, 0, ctx);
        vnode_put(vp);
    }
    vnode_put(parent);
    return error;
}

static int
shell_chmod(const char *path, unsigned mode)
{
    vfs_context_t ctx = vfs_context_current();
    vnode_t vp = NULL;
    int error = vnode_lookup(path, 0, &vp, ctx);
    if (error)
        return error;
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_SET(&va, va_mode, (mode_t)mode);
    VATTR_SET(&va, va_uid, 0);
    VATTR_SET(&va, va_gid, 0);
    error = vnode_setattr(vp, &va, ctx);
    vnode_put(vp);
    return error;
}

/* Recovery helper: give a restored system database the mobile owner and the
 * 0660 mode its daemon expects. The shell otherwise owns uploads as root. */
static int
shell_own_mobile(const char *path)
{
    vfs_context_t ctx = vfs_context_current();
    vnode_t vp = NULL;
    int error = vnode_lookup(path, 0, &vp, ctx);
    if (error)
        return error;
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_SET(&va, va_uid, 501);
    VATTR_SET(&va, va_gid, 501);
    VATTR_SET(&va, va_mode, 0660);
    error = vnode_setattr(vp, &va, ctx);
    if (!error)
        error = VNOP_FSYNC(vp, MNT_WAIT, ctx);
    vnode_put(vp);
    return error;
}

static uint32_t
shell_parse_uint(const char *text, int base)
{
    uint32_t value = 0;
    if (!text)
        return 0;
    while (*text == ' ')
        text++;
    if (base == 16 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X'))
        text += 2;
    for (; *text; text++) {
        int digit;
        if (*text >= '0' && *text <= '9')
            digit = *text - '0';
        else if (*text >= 'a' && *text <= 'f')
            digit = *text - 'a' + 10;
        else if (*text >= 'A' && *text <= 'F')
            digit = *text - 'A' + 10;
        else
            break;
        if (digit >= base)
            break;
        value = value * (uint32_t)base + (uint32_t)digit;
    }
    return value;
}

static int
shell_store(const char *path, uint32_t bytes, unsigned mode)
{
    char parent[256];
    uint8_t discard[256];
    shell_trace("store enter %s size=%u mode=%o", path, bytes, mode);
    strlcpy(parent, path, sizeof(parent));
    char *slash = strrchr(parent, '/');
    if (!slash || !slash[1]) {
        while (bytes) {
            uint32_t n = bytes > sizeof(discard) ? sizeof(discard) : bytes;
            if (shell_read_exact(discard, n))
                return ETIMEDOUT;
            bytes -= n;
        }
        return EINVAL;
    }
    *slash = 0;
    int error = shell_mkdir_p(parent);
    if (error && error != EEXIST) {
        shell_printf("ERR mkdir %d %s\n", error, path);
        while (bytes) {
            uint32_t n = bytes > sizeof(discard) ? sizeof(discard) : bytes;
            if (shell_read_exact(discard, n))
                return ETIMEDOUT;
            bytes -= n;
        }
        return error;
    }

    vfs_context_t ctx = vfs_context_current();
    vnode_t vp = NULL;
    error = vnode_open(path, FREAD | FWRITE | O_CREAT | O_TRUNC | O_NOFOLLOW,
        (mode_t)(mode ? mode : 0644), 0, &vp, ctx);
    if (error) {
        shell_printf("ERR open %d %s\n", error, path);
        while (bytes) {
            uint32_t n = bytes > sizeof(discard) ? sizeof(discard) : bytes;
            if (shell_read_exact(discard, n))
                return ETIMEDOUT;
            bytes -= n;
        }
        return error;
    }
    shell_trace("store begin %s size=%u", path, bytes);

    static uint8_t io[65536];
    uint32_t offset = 0;
    while (offset < bytes) {
        uint32_t n = bytes - offset;
        if (n > sizeof(io))
            n = sizeof(io);
        if (shell_read_exact(io, n)) {
            shell_trace("store rx timeout %s off=%u", path, offset);
            error = ETIMEDOUT;
            break;
        }
        int resid = 0;
        shell_trace("store wr %s off=%u n=%u", path, offset, n);
        error = vn_rdwr(UIO_WRITE, vp, (caddr_t)io, n, (off_t)offset,
            UIO_SYSSPACE, IO_NOAUTH, vfs_context_ucred(ctx),
            &resid, current_proc());
        shell_trace("store wr done %s off=%u err=%d resid=%d", path,
            offset, error, resid);
        if (error || resid)
            break;
        offset += n;
    }
    if (error)
        shell_printf("ERR write %d %s\n", error, path);
    if (!error) {
        struct vnode_attr va;
        VATTR_INIT(&va);
        VATTR_SET(&va, va_uid, 0);
        VATTR_SET(&va, va_gid, 0);
        VATTR_SET(&va, va_mode, (mode_t)(mode ? mode : 0644));
        error = vnode_setattr(vp, &va, ctx);
        if (!error) {
            shell_trace("store fsync %s", path);
            error = VNOP_FSYNC(vp, MNT_WAIT, ctx);
            shell_trace("store fsync done %s err=%d", path, error);
        }
        if (error)
            shell_printf("ERR meta %d %s\n", error, path);
    }
    shell_trace("store close %s", path);
    int close_error = vnode_close(vp, FREAD | FWRITE, ctx);
    shell_trace("store done %s close=%d err=%d", path, close_error, error);
    if (!error)
        error = close_error;
    return error;
}

static int
shell_put(const char *path, uint32_t bytes, unsigned mode)
{
    int error = shell_store(path, bytes, mode);
    if (error)
        return error;
    shell_printf("OK %u\n", bytes);
    return 0;
}

static int
shell_symlink(const char *path, const char *target)
{
    char parent[256];
    strlcpy(parent, path, sizeof(parent));
    char *slash = strrchr(parent, '/');
    if (!slash || !slash[1])
        return EINVAL;
    *slash = 0;
    int error = shell_mkdir_p(parent);
    if (error && error != EEXIST)
        return error;
    vfs_context_t ctx = vfs_context_current();
    vnode_t parent_vp = NULL, vp = NULL;
    error = vnode_lookup(parent, 0, &parent_vp, ctx);
    if (error)
        return error;
    struct componentname cn;
    memset(&cn, 0, sizeof(cn));
    cn.cn_nameiop = CREATE;
    cn.cn_flags = ISLASTCN;
    cn.cn_nameptr = cn.cn_pnbuf = __DECONST(char *, slash + 1);
    cn.cn_namelen = (int)strlen(slash + 1);
    cn.cn_pnlen = cn.cn_namelen + 1;
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_SET(&va, va_type, VLNK);
    VATTR_SET(&va, va_mode, 0777);
    VATTR_SET(&va, va_uid, 0);
    VATTR_SET(&va, va_gid, 0);
    error = VNOP_SYMLINK(parent_vp, &vp, &cn, &va,
        __DECONST(char *, target), ctx);
    if (vp)
        vnode_put(vp);
    vnode_put(parent_vp);
    return error;
}

/* Batch transfer: headers are newline-delimited ASCII, file payloads are
 * the exact byte count following the header newline. Ends with END and
 * answers "OK files dirs links errors". Errors are reported inline and do
 * not abort the batch; the host decides whether to retry. */
static int
shell_putbatch(void)
{
    static char line[512];
    char target[512];
    unsigned files = 0, dirs = 0, links = 0, errors = 0, seq = 0;

    shell_puts("BATCH\n");
    for (;;) {
        int line_error = shell_read_line(line, sizeof(line));
        if (line_error) {
            shell_puts("ERR timeout\n");
            return line_error;
        }
        if (!line[0])
            continue;
        if (!strcmp(line, "END")) {
            shell_printf("OK %u %u %u %u\n", files, dirs, links, errors);
            return errors ? EIO : 0;
        }
        if (!strncmp(line, "F ", 2)) {
            char *mode_s = line + 2;
            char *space = strchr(mode_s, ' ');
            if (!space)
                goto proto;
            *space++ = 0;
            char *size_s = space;
            space = strchr(size_s, ' ');
            if (!space)
                goto proto;
            *space++ = 0;
            unsigned mode = (unsigned)shell_parse_uint(mode_s, 8);
            uint32_t bytes = shell_parse_uint(size_s, 10);
            int error = shell_store(space, bytes, mode);
            if (error == ETIMEDOUT) {
                shell_puts("ERR timeout\n");
                return error;
            }
            if (error)
                errors++;
            else
                files++;
            shell_printf("A %u\n", ++seq);
            continue;
        }
        if (!strncmp(line, "D ", 2)) {
            char *mode_s = line + 2;
            char *space = strchr(mode_s, ' ');
            if (!space)
                goto proto;
            *space++ = 0;
            int error = shell_mkdir_p(space);
            if (error && error != EEXIST) {
                shell_printf("ERR mkdir %d %s\n", error, space);
                errors++;
            } else {
                dirs++;
            }
            shell_printf("A %u\n", ++seq);
            continue;
        }
        if (!strncmp(line, "L ", 2)) {
            const char *path = line + 2;
            int error = shell_read_line(target, sizeof(target));
            if (error) {
                shell_puts("ERR timeout\n");
                return error;
            }
            error = shell_symlink(path, target);
            if (error) {
                shell_printf("ERR symlink %d %s\n", error, path);
                errors++;
            } else {
                links++;
            }
            shell_printf("A %u\n", ++seq);
            continue;
        }
proto:
        shell_printf("ERR proto %s\n", line);
        errors++;
        shell_printf("A %u\n", ++seq);
    }
}

static int
shell_rename(const char *from, const char *to)
{
    char from_parent[256], to_parent[256], from_name[256], to_name[256];
    vfs_context_t ctx = vfs_context_current();
    vnode_t fdvp = NULL, fvp = NULL, tdvp = NULL, tvp = NULL;
    int error;

    strlcpy(from_parent, from, sizeof(from_parent));
    char *slash = strrchr(from_parent, '/');
    if (!slash || !slash[1])
        return EINVAL;
    strlcpy(from_name, slash + 1, sizeof(from_name));
    *slash = 0;

    strlcpy(to_parent, to, sizeof(to_parent));
    slash = strrchr(to_parent, '/');
    if (!slash || !slash[1])
        return EINVAL;
    strlcpy(to_name, slash + 1, sizeof(to_name));
    *slash = 0;

    error = vnode_lookup(from_parent, 0, &fdvp, ctx);
    if (error)
        return error;
    error = vnode_lookup(to_parent, 0, &tdvp, ctx);
    if (error)
        goto out;
    error = vnode_lookup(from, 0, &fvp, ctx);
    if (error)
        goto out;
    if (vnode_lookup(to, 0, &tvp, ctx))
        tvp = NULL;

    struct componentname fcn, tcn;
    memset(&fcn, 0, sizeof(fcn));
    fcn.cn_nameiop = DELETE;
    fcn.cn_flags = ISLASTCN;
    fcn.cn_nameptr = fcn.cn_pnbuf = from_name;
    fcn.cn_namelen = (int)strlen(from_name);
    fcn.cn_pnlen = fcn.cn_namelen + 1;
    memset(&tcn, 0, sizeof(tcn));
    tcn.cn_nameiop = RENAME;
    tcn.cn_flags = ISLASTCN;
    tcn.cn_nameptr = tcn.cn_pnbuf = to_name;
    tcn.cn_namelen = (int)strlen(to_name);
    tcn.cn_pnlen = tcn.cn_namelen + 1;

    error = VNOP_RENAME(fdvp, fvp, &fcn, tdvp, tvp, &tcn, ctx);
out:
    if (tvp)
        vnode_put(tvp);
    if (fvp)
        vnode_put(fvp);
    if (tdvp)
        vnode_put(tdvp);
    if (fdvp)
        vnode_put(fdvp);
    return error;
}

static int
shell_cat(const char *path)
{
    uint32_t generation = shell_console_generation();
    vfs_context_t ctx = vfs_context_current();
    vnode_t vp = NULL;
    int error = vnode_lookup(path, 0, &vp, ctx);
    if (error) {
        shell_printf("ERR open %d\n", error);
        return error;
    }
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_data_size);
    error = vnode_getattr(vp, &va, ctx);
    if (!error && !VATTR_IS_SUPPORTED(&va, va_data_size))
        error = ENOTSUP;
    uint64_t size = error ? 0 : va.va_data_size;
    static uint8_t io[CDC_TX_BUF_SIZE];
    uint64_t offset = 0;
    while (!error && offset < size) {
        unsigned n = size - offset > sizeof(io) ? sizeof(io) :
            (unsigned)(size - offset);
        int resid = 0;
        error = vn_rdwr(UIO_READ, vp, (caddr_t)io, n, (off_t)offset,
            UIO_SYSSPACE, IO_NOAUTH, vfs_context_ucred(ctx), &resid,
            current_proc());
        if (!error && resid)
            error = EIO;
        if (!error)
            error = shell_write(io, n, generation);
        offset += n;
    }
    vnode_put(vp);
    if (error) {
        if (error != ENOTCONN && error != ETIMEDOUT) {
            char reply[32];
            snprintf(reply, sizeof(reply), "ERR read %d\n", error);
            (void)shell_write((const uint8_t *)reply, (unsigned)strlen(reply), generation);
        }
        return error;
    }
    static const uint8_t ok[] = "\nOK\n";
    return shell_write(ok, sizeof(ok) - 1, generation);
}

#if MACH_KDP && CONFIG_KDP_INTERACTIVE_DEBUGGING
#define PEARL_KDP_FRAME_HEADER 42U /* Ethernet + IPv4 + UDP, no options */
#define PEARL_KDP_FRAME_MAX (PEARL_KDP_FRAME_HEADER + MAX_KDP_PKT_SIZE)
#define PEARL_KDPF_HEADER 12U
static const uint8_t pearl_kdpf_magic[4] = {'K', 'D', 'P', 'F'};
static thread_t pearl_kdp_thread;
static volatile int pearl_kdp_session;
static uint64_t pearl_kdp_deadline;
static bool pearl_kdp_polled;
static unsigned pearl_kdp_rx_used, pearl_kdp_rx_length;
static uint8_t pearl_kdp_rx[PEARL_KDPF_HEADER + PEARL_KDP_FRAME_MAX];
static uint8_t pearl_kdp_tx[PEARL_KDPF_HEADER + PEARL_KDP_FRAME_MAX];

static void
pearl_kdp_checkpoint(const char *message)
{
    unsigned length = (unsigned)strlen(message);
    yukino_pstore_append(message, length);
    pearl_usb_console_write(message, (int)length);
    /* KDP may never return; keep the checkpoint on the kernel display too. */
    printf("%s", message);
}

bool
pearl_usb_kdp_active(void)
{
    /* KDP traps can run on a different CPU/thread context than the USB log
     * thread that armed the session; ownership is the session, not the
     * current_thread() pointer. */
    return __atomic_load_n(&pearl_kdp_session, __ATOMIC_ACQUIRE) != 0;
}

bool
pearl_usb_kdp_expired(void)
{
    return pearl_usb_kdp_active() && (mach_absolute_time() >= pearl_kdp_deadline ||
        (rd(usb.mac, U3D_COMMON_USB_INTR) & 4U));
}

static bool
pearl_kdp_valid_frame(const uint8_t *frame, unsigned len)
{
    if (len < PEARL_KDP_FRAME_HEADER + sizeof(kdp_hdr_t) || len > PEARL_KDP_FRAME_MAX)
        return false;
    unsigned ip_len = ((unsigned)frame[16] << 8) | frame[17];
    unsigned fragment = ((unsigned)frame[20] << 8) | frame[21];
    unsigned udp_port = ((unsigned)frame[36] << 8) | frame[37];
    unsigned udp_len = ((unsigned)frame[38] << 8) | frame[39];
    unsigned kdp_len = (unsigned)frame[44] | ((unsigned)frame[45] << 8);
    return frame[12] == 8 && frame[13] == 0 && frame[14] == 0x45 &&
        frame[23] == 17 && !(fragment & 0x3fffU) && udp_port == KDP_REMOTE_PORT &&
        ip_len == len - 14U && udp_len == len - 34U && kdp_len == len - PEARL_KDP_FRAME_HEADER;
}

static unsigned
pearl_kdp_receive_byte(uint8_t byte)
{
    if (pearl_kdp_rx_used < sizeof(pearl_kdpf_magic)) {
        if (byte != pearl_kdpf_magic[pearl_kdp_rx_used]) {
            pearl_kdp_rx_used = 0;
            if (byte != pearl_kdpf_magic[0])
                return 0;
        }
    }
    pearl_kdp_rx[pearl_kdp_rx_used++] = byte;
    if (pearl_kdp_rx_used == PEARL_KDPF_HEADER) {
        pearl_kdp_rx_length = (unsigned)pearl_kdp_rx[6] | ((unsigned)pearl_kdp_rx[7] << 8);
        if (pearl_kdp_rx[4] != 1 || pearl_kdp_rx[5] || !pearl_kdp_rx_length ||
            pearl_kdp_rx_length > PEARL_KDP_FRAME_MAX) {
            pearl_kdp_rx_used = 0;
            return 0;
        }
    }
    if (pearl_kdp_rx_used < PEARL_KDPF_HEADER ||
        pearl_kdp_rx_used - PEARL_KDPF_HEADER != pearl_kdp_rx_length)
        return 0;
    pearl_kdp_rx_used = 0;
    uint32_t crc = 0;
    for (unsigned i = 0; i < 4; ++i)
        crc |= (uint32_t)pearl_kdp_rx[8 + i] << (8 * i);
    return crc32(0, pearl_kdp_rx + PEARL_KDPF_HEADER, pearl_kdp_rx_length) == crc ?
        pearl_kdp_rx_length : 0;
}

static void
pearl_kdp_send(void *packet, unsigned int len)
{
    if (!pearl_usb_kdp_active() || len > PEARL_KDP_FRAME_MAX || !len)
        return;
    memcpy(pearl_kdp_tx, pearl_kdpf_magic, sizeof(pearl_kdpf_magic));
    pearl_kdp_tx[4] = 1;
    pearl_kdp_tx[5] = 0;
    pearl_kdp_tx[6] = (uint8_t)len;
    pearl_kdp_tx[7] = (uint8_t)(len >> 8);
    uint32_t crc = (uint32_t)crc32(0, packet, len);
    for (unsigned i = 0; i < 4; ++i)
        pearl_kdp_tx[8 + i] = (uint8_t)(crc >> (8 * i));
    memcpy(pearl_kdp_tx + PEARL_KDPF_HEADER, packet, len);
    uint64_t deadline;
    clock_interval_to_deadline(100, NSEC_PER_MSEC, &deadline);
    do {
        usb_cdc_console_poll();
        if (!usb_cdc_console_busy()) {
            (void)usb_cdc_console_queue(pearl_kdp_tx, PEARL_KDPF_HEADER + len);
            return;
        }
    } while (mach_absolute_time() < deadline && !pearl_usb_kdp_expired());
}

static void
pearl_kdp_receive(void *packet, unsigned int *len, unsigned int timeout)
{
    *len = 0;
    if (!pearl_usb_kdp_active())
        return;
    if (!pearl_kdp_polled) {
        pearl_kdp_polled = true;
        pearl_kdp_checkpoint("PEARL KDP: polling CDC\n");
    }
    uint64_t deadline;
    clock_interval_to_deadline(timeout, NSEC_PER_MSEC, &deadline);
    do {
        if (usb_composite_mode)
            usb_cdc_rx_poll();
        else
            usb_rx_poll();
        usb_cdc_console_poll();
        uint8_t byte;
        while (shell_rx_get(&byte)) {
            unsigned int bytes = pearl_kdp_receive_byte(byte);
            const uint8_t *frame = pearl_kdp_rx + PEARL_KDPF_HEADER;
            if (bytes && pearl_kdp_valid_frame(frame, bytes)) {
                memcpy(packet, frame, bytes);
                *len = bytes;
                clock_interval_to_deadline(300, NSEC_PER_SEC, &pearl_kdp_deadline);
                return;
            }
            if (mach_absolute_time() >= deadline)
                return;
        }
    } while (mach_absolute_time() < deadline && !pearl_usb_kdp_expired());
}

int
pearl_usb_kdp_available(void)
{
    return usb_composite_mode && usb.configured && usb_cdc_console_ready() &&
        usb_cdc_console_rx_ready() && current_debugger == NO_CUR_DB &&
        (debug_boot_arg & DB_KDP_BP_DIS) &&
        !(debug_boot_arg & (DB_HALT | DB_KDP_GETC_ENA)) &&
        !kernel_debugging_restricted();
}

unsigned
pearl_usb_kdp_debug_state(void)
{
    extern int reattach_wait;
    extern int csr_get_active_config(uint32_t *);
    extern volatile uint32_t debug_enabled;
    uint32_t csr = 0;
    unsigned bits = 0;
    if (usb_composite_mode) bits |= 1U;
    if (usb.configured) bits |= 2U;
    if (usb_cdc_console_ready()) bits |= 4U;
    if (usb_cdc_console_rx_ready()) bits |= 8U;
    if (current_debugger == NO_CUR_DB) bits |= 16U;
    if (debug_boot_arg & DB_KDP_BP_DIS) bits |= 32U;
    if (!(debug_boot_arg & (DB_HALT | DB_KDP_GETC_ENA))) bits |= 64U;
    if (!kernel_debugging_restricted()) bits |= 128U;
    if (!reattach_wait) bits |= 256U;
    /* Raw state for the one-shot disabled diagnostic. */
    (void)csr_get_active_config(&csr);
    if (csr & 8U) bits |= 1U << 9;
    if (debug_enabled) bits |= 1U << 10;
    bits |= (current_debugger & 0xfU) << 11;
    if (reattach_wait) bits |= 1U << 15;
    if (pearl_usb_kdp_available()) bits |= 1U << 16;
    DTEntry asmb;
    const void *sip = NULL;
    unsigned sip_bytes = 0;
    if (SecureDTLookupEntry(NULL, "/chosen/asmb", &asmb) == kSuccess &&
        SecureDTGetProperty(asmb, "lp-sip0", &sip, &sip_bytes) == kSuccess &&
        sip_bytes == sizeof(uint64_t) && sip && *(const uint64_t *)sip == 8)
        bits |= 1U << 17;
    bits |= (csr & 0xfffU) << 20;
    return bits;
}

static bool
pearl_kdp_run_locked(void)
{
    /* The shell or EP0 worker owns USB before parking the other CPUs. KDP
     * callbacks drive the same QMU synchronously without taking any locks. */
    if (!pearl_usb_kdp_available() || !pearl_cdc_debugger_begin()) {
        pearl_kdp_checkpoint("PEARL KDP: deferred, USB or watchdog busy\n");
        return false;
    }
    pearl_kdp_polled = false;
    pearl_kdp_rx_used = 0;
    kdp_reset();
    kdp_register_send_receive(pearl_kdp_send, pearl_kdp_receive);
    clock_interval_to_deadline(30, NSEC_PER_SEC, &pearl_kdp_deadline);
    __atomic_store_n(&pearl_kdp_thread, current_thread(), __ATOMIC_RELEASE);
    __atomic_store_n(&pearl_kdp_session, 1, __ATOMIC_RELEASE);
    pearl_kdp_checkpoint("PEARL KDP: entering debugger\n");
    Debugger("Pearl USB KDP");
    __atomic_store_n(&pearl_kdp_session, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&pearl_kdp_thread, THREAD_NULL, __ATOMIC_RELEASE);
    kdp_unregister_send_receive(pearl_kdp_send, pearl_kdp_receive);
    __atomic_store_n(&shell_rx_tail, shell_rx_head, __ATOMIC_RELEASE);
    pearl_cdc_debugger_end();
    pearl_kdp_checkpoint("PEARL KDP: returned to CDC\n");
    return pearl_kdp_polled;
}

static int
shell_kdp(void)
{
    if (!pearl_usb_kdp_available()) {
        shell_puts("ERR KDP disabled\n");
        return EPERM;
    }
    static const uint8_t ready[] = "KDP READY\n";
    uint32_t generation = shell_console_generation();
    int error = shell_write(ready, sizeof(ready) - 1, generation);
    if (error)
        return error;
    lck_mtx_lock(&usb_control_lock);
    if (usb.config_generation != generation || !pearl_usb_kdp_available()) {
        lck_mtx_unlock(&usb_control_lock);
        return ENOTCONN;
    }

    bool ran = pearl_kdp_run_locked();
    lck_mtx_unlock(&usb_control_lock);
    shell_puts(ran ? "KDP DONE\n" : "KDP BUSY\n");
    return ran ? 0 : EBUSY;
}
#else
bool pearl_usb_kdp_active(void) { return false; }
bool pearl_usb_kdp_expired(void) { return false; }
int pearl_usb_kdp_available(void) { return 0; }
unsigned pearl_usb_kdp_debug_state(void) { return 0; }
#endif

static int
shell_execute(char *line)
{
    while (*line == ' ')
        line++;
    if (!*line)
        return 0;
    if (!strcmp(line, "help")) {
        shell_puts("PEARL shell: help echo cat put putbatch quiet loud trace mv mkdir rm chmod own sync usbstat\n");
        return 0;
    }
#if MACH_KDP && CONFIG_KDP_INTERACTIVE_DEBUGGING
    if (!strcmp(line, "kdp"))
        return shell_kdp();
#endif
    if (!strcmp(line, "usbstat")) {
        char text[512];
        pearl_usb_phy_line(text, sizeof(text));
        shell_puts(text);
        shell_puts("\n");
        return 0;
    }
    if (!strcmp(line, "quiet")) {
        shell_quiet = 1;
        shell_puts("OK\n");
        return 0;
    }
    if (!strcmp(line, "loud")) {
        shell_quiet = 0;
        shell_puts("OK\n");
        return 0;
    }
    if (!strcmp(line, "trace on")) {
        shell_trace_on = 1;
        shell_puts("OK\n");
        return 0;
    }
    if (!strcmp(line, "trace off")) {
        shell_trace_on = 0;
        shell_puts("OK\n");
        return 0;
    }
    if (!strcmp(line, "putbatch")) {
        return shell_putbatch();
    }
    if (!strncmp(line, "echo ", 5)) {
        shell_puts(line + 5);
        shell_puts("\n");
        return 0;
    }
    if (!strcmp(line, "sync")) {
        shell_puts("OK\n");
        return 0;
    }
    if (!strncmp(line, "put ", 4)) {
        char *mode_s = strrchr(line, ' ');
        if (!mode_s)
            return EINVAL;
        *mode_s++ = 0;
        char *size_s = strrchr(line, ' ');
        if (!size_s)
            return EINVAL;
        *size_s++ = 0;
        char *path = line + 4;
        while (*path == ' ')
            path++;
        if (*path == '"' && path[strlen(path) - 1] == '"') {
            path++;
            path[strlen(path) - 1] = 0;
        }
        uint32_t bytes = shell_parse_uint(size_s, 10);
        unsigned mode = (unsigned)shell_parse_uint(mode_s, 8);
        shell_printf("READY %u\n", bytes);
        return shell_put(path, bytes, mode);
    }
    if (!strncmp(line, "mv ", 3)) {
        char *from = line + 3;
        while (*from == ' ')
            from++;
        char *space = strchr(from, ' ');
        if (!space)
            return EINVAL;
        *space++ = 0;
        while (*space == ' ')
            space++;
        int error = shell_rename(from, space);
        shell_printf(error ? "ERR %d\n" : "OK\n", error);
        return error;
    }
    if (!strncmp(line, "cat ", 4)) {
        const char *path = line + 4;
        while (*path == ' ')
            path++;
        return shell_cat(path);
    }
    if (!strncmp(line, "mkdir ", 6)) {
        const char *path = line + 6;
        while (*path == ' ')
            path++;
        int error = shell_mkdir_p(path);
        shell_printf(error ? "ERR %d\n" : "OK\n", error);
        return error;
    }
    if (!strncmp(line, "rm ", 3)) {
        const char *path = line + 3;
        while (*path == ' ')
            path++;
        int error = shell_remove(path);
        shell_printf(error ? "ERR %d\n" : "OK\n", error);
        return error;
    }
    if (!strncmp(line, "chmod ", 6)) {
        char *mode_s = strrchr(line, ' ');
        if (!mode_s)
            return EINVAL;
        *mode_s++ = 0;
        const char *path = line + 6;
        while (*path == ' ')
            path++;
        int error = shell_chmod(path, (unsigned)shell_parse_uint(mode_s, 8));
        shell_printf(error ? "ERR %d\n" : "OK\n", error);
        return error;
    }
    if (!strncmp(line, "own ", 4)) {
        const char *path = line + 4;
        while (*path == ' ')
            path++;
        int error = shell_own_mobile(path);
        shell_printf(error ? "ERR %d\n" : "OK\n", error);
        return error;
    }
    if (!strcmp(line, "bluetooth address")) {
        extern void pearl_bluetooth_address(void (*)(const char *)) __attribute__((weak));
        if (!pearl_bluetooth_address) { shell_puts("ERR nobluetooth\n"); return ENODEV; }
        pearl_bluetooth_address(shell_puts);
        return 0;
    }
    if (!strcmp(line, "bluetooth status")) {
        extern void pearl_bluetooth_status(void (*)(const char *)) __attribute__((weak));
        if (!pearl_bluetooth_status) { shell_puts("ERR nobluetooth\n"); return ENODEV; }
        pearl_bluetooth_status(shell_puts);
        return 0;
    }
    if (!strcmp(line, "modem") || !strncmp(line, "modem ", 6)) {
        extern void pearl_modem_shell(const char *, void (*)(const char *)) __attribute__((weak));
        if (pearl_modem_shell) {
            pearl_modem_shell(line[5] ? line + 6 : "", shell_puts);
            return 0;
        }
        shell_puts("ERR nomodem\n");
        return ENODEV;
    }
    if (!strcmp(line, "cpufreq") || !strncmp(line, "cpufreq ", 8)) {
        extern void pearl_cpufreq_shell(const char *, void (*)(const char *)) __attribute__((weak));
        if (pearl_cpufreq_shell) {
            pearl_cpufreq_shell(line[7] ? line + 8 : "", shell_puts);
            return 0;
        }
        shell_puts("ERR nocpufreq\n");
        return ENODEV;
    }
    if (!strcmp(line, "gpufreq") || !strncmp(line, "gpufreq ", 8)) {
        extern void pearl_gpufreq_shell(const char *, void (*)(const char *)) __attribute__((weak));
        if (pearl_gpufreq_shell) {
            pearl_gpufreq_shell(line[7] ? line + 8 : "", shell_puts);
            return 0;
        }
        shell_puts("ERR nogpufreq\n");
        return ENODEV;
    }
    if (!strcmp(line, "power") || !strncmp(line, "power ", 6)) {
        extern void pearl_power_shell(const char *, void (*)(const char *)) __attribute__((weak));
        if (pearl_power_shell) {
            pearl_power_shell(line[5] ? line + 6 : "", shell_puts);
            return 0;
        }
        shell_puts("ERR nopower\n");
        return ENODEV;
    }
    if (!strcmp(line, "audio") || !strncmp(line, "audio ", 6)) {
        extern void pearl_audio_shell(const char *, void (*)(const char *)) __attribute__((weak));
        if (pearl_audio_shell) {
            pearl_audio_shell(line[5] ? line + 6 : "", shell_puts);
            return 0;
        }
        shell_puts("ERR noaudio\n");
        return ENODEV;
    }
    if (!strcmp(line, "haptic") || !strncmp(line, "haptic ", 7)) {
        extern void pearl_haptic_shell(const char *, void (*)(const char *)) __attribute__((weak));
        if (pearl_haptic_shell) {
            pearl_haptic_shell(line[6] ? line + 7 : "", shell_puts);
            return 0;
        }
        shell_puts("ERR nohaptic\n");
        return ENODEV;
    }
    shell_puts("ERR unknown\n");
    return EINVAL;
}

static void
pearlsh_poll(void)
{
    if (!usb_cdc_mode)
        return;
    if (usb.dtr && !shell_dtr) {
        shell_dtr = 1;
        shell_started = 0;
        shell_quiet = 0;
        shell_trace_on = 0;
    } else if (!usb.dtr) {
        shell_dtr = 0;
    }
    if (!usb.configured || !usb_cdc_console_rx_ready() ||
        !usb_cdc_console_ready())
        return;
    if (!shell_started) {
        shell_started = 1;
        printf("PEARL USB: shell prompt rx=%u tx=%u\n",
            usb_cdc_console_rx_ready(), usb_cdc_console_ready());
        shell_puts("\nPEARL> ");
    }
    uint8_t value;
    while (shell_rx_get(&value)) {
        if (value == '\r' || value == '\n') {
            if (!shell_line_len) {
                shell_puts("PEARL> ");
                continue;
            }
            shell_line[shell_line_len] = 0;
            shell_line_len = 0;
            shell_execute(shell_line);
            shell_puts("PEARL> ");
        } else if (value == 8 || value == 127) {
            if (shell_line_len)
                shell_line_len--;
        } else if (value >= 32 && value < 127) {
            if (shell_line_len + 1 < sizeof(shell_line))
                shell_line[shell_line_len++] = (char)value;
        }
    }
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
	static int reported;
	vfs_context_t ctx = vfs_context_current();

	if (usb.log_vp)
		return;
	for (unsigned i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
		vnode_t vp = NULL;
		errno_t error = vnode_open(paths[i], O_WRONLY | O_CREAT,
		    0644, 0, &vp, ctx);
		if (error == 0 && vp) {
			struct vnode_attr va;
			VATTR_INIT(&va);
			VATTR_WANTED(&va, va_data_size);
			if (vnode_getattr(vp, &va, ctx) != 0 ||
			    !VATTR_IS_SUPPORTED(&va, va_data_size) || va.va_data_size < 0) {
				(void)vnode_close(vp, FWRITE, ctx);
				continue;
			}
			usb.log_vp = vp;
			usb.log_file_off = (uint64_t)va.va_data_size;
			static const char banner[] = "\n===== YukinoXNU boot =====\n";
			usb_log_file_write(banner, sizeof(banner) - 1);
			printf("PEARL USB: persistent console log at %s\n", paths[i]);
			return;
		}
	}
	if (!reported) {
		reported = 1;
		printf("PEARL USB: persistent console log open failed\n");
	}
}

static void
usb_log_file_write(const char *data, uint32_t len)
{
	uio_t uio;
	vfs_context_t ctx;
	user_ssize_t resid;

	if (!usb.log_vp || !len)
		return;
	uio = uio_create(1, usb.log_file_off, UIO_SYSSPACE, UIO_WRITE);
	if (!uio)
		return;
	if (uio_addiov(uio, (user_addr_t)(uintptr_t)data, len) != 0) {
		uio_free(uio);
		return;
	}
	ctx = vfs_context_current();
	if (VNOP_WRITE(usb.log_vp, uio, 0, ctx) == 0) {
		resid = uio_resid(uio);
		usb.log_file_off += len - (uint32_t)resid;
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

	if (usb_cdc_mode) {
		usb_log_raw_sync();
		usb.log_file_pos = 0;
		usb_log_file_open();
		if (usb.log_vp)
			usb_log_file_sync();
	}

	unsigned log_open_ticks = 0;
	for (;;) {
		if (usb_cdc_mode) {
			usb_log_file_sync();
			if (!usb.log_vp && ++log_open_ticks >= 1000) {
				log_open_ticks = 0;
				usb_log_file_open();
				if (usb.log_vp)
					usb_log_file_sync();
			}
		}
		lck_mtx_lock(&usb_control_lock);
#if MACH_KDP && CONFIG_KDP_INTERACTIVE_DEBUGGING
		bool kdp_requested = pearl_cdc_control_take_debugger();
		bool kdp_ran = kdp_requested && pearl_kdp_run_locked();
#endif
		uint32_t configured = usb.configured;
		if (configured) {
			usb_rx_poll();
			if (usb_composite_mode)
				usb_cdc_rx_poll();
			if (usb.tx_ready) {
				usb_tx_poll();
				if (usb_composite_mode)
					usb_cdc_tx_poll();
				if (usb_apple_mode)
					apple_tx_flush();
				if (usb_cdc_mode && !shell_quiet && usb.dtr &&
				    !usb_cdc_console_busy()) {
					uint64_t next_pos = usb.log_pos;
					uint32_t n = usb_console_copy(&next_pos,
					    chunk, sizeof(chunk));
					if (n && usb_cdc_console_queue(
					    (const uint8_t *)chunk, n))
						usb.log_pos = next_pos;
				} else if (shell_quiet) {
					uint64_t next_pos = usb.log_pos;
					(void)usb_console_copy(&next_pos,
					    chunk, sizeof(chunk));
					usb.log_pos = next_pos;
				}
			}
		}
		lck_mtx_unlock(&usb_control_lock);
#if MACH_KDP && CONFIG_KDP_INTERACTIVE_DEBUGGING
		if (kdp_requested)
			shell_puts(kdp_ran ? "KDP DONE\nPEARL> " : "KDP BUSY\nPEARL> ");
#endif
		/* Shell I/O may sleep in HFS for seconds.  Keep it off the
		 * control lock so EP0 (CDC status/reboot) still runs while a
		 * file write is in flight; the bulk endpoints have no other
		 * user in this thread. */
		if (configured)
			pearlsh_poll();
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
		pearl_cdc_control_reset();
		(void)usb_stop_data_endpoints();
		shell_rx_head = shell_rx_tail = 0;
		shell_line_len = 0;
		shell_started = 0;
		wr(usb.mac, U3D_DEVICE_CONF, conf & ~(0x7fU << 24));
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

static void
usb_phy_hs_slew_cal(void)
{
    uint32_t tmp;
    int fm_out = 0;
    int calib = 4;
    unsigned spin;

    /* Mainline generic-tphy-v2 HS slew calibration. */
    wr(usb.phy, PHY_USBPHYACR5,
        rd(usb.phy, PHY_USBPHYACR5) | PHY_PA5_HSTX_SRCAL_EN);
    delay(1);

    wr(usb.phy, PHY_U2FREQ_FMMONR1,
        rd(usb.phy, PHY_U2FREQ_FMMONR1) | PHY_FM_FRCK_EN);

    tmp = rd(usb.phy, PHY_U2FREQ_FMCR0);
    tmp &= ~(0xffffffU | (3U << 26));
    tmp |= 1024U;
    wr(usb.phy, PHY_U2FREQ_FMCR0, tmp);
    wr(usb.phy, PHY_U2FREQ_FMCR0, tmp | PHY_FM_FREQDET_EN);

    for (spin = 0; spin < 200; spin++) {
        if (rd(usb.phy, PHY_U2FREQ_FMMONR1) & PHY_FM_VALID)
            break;
        delay(1);
    }
    if (spin < 200)
        fm_out = rd(usb.phy, PHY_U2FREQ_VALUE);

    wr(usb.phy, PHY_U2FREQ_FMCR0,
        rd(usb.phy, PHY_U2FREQ_FMCR0) & ~PHY_FM_FREQDET_EN);
    wr(usb.phy, PHY_U2FREQ_FMMONR1,
        rd(usb.phy, PHY_U2FREQ_FMMONR1) & ~PHY_FM_FRCK_EN);

    if (fm_out > 0) {
        uint32_t v = (26U * 28U * 1024U) / (uint32_t)fm_out;
        calib = (int)((v + 500U) / 1000U);
    }
    if (calib < 0)
        calib = 0;
    if (calib > 7)
        calib = 7;
    tmp = rd(usb.phy, PHY_USBPHYACR5);
    tmp &= ~PHY_PA5_HSTX_SRCTRL;
    tmp |= ((uint32_t)calib << 12);
    tmp &= ~PHY_PA5_HSTX_SRCAL_EN;
    wr(usb.phy, PHY_USBPHYACR5, tmp);
    usb.hs_fm = fm_out;
    usb.hs_calib = calib;
    printf("PEARL USB: HS slew fm=%d calib=%d\n", fm_out, calib);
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
	usb.phy_in_acr0 = rd(usb.phy, PHY_USBPHYACR0);
	usb.phy_in_acr1 = rd(usb.phy, PHY_USBPHYACR1);
	usb.phy_in_acr5 = rd(usb.phy, PHY_USBPHYACR5);
	usb.phy_in_acr6 = rd(usb.phy, PHY_USBPHYACR6);
	usb.phy_in_dtm0 = inherited_dtm0;
	usb.phy_in_dtm1 = rd(usb.phy, PHY_U2PHYDTM1);
	usb.phy_in_fm = rd(usb.phy, PHY_U2FREQ_VALUE);
	uint32_t dtm0 = inherited_dtm0 & ~(PHY_DTM0_FORCE_UART | PHY_DTM0_FORCE_DATAIN |
	    PHY_DTM0_FORCE_DM_PD | PHY_DTM0_FORCE_DP_PD | PHY_DTM0_FORCE_XCVRSEL |
	    PHY_DTM0_FORCE_SUSPEND | PHY_DTM0_FORCE_TERMSEL | PHY_DTM0_DATAIN |
	    PHY_DTM0_DM_PD | PHY_DTM0_DP_PD | PHY_DTM0_XCVRSEL | PHY_DTM0_TERMSEL);
	wr(usb.phy, PHY_U2PHYDTM0, dtm0);
	uint32_t dtm1 = rd(usb.phy, PHY_U2PHYDTM1);
	dtm1 &= ~(1U << 16);
	wr(usb.phy, PHY_U2PHYDTM1, dtm1);
	wr(usb.phy, PHY_USBPHYACR0, rd(usb.phy, PHY_USBPHYACR0) | (1U << 5));
	/* Force the U2 PLL on and select the 26 MHz reference divider. */
	uint32_t acr0 = rd(usb.phy, PHY_USBPHYACR0);
	acr0 &= ~(3U << 6);
	acr0 |= (1U << 5) | (1U << 15);
	wr(usb.phy, PHY_USBPHYACR0, acr0);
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

	usb_phy_hs_slew_cal();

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
	if (usb_high_speed)
		usb_setbits(usb.mac, U3D_POWER_MANAGEMENT, (1U << 5)); /* HS_ENABLE */
	else
		usb_clrbits(usb.mac, U3D_POWER_MANAGEMENT, (1U << 5));
	/* USB2 high-speed chirp is controlled by HS_ENABLE; descriptors still
	 * advertise 64-byte bulk endpoints until the link speed is confirmed. */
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

	/* Connect after the PHY has settled and the speed policy is programmed. */
	usb_setbits(usb.mac, U3D_POWER_MANAGEMENT,
	    (1U << 6) | (1U << 0));
	usb.phy_out_acr0 = rd(usb.phy, PHY_USBPHYACR0);
	usb.phy_out_acr5 = rd(usb.phy, PHY_USBPHYACR5);
	usb.phy_out_dtm0 = rd(usb.phy, PHY_U2PHYDTM0);
	usb.phy_out_dtm1 = rd(usb.phy, PHY_U2PHYDTM1);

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
	pearl_cdc_control_start();
	pearl_cdc_control_reset();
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
	int apple = 0;
	int both = 0;
	int hs = 0;
	PE_parse_boot_argn("-usb-apple", &apple, sizeof(apple));
	PE_parse_boot_argn("-usb-both", &both, sizeof(both));
	PE_parse_boot_argn("-usb-highspeed", &hs, sizeof(hs));
	usb_composite_mode = both != 0;
	usb_apple_mode = (apple || both) != 0;
	usb_cdc_mode = (!apple || both) != 0;
	usb_high_speed = on == 2 || hs != 0;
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
	rx_gpd = (struct qmu_gpd *)(usb.dma + 0x3000);
	rx_gpd_pa = usb.dma_pa + 0x3000;
	rxbuf = usb.dma + 0x4000;
	rxbuf_pa = usb.dma_pa + 0x4000;
	cdc_tx_gpd = (struct qmu_gpd *)(usb.dma + 0x24000);
	cdc_tx_gpd_pa = usb.dma_pa + 0x24000;
	cdc_txbuf = usb.dma + 0x25000;
	cdc_txbuf_pa = usb.dma_pa + 0x25000;
	cdc_rx_gpd = (struct qmu_gpd *)(usb.dma + 0x27000);
	cdc_rx_gpd_pa = usb.dma_pa + 0x27000;
	cdc_rxbuf = usb.dma + 0x28000;
	cdc_rxbuf_pa = usb.dma_pa + 0x28000;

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
