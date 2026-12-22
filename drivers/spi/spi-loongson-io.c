// SPDX-License-Identifier: GPL-2.0+
//
// Platform driver for Loongson-2K0300 SPI IO Support
//
// Copyright (C) 2017-2026 Loongson Technology Corporation Limited

#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/completion.h>
#include <linux/dmaengine.h>
#include <linux/dma-mapping.h>
#include <linux/err.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/spi/spi.h>
#include <linux/scatterlist.h>
#include <linux/string.h>

/* Loongson SPI-IO Controller registers */
#define LOONGSON_SPI_IO_CR1_REG			0x00
#define LOONGSON_SPI_IO_CR2_REG			0x04
#define LOONGSON_SPI_IO_CR3_REG			0x08
#define LOONGSON_SPI_IO_CR4_REG			0x0c
#define LOONGSON_SPI_IO_IER_REG			0x10
#define LOONGSON_SPI_IO_SR1_REG			0x14
#define LOONGSON_SPI_IO_SR2_REG			0x18
#define LOONGSON_SPI_IO_CFG1_REG		0x20
#define LOONGSON_SPI_IO_CFG2_REG		0x24
#define LOONGSON_SPI_IO_CFG3_REG		0x28
#define LOONGSON_SPI_IO_CRC1_REG		0x30
#define LOONGSON_SPI_IO_CRC2_REG		0x34
#define LOONGSON_SPI_IO_DR_REG			0x40

/* Bitfields of LOONGSON_SPI_IO_CR1_REG */
#define LOONGSON_SPI_IO_CR1_SPE			BIT(0)
#define LOONGSON_SPI_IO_CR1_CSTART		BIT(1)
#define LOONGSON_SPI_IO_CR1_AUTOSUS		BIT(2)
#define LOONGSON_SPI_IO_CR1_SSREV		BIT(8)

#define LOONGSON_SPI_IO_CR1_START_MASK		(LOONGSON_SPI_IO_CR1_CSTART | \
						 LOONGSON_SPI_IO_CR1_AUTOSUS)

/* Bitfields of LOONGSON_SPI_IO_CR2_REG */
#define LOONGSON_SPI_IO_CR2_RXFTHLV		GENMASK(1, 0)
#define LOONGSON_SPI_IO_CR2_RXDMAEN		BIT(7)
#define LOONGSON_SPI_IO_CR2_TXFTHLV		GENMASK(9, 8)
#define LOONGSON_SPI_IO_CR2_TXDMAEN		BIT(15)

#define LOONGSON_SPI_IO_CR2_DMAEN_MASK		(LOONGSON_SPI_IO_CR2_RXDMAEN | \
						 LOONGSON_SPI_IO_CR2_TXDMAEN)

#define LOONGSON_SPI_IO_CR2_MAX_FTHLV		FIELD_MAX(LOONGSON_SPI_IO_CR2_RXFTHLV)

/* Bitfields of LOONGSON_SPI_IO_CR3_REG */
#define LOONGSON_SPI_IO_CR3_TSIZE		GENMASK(15, 0)

#define LOONGSON_SPI_IO_MAX_FRAMES		(FIELD_MAX(LOONGSON_SPI_IO_CR3_TSIZE) + 1)

/* Bitfields of LOONGSON_SPI_IO_CR4_REG */
#define LOONGSON_SPI_IO_CR4_CTSIZE		GENMASK(15, 0)

/* Bitfields of LOONGSON_SPI_IO_IER_REG */
#define LOONGSON_SPI_IO_IER_RXAIE		BIT(0)
#define LOONGSON_SPI_IO_IER_TXAIE		BIT(1)
#define LOONGSON_SPI_IO_IER_DXAIE		BIT(2)
#define LOONGSON_SPI_IO_IER_RXEIE		BIT(4)
#define LOONGSON_SPI_IO_IER_TXEIE		BIT(5)
#define LOONGSON_SPI_IO_IER_SUSPIE		BIT(7)
#define LOONGSON_SPI_IO_IER_OVRIE		BIT(8)
#define LOONGSON_SPI_IO_IER_UDRIE		BIT(9)
#define LOONGSON_SPI_IO_IER_CRCEIE		BIT(10)
#define LOONGSON_SPI_IO_IER_MODFIE		BIT(11)
#define LOONGSON_SPI_IO_IER_EOTIE		BIT(15)

#define LOONGSON_SPI_IO_IER_ERR_MASK		(LOONGSON_SPI_IO_IER_OVRIE | \
						 LOONGSON_SPI_IO_IER_UDRIE | \
						 LOONGSON_SPI_IO_IER_CRCEIE | \
						 LOONGSON_SPI_IO_IER_MODFIE)

/* Bitfields of LOONGSON_SPI_IO_SR1_REG */
#define LOONGSON_SPI_IO_SR1_RXA			BIT(0)
#define LOONGSON_SPI_IO_SR1_TXA			BIT(1)
#define LOONGSON_SPI_IO_SR1_DXA			BIT(2)
#define LOONGSON_SPI_IO_SR1_RXE			BIT(4)
#define LOONGSON_SPI_IO_SR1_TXE			BIT(5)
#define LOONGSON_SPI_IO_SR1_SUSP		BIT(7)
#define LOONGSON_SPI_IO_SR1_OVR			BIT(8)
#define LOONGSON_SPI_IO_SR1_UDR			BIT(9)
#define LOONGSON_SPI_IO_SR1_CRCE		BIT(10)
#define LOONGSON_SPI_IO_SR1_MODF		BIT(11)
#define LOONGSON_SPI_IO_SR1_EOT			BIT(15)

#define LOONGSON_SPI_IO_SR1_ERR_MASK		(LOONGSON_SPI_IO_SR1_OVR | \
						 LOONGSON_SPI_IO_SR1_UDR | \
						 LOONGSON_SPI_IO_SR1_MODF | \
						 LOONGSON_SPI_IO_SR1_CRCE)

/* Bitfields of LOONGSON_SPI_IO_SR2_REG */
#define LOONGSON_SPI_IO_SR2_RXFLV		GENMASK(2, 0)
#define LOONGSON_SPI_IO_SR2_TXFLV		GENMASK(10, 8)

/* Bitfields of LOONGSON_SPI_IO_CFG1_REG */
#define LOONGSON_SPI_IO_CFG1_CPOL		BIT(0)
#define LOONGSON_SPI_IO_CFG1_CPHA		BIT(1)
#define LOONGSON_SPI_IO_CFG1_LSBFRST		BIT(7)
#define LOONGSON_SPI_IO_CFG1_DSIZE		GENMASK(12, 8)

