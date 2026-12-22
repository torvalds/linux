// SPDX-License-Identifier: GPL-2.0-only
/*
 * Atheros AR71XX/AR724X/AR913X built-in hardware watchdog timer.
 *
 * Copyright (C) 2008-2011 Gabor Juhos <juhosg@openwrt.org>
 * Copyright (C) 2008 Imre Kaloz <kaloz@openwrt.org>
 *
 * This driver was based on: drivers/watchdog/ixp4xx_wdt.c
 *	Author: Deepak Saxena <dsaxena@plexity.net>
 *	Copyright 2004 (c) MontaVista, Software, Inc.
 *
 * which again was based on sa1100 driver,
 *	Copyright (C) 2000 Oleg Drokin <green@crimea.edu>
 */

#include <linux/bitops.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/io.h>
#include <linux/math64.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/stringify.h>
#include <linux/watchdog.h>

#define DRIVER_NAME	"ath79-wdt"

#define WDT_TIMEOUT	15	/* seconds */

#define WDOG_REG_CTRL		0x00
#define WDOG_REG_TIMER		0x04

#define WDOG_CTRL_LAST_RESET	BIT(31)
#define WDOG_CTRL_ACTION_MASK	3
#define WDOG_CTRL_ACTION_NONE	0	/* no action */
#define WDOG_CTRL_ACTION_GPI	1	/* general purpose interrupt */
#define WDOG_CTRL_ACTION_NMI	2	/* NMI */
#define WDOG_CTRL_ACTION_FCR	3	/* full chip reset */

static bool nowayout = WATCHDOG_NOWAYOUT;
module_param(nowayout, bool, 0);
MODULE_PARM_DESC(nowayout, "Watchdog cannot be stopped once started "
			   "(default=" __stringify(WATCHDOG_NOWAYOUT) ")");

static unsigned int timeout;
module_param(timeout, uint, 0);
MODULE_PARM_DESC(timeout, "Watchdog timeout in seconds "
			  "(default=" __stringify(WDT_TIMEOUT) "s)");

struct ath79_wdt {
	struct watchdog_device wdd;
	void __iomem *base;
	unsigned long freq;
};

static inline void ath79_wdt_wr(struct ath79_wdt *wdt, unsigned int reg,
				u32 val)
{
	iowrite32(val, wdt->base + reg);
}

static inline u32 ath79_wdt_rr(struct ath79_wdt *wdt, unsigned int reg)
{
	return ioread32(wdt->base + reg);
}

static int ath79_wdt_ping(struct watchdog_device *wdd)
{
	struct ath79_wdt *wdt = watchdog_get_drvdata(wdd);
	unsigned int ms = min(wdd->timeout * 1000, wdd->max_hw_heartbeat_ms);

	ath79_wdt_wr(wdt, WDOG_REG_TIMER, div_u64((u64)wdt->freq * ms, 1000));
	/* flush write */
	ath79_wdt_rr(wdt, WDOG_REG_TIMER);

	return 0;
}

static int ath79_wdt_start(struct watchdog_device *wdd)
{
	struct ath79_wdt *wdt = watchdog_get_drvdata(wdd);

	ath79_wdt_ping(wdd);

	/*
	 * Updating the TIMER register requires a few microseconds
	 * on the AR934x SoCs at least. Use a small delay to ensure
	 * that the TIMER register is updated within the hardware
	 * before enabling the watchdog.
	 */
	udelay(2);

	ath79_wdt_wr(wdt, WDOG_REG_CTRL, WDOG_CTRL_ACTION_FCR);
	/* flush write */
	ath79_wdt_rr(wdt, WDOG_REG_CTRL);

	return 0;
}

static int ath79_wdt_stop(struct watchdog_device *wdd)
{
	struct ath79_wdt *wdt = watchdog_get_drvdata(wdd);

	ath79_wdt_wr(wdt, WDOG_REG_CTRL, WDOG_CTRL_ACTION_NONE);
	/* flush write */
	ath79_wdt_rr(wdt, WDOG_REG_CTRL);

	return 0;
}

static const struct watchdog_info ath79_wdt_info = {
	.options		= WDIOF_SETTIMEOUT | WDIOF_KEEPALIVEPING |
				  WDIOF_MAGICCLOSE | WDIOF_CARDRESET,
	.identity		= "ATH79 watchdog",
};

static const struct watchdog_ops ath79_wdt_ops = {
	.owner		= THIS_MODULE,
	.start		= ath79_wdt_start,
	.stop		= ath79_wdt_stop,
	.ping		= ath79_wdt_ping,
};

static int ath79_wdt_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct ath79_wdt *wdt;
	struct clk *clk;
	u32 ctrl;

	wdt = devm_kzalloc_obj(dev, *wdt);
	if (!wdt)
		return -ENOMEM;

	wdt->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(wdt->base))
		return PTR_ERR(wdt->base);

	clk = devm_clk_get_enabled(dev, "wdt");
	if (IS_ERR(clk))
		return PTR_ERR(clk);

	wdt->freq = clk_get_rate(clk);
	if (!wdt->freq)
		return -EINVAL;

	wdt->wdd.info = &ath79_wdt_info;
	wdt->wdd.ops = &ath79_wdt_ops;
	wdt->wdd.parent = dev;
	wdt->wdd.min_timeout = 1;
	wdt->wdd.max_hw_heartbeat_ms = div_u64(U32_MAX * 1000ULL, wdt->freq);
	wdt->wdd.timeout = WDT_TIMEOUT;

	watchdog_set_drvdata(&wdt->wdd, wdt);
	watchdog_init_timeout(&wdt->wdd, timeout, dev);
	watchdog_set_nowayout(&wdt->wdd, nowayout);
	watchdog_stop_on_reboot(&wdt->wdd);

	ctrl = ath79_wdt_rr(wdt, WDOG_REG_CTRL);
	if (ctrl & WDOG_CTRL_LAST_RESET)
		wdt->wdd.bootstatus = WDIOF_CARDRESET;

	if ((ctrl & WDOG_CTRL_ACTION_MASK) == WDOG_CTRL_ACTION_FCR)
		set_bit(WDOG_HW_RUNNING, &wdt->wdd.status);

	return devm_watchdog_register_device(dev, &wdt->wdd);
}

static const struct of_device_id ath79_wdt_match[] = {
	{ .compatible = "qca,ar7130-wdt" },
	{},
};
MODULE_DEVICE_TABLE(of, ath79_wdt_match);

static struct platform_driver ath79_wdt_driver = {
	.probe		= ath79_wdt_probe,
	.driver		= {
		.name	= DRIVER_NAME,
		.of_match_table = ath79_wdt_match,
	},
};

module_platform_driver(ath79_wdt_driver);

MODULE_DESCRIPTION("Atheros AR71XX/AR724X/AR913X hardware watchdog driver");
MODULE_AUTHOR("Gabor Juhos <juhosg@openwrt.org");
MODULE_AUTHOR("Imre Kaloz <kaloz@openwrt.org");
MODULE_LICENSE("GPL v2");
MODULE_ALIAS("platform:" DRIVER_NAME);
