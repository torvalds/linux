// SPDX-License-Identifier: GPL-2.0-only
/*
 * MStar/SigmaStar SPI flash controller (QSPI)
 *
 * Copyright (C) 2026 Angelo Compagnucci <angelo.compagnucci@gmail.com>
 *
 * The controller has two parts:
 * - FSP, a small command engine: up to 15 bytes are sent from a write
 *   buffer, then up to 10 bytes are received into a read buffer. The
 *   driver uses it on one line only.
 * - A memory-mapped window: a CPU read from the window sends a read
 *   command with the window offset as address and returns the data.
 *   The opcode, the address length and the data bus width are set in
 *   the QSPI registers.
 *
 * All registers are 16 bits wide, at a 4-byte stride.
 */

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/clk.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/minmax.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/spi/spi.h>
#include <linux/spi/spi-mem.h>
#include <linux/string.h>
#include <linux/types.h>

#define MSC313_REG(n)			((n) * 4)

/* FSP registers */
#define FSP_WBUF(n)			MSC313_REG(0x60 + (n))
#define FSP_WBUF2(n)			MSC313_REG(0x70 + (n))
#define FSP_RBUF(n)			MSC313_REG(0x65 + (n))
#define FSP_WSIZE			MSC313_REG(0x6a)
#define FSP_RSIZE			MSC313_REG(0x6b)
#define FSP_CTRL			MSC313_REG(0x6c)
#define   FSP_CTRL_EN			BIT(0)
#define   FSP_CTRL_NRESET		BIT(1)
#define FSP_TRIGGER			MSC313_REG(0x6d)
#define   FSP_TRIGGER_GO		BIT(0)
#define FSP_DONE			MSC313_REG(0x6e)
#define   FSP_DONE_FLAG			BIT(0)
#define FSP_CLEAR			MSC313_REG(0x6f)
#define   FSP_CLEAR_DONE		BIT(0)
#define FSP_QUAD			MSC313_REG(0x75)

/* The first 10 write buffer bytes are at FSP_WBUF, the others at FSP_WBUF2 */
#define FSP_WBUF_LEN			10
/* FSP_WSIZE and FSP_RSIZE are 4-bit fields */
#define FSP_WRITE_MAX			15
#define FSP_READ_MAX			10

/* QSPI registers */
#define QSPI_REG(n)			(0x200 + MSC313_REG(n))
#define QSPI_SW_MODE			QSPI_REG(0x0a)
#define   QSPI_SW_MODE_CS_EN		BIT(0)
#define QSPI_CMD_111			QSPI_REG(0x50)
#define   QSPI_CMD_111_FAST		GENMASK(15, 8)
#define QSPI_CMD_112			QSPI_REG(0x51)
#define   QSPI_CMD_112_OP		GENMASK(7, 0)
#define QSPI_CMD_114			QSPI_REG(0x52)
#define   QSPI_CMD_114_OP		GENMASK(7, 0)
#define QSPI_CFG			QSPI_REG(0x70)
#define   QSPI_CFG_4BYTE		BIT(11)
#define QSPI_MODE_SEL			QSPI_REG(0x72)
#define   QSPI_MODE_111_FAST		0x1
#define   QSPI_MODE_112			0x2
#define   QSPI_MODE_114			0xa
#define QSPI_FUNC			QSPI_REG(0x7d)
#define   QSPI_FUNC_USER_CMD		BIT(3)
#define   QSPI_FUNC_ADDR_2BYTE		BIT(11)
#define QSPI_ENDIAN			QSPI_REG(0x7f)

#define MSC313_QSPI_TIMEOUT_US		10000

struct msc313_qspi {
	void __iomem *base;
	void __iomem *window;
	resource_size_t window_size;
	struct clk *clk;
	unsigned int freq;
};

static void msc313_qspi_fsp_set_wbuf(struct msc313_qspi *qspi,
				     const u8 *buf, unsigned int len)
{
	unsigned int i;
	u16 val;

	for (i = 0; i < len; i += 2) {
		val = buf[i];
		if (i + 1 < len)
			val |= buf[i + 1] << 8;

		if (i < FSP_WBUF_LEN)
			writew(val, qspi->base + FSP_WBUF(i / 2));
		else
			writew(val, qspi->base + FSP_WBUF2((i - FSP_WBUF_LEN) / 2));
	}
}

static void msc313_qspi_fsp_get_rbuf(struct msc313_qspi *qspi,
				     u8 *buf, unsigned int len)
{
	unsigned int i;
	u16 val = 0;

	for (i = 0; i < len; i++) {
		if (!(i & 1))
			val = readw(qspi->base + FSP_RBUF(i / 2));
		buf[i] = val >> (8 * (i & 1));
	}
}

static unsigned int msc313_qspi_hdr_len(const struct spi_mem_op *op)
{
	return op->cmd.nbytes + op->addr.nbytes + op->dummy.nbytes;
}