/* Bitfields of LOONGSON_SPI_IO_CFG2_REG */
#define LOONGSON_SPI_IO_CFG2_BRDEC		GENMASK(7, 2)
#define LOONGSON_SPI_IO_CFG2_BRINT		GENMASK(15, 8)

#define LOONGSON_SPI_IO_CFG2_MIN_BRINT		2
#define LOONGSON_SPI_IO_CFG2_MAX_BRINT		FIELD_MAX(LOONGSON_SPI_IO_CFG2_BRINT)

/* Bitfields of LOONGSON_SPI_IO_CFG3_REG */
#define LOONGSON_SPI_IO_CFG3_MSTR		BIT(0)
#define LOONGSON_SPI_IO_CFG3_DIOSWP		BIT(1)
#define LOONGSON_SPI_IO_CFG3_DIE		BIT(2)
#define LOONGSON_SPI_IO_CFG3_DOE		BIT(3)
#define LOONGSON_SPI_IO_CFG3_SSMODE		GENMASK(9, 8)

/* Bitfields of LOONGSON_SPI_IO_CRC1_REG */
#define LOONGSON_SPI_IO_CRC1_CRCEN		BIT(0)
#define LOONGSON_SPI_IO_CRC1_CRCPOLY		GENMASK(31, 1)

/* Bitfields of LOONGSON_SPI_IO_CRC2_REG */
#define LOONGSON_SPI_IO_CRC2_RCRCINI		BIT(0)
#define LOONGSON_SPI_IO_CRC2_TCRCINI		BIT(1)
#define LOONGSON_SPI_IO_CRC2_CRCSIZE		GENMASK(12, 8)

/*
 * Driver-side software chunk size, not a hardware limit: the FIFO is serviced
 * four bytes at a time and each transfer's timeout has a one second floor, so
 * split oversized messages into pieces that comfortably fit.
 */
#define LOONGSON_SPI_IO_XFER_CHUNK_SIZE		SZ_64K

/**
 * enum xfer_mode - Loongson SPI transfer mode
 * @XFER_IDLE: no transfer is in progress
 * @XFER_INTERRUPT: interrupt-driven batch transfer
 * @XFER_DMA: DMA-driven transfer
 */
enum xfer_mode {
	XFER_IDLE,
	XFER_INTERRUPT,
	XFER_DMA,
};

/**
 * struct loongson_spi_priv - private data for the Loongson SPI controller
 * @controller: SPI controller instance
 * @dev: device backing the controller
 * @base: MMIO base address of the SPI controller
 * @hz: last requested SPI bus clock in Hz
 * @clk_rate: parent clock rate in Hz
 * @mode: current SPI mode bits
 * @bits_per_word: current word size in bits
 * @frame_bytes: bytes occupied by one frame in the FIFO and transfer buffers
 * @irq: interrupt number
 * @tx_buf: current transmit buffer for interrupt mode
 * @rx_buf: current receive buffer for interrupt mode
 * @remaining: bytes left in the current interrupt transfer
 * @xfer_ret: result of the current transfer
 * @batch_size: number of bytes in the current interrupt batch
 * @xfer_completion: completion signaled when the current transfer finishes
 * @dma_tx: DMA channel for TX
 * @dma_rx: DMA channel for RX
 * @use_dma: true if both DMA channels are available
 * @phys_base: physical base address used for DMA slave configuration
 * @xfer_mode: current transfer mode
 */
struct loongson_spi_priv {
	struct spi_controller   *controller;
	struct device		*dev;
	void __iomem		*base;
	u32                     hz;
	u64                     clk_rate;
	u8                      mode;
	u8			bits_per_word;
	u8			frame_bytes;

	int			irq;
	const u8		*tx_buf;
	u8			*rx_buf;
	u32			remaining;
	int			xfer_ret;
	u32			batch_size;
	struct completion	xfer_completion;

	struct dma_chan		*dma_tx;
	struct dma_chan		*dma_rx;
	bool			use_dma;
	phys_addr_t		phys_base;
	enum xfer_mode		xfer_mode;
};

/* Module parameter: DMA threshold (bytes), adjustable at runtime */
static unsigned int dma_threshold = 1024;
module_param(dma_threshold, uint, 0644);
MODULE_PARM_DESC(dma_threshold, "Minimum transfer length to use DMA (default 1024)");

static void loongson_spi_writel(struct loongson_spi_priv *priv, u32 reg, u32 data)
{
	writel(data, priv->base + reg);
}

static u32 loongson_spi_readl(struct loongson_spi_priv *priv, u32 reg)
{
	return readl(priv->base + reg);
}

static void loongson_spi_update_bits(struct loongson_spi_priv *priv, u32 reg,
				     u32 mask, u32 val)
{
	u32 tmp = readl(priv->base + reg);

	tmp &= ~mask;
	tmp |= val & mask;
	writel(tmp, priv->base + reg);
}

/**
 * loongson_spi_io_read_dr() - Read one complete frame from the RX FIFO
 * @priv: controller private data
 *
 * The APB read width follows the 1, 2 or 4 byte FIFO storage width selected
 * by DSIZE. The unused high bits are zero and the low byte is stored first.
 *
 * Return: one frame in a little-endian container.
 */
static u32 loongson_spi_io_read_dr(struct loongson_spi_priv *priv)
{
	void __iomem *dr = priv->base + LOONGSON_SPI_IO_DR_REG;

	switch (priv->frame_bytes) {
	case 1:
		return readb(dr);
	case 2:
		return readw(dr);
	default:
		return readl(dr);
	}
}

/**
 * loongson_spi_io_write_dr() - Write one complete frame to the TX FIFO
 * @priv: controller private data
 * @data: frame in a little-endian container
 *
 * Select the APB write strobes for a 1, 2 or 4 byte FIFO access according to
 * the storage width selected by DSIZE.
 */
static void loongson_spi_io_write_dr(struct loongson_spi_priv *priv, u32 data)
{
	void __iomem *dr = priv->base + LOONGSON_SPI_IO_DR_REG;

	if (priv->frame_bytes == 1)
		writeb(data, dr);
	else if (priv->frame_bytes == 2)
		writew(data, dr);
	else
		writel(data, dr);
}

