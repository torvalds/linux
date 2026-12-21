// SPDX-License-Identifier: GPL-2.0+
//
// MXC GPIO support. (c) 2008 Daniel Mack <daniel@caiaq.de>
// Copyright 2008 Juergen Beisert, kernel@pengutronix.de
//
// Based on code from Freescale Semiconductor,
// Authors: Daniel Mack, Juergen Beisert.
// Copyright (C) 2004-2010 Freescale Semiconductor, Inc. All Rights Reserved.

#include <linux/bitfield.h>
#include <linux/bitops.h>
#include <linux/cleanup.h>
#include <linux/clk.h>
#include <linux/err.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/irqchip/chained_irq.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/syscore_ops.h>
#include <linux/gpio/driver.h>
#include <linux/gpio/generic.h>
#include <linux/of.h>
#include <linux/bug.h>

static void mxc_gpio_pm_release(struct device *dev)
{
	if (!dev)
		return;

	if (pm_runtime_enabled(dev))
		pm_runtime_disable(dev);

	pm_runtime_put_noidle(dev);
}

DEFINE_FREE(mxc_gpio_pm_cleanup, struct device *,
	    mxc_gpio_pm_release(_T))

#define IMX_SCU_WAKEUP_OFF		0
#define IMX_SCU_WAKEUP_LOW_LVL		4
#define IMX_SCU_WAKEUP_FALL_EDGE	5
#define IMX_SCU_WAKEUP_RISE_EDGE	6
#define IMX_SCU_WAKEUP_HIGH_LVL		7

#define MXC_GPIO_HAS_POWER_OFF		BIT(0)
#define MXC_GPIO_HAS_PAD_WAKEUP		BIT(1)
#define MXC_GPIO_FALL_EDGE_WAKEUP_BROKEN	BIT(2)

/* device type dependent stuff */
struct mxc_gpio_hwdata {
	unsigned int dr_reg;
	unsigned int gdir_reg;
	unsigned int psr_reg;
	unsigned int icr1_reg;
	unsigned int icr2_reg;
	unsigned int imr_reg;
	unsigned int isr_reg;
	int edge_sel_reg;
	unsigned int low_level;
	unsigned int high_level;
	unsigned int rise_edge;
	unsigned int fall_edge;
	unsigned int flags;
};

struct mxc_gpio_reg_saved {
	u32 icr1;
	u32 icr2;
	u32 imr;
	u32 gdir;
	u32 edge_sel;
	u32 dr;
};

struct mxc_gpio_port {
	struct list_head node;
	void __iomem *base;
	struct clk *clk;
	int irq;
	int irq_high;
	void (*mx_irq_handler)(struct irq_desc *desc);
	struct irq_domain *domain;
	struct gpio_generic_chip gen_gc;
	struct device *dev;
	unsigned long both_edges;
	struct mxc_gpio_reg_saved gpio_saved_reg;
	bool is_pad_wakeup;
	unsigned long wakeup_pads;
	u32 pad_type[32];
	const struct mxc_gpio_hwdata *hwdata;
};

#define MXC_GPIO_HW_DATA_COMMON	\
	.dr_reg		= 0x00,	\
	.gdir_reg	= 0x04,	\
	.psr_reg	= 0x08,	\
	.icr1_reg	= 0x0c,	\
	.icr2_reg	= 0x10,	\
	.imr_reg	= 0x14,	\
	.isr_reg	= 0x18,	\
	.edge_sel_reg	= 0x1c,	\
	.low_level	= 0x00,	\
	.high_level	= 0x01,	\
	.rise_edge	= 0x02,	\
	.fall_edge	= 0x03

static struct mxc_gpio_hwdata imx1_imx21_gpio_hwdata = {
	.dr_reg		= 0x1c,
	.gdir_reg	= 0x00,
	.psr_reg	= 0x24,
	.icr1_reg	= 0x28,
	.icr2_reg	= 0x2c,
	.imr_reg	= 0x30,
	.isr_reg	= 0x34,
	.edge_sel_reg	= -EINVAL,
	.low_level	= 0x03,
	.high_level	= 0x02,
	.rise_edge	= 0x00,
	.fall_edge	= 0x01,
};

