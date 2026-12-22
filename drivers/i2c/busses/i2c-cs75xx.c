// SPDX-License-Identifier: GPL-2.0-only
/*
 * Cortina Systems CS75xx I2C ("Bi-Wire") controller
 *
 * The controller works one byte at a time: software writes the byte to
 * transmit and a command (start, stop, read, write, acknowledge) and gets
 * an interrupt when the command has completed.
 */

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/cleanup.h>
#include <linux/clk.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/spinlock.h>

#define CS75XX_I2C_CFG		0x00
#define CS75XX_I2C_CTRL		0x04
#define CS75XX_I2C_TXR		0x08
#define CS75XX_I2C_RXR		0x0c
#define CS75XX_I2C_ACK		0x10
#define CS75XX_I2C_IE		0x14
#define CS75XX_I2C_INT		0x18

#define CS75XX_I2C_CFG_EN	BIT(0)
#define CS75XX_I2C_CFG_PRER	GENMASK(31, 16)

#define CS75XX_I2C_CTRL_NACK	BIT(3)
#define CS75XX_I2C_CTRL_WRITE	BIT(4)
#define CS75XX_I2C_CTRL_READ	BIT(5)
#define CS75XX_I2C_CTRL_STOP	BIT(6)
#define CS75XX_I2C_CTRL_START	BIT(7)

#define CS75XX_I2C_ACK_AL	BIT(0)
#define CS75XX_I2C_ACK_BUSY	BIT(1)
#define CS75XX_I2C_ACK_NACK	BIT(2)

#define CS75XX_I2C_INT_DONE	BIT(0)

enum cs75xx_i2c_state {
	CS75XX_I2C_IDLE,
	CS75XX_I2C_ADDR,
	CS75XX_I2C_WRITE,
	CS75XX_I2C_READ,
	CS75XX_I2C_STOP,
};

struct cs75xx_i2c {
	struct i2c_adapter adap;
	struct device *dev;
	void __iomem *base;
	int irq;
	u32 prer;

	spinlock_t lock;	/* protects the transfer state */
	struct completion done;
	enum cs75xx_i2c_state state;
	struct i2c_msg *msg;
	unsigned int pos;
	bool last;
	int err;
};

static void cs75xx_i2c_hw_init(struct cs75xx_i2c *i2c)
{
	if (readl(i2c->base + CS75XX_I2C_CFG) & CS75XX_I2C_CFG_EN) {
		writel(0, i2c->base + CS75XX_I2C_CFG);
		fsleep(5000);
	}

	writel(FIELD_PREP(CS75XX_I2C_CFG_PRER, i2c->prer) | CS75XX_I2C_CFG_EN,
	       i2c->base + CS75XX_I2C_CFG);
	fsleep(5000);
}

/*
 * Reset the controller and enable its interrupt again, with the handler
 * kept away from the registers meanwhile
 */
static void cs75xx_i2c_reset(struct cs75xx_i2c *i2c)
{
	disable_irq(i2c->irq);
	cs75xx_i2c_hw_init(i2c);
	writel(CS75XX_I2C_INT_DONE, i2c->base + CS75XX_I2C_INT);
	writel(CS75XX_I2C_INT_DONE, i2c->base + CS75XX_I2C_IE);
	enable_irq(i2c->irq);
}

static void cs75xx_i2c_finish(struct cs75xx_i2c *i2c, int err)
{
	i2c->err = err;
	i2c->state = CS75XX_I2C_IDLE;
	complete(&i2c->done);
}

/*
 * End the transfer with a stop condition and complete it only once the
 * stop is done, so that its interrupt cannot be taken for the next one
 */
static void cs75xx_i2c_abort(struct cs75xx_i2c *i2c, int err)
{
	i2c->err = err;
	i2c->state = CS75XX_I2C_STOP;
	writel(CS75XX_I2C_CTRL_STOP, i2c->base + CS75XX_I2C_CTRL);
}

/* Start the transfer of the next data byte of the message */
static void cs75xx_i2c_next_byte(struct cs75xx_i2c *i2c)
{
	struct i2c_msg *msg = i2c->msg;
	bool last_byte = i2c->pos == msg->len - 1;
	u32 cmd;

	if (msg->flags & I2C_M_RD) {
		i2c->state = CS75XX_I2C_READ;
		cmd = CS75XX_I2C_CTRL_READ;
		/* Do not acknowledge the last byte of a read */
		if (last_byte)
			cmd |= CS75XX_I2C_CTRL_NACK;
	} else {
		i2c->state = CS75XX_I2C_WRITE;
		writel(msg->buf[i2c->pos++], i2c->base + CS75XX_I2C_TXR);
		cmd = CS75XX_I2C_CTRL_WRITE;
	}

	if (last_byte && i2c->last)
		cmd |= CS75XX_I2C_CTRL_STOP;

	writel(cmd, i2c->base + CS75XX_I2C_CTRL);
}