/**
 * loongson_spi_io_cfg_write() - Write a configuration register
 * @priv: controller private data
 * @reg: configuration register offset
 * @val: value to write
 *
 * CFG1/CFG2/CFG3 and CRCx writes are rejected while CR1.SPE is set.
 * Temporarily disable the peripheral and restore CR1 around the write.
 * The caller must ensure that no transfer is active. In normal SS mode
 * ss_o = !SPE, so callers must also ensure CS is deasserted; toggling SPE
 * while CS is active glitches the CS line.
 */
static void loongson_spi_io_cfg_write(struct loongson_spi_priv *priv, u32 reg, u32 val)
{
	u32 cr1 = loongson_spi_readl(priv, LOONGSON_SPI_IO_CR1_REG);

	loongson_spi_writel(priv, LOONGSON_SPI_IO_CR1_REG,
			    cr1 & ~LOONGSON_SPI_IO_CR1_SPE);
	loongson_spi_writel(priv, reg, val);
	loongson_spi_writel(priv, LOONGSON_SPI_IO_CR1_REG, cr1);
}

/**
 * loongson_spi_io_timeout() - Calculate a transfer completion timeout
 * @priv: controller private data
 * @xfer: SPI transfer being timed
 *
 * Use twice the calculated wire time, with a minimum timeout of one second.
 *
 * Return: timeout in jiffies.
 */
static unsigned long loongson_spi_io_timeout(struct loongson_spi_priv *priv,
					     struct spi_transfer *xfer)
{
	u64 frames = xfer->len / priv->frame_bytes;
	u64 nsec = frames * priv->bits_per_word * NSEC_PER_SEC;
	u32 rate = priv->hz ? priv->hz : 1000;
	u64 msec = DIV64_U64_ROUND_UP(nsec, (u64)rate * NSEC_PER_MSEC);

	return msecs_to_jiffies(max_t(u64, msec * 2, 1000));
}

/**
 * loongson_spi_io_set_thresh() - Program the FIFO thresholds
 * @priv: controller private data
 * @dma: true selects the maximum threshold (4 bytes) for DMA; false selects
 *       the minimum, i.e. one frame aligned up to DSIZE, for interrupt-driven
 *       batches
 */
static void loongson_spi_io_set_thresh(struct loongson_spi_priv *priv, bool dma)
{
	u32 val = 0;

	if (dma)
		val = FIELD_PREP(LOONGSON_SPI_IO_CR2_RXFTHLV, LOONGSON_SPI_IO_CR2_MAX_FTHLV) |
		      FIELD_PREP(LOONGSON_SPI_IO_CR2_TXFTHLV, LOONGSON_SPI_IO_CR2_MAX_FTHLV);

	loongson_spi_update_bits(priv, LOONGSON_SPI_IO_CR2_REG,
				 LOONGSON_SPI_IO_CR2_RXFTHLV | LOONGSON_SPI_IO_CR2_TXFTHLV,
				 val);
}

/**
 * loongson_spi_io_drain_rx() - Discard every frame currently in the RX FIFO
 * @priv: controller private data
 */
static void loongson_spi_io_drain_rx(struct loongson_spi_priv *priv)
{
	while (FIELD_GET(LOONGSON_SPI_IO_SR2_RXFLV,
			 loongson_spi_readl(priv, LOONGSON_SPI_IO_SR2_REG)))
		loongson_spi_io_read_dr(priv);
}

/**
 * loongson_spi_io_set_cs() - Drive the chip-select output level
 * @spi: SPI target device
 * @level: true drives the CS line to logic high, i.e. deasserted for the
 *         default active-low chip selects (SPI core passes the electrical
 *         level, not the logical assert state)
 *
 * SSREV selects the CS output level.
 */
static void loongson_spi_io_set_cs(struct spi_device *spi, bool level)
{
	struct loongson_spi_priv *priv = spi_controller_get_devdata(spi->controller);
	u32 val = level ? LOONGSON_SPI_IO_CR1_SSREV : 0;

	loongson_spi_update_bits(priv, LOONGSON_SPI_IO_CR1_REG,
				 LOONGSON_SPI_IO_CR1_SSREV, val);
}

/**
 * loongson_spi_io_set_clk() - Program the SPI bus clock divider
 * @priv: controller private data
 * @hz: requested SPI bus clock in Hz
 */
static void loongson_spi_io_set_clk(struct loongson_spi_priv *priv, unsigned int hz)
{
	u32 val;

	val = clamp_val(DIV_ROUND_UP_ULL(priv->clk_rate, hz),
			LOONGSON_SPI_IO_CFG2_MIN_BRINT, LOONGSON_SPI_IO_CFG2_MAX_BRINT);

	loongson_spi_io_cfg_write(priv, LOONGSON_SPI_IO_CFG2_REG,
				  FIELD_PREP(LOONGSON_SPI_IO_CFG2_BRINT, val));

	priv->hz = hz;
}

/**
 * loongson_spi_io_set_mode() - Apply SPI mode bits and word size
 * @priv: controller private data
 * @mode: SPI mode bits from the target device
 * @bits_per_word: word size in bits
 *
 * Configure CPOL, CPHA and LSB_FIRST. DSIZE is programmed as the word size
 * minus one.
 */
static void loongson_spi_io_set_mode(struct loongson_spi_priv *priv, u32 mode,
				     u8 bits_per_word)
{
	u32 val = 0;

	if (mode & SPI_CPOL)
		val |= LOONGSON_SPI_IO_CFG1_CPOL;

	if (mode & SPI_CPHA)
		val |= LOONGSON_SPI_IO_CFG1_CPHA;

	if (mode & SPI_LSB_FIRST)
		val |= LOONGSON_SPI_IO_CFG1_LSBFRST;

	val |= FIELD_PREP(LOONGSON_SPI_IO_CFG1_DSIZE, bits_per_word - 1);
	loongson_spi_io_cfg_write(priv, LOONGSON_SPI_IO_CFG1_REG, val);

	priv->mode = mode;
	priv->bits_per_word = bits_per_word;

	if (bits_per_word <= 8)
		priv->frame_bytes = 1;
	else if (bits_per_word <= 16)
		priv->frame_bytes = 2;
	else
		priv->frame_bytes = 4;
}

/**
 * loongson_spi_io_update_state() - Apply per-transfer clock and device mode
 * @spi: SPI target device
 * @t: SPI transfer being configured
 */
