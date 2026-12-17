// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2024 Linus Walleij <linus.walleij@linaro.org>

#include <linux/bits.h>
#include <linux/io.h>
#include <linux/irqchip/arm-gic.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_irq.h>
#include <linux/smp.h>

#include <asm/cputype.h>
#include <asm/mach/arch.h>
#include <asm/mach/map.h>
#include <asm/smp_plat.h>

#ifdef CONFIG_DEBUG_BCMBCA
/* This is needed for LL-debug/earlyprintk/debug-macro.S */
static struct map_desc bcmbca_io_desc[] __initdata = {
	{
		.virtual = CONFIG_DEBUG_UART_VIRT,
		.pfn = __phys_to_pfn(CONFIG_DEBUG_UART_PHYS),
		.length = SZ_4K,
		.type = MT_DEVICE,
	},
};
#endif

static void __init bcmbca_map_io(void)
{
#ifdef CONFIG_DEBUG_BCMBCA
	iotable_init(bcmbca_io_desc, ARRAY_SIZE(bcmbca_io_desc));
#endif
}

#ifdef CONFIG_SMP
#define BCMBCA_GIC_CPU_IFS	8
#define BCMBCA_SGIR_TARGET_SHIFT	16
#define BCMBCA_WAKEUP_SGI	0

static int bcmbca_boot_secondary(unsigned int cpu, struct task_struct *idle)
{
	unsigned int gic_cpu = MPIDR_AFFINITY_LEVEL(cpu_logical_map(cpu), 0);
	struct device_node *np, *gic_node;
	void __iomem *mailbox, *gic_dist;
	u32 release_addr;
	int ret;

	if (gic_cpu >= BCMBCA_GIC_CPU_IFS)
		return -EINVAL;

	np = of_get_cpu_node(cpu, NULL);
	if (!np)
		return -ENODEV;

	ret = of_property_read_u32(np, "cpu-release-addr", &release_addr);
	if (ret) {
		of_node_put(np);
		pr_err("CPU%u: missing or invalid cpu-release-addr property\n", cpu);
		return ret;
	}

	gic_node = of_irq_find_parent(np);
	of_node_put(np);
	if (!of_device_is_compatible(gic_node, "arm,cortex-a7-gic") ||
	    !of_device_is_available(gic_node)) {
		of_node_put(gic_node);
		return -ENODEV;
	}

	gic_dist = of_iomap(gic_node, 0);
	of_node_put(gic_node);
	if (!gic_dist)
		return -ENOMEM;

	mailbox = ioremap(release_addr, sizeof(u32));
	if (!mailbox) {
		iounmap(gic_dist);
		return -ENOMEM;
	}

	/*
	 * The CFE stub reads GPIO GeneralPurpose after an interrupt and
	 * branches to it in ARM state. Clear any Thumb function pointer
	 * tag and complete the MMIO write before sending the wakeup IPI.
	 */
	writel(__pa_symbol(secondary_startup_arm) & ~1, mailbox);
	dsb(sy);

	/*
	 * The integrated Cortex-A7 GIC uses the hardware core ID as its
	 * target bit. Linux has yet to discover the secondary's GIC target.
	 * Use SGI 0, the same interrupt as the ARM GICv2 wakeup IPI.
	 */
	writel_relaxed(BIT(BCMBCA_SGIR_TARGET_SHIFT + gic_cpu) | BCMBCA_WAKEUP_SGI,
		       gic_dist + GIC_DIST_SOFTINT);
	iounmap(mailbox);
	iounmap(gic_dist);

	return 0;
}

static const struct smp_operations bcmbca_smp_ops __initconst = {
	.smp_boot_secondary = bcmbca_boot_secondary,
};

CPU_METHOD_OF_DECLARE(bcmbca_smp, "brcm,bca-smp", &bcmbca_smp_ops);
#endif

static const char * const bcmbca_dt_compat[] = {
	/* TODO: Add other BCMBCA SoCs here to get debug UART support */
	"brcm,bcm6846",
	NULL,
};

DT_MACHINE_START(BCMBCA_DT, "BCMBCA Broadband Access Processors")
	.map_io = bcmbca_map_io,
	.dt_compat = bcmbca_dt_compat,
MACHINE_END