static struct mxc_gpio_hwdata imx31_gpio_hwdata = {
	.dr_reg		= 0x00,
	.gdir_reg	= 0x04,
	.psr_reg	= 0x08,
	.icr1_reg	= 0x0c,
	.icr2_reg	= 0x10,
	.imr_reg	= 0x14,
	.isr_reg	= 0x18,
	.edge_sel_reg	= -EINVAL,
	.low_level	= 0x00,
	.high_level	= 0x01,
	.rise_edge	= 0x02,
	.fall_edge	= 0x03,
};

static struct mxc_gpio_hwdata imx35_gpio_hwdata = {
	MXC_GPIO_HW_DATA_COMMON,
};

static struct mxc_gpio_hwdata imx7d_gpio_hwdata = {
	MXC_GPIO_HW_DATA_COMMON,
	.flags = MXC_GPIO_HAS_POWER_OFF,
};

static struct mxc_gpio_hwdata imx8qm_gpio_hwdata = {
	MXC_GPIO_HW_DATA_COMMON,
	.flags = MXC_GPIO_FALL_EDGE_WAKEUP_BROKEN | MXC_GPIO_HAS_PAD_WAKEUP,
};

static struct mxc_gpio_hwdata imx8qxp_gpio_hwdata = {
	MXC_GPIO_HW_DATA_COMMON,
	.flags = MXC_GPIO_HAS_PAD_WAKEUP,
};

static inline bool mxc_gpio_fall_edge_wakeup_broken(struct mxc_gpio_port *port)
{
	return port->hwdata->flags & MXC_GPIO_FALL_EDGE_WAKEUP_BROKEN;
}

static inline bool mxc_gpio_has_pad_wakeup(struct mxc_gpio_port *port)
{
	return port->hwdata->flags & MXC_GPIO_HAS_PAD_WAKEUP;
}

static inline bool mxc_gpio_has_power_off(struct mxc_gpio_port *port)
{
	return port->hwdata->flags & MXC_GPIO_HAS_POWER_OFF;
}

#define GPIO_DR			(port->hwdata->dr_reg)
#define GPIO_GDIR		(port->hwdata->gdir_reg)
#define GPIO_PSR		(port->hwdata->psr_reg)
#define GPIO_ICR1		(port->hwdata->icr1_reg)
#define GPIO_ICR2		(port->hwdata->icr2_reg)
#define GPIO_IMR		(port->hwdata->imr_reg)
#define GPIO_ISR		(port->hwdata->isr_reg)
#define GPIO_EDGE_SEL		(port->hwdata->edge_sel_reg)

#define GPIO_INT_LOW_LEV	(port->hwdata->low_level)
#define GPIO_INT_HIGH_LEV	(port->hwdata->high_level)
#define GPIO_INT_RISE_EDGE	(port->hwdata->rise_edge)
#define GPIO_INT_FALL_EDGE	(port->hwdata->fall_edge)
#define GPIO_INT_BOTH_EDGES	0x4

#define MXC_ICR_REG(gpio)	(GPIO_ICR1 + (((gpio) & 0x10) >> 2))
#define MXC_ICR_MASK(gpio)	(0x3U << (((gpio) & 0xf) << 1))

static const struct of_device_id mxc_gpio_dt_ids[] = {
	{ .compatible = "fsl,imx1-gpio", .data = &imx1_imx21_gpio_hwdata },
	{ .compatible = "fsl,imx21-gpio", .data = &imx1_imx21_gpio_hwdata },
	{ .compatible = "fsl,imx31-gpio", .data = &imx31_gpio_hwdata },
	{ .compatible = "fsl,imx35-gpio", .data = &imx35_gpio_hwdata },
	{ .compatible = "fsl,imx7d-gpio", .data = &imx7d_gpio_hwdata },
	{ .compatible = "fsl,imx8dxl-gpio", .data = &imx8qxp_gpio_hwdata },
	{ .compatible = "fsl,imx8qm-gpio", .data = &imx8qm_gpio_hwdata },
	{ .compatible = "fsl,imx8qxp-gpio", .data = &imx8qxp_gpio_hwdata },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, mxc_gpio_dt_ids);

/*
 * MX2 has one interrupt *for all* gpio ports. The list is used
 * to save the references to all ports, so that mx2_gpio_irq_handler
 * can walk through all interrupt status registers.
 */