static void loongson_spi_io_update_state(struct spi_device *spi, struct spi_transfer *t)
{
	struct loongson_spi_priv *priv = spi_controller_get_devdata(spi->controller);
	u8 bits_per_word = spi->bits_per_word;

	if (t && t->bits_per_word)
		bits_per_word = t->bits_per_word;

	if (t && priv->hz != t->speed_hz)
		loongson_spi_io_set_clk(priv, t->speed_hz);

	if (((spi->mode ^ priv->mode) & (SPI_MODE_X_MASK | SPI_LSB_FIRST)) ||
	    priv->bits_per_word != bits_per_word)
		loongson_spi_io_set_mode(priv, spi->mode, bits_per_word);
}

/**
 * loongson_spi_io_setup() - Validate an SPI target chip select
 * @spi: SPI target device being configured
 *
 * Return: 0 if the chip select is supported, otherwise %-EINVAL.
 */
static int loongson_spi_io_setup(struct spi_device *spi)
{
	if (spi_get_chipselect(spi, 0) >= spi->controller->num_chipselect)
		return -EINVAL;

	return 0;
}

/**
 * loongson_spi_io_optimize_message() - Split oversized transfers once
 * @msg: message to optimize
 *
 * Return: 0 on success, or a negative error code.
 */
static int loongson_spi_io_optimize_message(struct spi_message *msg)
{
	struct spi_controller *ctrl = msg->spi->controller;

	return spi_split_transfers_maxsize(ctrl, msg,
					   LOONGSON_SPI_IO_XFER_CHUNK_SIZE);
}

/**
 * loongson_spi_io_prepare_message() - Set up the controller for one message
 * @ctrl: SPI controller
 * @msg: message that is about to be transferred
 *
 * Runs before spi_map_msg(), so tx_sg/rx_sg are not available yet. Only resets
 * message-scoped FIFO/status state; the DMA or interrupt path programs its own
 * thresholds per transfer.
 *
 * Return: always 0.
 */
static int loongson_spi_io_prepare_message(struct spi_controller *ctrl,
					   struct spi_message *msg)
{
	struct loongson_spi_priv *priv = spi_controller_get_devdata(ctrl);

	loongson_spi_io_drain_rx(priv);
	loongson_spi_writel(priv, LOONGSON_SPI_IO_SR1_REG,
			    LOONGSON_SPI_IO_SR1_EOT | LOONGSON_SPI_IO_SR1_ERR_MASK);

	return 0;
}

/**
 * loongson_spi_can_dma() - Check whether a transfer can use DMA
 * @ctrl: SPI controller
 * @spi: SPI target device
 * @xfer: SPI transfer to check
 *
 * DMA requires both channels, non-NULL TX and RX buffers with four-byte
 * aligned addresses, a non-zero four-byte-aligned length, and a transfer
 * at least as large as dma_threshold.
 *
 * Return: true when DMA is supported for @xfer.
 */
static bool loongson_spi_can_dma(struct spi_controller *ctrl, struct spi_device *spi,
				 struct spi_transfer *xfer)
{
	struct loongson_spi_priv *priv = spi_controller_get_devdata(ctrl);

	if (!priv->use_dma)
		return false;

	if (!xfer->len || (xfer->len % 4))
		return false;

	if (!xfer->tx_buf || !xfer->rx_buf)
		return false;

	if (!IS_ALIGNED((unsigned long)xfer->tx_buf, 4) ||
	    !IS_ALIGNED((unsigned long)xfer->rx_buf, 4))
		return false;

	if (xfer->len < dma_threshold)
		return false;

	return true;
}

/**
 * loongson_spi_io_start_batch() - Start one interrupt-driven FIFO batch
 * @priv: controller private data
 *
 * Preload up to four FIFO bytes using whole frames, with zero-filled frames
 * when no TX buffer is present. TSIZE counts frames rather than bytes.
 */
static void loongson_spi_io_start_batch(struct loongson_spi_priv *priv)
{
	u32 batch_size, frames;
	u32 tx_data;

	if (priv->remaining == 0)
		return;

	batch_size = min_t(u32, priv->remaining, 4);
	frames = batch_size / priv->frame_bytes;
	priv->batch_size = batch_size;

	loongson_spi_writel(priv, LOONGSON_SPI_IO_CR3_REG, frames - 1);
	loongson_spi_writel(priv, LOONGSON_SPI_IO_CR4_REG, 0);

	for (unsigned int i = 0; i < batch_size; i += priv->frame_bytes) {
		tx_data = 0;
		if (priv->tx_buf) {
			memcpy(&tx_data, priv->tx_buf, priv->frame_bytes);
			priv->tx_buf += priv->frame_bytes;
		}
		loongson_spi_io_write_dr(priv, tx_data);
	}

	loongson_spi_writel(priv, LOONGSON_SPI_IO_SR1_REG, LOONGSON_SPI_IO_SR1_EOT);
	loongson_spi_update_bits(priv, LOONGSON_SPI_IO_CR1_REG,
				 LOONGSON_SPI_IO_CR1_START_MASK,
				 LOONGSON_SPI_IO_CR1_START_MASK);
}

/**
 * loongson_spi_dma_config_and_submit() - Prepare RX and TX slave DMA
 * @priv: controller private data
 * @xfer: SPI transfer with scatterlists mapped by SPI core
 *
 * Configure both DMA channels for the shared data register and submit RX
 * before TX. Descriptors remain pending until the caller issues them.
 *
 * Return: 0 on success, or a negative error code on configuration,
 * preparation or submission failure.
 */
static int loongson_spi_dma_config_and_submit(struct loongson_spi_priv *priv,
					      struct spi_transfer *xfer)
{
	struct dma_async_tx_descriptor *tx_desc, *rx_desc;
	struct dma_slave_config tx_cfg = {0}, rx_cfg = {0};
	struct device *dev = priv->dev;
	int ret;

	tx_cfg.direction = DMA_MEM_TO_DEV;
	tx_cfg.dst_addr = priv->phys_base + LOONGSON_SPI_IO_DR_REG;
	tx_cfg.dst_addr_width = DMA_SLAVE_BUSWIDTH_4_BYTES;
	tx_cfg.dst_maxburst = 1;

	ret = dmaengine_slave_config(priv->dma_tx, &tx_cfg);
	if (ret) {
		dev_err(dev, "TX DMA config failed: %d", ret);
		return ret;
	}

