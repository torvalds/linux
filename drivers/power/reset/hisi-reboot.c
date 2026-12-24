// SPDX-License-Identifier: GPL-2.0-only
/*
 * HiSilicon SoC reset code
 *
 * Copyright (c) 2014 HiSilicon Ltd.
 * Copyright (c) 2014 Linaro Ltd.
 *
 * Author: Haojian Zhuang <haojian.zhuang@linaro.org>
 */

#include <linux/err.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/reboot.h>
#include <linux/slab.h>

#include <asm/proc-fns.h>

struct hisi_reboot {
	void __iomem *base;
	u32 offset;
};

static int hisi_restart_handler(struct sys_off_data *data)
{
	struct hisi_reboot *reboot = data->cb_data;

	writel_relaxed(0xdeadbeef, reboot->base + reboot->offset);

	while (1)
		cpu_do_idle();

	return NOTIFY_DONE;
}

static int hisi_reboot_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct hisi_reboot *reboot;
	int ret;

	reboot = devm_kzalloc(dev, sizeof(*reboot), GFP_KERNEL);
	if (!reboot)
		return -ENOMEM;

	ret = of_property_read_u32(dev->of_node, "reboot-offset",
				   &reboot->offset);
	if (ret)
		return dev_err_probe(dev, ret, "failed to read reboot-offset\n");

	reboot->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(reboot->base))
		return PTR_ERR(reboot->base);

	ret = devm_register_sys_off_handler(dev, SYS_OFF_MODE_RESTART, 128,
					    hisi_restart_handler, reboot);
	if (ret)
		return dev_err_probe(dev, ret, "failed to register restart handler\n");

	return 0;
}

static const struct of_device_id hisi_reboot_of_match[] = {
	{ .compatible = "hisilicon,sysctrl" },
	{}
};
MODULE_DEVICE_TABLE(of, hisi_reboot_of_match);

static struct platform_driver hisi_reboot_driver = {
	.probe = hisi_reboot_probe,
	.driver = {
		.name = "hisi-reboot",
		.of_match_table = hisi_reboot_of_match,
	},
};
module_platform_driver(hisi_reboot_driver);