static LIST_HEAD(mxc_gpio_ports);

/* Note: This driver assumes 32 GPIOs are handled in one register */

static void icr_update_edge(struct mxc_gpio_port *port, u32 gpio, u32 edge)
{
	void __iomem *reg = port->base;
	u32 val;

	reg += MXC_ICR_REG(gpio);
	val = readl(reg) & ~MXC_ICR_MASK(gpio);
	writel(val | field_prep(MXC_ICR_MASK(gpio), edge), reg);
}

static u32 icr_get_edge(struct mxc_gpio_port *port, u32 gpio)
{
	return field_get(MXC_ICR_MASK(gpio), readl(port->base + MXC_ICR_REG(gpio)));
}

static int gpio_set_irq_type(struct irq_data *d, u32 type)
{
	struct irq_chip_generic *gc = irq_data_get_irq_chip_data(d);
	struct mxc_gpio_port *port = gc->private;
	u32 val;
	u32 gpio_idx = d->hwirq;
	int edge;

	clear_bit(gpio_idx, &port->both_edges);
	switch (type) {
	case IRQ_TYPE_EDGE_RISING:
		edge = GPIO_INT_RISE_EDGE;
		break;
	case IRQ_TYPE_EDGE_FALLING:
		edge = GPIO_INT_FALL_EDGE;
		break;
	case IRQ_TYPE_EDGE_BOTH:
		if (GPIO_EDGE_SEL >= 0) {
			edge = GPIO_INT_BOTH_EDGES;
		} else {
			val = port->gen_gc.gc.get(&port->gen_gc.gc, gpio_idx);
			if (val) {
				edge = GPIO_INT_LOW_LEV;
				pr_debug("mxc: set GPIO %d to low trigger\n", gpio_idx);
			} else {
				edge = GPIO_INT_HIGH_LEV;
				pr_debug("mxc: set GPIO %d to high trigger\n", gpio_idx);
			}
			set_bit(gpio_idx, &port->both_edges);
		}
		break;
	case IRQ_TYPE_LEVEL_LOW:
		edge = GPIO_INT_LOW_LEV;
		break;
	case IRQ_TYPE_LEVEL_HIGH:
		edge = GPIO_INT_HIGH_LEV;
		break;
	default:
		return -EINVAL;
	}

	scoped_guard(gpio_generic_lock_irqsave, &port->gen_gc) {
		if (GPIO_EDGE_SEL >= 0) {
			val = readl(port->base + GPIO_EDGE_SEL);
			if (edge == GPIO_INT_BOTH_EDGES)
				writel(val | BIT(gpio_idx),
				       port->base + GPIO_EDGE_SEL);
			else
				writel(val & ~BIT(gpio_idx),
				       port->base + GPIO_EDGE_SEL);
		}

		if (edge != GPIO_INT_BOTH_EDGES)
			icr_update_edge(port, gpio_idx, edge);

		writel(BIT(gpio_idx), port->base + GPIO_ISR);
		port->pad_type[gpio_idx] = type;
	}

	return port->gen_gc.gc.direction_input(&port->gen_gc.gc, gpio_idx);
}

static void mxc_flip_edge(struct mxc_gpio_port *port, u32 gpio)
{
	u32 edge;

	guard(gpio_generic_lock_irqsave)(&port->gen_gc);

	edge = icr_get_edge(port, gpio);
	if (edge == GPIO_INT_HIGH_LEV) {
		edge = GPIO_INT_LOW_LEV;
		pr_debug("mxc: switch GPIO %d to low trigger\n", gpio);
	} else if (edge == GPIO_INT_LOW_LEV) {
		edge = GPIO_INT_HIGH_LEV;
		pr_debug("mxc: switch GPIO %d to high trigger\n", gpio);
	} else {
		pr_err("mxc: invalid configuration for GPIO %d: %x\n",
		       gpio, edge);
		return;
	}
	icr_update_edge(port, gpio, edge);
}

/* handle 32 interrupts in one status register */
static void mxc_gpio_irq_handler(struct mxc_gpio_port *port, u32 irq_stat)
{
	while (irq_stat != 0) {
		int irqoffset = fls(irq_stat) - 1;

		if (test_bit(irqoffset, &port->both_edges))
			mxc_flip_edge(port, irqoffset);

		generic_handle_domain_irq(port->domain, irqoffset);

		irq_stat &= ~BIT(irqoffset);
	}
}