	rx_cfg.direction = DMA_DEV_TO_MEM;
	rx_cfg.src_addr = priv->phys_base + LOONGSON_SPI_IO_DR_REG;
	rx_cfg.src_addr_width = DMA_SLAVE_BUSWIDTH_4_BYTES;
	rx_cfg.src_maxburst = 1;

	ret = dmaengine_slave_config(priv->dma_rx, &rx_cfg);
	if (ret) {
		dev_err(dev, "RX DMA config failed: %d", ret);
		return ret;
	}

	rx_desc = dmaengine_prep_slave_sg(priv->dma_rx, xfer->rx_sg.sgl,
					  xfer->rx_sg.nents, DMA_DEV_TO_MEM,
					  DMA_CTRL_ACK);
	if (IS_ERR_OR_NULL(rx_desc)) {
		ret = rx_desc ? PTR_ERR(rx_desc) : -ENOMEM;
		dev_err(priv->dev, "RX DMA prep_slave_sg failed: %d", ret);
		return ret;
	}

	ret = dma_submit_error(dmaengine_submit(rx_desc));
	if (ret) {
		dev_err(dev, "RX DMA submit failed");
		return ret;
	}

	tx_desc = dmaengine_prep_slave_sg(priv->dma_tx, xfer->tx_sg.sgl,
					  xfer->tx_sg.nents, DMA_MEM_TO_DEV,
					  DMA_CTRL_ACK);
	if (IS_ERR_OR_NULL(tx_desc)) {
		ret = tx_desc ? PTR_ERR(tx_desc) : -ENOMEM;
		dev_err(priv->dev, "TX DMA prep_slave_sg failed: %d", ret);
		return ret;
	}

	ret = dma_submit_error(dmaengine_submit(tx_desc));
	if (ret) {
		dev_err(dev, "TX DMA submit failed");
		return ret;
	}

	return 0;
}

/**
 * loongson_spi_dma_wait_eot() - Wait for the current DMA chunk to finish
 * @priv: controller private data
 * @xfer: SPI transfer used to calculate the timeout
 *
 * Return: 0 after EOT, %-ETIMEDOUT if EOT does not arrive, or the error
 * recorded by the IRQ handler.
 */
static int loongson_spi_dma_wait_eot(struct loongson_spi_priv *priv,
				     struct spi_transfer *xfer)
{
	if (!wait_for_completion_timeout(&priv->xfer_completion,
					 loongson_spi_io_timeout(priv, xfer))) {
		dev_err(priv->dev, "DMA transfer timeout (no EOT)");
		return -ETIMEDOUT;
	}

	return priv->xfer_ret;
}

/**
 * loongson_spi_dma_transfer() - Run one DMA-driven SPI transfer
 * @priv: controller private data
 * @xfer: SPI transfer with TX and RX scatterlists
 * @bus_started: set to true once CSTART has been written
 *
 * One pair of DMA descriptors covers the complete transfer. The SPI engine
 * is restarted in chunks of at most %LOONGSON_SPI_IO_MAX_FRAMES because its
 * transfer-count register is 16 bits wide. RX is issued before TX.
 *
 * All exits disable EOT/error interrupts, stop the engine and terminate
 * both DMA channels. Any RX FIFO residue is discarded by the message
 * teardown path. @bus_started tells the caller whether a failure can
 * safely retry the transfer in interrupt mode: once it is true, retrying
 * would duplicate bus traffic and is therefore not allowed.
 *
 * Return: 0 on success, or a negative error code.
 */
static int loongson_spi_dma_transfer(struct loongson_spi_priv *priv,
				     struct spi_transfer *xfer,
				     bool *bus_started)
{
	u32 frames = xfer->len / priv->frame_bytes;
	u32 done, chunk_frames;
	int ret;

	*bus_started = false;

	ret = loongson_spi_dma_config_and_submit(priv, xfer);
	if (ret)
		goto out_stop;

	priv->xfer_ret = 0;
	priv->xfer_mode = XFER_DMA;

	loongson_spi_update_bits(priv, LOONGSON_SPI_IO_CR1_REG,
				 LOONGSON_SPI_IO_CR1_AUTOSUS,
				 LOONGSON_SPI_IO_CR1_AUTOSUS);

	/* RX must be ready before TX can start filling the controller FIFO. */
	dma_async_issue_pending(priv->dma_rx);
	dma_async_issue_pending(priv->dma_tx);

	loongson_spi_update_bits(priv, LOONGSON_SPI_IO_CR2_REG,
				 LOONGSON_SPI_IO_CR2_DMAEN_MASK,
				 LOONGSON_SPI_IO_CR2_DMAEN_MASK);

	for (done = 0; done < frames; done += chunk_frames) {
		chunk_frames = min_t(u32, frames - done,
				     LOONGSON_SPI_IO_MAX_FRAMES);

		priv->xfer_ret = 0;
		reinit_completion(&priv->xfer_completion);
		loongson_spi_writel(priv, LOONGSON_SPI_IO_CR3_REG,
				    chunk_frames - 1);
		loongson_spi_writel(priv, LOONGSON_SPI_IO_CR4_REG, 0);
		loongson_spi_writel(priv, LOONGSON_SPI_IO_SR1_REG,
				    LOONGSON_SPI_IO_SR1_EOT);

		*bus_started = true;
		loongson_spi_update_bits(priv, LOONGSON_SPI_IO_CR1_REG,
					 LOONGSON_SPI_IO_CR1_CSTART,
					 LOONGSON_SPI_IO_CR1_CSTART);

		ret = loongson_spi_dma_wait_eot(priv, xfer);
		if (ret)
			break;
	}

out_stop:
	loongson_spi_update_bits(priv, LOONGSON_SPI_IO_IER_REG,
				 LOONGSON_SPI_IO_IER_EOTIE |
				 LOONGSON_SPI_IO_IER_ERR_MASK, 0);
	priv->xfer_mode = XFER_IDLE;

	loongson_spi_update_bits(priv, LOONGSON_SPI_IO_CR1_REG,
				 LOONGSON_SPI_IO_CR1_CSTART, 0);
	loongson_spi_update_bits(priv, LOONGSON_SPI_IO_CR2_REG,
				 LOONGSON_SPI_IO_CR2_DMAEN_MASK, 0);

	/* Quiesce both DMA channels before returning. */
	dmaengine_terminate_sync(priv->dma_tx);
	dmaengine_terminate_sync(priv->dma_rx);

	return ret;
}

