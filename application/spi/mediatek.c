/* SPDX-License-Identifier: GPL-2.0-only
 * MediaTek SPI FIFO path for the MT6895 SPI2 controller.
 *
 * Register layout follows spi-mt65xx.c for the mt6983-compatible IPM block:
 * the controller owns CS for the whole packet, SCK/CS timing lives in
 * CFG2/CFG0 (enhanced timing), and packet length lives in CFG1.  This path
 * deliberately handles one FIFO-sized packet at a time; callers must keep
 * transfers at or below 32 bytes.  It never uses DMA or interrupt delivery.
 */
#include <lk/spi.h>

#define SPI_CFG0       0x00
#define SPI_CFG1       0x04
#define SPI_TX_DATA    0x10
#define SPI_RX_DATA    0x14
#define SPI_CMD        0x18
#define SPI_STATUS0    0x1c
#define SPI_STATUS1    0x20
#define SPI_PAD_SEL    0x24
#define SPI_CFG2       0x28
#define SPI_CFG3       0x40

#define CMD_ACT        (1U << 0)
#define CMD_RST        (1U << 2)
#define CMD_TXMSBF     (1U << 12)
#define CMD_RXMSBF     (1U << 13)
#define CMD_FINISH_IE  (1U << 16)
#define CMD_PAUSE_IE   (1U << 17)
#define CMD_NONIDLE    (1U << 19)

#define MAX_FIFO       32U
#define CMD_BASE       (CMD_TXMSBF | CMD_RXMSBF | CMD_FINISH_IE | CMD_PAUSE_IE | CMD_NONIDLE)

static void reset(struct lk_spi *b)
{
    lk_u32 command = b->read(b->context, SPI_CMD);
    b->write(b->context, SPI_CMD, command | CMD_RST);
    b->write(b->context, SPI_CMD, command & ~CMD_RST);
}

int lk_mtk_spi_init(struct lk_spi *b)
{
    if (!b || !b->read || !b->write || !b->time_us || !b->speed_hz ||
        b->source_hz > 1000000000 || b->speed_hz < 100000 ||
        b->speed_hz > b->source_hz / 2 || !b->timeout_us ||
        b->timeout_us > 1000000 || b->pad > 3)
        return -1;

    reset(b);
    b->write(b->context, SPI_PAD_SEL, b->pad);
    b->write(b->context, SPI_CFG3, 0);           /* full duplex, one data pin */
    b->write(b->context, SPI_CMD, CMD_BASE);     /* idle, MSB first, IPM non-idle */
    b->failed = 0;
    (void)b->read(b->context, SPI_STATUS0);
    (void)b->read(b->context, SPI_STATUS1);
    return 0;
}

int lk_mtk_spi_transfer(struct lk_spi *b, const unsigned char *tx,
                        unsigned char *rx, lk_u32 size)
{
    if (!b || !tx || !rx || !size || size > MAX_FIFO || b->failed)
        return -1;

    lk_u32 divider = (b->source_hz + b->speed_hz - 1) / b->speed_hz;
    lk_u32 half = (divider + 1) / 2;
    if (!half || half > 0xffff)
        return -1;
    /* Enhanced timing: CFG2 carries SCK high/low, CFG0 carries CS hold/setup. */
    lk_u32 timing = (half - 1) | ((half - 1) << 16);
    lk_u32 cs_time = half * 2;
    lk_u32 cs_timing = (cs_time - 1) | ((cs_time - 1) << 16);
    b->write(b->context, SPI_CFG2, timing);
    b->write(b->context, SPI_CFG0, cs_timing);

    lk_u32 config = b->read(b->context, SPI_CFG1);
    config &= ~(0xffff0000U | 0xff00U | 0xffU);
    config |= ((size - 1) & 0xffffU) << 16;      /* IPM packet length */
    config |= (cs_time - 1) & 0xffU;             /* CS idle */
    b->write(b->context, SPI_CFG1, config);

    b->write(b->context, SPI_CFG3, 0);
    (void)b->read(b->context, SPI_STATUS0);
    (void)b->read(b->context, SPI_STATUS1);

    for (lk_u32 i = 0; i < size; i += 4) {
        lk_u32 word = 0;
        for (lk_u32 j = 0; j < 4 && i + j < size; ++j)
            word |= (lk_u32)tx[i + j] << (8 * j);
        b->write(b->context, SPI_TX_DATA, word);
    }

    b->write(b->context, SPI_CMD, CMD_BASE | CMD_ACT);
    lk_u64 start = b->time_us(b->context);
    unsigned polls = 0;
    while (!b->read(b->context, SPI_STATUS1)) {
        if (++polls >= 200000 || b->time_us(b->context) - start >= b->timeout_us) {
            reset(b);
            b->failed = 1;
            return -3;
        }
    }
    (void)b->read(b->context, SPI_STATUS0);

    for (lk_u32 i = 0; i < size; i += 4) {
        lk_u32 word = b->read(b->context, SPI_RX_DATA);
        for (lk_u32 j = 0; j < 4 && i + j < size; ++j)
            rx[i + j] = (unsigned char)(word >> (8 * j));
    }
    /* Clear ACT; the controller has already released CS at packet end. */
    b->write(b->context, SPI_CMD, CMD_BASE);
    return 0;
}
