// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Aaeon MCU Watchdog driver
 *
 * Copyright (C) 2026 Bootlin
 * Author: Jérémie Dautheribes <jeremie.dautheribes@bootlin.com>
 * Author: Thomas Perrot <thomas.perrot@bootlin.com>
 */

#include <linux/mfd/aaeon-mcu.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/watchdog.h>

#define AAEON_MCU_WDT_PING_REG		AAEON_MCU_REG(0x73, 0x00)
#define AAEON_MCU_WDT_STATUS_RUNNING	0x01

#define AAEON_MCU_WDT_TIMEOUT		240
#define AAEON_MCU_WDT_HEARTBEAT_MS	25000
/* The MCU cannot expire earlier than its fixed heartbeat. */
#define AAEON_MCU_WDT_MIN_TIMEOUT	(AAEON_MCU_WDT_HEARTBEAT_MS / 1000)

static unsigned int timeout;
module_param(timeout, uint, 0);
MODULE_PARM_DESC(timeout, "Watchdog timeout in seconds");

struct aaeon_mcu_wdt {
	struct watchdog_device wdt;
	struct regmap *regmap;
};

static int aaeon_mcu_wdt_cmd(struct aaeon_mcu_wdt *data, unsigned int reg)
{
	return regmap_write(data->regmap, reg, 0);
}

static int aaeon_mcu_wdt_start(struct watchdog_device *wdt)
{
	struct aaeon_mcu_wdt *data = watchdog_get_drvdata(wdt);

	return aaeon_mcu_wdt_cmd(data, AAEON_MCU_WDT_START_REG);
}

static int aaeon_mcu_wdt_status(struct watchdog_device *wdt, bool *enabled)
{
	struct aaeon_mcu_wdt *data = watchdog_get_drvdata(wdt);
	unsigned int rsp;
	int ret;

	ret = regmap_read(data->regmap, AAEON_MCU_WDT_STATUS_REG, &rsp);
	if (ret)
		return ret;

	*enabled = rsp == AAEON_MCU_WDT_STATUS_RUNNING;
	return 0;
}

static int aaeon_mcu_wdt_stop(struct watchdog_device *wdt)
{
	struct aaeon_mcu_wdt *data = watchdog_get_drvdata(wdt);

	return aaeon_mcu_wdt_cmd(data, AAEON_MCU_WDT_STOP_REG);
}

static int aaeon_mcu_wdt_ping(struct watchdog_device *wdt)
{
	struct aaeon_mcu_wdt *data = watchdog_get_drvdata(wdt);

	return aaeon_mcu_wdt_cmd(data, AAEON_MCU_WDT_PING_REG);
}

static const struct watchdog_info aaeon_mcu_wdt_info = {
	.identity	= "Aaeon MCU Watchdog",
	.options	= WDIOF_KEEPALIVEPING | WDIOF_MAGICCLOSE | WDIOF_SETTIMEOUT
};

static const struct watchdog_ops aaeon_mcu_wdt_ops = {
	.owner		= THIS_MODULE,
	.start		= aaeon_mcu_wdt_start,
	.stop		= aaeon_mcu_wdt_stop,
	.ping		= aaeon_mcu_wdt_ping,
};

static int aaeon_mcu_wdt_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct watchdog_device *wdt;
	struct aaeon_mcu_wdt *data;
	bool enabled;
	int ret;

	data = devm_kzalloc(dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	data->regmap = dev_get_regmap(dev->parent, NULL);
	if (!data->regmap)
		return -ENODEV;

	wdt = &data->wdt;
	wdt->parent = dev;
	wdt->info = &aaeon_mcu_wdt_info;
	wdt->ops = &aaeon_mcu_wdt_ops;
	/*
	 * The MCU firmware has a fixed hardware timeout of 25 seconds that
	 * cannot be changed. The watchdog core handles automatic pinging to
	 * support software timeouts longer than the hardware limit. The default
	 * software timeout of 240 seconds can be overridden via the DT
	 * timeout-sec property of the MCU node or the timeout module
	 * parameter.
	 */
	wdt->timeout = AAEON_MCU_WDT_TIMEOUT;
	wdt->min_timeout = AAEON_MCU_WDT_MIN_TIMEOUT;
	wdt->max_hw_heartbeat_ms = AAEON_MCU_WDT_HEARTBEAT_MS;
	watchdog_init_timeout(wdt, timeout, dev->parent);

	watchdog_set_drvdata(wdt, data);
	watchdog_set_nowayout(wdt, WATCHDOG_NOWAYOUT);
	watchdog_stop_on_reboot(wdt);
	watchdog_stop_ping_on_suspend(wdt);
	dev_set_drvdata(dev, wdt);

	ret = aaeon_mcu_wdt_status(wdt, &enabled);
	if (ret)
		return ret;

	if (enabled)
		set_bit(WDOG_HW_RUNNING, &wdt->status);

	return devm_watchdog_register_device(dev, wdt);
}

static int aaeon_mcu_wdt_suspend(struct device *dev)
{
	struct watchdog_device *wdt = dev_get_drvdata(dev);

	/*
	 * The MCU would reset a system suspended for longer than its 25 second
	 * heartbeat, so stop it here even if nowayout is set.
	 */
	if (watchdog_active(wdt) || watchdog_hw_running(wdt))
		return aaeon_mcu_wdt_stop(wdt);

	return 0;
}

static int aaeon_mcu_wdt_resume(struct device *dev)
{
	struct watchdog_device *wdt = dev_get_drvdata(dev);

	if (watchdog_active(wdt) || watchdog_hw_running(wdt))
		return aaeon_mcu_wdt_start(wdt);

	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(aaeon_mcu_wdt_pm_ops,
				aaeon_mcu_wdt_suspend, aaeon_mcu_wdt_resume);

static struct platform_driver aaeon_mcu_wdt_driver = {
	.driver		= {
		.name	= "aaeon-mcu-wdt",
		.pm	= pm_sleep_ptr(&aaeon_mcu_wdt_pm_ops),
	},
	.probe		= aaeon_mcu_wdt_probe,
};

module_platform_driver(aaeon_mcu_wdt_driver);

MODULE_ALIAS("platform:aaeon-mcu-wdt");
MODULE_DESCRIPTION("Aaeon MCU Watchdog Driver");
MODULE_AUTHOR("Jérémie Dautheribes <jeremie.dautheribes@bootlin.com>");
MODULE_LICENSE("GPL");