static void cs75xx_i2c_process(struct cs75xx_i2c *i2c, u32 ack)
{
	struct i2c_msg *msg = i2c->msg;

	/* Late interrupt of a transfer that timed out */
	if (i2c->state == CS75XX_I2C_IDLE)
		return;

	if (i2c->state == CS75XX_I2C_STOP) {
		cs75xx_i2c_finish(i2c, i2c->err);
		return;
	}

	if (ack & CS75XX_I2C_ACK_AL) {
		cs75xx_i2c_finish(i2c, -EAGAIN);
		return;
	}

	switch (i2c->state) {
	case CS75XX_I2C_ADDR:
		if (ack & CS75XX_I2C_ACK_NACK) {
			cs75xx_i2c_abort(i2c, -ENXIO);
			return;
		}
		cs75xx_i2c_next_byte(i2c);
		break;

	case CS75XX_I2C_WRITE:
		if (ack & CS75XX_I2C_ACK_NACK) {
			/* The last byte of the last message carried the stop */
			if (i2c->pos == msg->len && i2c->last)
				cs75xx_i2c_finish(i2c, -EIO);
			else
				cs75xx_i2c_abort(i2c, -EIO);
			return;
		}
		if (i2c->pos == msg->len) {
			cs75xx_i2c_finish(i2c, 0);
			return;
		}
		cs75xx_i2c_next_byte(i2c);
		break;

	case CS75XX_I2C_READ:
		msg->buf[i2c->pos++] = readl(i2c->base + CS75XX_I2C_RXR);
		if (i2c->pos == msg->len) {
			cs75xx_i2c_finish(i2c, 0);
			return;
		}
		cs75xx_i2c_next_byte(i2c);
		break;

	default:
		break;
	}
}

static irqreturn_t cs75xx_i2c_isr(int irq, void *dev_id)
{
	struct cs75xx_i2c *i2c = dev_id;
	u32 ctrl, ack;

	guard(spinlock)(&i2c->lock);

	if (!(readl(i2c->base + CS75XX_I2C_INT) & CS75XX_I2C_INT_DONE))
		return IRQ_NONE;

	writel(CS75XX_I2C_INT_DONE, i2c->base + CS75XX_I2C_INT);

	/* Acknowledge DONE with a CTRL read/writeback, as in the vendor driver. */
	ctrl = readl(i2c->base + CS75XX_I2C_CTRL);
	writel(ctrl, i2c->base + CS75XX_I2C_CTRL);

	ack = readl(i2c->base + CS75XX_I2C_ACK);
	cs75xx_i2c_process(i2c, ack);

	return IRQ_HANDLED;
}

static int cs75xx_i2c_xfer_msg(struct cs75xx_i2c *i2c, struct i2c_msg *msg,
			       bool last)
{
	unsigned long time_left;

	spin_lock_irq(&i2c->lock);
	reinit_completion(&i2c->done);
	i2c->msg = msg;
	i2c->pos = 0;
	i2c->last = last;
	i2c->err = 0;
	i2c->state = CS75XX_I2C_ADDR;
	writel(i2c_8bit_addr_from_msg(msg), i2c->base + CS75XX_I2C_TXR);
	writel(CS75XX_I2C_CTRL_START | CS75XX_I2C_CTRL_WRITE,
	       i2c->base + CS75XX_I2C_CTRL);
	spin_unlock_irq(&i2c->lock);

	time_left = wait_for_completion_timeout(&i2c->done, i2c->adap.timeout);
	if (!time_left) {
		spin_lock_irq(&i2c->lock);
		i2c->state = CS75XX_I2C_IDLE;
		spin_unlock_irq(&i2c->lock);
		dev_err(i2c->dev, "transfer timed out, resetting the controller\n");
		cs75xx_i2c_reset(i2c);
		return -ETIMEDOUT;
	}

	return i2c->err;
}

static int cs75xx_i2c_xfer(struct i2c_adapter *adap, struct i2c_msg *msgs,
			   int num)
{
	struct cs75xx_i2c *i2c = i2c_get_adapdata(adap);
	u32 val;
	int i, ret;

	/* Validate every message before starting a combined transfer. */
	for (i = 0; i < num; i++) {
		if (msgs[i].flags & ~(I2C_M_RD | I2C_M_DMA_SAFE))
			return -EOPNOTSUPP;
		if (msgs[i].addr > 0x7f)
			return -EINVAL;
	}

	/* Another master may hold the bus for a whole transfer */
	if (readl_poll_timeout(i2c->base + CS75XX_I2C_ACK, val,
			       !(val & CS75XX_I2C_ACK_BUSY), 100,
			       jiffies_to_usecs(adap->timeout))) {
		cs75xx_i2c_reset(i2c);
		if (readl(i2c->base + CS75XX_I2C_ACK) & CS75XX_I2C_ACK_BUSY)
			return -EBUSY;
	}

	for (i = 0; i < num; i++) {
		ret = cs75xx_i2c_xfer_msg(i2c, &msgs[i], i == num - 1);
		if (ret)
			return ret;
	}

	return num;
}

