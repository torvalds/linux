// SPDX-License-Identifier: GPL-2.0-only

#include <linux/clk.h>
#include <linux/interrupt.h>
#include <linux/irqdesc.h>
#include <linux/irqdomain.h>
#include <linux/irq.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pci.h>
#include <linux/platform_device.h>
#include <linux/reset.h>

/*
 * The MSIGEN interrupt controller collects events within the
 * TC9564 chip and signals them as MSIs to the host.  Each of
 * the two PCI functions within the TC9564 has an MSIGEN unit.
 *
 * The TC9564 is a fairly complex chip that attaches to a host
 * via the upstream port of a PCIe switch it implements.  That
 * switch has three downstream ports, and one of those has an
 * embedded PCI endpoint.  The PCI endpoint implements two PCI
 * functions, and a 10 Gbps-capable XGMAC interface is attached
 * to each.
 *
 * PCIe BARs provide access to registers that manage these
 * internal functions.  The SoC is modeled using a PCI endpoint
 * bus in devicetree.  IP blocks (like MSIGEN) are then bound
 * to platform drivers that do MMIO via the PCI BARs.  A PCI
 * endpoint device is the parent of each endpoint bus, and
 * the grandparent of the devices attached to each bus.
 */

/* 23 actual IRQs; IRQ bits 22 and 23 are reserved */
#define MSIGEN_HWIRQ_COUNT		25

#define MSIGEN_MSI_OUT_EN_OFFSET	0x0000
#define MSIGEN_MSI_MASK_CLR_OFFSET	0x000c
#define MSI_MASK_VALUE			BIT(0)
#define MSIGEN_INT_STS_OFFSET		0x0010

/**
 * struct tc9564_msigen - Context for MSIGEN IRQ domain
 * @pdev:	Pointer PCI device this MSIGEN is associated with
 * @ioaddr:	Pointer to MSIGEN registers
 * @irq_domain:	IRQ domain for events represented by an MSI interrupt
 * @irq:	IRQ number for MSIGEN
 */
struct tc9564_msigen {
	struct pci_dev		*pdev;
	void __iomem		*ioaddr;
	struct irq_domain	*irq_domain;
	unsigned int		irq;
};

#ifdef CONFIG_SMP
/* Mask the IRQ before redirection; it will be unmasked once handled */
static void tc9564_irq_pre_redirect(struct irq_data *data)
{
	irq_gc_mask_clr_bit(data);
}
#endif

static int tc9564_msigen_irq_chip_init(struct irq_chip_generic *gc)
{
	struct tc9564_msigen *msigen = gc->domain->host_data;

	gc->reg_base = msigen->ioaddr;
	gc->chip_types[0].regs.mask = MSIGEN_MSI_OUT_EN_OFFSET;
	gc->chip_types[0].chip.irq_mask = irq_gc_mask_clr_bit;
	gc->chip_types[0].chip.irq_unmask = irq_gc_mask_set_bit;
#ifdef CONFIG_SMP
	gc->chip_types[0].chip.irq_pre_redirect = tc9564_irq_pre_redirect;
#endif
	/* Disable all interrupts */
	irq_reg_writel(gc, 0, MSIGEN_MSI_OUT_EN_OFFSET);

	return 0;
}

static void tc9564_msigen_irq_chip_exit(struct irq_chip_generic *gc)
{
	irq_reg_writel(gc, 0, MSIGEN_MSI_OUT_EN_OFFSET);
}

static irqreturn_t tc9564_msigen_irq_handler(int irq, void *dev_id)
{
	struct tc9564_msigen *msigen = dev_id;
	void __iomem *ioaddr = msigen->ioaddr;
	struct irq_domain *irq_domain;
	unsigned long status;
	unsigned long hwirq;

	irq_domain = msigen->irq_domain;

	status = readl(ioaddr + MSIGEN_INT_STS_OFFSET);
	for_each_set_bit(hwirq, &status, MSIGEN_HWIRQ_COUNT)
		generic_handle_demux_domain_irq(irq_domain, hwirq);

	/*
	 * Signal EOI to MSIGEN.  If any interrupts are still asserted
	 * then this will cause the MSI to be regenerated.  This needs
	 * to be done even if no bits were set in the INT_STS register.
	 */
	writel(MSI_MASK_VALUE, ioaddr + MSIGEN_MSI_MASK_CLR_OFFSET);

	return status ? IRQ_HANDLED : IRQ_NONE;
}

