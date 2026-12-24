// SPDX-License-Identifier: GPL-2.0-only
/*
 * Cortina Systems CS75xx peripheral interrupt controller
 *
 * The low speed peripherals on the register bus (timers, GPIO banks, I2C,
 * MDIO, SPI, ...) share a single GIC interrupt. A status register shows
 * the level of the 15 sources and an enable register masks them; there is
 * nothing to acknowledge, the sources are cleared in the peripherals.
 */

#include <linux/bitops.h>
#include <linux/cleanup.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/irq.h>
#include <linux/irqchip.h>
#include <linux/irqchip/chained_irq.h>
#include <linux/irqdomain.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_irq.h>

#define CS75XX_INTC_STATUS	0x00
#define CS75XX_INTC_ENABLE	0x04

#define CS75XX_INTC_NR_IRQS	15

static void cs75xx_intc_handler(struct irq_desc *desc)
{
	struct irq_domain *domain = irq_desc_get_handler_data(desc);
	struct irq_chip *chip = irq_desc_get_chip(desc);
	struct irq_chip_generic *gc;
	unsigned long pending;
	unsigned int hwirq;

	gc = irq_get_domain_generic_chip(domain, 0);
	guard_chained_irq(chip, desc);

	scoped_guard(raw_spinlock, &gc->lock)
		pending = readl(gc->reg_base + CS75XX_INTC_STATUS) & gc->mask_cache;
	for_each_set_bit(hwirq, &pending, CS75XX_INTC_NR_IRQS)
		generic_handle_domain_irq(domain, hwirq);
}

struct cs75xx_intc_setup {
	void __iomem	*base;
	unsigned int	parent_irq;
};

static int __init cs75xx_intc_chip_init(struct irq_chip_generic *gc)
{
	const struct cs75xx_intc_setup *setup = gc->domain->init_data;

	gc->reg_base = setup->base;
	gc->chip_types[0].regs.mask = CS75XX_INTC_ENABLE;
	gc->chip_types[0].chip.irq_mask = irq_gc_mask_clr_bit;
	gc->chip_types[0].chip.irq_unmask = irq_gc_mask_set_bit;
	return 0;
}

static int __init cs75xx_intc_domain_init(struct irq_domain *domain)
{
	const struct cs75xx_intc_setup *setup = domain->init_data;

	irq_set_chained_handler_and_data(setup->parent_irq, cs75xx_intc_handler, domain);
	return 0;
}

static int __init cs75xx_intc_init(struct device_node *np, struct device_node *parent)
{
	struct cs75xx_intc_setup setup;
	struct irq_domain_chip_generic_info gc_info = {
		.name			= "cs75xx-intc",
		.handler		= handle_level_irq,
		.irqs_per_chip		= CS75XX_INTC_NR_IRQS,
		.num_ct			= 1,
		.irq_flags_to_clear	= IRQ_NOREQUEST,
		.irq_flags_to_set	= IRQ_LEVEL | IRQ_NOPROBE,
		.gc_flags		= IRQ_GC_INIT_MASK_CACHE,
		.init			= cs75xx_intc_chip_init,
	};
	struct irq_domain_info info = {
		.fwnode			= of_fwnode_handle(np),
		.size			= CS75XX_INTC_NR_IRQS,
		.hwirq_max		= CS75XX_INTC_NR_IRQS,
		.ops			= &irq_generic_chip_ops,
		.dgc_info		= &gc_info,
		.init			= cs75xx_intc_domain_init,
		.init_data		= &setup,
	};
	struct irq_domain *domain;
	struct resource res;
	int ret, parent_irq;
	void __iomem *base;

	ret = of_address_to_resource(np, 0, &res);
	if (ret)
		return ret;

	base = of_io_request_and_map(np, 0, of_node_full_name(np));
	if (IS_ERR(base)) {
		pr_err("%pOF: unable to map registers\n", np);
		return PTR_ERR(base);
	}

	/* Mask everything before the chained handler is installed */
	writel(0, base + CS75XX_INTC_ENABLE);

	parent_irq = irq_of_parse_and_map(np, 0);
	if (!parent_irq) {
		pr_err("%pOF: unable to map parent interrupt\n", np);
		ret = -EINVAL;
		goto err_unmap;
	}

	setup.base = base;
	setup.parent_irq = parent_irq;
	domain = irq_domain_instantiate(&info);
	if (IS_ERR(domain)) {
		ret = PTR_ERR(domain);
		goto err_dispose;
	}

	return 0;

err_dispose:
	irq_dispose_mapping(parent_irq);
err_unmap:
	iounmap(base);
	release_mem_region(res.start, resource_size(&res));
	return ret;
}

IRQCHIP_DECLARE(cs7542_intc, "cortina,cs7542-intc", cs75xx_intc_init);