/* MX1 and MX3 has one interrupt *per* gpio port */
static void mx3_gpio_irq_handler(struct irq_desc *desc)
{
	u32 irq_stat;
	struct mxc_gpio_port *port = irq_desc_get_handler_data(desc);
	struct irq_chip *chip = irq_desc_get_chip(desc);

	if (port->is_pad_wakeup)
		return;

	chained_irq_enter(chip, desc);

	irq_stat = readl(port->base + GPIO_ISR) & readl(port->base + GPIO_IMR);

	mxc_gpio_irq_handler(port, irq_stat);

	chained_irq_exit(chip, desc);
}

/* MX2 has one interrupt *for all* gpio ports */
static void mx2_gpio_irq_handler(struct irq_desc *desc)
{
	u32 irq_msk, irq_stat;
	struct mxc_gpio_port *port;
	struct irq_chip *chip = irq_desc_get_chip(desc);

	chained_irq_enter(chip, desc);

	/* walk through all interrupt status registers */
	list_for_each_entry(port, &mxc_gpio_ports, node) {
		irq_msk = readl(port->base + GPIO_IMR);
		if (!irq_msk)
			continue;

		irq_stat = readl(port->base + GPIO_ISR) & irq_msk;
		if (irq_stat)
			mxc_gpio_irq_handler(port, irq_stat);
	}
	chained_irq_exit(chip, desc);
}

/*
 * Set interrupt number "irq" in the GPIO as a wake-up source.
 * While system is running, all registered GPIO interrupts need to have
 * wake-up enabled. When system is suspended, only selected GPIO interrupts
 * need to have wake-up enabled.
 * @param  irq          interrupt source number
 * @param  enable       enable as wake-up if equal to non-zero
 * @return       This function returns 0 on success.
 */
static int gpio_set_wake_irq(struct irq_data *d, u32 enable)
{
	struct irq_chip_generic *gc = irq_data_get_irq_chip_data(d);
	struct mxc_gpio_port *port = gc->private;
	u32 gpio_idx = d->hwirq;
	int ret;

	if (port->irq_high && (gpio_idx >= 16))
		ret = irq_set_irq_wake(port->irq_high, enable);
	else
		ret = irq_set_irq_wake(port->irq, enable);
	if (ret)
		return ret;

	assign_bit(gpio_idx, &port->wakeup_pads, enable);

	return 0;
}

static int mxc_gpio_init_gc(struct mxc_gpio_port *port, int irq_base)
{
	struct irq_chip_generic *gc;
	struct irq_chip_type *ct;
	int rv;

	gc = devm_irq_alloc_generic_chip(port->dev, "gpio-mxc", 1, irq_base,
					 port->base, handle_level_irq);
	if (!gc)
		return -ENOMEM;
	gc->private = port;

	ct = gc->chip_types;
	ct->chip.irq_ack = irq_gc_ack_set_bit;
	ct->chip.irq_mask = irq_gc_mask_clr_bit;
	ct->chip.irq_unmask = irq_gc_mask_set_bit;
	ct->chip.irq_set_type = gpio_set_irq_type;
	ct->chip.irq_set_wake = gpio_set_wake_irq;
	ct->chip.flags = IRQCHIP_MASK_ON_SUSPEND | IRQCHIP_ENABLE_WAKEUP_ON_SUSPEND;
	ct->regs.ack = GPIO_ISR;
	ct->regs.mask = GPIO_IMR;

	rv = devm_irq_setup_generic_chip(port->dev, gc, IRQ_MSK(32),
					 IRQ_GC_INIT_NESTED_LOCK,
					 IRQ_NOREQUEST, 0);

	return rv;
}

static int mxc_gpio_to_irq(struct gpio_chip *gc, unsigned int offset)
{
	struct mxc_gpio_port *port = gpiochip_get_data(gc);

	return irq_find_mapping(port->domain, offset);
}

static int mxc_gpio_request(struct gpio_chip *chip, unsigned int offset)
{
	int ret;

	ret = gpiochip_generic_request(chip, offset);
	if (ret)
		return ret;

	return pm_runtime_resume_and_get(chip->parent);
}

