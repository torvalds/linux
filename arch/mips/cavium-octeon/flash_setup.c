/*
 *   Octeon Bootbus flash setup
 *
 * This file is subject to the terms and conditions of the GNU General Public
 * License.  See the file "COPYING" in the main directory of this archive
 * for more details.
 *
 * Copyright (C) 2007, 2008 Cavium Networks
 */
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/semaphore.h>
#include <linux/mtd/mtd.h>
#include <linux/mtd/map.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/mtd/partitions.h>

#include <asm/octeon/octeon.h>

static const char *part_probe_types[] = {
	"cmdlinepart",
#if IS_ENABLED(CONFIG_MTD_REDBOOT_PARTS)
	"RedBoot",
#endif
	NULL
};

static map_word octeon_flash_map_read(struct map_info *map, unsigned long ofs)
{
	map_word r;

	down(&octeon_bootbus_sem);
	r = inline_map_read(map, ofs);
	up(&octeon_bootbus_sem);

	return r;
}

static void octeon_flash_map_write(struct map_info *map, const map_word datum,
				   unsigned long ofs)
{
	down(&octeon_bootbus_sem);
	inline_map_write(map, datum, ofs);
	up(&octeon_bootbus_sem);
}

static void octeon_flash_map_copy_from(struct map_info *map, void *to,
				       unsigned long from, ssize_t len)
{
	down(&octeon_bootbus_sem);
	inline_map_copy_from(map, to, from, len);
	up(&octeon_bootbus_sem);
}

static void octeon_flash_map_copy_to(struct map_info *map, unsigned long to,
				     const void *from, ssize_t len)
{
	down(&octeon_bootbus_sem);
	inline_map_copy_to(map, to, from, len);
	up(&octeon_bootbus_sem);
}

static bool octeon_flash_bus_shared(void)
{
	struct device_node *np;
	bool shared;

	np = of_find_compatible_node(NULL, NULL, "cavium,octeon-6130-mmc");
	shared = !!np;
	of_node_put(np);
	return shared;
}

/*
 * Module/ driver initialization.
 *
 * Returns Zero on success
 */
static int octeon_flash_probe(struct platform_device *pdev)
{
	union cvmx_mio_boot_reg_cfgx region_cfg;
	struct map_info *map;
	struct mtd_info *mtd;
	u32 cs;
	int r;
	struct device_node *np = pdev->dev.of_node;

	r = of_property_read_u32(np, "reg", &cs);
	if (r)
		return r;

	/*
	 * Read the bootbus region 0 setup to determine the base
	 * address of the flash.
	 */
	region_cfg.u64 = cvmx_read_csr(CVMX_MIO_BOOT_REG_CFGX(cs));
	if (region_cfg.s.en) {
		if (!map_bankwidth_supported(region_cfg.s.width + 1)) {
			pr_err("Unsupported flash bank width %d\n",
			       region_cfg.s.width + 1);
			return -EINVAL;
		}
		map = devm_kzalloc(&pdev->dev, sizeof(*map), GFP_KERNEL);
		if (!map)
			return -ENOMEM;
		/*
		 * The bootloader always takes the flash and sets its
		 * address so the entire flash fits below
		 * 0x1fc00000. This way the flash aliases to
		 * 0x1fc00000 for booting. Software can access the
		 * full flash at the true address, while core boot can
		 * access 4MB.
		 */
		/* Use this name so old part lines work */
		map->name = "phys_mapped_flash";
		map->phys = region_cfg.s.base << 16;
		map->size = 0x1fc00000 - map->phys;
		/* 8-bit bus (0 + 1) or 16-bit bus (1 + 1) */
		map->bankwidth = region_cfg.s.width + 1;
		map->virt = devm_ioremap(&pdev->dev, map->phys, map->size);
		if (!map->virt)
			return -ENOMEM;
		pr_notice("Bootbus flash: Setting flash for %luMB flash at 0x%08llx\n",
			  map->size >> 20, map->phys);
		/*
		 * The boot bus semaphore only serializes the flash against
		 * an eMMC host that shares the bus (the CIU3 parts have
		 * their own). Without one, use the simple accessors: they
		 * let MTD point at the flash, so jffs2 scans it in place.
		 * Not on little-endian: the boot bus needs the address
		 * swizzle of the I/O accessors, which a plain load through
		 * a pointed address does not get.
		 */
		if (octeon_flash_bus_shared() ||
		    IS_ENABLED(CONFIG_CPU_LITTLE_ENDIAN)) {
			map->read = octeon_flash_map_read;
			map->write = octeon_flash_map_write;
			map->copy_from = octeon_flash_map_copy_from;
			map->copy_to = octeon_flash_map_copy_to;
		} else {
			simple_map_init(map);
			/*
			 * The mapping is uncached XKPHYS, which plain loads
			 * may read, so MTD may point into it.
			 */
			map->cached = (void __force *)map->virt;
		}
		mtd = do_map_probe("cfi_probe", map);
		if (!mtd) {
			pr_err("Failed to register MTD device for flash\n");
			return -ENXIO;
		}
		mtd->owner = THIS_MODULE;
		r = mtd_device_parse_register(mtd, part_probe_types,
					      NULL, NULL, 0);
		if (r) {
			map_destroy(mtd);
			return r;
		}
	}
	return 0;
}

static const struct of_device_id of_flash_match[] = {
	{
		.compatible	= "cfi-flash",
	},
	{ },
};
MODULE_DEVICE_TABLE(of, of_flash_match);

static struct platform_driver of_flash_driver = {
	.driver = {
		.name = "octeon-of-flash",
		.of_match_table = of_flash_match,
		/* No remove(): the map and the MTD device stay registered */
		.suppress_bind_attrs = true,
	},
	.probe		= octeon_flash_probe,
};

static int octeon_flash_init(void)
{
	return platform_driver_register(&of_flash_driver);
}
late_initcall(octeon_flash_init);

MODULE_LICENSE("GPL");