/**
 * loongson_spi_io_irq_handler() - Handle SPI error and end-of-transfer IRQs
 * @irq: interrupt number
 * @dev_id: controller private data
 *
 * In interrupt mode, consume the current RX batch and start the next one.
 * In DMA mode, stop the engine and wake the chunk waiter. Controller errors
 * disable further interrupts and complete the wait with an error status.
 *
 * Return: %IRQ_HANDLED for a recognized error or EOT, otherwise %IRQ_NONE.
 */
static irqreturn_t loongson_spi_io_irq_handler(int irq, void *dev_id)
{
	struct loongson_spi_priv *priv = dev_id;
	u32 rx_data, sr1;

	sr1 = loongson_spi_readl(priv, LOONGSON_SPI_IO_SR1_REG);

	if (sr1 & LOONGSON_SPI_IO_SR1_ERR_MASK) {
		loongson_spi_writel(priv, LOONGSON_SPI_IO_SR1_REG,
				    sr1 & LOONGSON_SPI_IO_SR1_ERR_MASK);

		if (priv->xfer_mode == XFER_IDLE)
			return IRQ_HANDLED;

		dev_err(&priv->controller->dev, "SPI error: SR1=0x%x", sr1);
		loongson_spi_writel(priv, LOONGSON_SPI_IO_IER_REG, 0);
		loongson_spi_update_bits(priv, LOONGSON_SPI_IO_CR1_REG,
					 LOONGSON_SPI_IO_CR1_START_MASK |
					 LOONGSON_SPI_IO_CR1_CSTART, 0);
		priv->xfer_ret = -EIO;
		complete(&priv->xfer_completion);
		return IRQ_HANDLED;
	}

	if (!(sr1 & LOONGSON_SPI_IO_SR1_EOT))
		return IRQ_NONE;

	loongson_spi_writel(priv, LOONGSON_SPI_IO_SR1_REG, LOONGSON_SPI_IO_SR1_EOT);

	switch (priv->xfer_mode) {
	case XFER_DMA:
		loongson_spi_update_bits(priv, LOONGSON_SPI_IO_CR1_REG,
					 LOONGSON_SPI_IO_CR1_CSTART, 0);
		priv->xfer_ret = 0;
		complete(&priv->xfer_completion);
		break;
	case XFER_INTERRUPT:
		for (unsigned int i = 0; i < priv->batch_size; i += priv->frame_bytes) {
			rx_data = loongson_spi_io_read_dr(priv);
			if (priv->rx_buf) {
				memcpy(priv->rx_buf, &rx_data, priv->frame_bytes);
				priv->rx_buf += priv->frame_bytes;
			}
		}
		priv->remaining -= priv->batch_size;

		if (priv->remaining == 0) {
			loongson_spi_update_bits(priv, LOONGSON_SPI_IO_IER_REG,
						 LOONGSON_SPI_IO_IER_EOTIE, 0);
			loongson_spi_update_bits(priv, LOONGSON_SPI_IO_CR1_REG,
						 LOONGSON_SPI_IO_CR1_CSTART, 0);
			priv->xfer_ret = 0;
			complete(&priv->xfer_completion);
		} else {
			loongson_spi_io_start_batch(priv);
		}
		break;
	case XFER_IDLE:
	default:
		dev_warn(&priv->controller->dev, "EOT with no active transfer");
		break;
	}

	return IRQ_HANDLED;
}

/**
 * loongson_spi_io_setup_transfer() - Configure hardware state for one transfer
 * @spi: SPI target device
 * @xfer: transfer to prepare
 *
 * Apply per-transfer clock/mode updates, validate frame alignment and clear
 * stale controller status from any previous transfer.
 *
 * Return: 0 on success, or a negative error code.
 */
static int loongson_spi_io_setup_transfer(struct spi_device *spi, struct spi_transfer *xfer)
{
	struct loongson_spi_priv *priv = spi_controller_get_devdata(spi->controller);

	loongson_spi_io_update_state(spi, xfer);

	if (xfer->len % priv->frame_bytes) {
		dev_err(&spi->dev, "length %u is not aligned to %u-byte frames",
			xfer->len, priv->frame_bytes);
		return -EINVAL;
	}

	loongson_spi_writel(priv, LOONGSON_SPI_IO_SR1_REG,
			    LOONGSON_SPI_IO_SR1_EOT | LOONGSON_SPI_IO_SR1_ERR_MASK);

	return 0;
}

/**
 * loongson_spi_io_transfer_one_irq() - Execute one interrupt-driven SPI transfer
 * @spi: SPI target device
 * @xfer: transfer to execute
 *
 * Drive FIFO batches using the EOT interrupt until all bytes have been sent.
 *
 * Return: 0 on success, or a negative error code.
 */
static int loongson_spi_io_transfer_one_irq(struct spi_device *spi, struct spi_transfer *xfer)
{
	struct loongson_spi_priv *priv = spi_controller_get_devdata(spi->controller);
	int ret;

	loongson_spi_io_set_thresh(priv, false);

	priv->tx_buf = xfer->tx_buf;
	priv->rx_buf = xfer->rx_buf;
	priv->remaining = xfer->len;
	priv->xfer_ret = 0;

	reinit_completion(&priv->xfer_completion);
	priv->xfer_mode = XFER_INTERRUPT;

	loongson_spi_update_bits(priv, LOONGSON_SPI_IO_CR1_REG,
				 LOONGSON_SPI_IO_CR1_AUTOSUS, LOONGSON_SPI_IO_CR1_AUTOSUS);
	loongson_spi_update_bits(priv, LOONGSON_SPI_IO_IER_REG,
				 LOONGSON_SPI_IO_IER_EOTIE | LOONGSON_SPI_IO_IER_ERR_MASK,
				 LOONGSON_SPI_IO_IER_EOTIE | LOONGSON_SPI_IO_IER_ERR_MASK);

	loongson_spi_io_start_batch(priv);

	ret = wait_for_completion_timeout(&priv->xfer_completion,
					  loongson_spi_io_timeout(priv, xfer));
	priv->xfer_mode = XFER_IDLE;

	if (ret == 0) {
		loongson_spi_writel(priv, LOONGSON_SPI_IO_IER_REG, 0);
		dev_err(&spi->dev, "Interrupt transfer timeout");
		return -ETIMEDOUT;
	}

	return priv->xfer_ret;
}