static void mxc_gpio_free(struct gpio_chip *chip, unsigned int offset)
{
	gpiochip_generic_free(chip, offset);
	pm_runtime_put(chip->parent);
}

static void mxc_update_irq_chained_handler(struct mxc_gpio_port *port, bool enable)
{
	if (enable)
		irq_set_chained_handler_and_data(port->irq, port->mx_irq_handler, port);
	else
		irq_set_chained_handler_and_data(port->irq, NULL, NULL);

	/* setup handler for GPIO 16 to 31 */
	if (port->irq_high > 0) {
		if (enable)
			irq_set_chained_handler_and_data(port->irq_high,
							 port->mx_irq_handler,
							 port);
		else
			irq_set_chained_handler_and_data(port->irq_high, NULL, NULL);
	}
}

static int mxc_gpio_probe(struct platform_device *pdev)
{
	struct gpio_generic_chip_config config = { };
	struct device_node *np = pdev->dev.of_node;
	struct device *dev = &pdev->dev;
	struct irq_domain_info d_info;
	struct mxc_gpio_port *port;
	int irq_count;
	int irq_base;
	int err;

	port = devm_kzalloc_obj(&pdev->dev, *port);
	if (!port)
		return -ENOMEM;

	port->dev = dev;
	port->hwdata = device_get_match_data(dev);

	port->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(port->base))
		return PTR_ERR(port->base);

	irq_count = platform_irq_count(pdev);
	if (irq_count < 0)
		return dev_err_probe(dev, irq_count, "Failed to count irq\n");

	if (irq_count > 1) {
		port->irq_high = platform_get_irq(pdev, 1);
		if (port->irq_high < 0)
			port->irq_high = 0;
	}

	port->irq = platform_get_irq(pdev, 0);
	if (port->irq < 0)
		return port->irq;

	/* the controller clock is optional */
	port->clk = devm_clk_get_optional_enabled(dev, NULL);
	if (IS_ERR(port->clk))
		return dev_err_probe(dev, PTR_ERR(port->clk), "Failed to get clk\n");

	pm_runtime_get_noresume(dev);

	struct device *pm_guard __free(mxc_gpio_pm_cleanup) = dev;

	pm_runtime_set_active(dev);
	pm_runtime_enable(dev);

	/* disable the interrupt and clear the status */
	writel(0, port->base + GPIO_IMR);
	writel(~0, port->base + GPIO_ISR);

	if (of_device_is_compatible(np, "fsl,imx21-gpio")) {
		/*
		 * Setup one handler for all GPIO interrupts. Actually setting
		 * the handler is needed only once, but doing it for every port
		 * is more robust and easier.
		 */
		port->irq_high = 0;
		port->mx_irq_handler = mx2_gpio_irq_handler;
	} else
		port->mx_irq_handler = mx3_gpio_irq_handler;

	config.dev = dev;
	config.sz = 4;
	config.dat = port->base + GPIO_PSR;
	config.set = port->base + GPIO_DR;
	config.dirout = port->base + GPIO_GDIR;
	config.flags = GPIO_GENERIC_READ_OUTPUT_REG_SET;

	err = gpio_generic_chip_init(&port->gen_gc, &config);
	if (err)
		return dev_err_probe(dev, err, "Failed to init gpio chip\n");

	port->gen_gc.gc.request = mxc_gpio_request;
	port->gen_gc.gc.free = mxc_gpio_free;
	port->gen_gc.gc.to_irq = mxc_gpio_to_irq;
	/*
	 * Driver is DT-only, so a fixed base needs only be maintained for legacy
	 * userspace with sysfs interface.
	 */
	if (IS_ENABLED(CONFIG_GPIO_SYSFS))
		port->gen_gc.gc.base = of_alias_get_id(np, "gpio") * 32;
	else /* silence boot time warning */
		port->gen_gc.gc.base = -1;

	irq_base = devm_irq_alloc_descs(dev, -1, 0, 32, numa_node_id());
	if (irq_base < 0)
		return dev_err_probe(dev, irq_base, "Failed to alloc irq desc\n");

	d_info = (struct irq_domain_info) {
		.fwnode		= dev_fwnode(dev),
		.size		= 32,
		.hwirq_max	= 32,
		.virq_base	= irq_base,
		.ops		= &irq_domain_simple_ops,
		.dev		= dev,
	};

	port->domain = devm_irq_domain_instantiate(dev, &d_info);
	if (IS_ERR(port->domain))
		return dev_err_probe(dev, PTR_ERR(port->domain),
				     "Failed to create irq domain\n");

	irq_domain_set_pm_device(port->domain, dev);

	/* gpio-mxc can be a generic irq chip */
	err = mxc_gpio_init_gc(port, irq_base);
	if (err < 0)
		return dev_err_probe(dev, err, "Failed to init generic irq chip\n");

	/*
	 * Register the GPIO chip last: devm_gpiochip_add_data() makes the
	 * chip visible to consumers immediately, so the IRQ domain and
	 * generic irq chip must be ready before any to_irq() call.
	 */
	err = devm_gpiochip_add_data(dev, &port->gen_gc.gc, port);
	if (err)
		return dev_err_probe(dev, err, "Failed to add gpiochip data\n");

	list_add_tail(&port->node, &mxc_gpio_ports);

	mxc_update_irq_chained_handler(port, true);

	platform_set_drvdata(pdev, port);

	retain_and_null_ptr(pm_guard);
	pm_runtime_put_autosuspend(dev);

	return 0;
}