static int msc313_qspi_fsp_exec(struct msc313_qspi *qspi,
				const struct spi_mem_op *op)
{
	unsigned int hdr = msc313_qspi_hdr_len(op);
	unsigned int wlen = hdr, rlen = 0;
	u8 buf[FSP_WRITE_MAX] = { };
	unsigned int i;
	u16 val;
	int ret;

	buf[0] = op->cmd.opcode;
	for (i = 0; i < op->addr.nbytes; i++)
		buf[1 + i] = op->addr.val >> (8 * (op->addr.nbytes - i - 1));
	/* Dummy bytes are sent as 0x00 */

	if (op->data.dir == SPI_MEM_DATA_OUT) {
		memcpy(&buf[hdr], op->data.buf.out, op->data.nbytes);
		wlen += op->data.nbytes;
	} else if (op->data.dir == SPI_MEM_DATA_IN) {
		rlen = op->data.nbytes;
	}

	msc313_qspi_fsp_set_wbuf(qspi, buf, wlen);
	writew(wlen, qspi->base + FSP_WSIZE);
	writew(rlen, qspi->base + FSP_RSIZE);
	writew(FSP_TRIGGER_GO, qspi->base + FSP_TRIGGER);

	ret = readw_poll_timeout(qspi->base + FSP_DONE, val,
				 val & FSP_DONE_FLAG, 0,
				 MSC313_QSPI_TIMEOUT_US);
	writew(FSP_CLEAR_DONE, qspi->base + FSP_CLEAR);
	if (ret)
		return ret;

	if (rlen)
		msc313_qspi_fsp_get_rbuf(qspi, op->data.buf.in, rlen);

	return 0;
}

/* The window offset is the flash address: it cannot go past either */
static u64 msc313_qspi_window_end(struct msc313_qspi *qspi,
				  const struct spi_mem_op *op)
{
	return min_t(u64, qspi->window_size, BIT_ULL(8 * op->addr.nbytes));
}

/*
 * The window reads with an opcode set by software, 2 or 3 address bytes
 * on one line, 8 dummy cycles on one line, and data on 1, 2 or 4 lines.
 * Each CPU access sends a new command, so a read cannot rely on the chip
 * select staying asserted.
 */
static bool msc313_qspi_is_window_op(struct msc313_qspi *qspi,
				     const struct spi_mem_op *op)
{
	if (op->data.dir != SPI_MEM_DATA_IN || !op->data.nbytes)
		return false;

	if (op->addr.nbytes != 2 && op->addr.nbytes != 3)
		return false;

	if (op->addr.val >= msc313_qspi_window_end(qspi, op))
		return false;

	return op->dummy.nbytes == 1;
}

static void msc313_qspi_update_bits(struct msc313_qspi *qspi,
				    unsigned int reg, u16 mask, u16 val)
{
	writew((readw(qspi->base + reg) & ~mask) | val, qspi->base + reg);
}

static void msc313_qspi_window_read(struct msc313_qspi *qspi,
				    const struct spi_mem_op *op)
{
	u16 func = QSPI_FUNC_USER_CMD;
	u16 mode;

	if (op->addr.nbytes == 2)
		func |= QSPI_FUNC_ADDR_2BYTE;

	switch (op->data.buswidth) {
	case 4:
		msc313_qspi_update_bits(qspi, QSPI_CMD_114, QSPI_CMD_114_OP,
					FIELD_PREP(QSPI_CMD_114_OP, op->cmd.opcode));
		mode = QSPI_MODE_114;
		break;
	case 2:
		msc313_qspi_update_bits(qspi, QSPI_CMD_112, QSPI_CMD_112_OP,
					FIELD_PREP(QSPI_CMD_112_OP, op->cmd.opcode));
		mode = QSPI_MODE_112;
		break;
	default:
		msc313_qspi_update_bits(qspi, QSPI_CMD_111, QSPI_CMD_111_FAST,
					FIELD_PREP(QSPI_CMD_111_FAST, op->cmd.opcode));
		mode = QSPI_MODE_111_FAST;
		break;
	}

	writew(func, qspi->base + QSPI_FUNC);
	writew(mode, qspi->base + QSPI_MODE_SEL);

	memcpy_fromio(op->data.buf.in, qspi->window + op->addr.val,
		      op->data.nbytes);
}

static bool msc313_qspi_supports_op(struct spi_mem *mem,
				    const struct spi_mem_op *op)
{
	struct msc313_qspi *qspi = spi_controller_get_devdata(mem->spi->controller);
	unsigned int hdr = msc313_qspi_hdr_len(op);

	/* Only data in can be on more than one line (see mode_bits) */
	if (!spi_mem_default_supports_op(mem, op))
		return false;

	if (msc313_qspi_is_window_op(qspi, op))
		return op->addr.val + op->data.nbytes <=
		       msc313_qspi_window_end(qspi, op);

	if (op->data.nbytes && op->data.buswidth != 1)
		return false;

	if (op->data.dir == SPI_MEM_DATA_OUT)
		return hdr + op->data.nbytes <= FSP_WRITE_MAX;

	if (op->data.dir == SPI_MEM_DATA_IN && op->data.nbytes > FSP_READ_MAX)
		return false;

	return hdr <= FSP_WRITE_MAX;
}