/**
 * loongson_spi_io_transfer_one_dma() - Execute one DMA-driven SPI transfer
 * @spi: SPI target device
 * @xfer: transfer to execute
 *
 * Enable EOT and error interrupts, then submit both DMA channels via
 * loongson_spi_dma_transfer(). The transfer is retried in interrupt mode on
 * configuration failure before the bus has started; runtime DMA errors are
 * returned to SPI core without replay.
 *
 * Return: 0 on success, or a negative error code.
 */
static int loongson_spi_io_transfer_one_dma(struct spi_device *spi, struct spi_transfer *xfer)
{
	struct loongson_spi_priv *priv = spi_controller_get_devdata(spi->controller);
	bool bus_started = false;
	int ret;

	loongson_spi_io_set_thresh(priv, true);

	loongson_spi_update_bits(priv, LOONGSON_SPI_IO_SR1_REG,
				 LOONGSON_SPI_IO_SR1_EOT, LOONGSON_SPI_IO_SR1_EOT);
	loongson_spi_update_bits(priv, LOONGSON_SPI_IO_IER_REG,
				 LOONGSON_SPI_IO_IER_EOTIE | LOONGSON_SPI_IO_IER_ERR_MASK,
				 LOONGSON_SPI_IO_IER_EOTIE | LOONGSON_SPI_IO_IER_ERR_MASK);

	ret = loongson_spi_dma_transfer(priv, xfer, &bus_started);
	if (!ret)
		return 0;

	if (bus_started) {
		dev_err(&spi->dev, "DMA transfer failed: %d", ret);
		return ret;
	}

	dev_dbg(&spi->dev, "DMA setup failed with %d, using interrupt mode", ret);

	return loongson_spi_io_transfer_one_irq(spi, xfer);
}

/**
 * loongson_spi_io_transfer_one() - Execute one SPI transfer
 * @ctrl: SPI controller
 * @spi: SPI target device
 * @xfer: transfer to execute
 *
 * Apply clock and mode state, then run the transfer via DMA or
 * interrupt-driven FIFO batches.
 *
 * Return: 0 on success, or a negative error code.
 */
static int loongson_spi_io_transfer_one(struct spi_controller *ctrl, struct spi_device *spi,
					struct spi_transfer *xfer)
{
	int ret;

	if (xfer->len == 0)
		return 0;

	ret = loongson_spi_io_setup_transfer(spi, xfer);
	if (ret)
		return ret;

	if (ctrl->can_dma && ctrl->can_dma(ctrl, spi, xfer))
		return loongson_spi_io_transfer_one_dma(spi, xfer);

	return loongson_spi_io_transfer_one_irq(spi, xfer);
}

/**
 * loongson_spi_io_reginit() - Restore the basic controller configuration
 * @priv: controller private data
 *
 * Select master full-duplex pin directions and enable the SPI peripheral.
 */
static void loongson_spi_io_reginit(struct loongson_spi_priv *priv)
{
	u32 cr1;

	/* CFG3 is only writable while SPE is clear; cfg_write() handles that. */
	loongson_spi_io_cfg_write(priv, LOONGSON_SPI_IO_CFG3_REG,
				  LOONGSON_SPI_IO_CFG3_MSTR |
				  LOONGSON_SPI_IO_CFG3_DIE |
				  LOONGSON_SPI_IO_CFG3_DOE);

	cr1 = loongson_spi_readl(priv, LOONGSON_SPI_IO_CR1_REG);
	cr1 &= ~LOONGSON_SPI_IO_CR1_START_MASK;
	cr1 |= LOONGSON_SPI_IO_CR1_SPE;
	loongson_spi_writel(priv, LOONGSON_SPI_IO_CR1_REG, cr1);
}

/**
 * loongson_spi_io_reset_state() - Return the controller to its idle default
 * @priv: controller private data
 *
 * Only touches the controller itself: callers must have already stopped the
 * engine and, if applicable, DMA. Safe after spi_unmap_msg().
 */
static void loongson_spi_io_reset_state(struct loongson_spi_priv *priv)
{
	loongson_spi_writel(priv, LOONGSON_SPI_IO_IER_REG, 0);
	loongson_spi_update_bits(priv, LOONGSON_SPI_IO_CR1_REG,
				 LOONGSON_SPI_IO_CR1_START_MASK, 0);
	loongson_spi_update_bits(priv, LOONGSON_SPI_IO_CR2_REG,
				 LOONGSON_SPI_IO_CR2_DMAEN_MASK, 0);

	loongson_spi_io_set_thresh(priv, false);
	loongson_spi_io_drain_rx(priv);
	loongson_spi_writel(priv, LOONGSON_SPI_IO_SR1_REG,
			    LOONGSON_SPI_IO_SR1_EOT | LOONGSON_SPI_IO_SR1_ERR_MASK);

	priv->tx_buf = NULL;
	priv->rx_buf = NULL;
	priv->remaining = 0;
	priv->batch_size = 0;
	priv->xfer_ret = 0;
	priv->xfer_mode = XFER_IDLE;
	reinit_completion(&priv->xfer_completion);

	loongson_spi_io_reginit(priv);
}

/**
 * loongson_spi_io_handle_err() - Stop engine and DMA after a failed message
 * @ctrl: SPI controller
 * @msg: failed SPI message
 *
 * Runs before spi_unmap_msg(), so this is the only place where DMA must be
 * terminated: once the buffers are unmapped the descriptors are stale. The
 * final idle-state restore is made idempotent via loongson_spi_io_reset_state().
 */
static void loongson_spi_io_handle_err(struct spi_controller *ctrl,
				       struct spi_message *msg)
{
	struct loongson_spi_priv *priv = spi_controller_get_devdata(ctrl);

	loongson_spi_writel(priv, LOONGSON_SPI_IO_IER_REG, 0);
	synchronize_irq(priv->irq);

	loongson_spi_update_bits(priv, LOONGSON_SPI_IO_CR1_REG,
				 LOONGSON_SPI_IO_CR1_START_MASK, 0);
	loongson_spi_update_bits(priv, LOONGSON_SPI_IO_CR2_REG,
				 LOONGSON_SPI_IO_CR2_DMAEN_MASK, 0);

	if (priv->use_dma) {
		dmaengine_terminate_sync(priv->dma_tx);
		dmaengine_terminate_sync(priv->dma_rx);
	}

	loongson_spi_io_reset_state(priv);
}