static void mxc_gpio_save_regs(struct mxc_gpio_port *port)
{
	if (!mxc_gpio_has_power_off(port))
		return;

	port->gpio_saved_reg.icr1 = readl(port->base + GPIO_ICR1);
	port->gpio_saved_reg.icr2 = readl(port->base + GPIO_ICR2);
	port->gpio_saved_reg.imr = readl(port->base + GPIO_IMR);
	port->gpio_saved_reg.gdir = readl(port->base + GPIO_GDIR);
	port->gpio_saved_reg.edge_sel = readl(port->base + GPIO_EDGE_SEL);
	port->gpio_saved_reg.dr = readl(port->base + GPIO_DR);
}

static void mxc_gpio_restore_regs(struct mxc_gpio_port *port)
{
	if (!mxc_gpio_has_power_off(port))
		return;

	writel(port->gpio_saved_reg.icr1, port->base + GPIO_ICR1);
	writel(port->gpio_saved_reg.icr2, port->base + GPIO_ICR2);
	writel(port->gpio_saved_reg.imr, port->base + GPIO_IMR);
	writel(port->gpio_saved_reg.gdir, port->base + GPIO_GDIR);
	writel(port->gpio_saved_reg.edge_sel, port->base + GPIO_EDGE_SEL);
	writel(port->gpio_saved_reg.dr, port->base + GPIO_DR);
}

static bool mxc_gpio_generic_config(struct mxc_gpio_port *port,
		unsigned int offset, unsigned long conf)
{
	int ret;

	if (!mxc_gpio_has_pad_wakeup(port))
		return false;

	ret = gpiochip_generic_config(&port->gen_gc.gc, offset, conf);
	if (ret)
		return false;

	return true;
}

static bool mxc_gpio_set_pad_wakeup(struct mxc_gpio_port *port, bool enable)
{
	unsigned long config;
	bool ret = false;
	int i, type;

	static const u32 pad_type_map[] = {
		IMX_SCU_WAKEUP_OFF,		/* 0 */
		IMX_SCU_WAKEUP_RISE_EDGE,	/* IRQ_TYPE_EDGE_RISING */
		IMX_SCU_WAKEUP_FALL_EDGE,	/* IRQ_TYPE_EDGE_FALLING */
		IMX_SCU_WAKEUP_RISE_EDGE,	/* IRQ_TYPE_EDGE_BOTH */
		IMX_SCU_WAKEUP_HIGH_LVL,	/* IRQ_TYPE_LEVEL_HIGH */
		IMX_SCU_WAKEUP_OFF,		/* 5 */
		IMX_SCU_WAKEUP_OFF,		/* 6 */
		IMX_SCU_WAKEUP_OFF,		/* 7 */
		IMX_SCU_WAKEUP_LOW_LVL,		/* IRQ_TYPE_LEVEL_LOW */
	};

	for_each_set_bit(i, &port->wakeup_pads, 32) {
		type = port->pad_type[i];
		if (enable)
			config = pad_type_map[type];
		else
			config = IMX_SCU_WAKEUP_OFF;

		if (mxc_gpio_fall_edge_wakeup_broken(port) && config == IMX_SCU_WAKEUP_FALL_EDGE) {
			dev_warn_once(port->dev,
				      "No falling-edge support for wakeup on i.MX8QM\n");
			config = IMX_SCU_WAKEUP_OFF;
		}

		ret |= mxc_gpio_generic_config(port, i, config);
	}

	return ret;
}