static int tc9564_msigen_irq_domain_init(struct irq_domain *irq_domain)
{
	struct tc9564_msigen *msigen = irq_domain->host_data;
	struct pci_dev *pdev = msigen->pdev;
	char *name;
	int ret;

	name = devm_kasprintf(&pdev->dev, GFP_KERNEL, "msigen-%s", pci_name(pdev));
	if (!name)
		return -ENOMEM;

	ret = pci_alloc_irq_vectors(pdev, 1, 1, PCI_IRQ_MSI);
	if (ret < 0)
		return ret;

	/* The handler needs the irq_domain pointer, so initialize that now */
	msigen->irq_domain = irq_domain;
	msigen->irq = pci_irq_vector(pdev, 0);

	ret = request_irq(msigen->irq, tc9564_msigen_irq_handler, IRQF_NO_THREAD, name, msigen);
	if (ret)
		pci_free_irq_vectors(pdev);

	return ret;
}

static void tc9564_msigen_irq_domain_exit(struct irq_domain *irq_domain)
{
	struct tc9564_msigen *msigen = irq_domain->host_data;

	free_irq(msigen->irq, msigen);
	pci_free_irq_vectors(msigen->pdev);
}

/*
 * This device sits on a PCI endpoint bus.  We know the device is a
 * descendent of a PCI function, but it is not one of its direct
 * children.  Follow parent links up until we find the PCI device
 * ancestor.
 */
static struct pci_dev *tc9564_msigen_find_pci_dev(struct device *dev)
{
	struct device *ancestor;

	for (ancestor = dev->parent; ancestor; ancestor = ancestor->parent) {
		if (dev_is_pci(ancestor)) {
			/* We currently only support physical functions */
			if (!dev_is_pf(ancestor))
				return ERR_PTR(-EINVAL);

			return to_pci_dev(ancestor);
		}
	}

	return ERR_PTR(-ENXIO);
}

static int tc9564_msigen_probe(struct platform_device *pdev)
{
	struct irq_domain_chip_generic_info dgc_info = {
		.name		= "tc9564-msigen",
		.handler	= handle_level_irq,
		.irqs_per_chip	= MSIGEN_HWIRQ_COUNT,
		.num_ct		= 1,
		.init		= tc9564_msigen_irq_chip_init,
		.exit		= tc9564_msigen_irq_chip_exit,
	};
	struct irq_domain_info info = {
		.fwnode		= of_fwnode_handle(pdev->dev.of_node),
		.domain_flags	= IRQ_DOMAIN_FLAG_DESTROY_GC,
		.size		= MSIGEN_HWIRQ_COUNT,
		.hwirq_max	= MSIGEN_HWIRQ_COUNT,
		.ops		= &irq_generic_chip_ops,
		.dgc_info	= &dgc_info,
		.init		= tc9564_msigen_irq_domain_init,
		.exit		= tc9564_msigen_irq_domain_exit,
	};
	struct device *dev = &pdev->dev;
	struct irq_domain *irq_domain;
	struct tc9564_msigen *msigen;
	struct reset_control *reset;
	struct clk *clk;

	msigen = devm_kzalloc(dev, sizeof(*msigen), GFP_KERNEL);
	if (!msigen)
		return -ENOMEM;

	msigen->pdev = tc9564_msigen_find_pci_dev(dev);
	if (IS_ERR(msigen->pdev))
		return dev_err_probe(dev, PTR_ERR(msigen->pdev), "failed to find PCI device\n");

	msigen->ioaddr = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(msigen->ioaddr))
		return dev_err_probe(dev, PTR_ERR(msigen->ioaddr), "failed to map registers\n");

	clk = devm_clk_get_enabled(dev, NULL);
	if (IS_ERR(clk))
		return dev_err_probe(dev, PTR_ERR(clk), "failed to get/enable clock\n");

	reset = devm_reset_control_get_shared_deasserted(dev, NULL);
	if (IS_ERR(reset))
		return dev_err_probe(dev, PTR_ERR(reset), "failed to get/deassert reset\n");

	info.host_data = msigen;
	irq_domain = devm_irq_domain_instantiate(dev, &info);
	if (IS_ERR(irq_domain))
		return dev_err_probe(dev, PTR_ERR(irq_domain), "failed to instantiate IRQ domain\n");

	return 0;
}

static const struct of_device_id tc9564_msigen_of_match[] = {
	{ .compatible	= "toshiba,tc9564-msigen" },
	{ }
};
MODULE_DEVICE_TABLE(of, tc9564_msigen_of_match);

static struct platform_driver tc9564_msigen_driver = {
	.probe	= tc9564_msigen_probe,
	.driver	= {
		.name		= KBUILD_MODNAME,
		.of_match_table	= tc9564_msigen_of_match,
	},
};
module_platform_driver(tc9564_msigen_driver);

MODULE_AUTHOR("Daniel Thompson <danielt@kernel.org>");
MODULE_DESCRIPTION("TC9564 MSIGEN IRQ Controller Driver");
MODULE_LICENSE("GPL");