/**
 * loongson_spi_io_unprepare_message() - Restore idle state after a message
 * @ctrl: SPI controller
 * @msg: completed message
 *
 * Runs after spi_unmap_msg() for both successful and failed messages, so it
 * must not touch DMA descriptors or buffers. transfer_one() has already
 * stopped the engine and, for DMA transfers, terminated both channels on every
 * exit path; therefore only the controller's idle state is restored here.
 *
 * Return: always 0.
 */
static int loongson_spi_io_unprepare_message(struct spi_controller *ctrl,
					     struct spi_message *msg)
{
	struct loongson_spi_priv *priv = spi_controller_get_devdata(ctrl);

	loongson_spi_io_reset_state(priv);

	return 0;
}

/**
 * loongson_spi_io_request_dma_chan() - Request an optional DMA channel
 * @dev: controller device
 * @name: DMA channel name, either "tx" or "rx"
 *
 * Absence of either channel is non-fatal and selects interrupt-only mode.
 * Probe deferral is preserved so the DMA provider can be probed later.
 *
 * Return: a DMA channel on success, NULL when unavailable, or an ERR_PTR
 * containing %-EPROBE_DEFER.
 */
static struct dma_chan *loongson_spi_io_request_dma_chan(struct device *dev,
							 const char *name)
{
	struct dma_chan *chan = devm_dma_request_chan(dev, name);

	if (IS_ERR(chan)) {
		int ret = PTR_ERR(chan);

		if (ret == -EPROBE_DEFER)
			return chan;
		dev_info(dev, "%s DMA unavailable with %d, using interrupt mode", name, ret);
		return NULL;
	}

	return chan;
}

static int loongson_spi_io_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct loongson_spi_priv *priv;
	struct spi_controller *host;
	struct resource *res;
	struct clk *clk;
	int ret;

	host = devm_spi_alloc_host(dev, sizeof(*priv));
	if (!host)
		return -ENOMEM;

	host->mode_bits = SPI_MODE_X_MASK | SPI_LSB_FIRST;
	host->bits_per_word_mask = SPI_BPW_MASK(8) | SPI_BPW_MASK(16) | SPI_BPW_MASK(32);
	host->setup = loongson_spi_io_setup;
	host->optimize_message = loongson_spi_io_optimize_message;
	host->prepare_message = loongson_spi_io_prepare_message;
	host->unprepare_message = loongson_spi_io_unprepare_message;
	host->transfer_one = loongson_spi_io_transfer_one;
	host->set_cs = loongson_spi_io_set_cs;
	host->handle_err = loongson_spi_io_handle_err;
	host->num_chipselect = 1;
	dev_set_drvdata(dev, host);

	priv = spi_controller_get_devdata(host);

	priv->base = devm_platform_get_and_ioremap_resource(pdev, 0, &res);
	if (IS_ERR(priv->base))
		return PTR_ERR(priv->base);

	priv->controller = host;
	priv->phys_base = res->start;
	priv->dev = dev;
	priv->xfer_mode = XFER_IDLE;
	priv->use_dma = false;
	priv->batch_size = 0;

	init_completion(&priv->xfer_completion);

	clk = devm_clk_get_enabled(dev, NULL);
	if (IS_ERR(clk))
		return dev_err_probe(dev, PTR_ERR(clk), "unable to get clock");
	priv->clk_rate = clk_get_rate(clk);
	if (!priv->clk_rate)
		return dev_err_probe(dev, -EINVAL, "clock rate is zero");

	/* the divider is >= 2, and BRINT is 8 bits wide. */
	host->max_speed_hz = (u32)min_t(u64,
					div_u64(priv->clk_rate, LOONGSON_SPI_IO_CFG2_MIN_BRINT),
					U32_MAX);
	host->min_speed_hz = (u32)min_t(u64,
					DIV_ROUND_UP_ULL(priv->clk_rate,
							 LOONGSON_SPI_IO_CFG2_MAX_BRINT),
					U32_MAX);

	priv->dma_tx = loongson_spi_io_request_dma_chan(dev, "tx");
	if (IS_ERR(priv->dma_tx))
		return PTR_ERR(priv->dma_tx);

	priv->dma_rx = loongson_spi_io_request_dma_chan(dev, "rx");
	if (IS_ERR(priv->dma_rx))
		return PTR_ERR(priv->dma_rx);

	if (priv->dma_tx && priv->dma_rx) {
		priv->use_dma = true;
		/* Let SPI core provide and map dummy buffers for full-duplex DMA. */
		host->flags |= SPI_CONTROLLER_MUST_RX | SPI_CONTROLLER_MUST_TX;
		host->dma_tx = priv->dma_tx;
		host->dma_rx = priv->dma_rx;
		host->can_dma = loongson_spi_can_dma;
		dev_info(dev, "DMA channels acquired");
	} else if (priv->dma_tx || priv->dma_rx) {
		return dev_err_probe(dev, -EINVAL,
				     "Both 'tx' and 'rx' DMA channels are required");
	} else {
		dev_info(dev, "no DMA channels, using interrupt mode only");
	}

	loongson_spi_io_reginit(priv);
	loongson_spi_writel(priv, LOONGSON_SPI_IO_IER_REG, 0);
	loongson_spi_writel(priv, LOONGSON_SPI_IO_SR1_REG,
			    LOONGSON_SPI_IO_SR1_EOT | LOONGSON_SPI_IO_SR1_ERR_MASK);

	priv->irq = platform_get_irq(pdev, 0);
	if (priv->irq < 0)
		return dev_err_probe(dev, priv->irq, "no IRQ resource");

	ret = devm_request_irq(dev, priv->irq, loongson_spi_io_irq_handler,
			       0, "loongson-spi-io", priv);
	if (ret)
		return dev_err_probe(dev, ret, "failed to request IRQ");

	return devm_spi_register_controller(dev, host);
}

static const struct of_device_id loongson_spi_io_id_table[] = {
	{ .compatible = "loongson,ls2k0300-spi-io" },
	{ }
};
MODULE_DEVICE_TABLE(of, loongson_spi_io_id_table);

static struct platform_driver loongson_spi_io_plat_driver = {
	.probe = loongson_spi_io_probe,
	.driver	= {
		.name	= "loongson-spi-io",
		.of_match_table = loongson_spi_io_id_table,
	},
};
module_platform_driver(loongson_spi_io_plat_driver);

MODULE_DESCRIPTION("Loongson spi io controller driver");
MODULE_AUTHOR("Loongson Technology Corporation Limited");
MODULE_LICENSE("GPL");