static int mxc_gpio_runtime_suspend(struct device *dev)
{
	struct mxc_gpio_port *port = dev_get_drvdata(dev);

	mxc_gpio_save_regs(port);
	clk_disable_unprepare(port->clk);
	mxc_update_irq_chained_handler(port, false);

	return 0;
}

static int mxc_gpio_runtime_resume(struct device *dev)
{
	struct mxc_gpio_port *port = dev_get_drvdata(dev);
	int ret;

	mxc_update_irq_chained_handler(port, true);
	ret = clk_prepare_enable(port->clk);
	if (ret) {
		mxc_update_irq_chained_handler(port, false);
		return ret;
	}

	mxc_gpio_restore_regs(port);

	return 0;
}

static int mxc_gpio_noirq_suspend(struct device *dev)
{
	struct platform_device *pdev = to_platform_device(dev);
	struct mxc_gpio_port *port = platform_get_drvdata(pdev);

	if (port->wakeup_pads > 0)
		port->is_pad_wakeup = mxc_gpio_set_pad_wakeup(port, true);

	return 0;
}

static int mxc_gpio_noirq_resume(struct device *dev)
{
	struct platform_device *pdev = to_platform_device(dev);
	struct mxc_gpio_port *port = platform_get_drvdata(pdev);

	if (port->wakeup_pads > 0)
		mxc_gpio_set_pad_wakeup(port, false);
	port->is_pad_wakeup = false;

	return 0;
}

static const struct dev_pm_ops mxc_gpio_dev_pm_ops = {
	NOIRQ_SYSTEM_SLEEP_PM_OPS(mxc_gpio_noirq_suspend, mxc_gpio_noirq_resume)
	RUNTIME_PM_OPS(mxc_gpio_runtime_suspend, mxc_gpio_runtime_resume, NULL)
};

static int mxc_gpio_syscore_suspend(void *data)
{
	struct mxc_gpio_port *port;
	int ret;

	/* walk through all ports */
	list_for_each_entry(port, &mxc_gpio_ports, node) {
		ret = clk_prepare_enable(port->clk);
		if (ret)
			return ret;
		mxc_gpio_save_regs(port);
		clk_disable_unprepare(port->clk);
	}

	return 0;
}

static void mxc_gpio_syscore_resume(void *data)
{
	struct mxc_gpio_port *port;
	int ret;

	/* walk through all ports */
	list_for_each_entry(port, &mxc_gpio_ports, node) {
		ret = clk_prepare_enable(port->clk);
		if (ret) {
			pr_err("mxc: failed to enable gpio clock %d\n", ret);
			return;
		}
		mxc_gpio_restore_regs(port);
		clk_disable_unprepare(port->clk);
	}
}

static const struct syscore_ops mxc_gpio_syscore_ops = {
	.suspend = mxc_gpio_syscore_suspend,
	.resume = mxc_gpio_syscore_resume,
};

static struct syscore mxc_gpio_syscore = {
	.ops = &mxc_gpio_syscore_ops,
};

static struct platform_driver mxc_gpio_driver = {
	.driver		= {
		.name	= "gpio-mxc",
		.of_match_table = mxc_gpio_dt_ids,
		.suppress_bind_attrs = true,
		.pm = pm_ptr(&mxc_gpio_dev_pm_ops),
	},
	.probe		= mxc_gpio_probe,
};

static int __init gpio_mxc_init(void)
{
	int ret;

	ret = platform_driver_register(&mxc_gpio_driver);
	if (ret)
		return ret;

	register_syscore(&mxc_gpio_syscore);
	return 0;
}
subsys_initcall(gpio_mxc_init);

MODULE_AUTHOR("Shawn Guo <shawn.guo@linaro.org>");
MODULE_DESCRIPTION("i.MX GPIO Driver");
MODULE_LICENSE("GPL");