static u32 cs75xx_i2c_func(struct i2c_adapter *adap)
{
	return I2C_FUNC_I2C | (I2C_FUNC_SMBUS_EMUL & ~I2C_FUNC_SMBUS_QUICK);
}

static const struct i2c_algorithm cs75xx_i2c_algo = {
	.xfer = cs75xx_i2c_xfer,
	.functionality = cs75xx_i2c_func,
};

/* A message always carries at least one data byte after the address */
static const struct i2c_adapter_quirks cs75xx_i2c_quirks = {
	.flags = I2C_AQ_NO_ZERO_LEN,
};

static void cs75xx_i2c_disable(void *data)
{
	struct cs75xx_i2c *i2c = data;

	writel(0, i2c->base + CS75XX_I2C_IE);
	writel(0, i2c->base + CS75XX_I2C_CFG);
}

static int cs75xx_i2c_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct cs75xx_i2c *i2c;
	unsigned long ref_rate;
	struct clk *clk;
	u32 bus_rate;
	u64 div;
	int ret;

	i2c = devm_kzalloc(dev, sizeof(*i2c), GFP_KERNEL);
	if (!i2c)
		return -ENOMEM;

	i2c->dev = dev;
	spin_lock_init(&i2c->lock);
	init_completion(&i2c->done);

	i2c->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(i2c->base))
		return PTR_ERR(i2c->base);

	i2c->irq = platform_get_irq(pdev, 0);
	if (i2c->irq < 0)
		return i2c->irq;

	clk = devm_clk_get_enabled(dev, NULL);
	if (IS_ERR(clk))
		return dev_err_probe(dev, PTR_ERR(clk), "failed to get clock\n");

	ref_rate = clk_get_rate(clk);
	if (device_property_read_u32(dev, "clock-frequency", &bus_rate))
		bus_rate = I2C_MAX_STANDARD_MODE_FREQ;
	if (!bus_rate || bus_rate > I2C_MAX_FAST_MODE_FREQ)
		return dev_err_probe(dev, -EINVAL,
				     "unsupported bus frequency %u Hz\n",
				     bus_rate);

	div = DIV_ROUND_UP_ULL(ref_rate, 5ULL * bus_rate);
	if (!div || div - 1 > FIELD_MAX(CS75XX_I2C_CFG_PRER))
		return dev_err_probe(dev, -EINVAL,
				     "cannot derive %u Hz from %lu Hz\n",
				     bus_rate, ref_rate);
	i2c->prer = div - 1;

	cs75xx_i2c_hw_init(i2c);

	writel(0, i2c->base + CS75XX_I2C_IE);
	writel(CS75XX_I2C_INT_DONE, i2c->base + CS75XX_I2C_INT);

	ret = devm_add_action_or_reset(dev, cs75xx_i2c_disable, i2c);
	if (ret)
		return ret;

	ret = devm_request_irq(dev, i2c->irq, cs75xx_i2c_isr, 0, dev_name(dev),
			       i2c);
	if (ret)
		return ret;

	writel(CS75XX_I2C_INT_DONE, i2c->base + CS75XX_I2C_IE);

	i2c->adap.owner = THIS_MODULE;
	i2c->adap.algo = &cs75xx_i2c_algo;
	i2c->adap.quirks = &cs75xx_i2c_quirks;
	i2c->adap.retries = 3;
	i2c->adap.dev.parent = dev;
	device_set_node(&i2c->adap.dev, dev_fwnode(dev));
	strscpy(i2c->adap.name, dev_name(dev), sizeof(i2c->adap.name));
	i2c_set_adapdata(&i2c->adap, i2c);

	ret = devm_i2c_add_adapter(dev, &i2c->adap);
	if (ret)
		return ret;

	dev_dbg(dev, "bus %u Hz, reference %lu Hz\n", bus_rate,
		ref_rate);

	return 0;
}

static const struct of_device_id cs75xx_i2c_of_match[] = {
	{ .compatible = "cortina,cs7542-i2c" },
	{ }
};
MODULE_DEVICE_TABLE(of, cs75xx_i2c_of_match);

static struct platform_driver cs75xx_i2c_driver = {
	.probe = cs75xx_i2c_probe,
	.driver = {
		.name = "cs75xx-i2c",
		.of_match_table = cs75xx_i2c_of_match,
	},
};
module_platform_driver(cs75xx_i2c_driver);

MODULE_DESCRIPTION("Cortina Systems CS75xx I2C controller driver");
MODULE_LICENSE("GPL");