static int msc313_qspi_adjust_op_size(struct spi_mem *mem,
				      struct spi_mem_op *op)
{
	struct msc313_qspi *qspi = spi_controller_get_devdata(mem->spi->controller);
	unsigned int hdr = msc313_qspi_hdr_len(op);

	if (msc313_qspi_is_window_op(qspi, op)) {
		op->data.nbytes = min_t(u64, op->data.nbytes,
					msc313_qspi_window_end(qspi, op) -
					op->addr.val);
		return 0;
	}

	if (hdr > FSP_WRITE_MAX ||
	    (op->data.dir == SPI_MEM_DATA_OUT && hdr == FSP_WRITE_MAX))
		return -EOPNOTSUPP;

	if (op->data.dir == SPI_MEM_DATA_OUT)
		op->data.nbytes = min(op->data.nbytes, FSP_WRITE_MAX - hdr);
	else if (op->data.dir == SPI_MEM_DATA_IN)
		op->data.nbytes = min(op->data.nbytes, FSP_READ_MAX);

	return 0;
}

static int msc313_qspi_exec_op(struct spi_mem *mem,
			       const struct spi_mem_op *op)
{
	struct msc313_qspi *qspi = spi_controller_get_devdata(mem->spi->controller);
	int ret;

	if (op->max_freq && op->max_freq != qspi->freq) {
		ret = clk_set_rate(qspi->clk, op->max_freq);
		if (ret)
			return ret;
		qspi->freq = op->max_freq;
	}

	if (msc313_qspi_is_window_op(qspi, op)) {
		msc313_qspi_window_read(qspi, op);
		return 0;
	}

	return msc313_qspi_fsp_exec(qspi, op);
}

static const struct spi_controller_mem_ops msc313_qspi_mem_ops = {
	.adjust_op_size = msc313_qspi_adjust_op_size,
	.supports_op = msc313_qspi_supports_op,
	.exec_op = msc313_qspi_exec_op,
};

static const struct spi_controller_mem_caps msc313_qspi_mem_caps = {
	.per_op_freq = true,
	.no_cs_assertion = true,
};

/* Do not depend on what the boot loader left in the registers */
static void msc313_qspi_hw_init(struct msc313_qspi *qspi)
{
	/* FSP on one line, with no command done pending */
	writew(FSP_CTRL_EN | FSP_CTRL_NRESET, qspi->base + FSP_CTRL);
	writew(0, qspi->base + FSP_QUAD);
	writew(FSP_CLEAR_DONE, qspi->base + FSP_CLEAR);

	/* Hardware chip select, 3-byte window addresses, CPU byte order */
	msc313_qspi_update_bits(qspi, QSPI_SW_MODE, QSPI_SW_MODE_CS_EN, 0);
	msc313_qspi_update_bits(qspi, QSPI_CFG, QSPI_CFG_4BYTE, 0);
	writew(0, qspi->base + QSPI_ENDIAN);
}

static int msc313_qspi_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct spi_controller *ctlr;
	struct msc313_qspi *qspi;
	struct resource *res;
	struct clk *mmap_clk;

	ctlr = devm_spi_alloc_host(dev, sizeof(*qspi));
	if (!ctlr)
		return -ENOMEM;

	qspi = spi_controller_get_devdata(ctlr);

	qspi->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(qspi->base))
		return PTR_ERR(qspi->base);

	qspi->window = devm_platform_get_and_ioremap_resource(pdev, 1, &res);
	if (IS_ERR(qspi->window))
		return PTR_ERR(qspi->window);
	qspi->window_size = resource_size(res);

	qspi->clk = devm_clk_get_enabled(dev, "spi");
	if (IS_ERR(qspi->clk))
		return dev_err_probe(dev, PTR_ERR(qspi->clk),
				     "failed to get the spi clock\n");

	/* A window read hangs the bus when this clock is off */
	mmap_clk = devm_clk_get_enabled(dev, "mmap");
	if (IS_ERR(mmap_clk))
		return dev_err_probe(dev, PTR_ERR(mmap_clk),
				     "failed to get the mmap clock\n");

	msc313_qspi_hw_init(qspi);

	ctlr->num_chipselect = 1;
	ctlr->mem_ops = &msc313_qspi_mem_ops;
	ctlr->mem_caps = &msc313_qspi_mem_caps;
	ctlr->mode_bits = SPI_RX_DUAL | SPI_RX_QUAD;

	return devm_spi_register_controller(dev, ctlr);
}

static const struct of_device_id msc313_qspi_of_match[] = {
	{ .compatible = "sstar,ssd20xd-qspi" },
	{ }
};
MODULE_DEVICE_TABLE(of, msc313_qspi_of_match);

static struct platform_driver msc313_qspi_driver = {
	.probe = msc313_qspi_probe,
	.driver = {
		.name = "msc313-qspi",
		.of_match_table = msc313_qspi_of_match,
	},
};
module_platform_driver(msc313_qspi_driver);

MODULE_AUTHOR("Angelo Compagnucci <angelo.compagnucci@gmail.com>");
MODULE_DESCRIPTION("MStar/SigmaStar SPI flash controller driver");
MODULE_LICENSE("GPL");
