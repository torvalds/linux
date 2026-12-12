// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Watchdog timer for PowerPC Book-E systems
 *
 * Author: Matthew McClintock
 * Maintainer: Kumar Gala <galak@kernel.crashing.org>
 *
 * Copyright 2005, 2008, 2010-2011 Freescale Semiconductor Inc.
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/math64.h>
#include <linux/module.h>
#include <linux/smp.h>
#include <linux/stringify.h>
#include <linux/watchdog.h>

#include <asm/reg_booke.h>
#include <asm/time.h>

/*
 * booke_wdt.booke_wdt_enabled=1 starts the watchdog at boot, and
 * booke_wdt.timeout sets the timeout in seconds. The hardware period used
 * follows the timeout. The older booke_wdt.booke_wdt_period sets the timeout
 * as the length of a watchdog period, below, and is only used without
 * booke_wdt.timeout.
 */

/*
 * The driver builds for e500 and for 44x/47x only. TCR[WRC] cannot be
 * cleared once it is set, so the watchdog can only be stopped by setting a
 * period that practically never expires. e500 has one: period 0 selects the
 * most significant time base bit. On 44x/47x period 0 is the shortest
 * period, 2^21 time base clocks, and the longest is 2^33.
 */
#ifdef	CONFIG_PPC_E500
#define WDTP(x)		((((x)&0x3)<<30)|(((x)&0x3c)<<15))
#define WDTP_MASK	(WDTP(0x3f))
#define WDT_CAN_STOP	true
#else
#define WDTP(x)		(TCR_WP(x))
#define WDTP_MASK	(TCR_WP_MASK)
#define WDT_CAN_STOP	false
#endif

static bool booke_wdt_enabled;
module_param(booke_wdt_enabled, bool, 0);
static unsigned int timeout;
module_param(timeout, uint, 0);
MODULE_PARM_DESC(timeout, "Watchdog timeout in seconds (default="
		 __stringify(CONFIG_BOOKE_WDT_DEFAULT_TIMEOUT) ")");
static int booke_wdt_period = -1;
module_param(booke_wdt_period, int, 0);
MODULE_PARM_DESC(booke_wdt_period,
		 "Watchdog timeout as the length of this watchdog period, if timeout is not set");
static bool nowayout = WATCHDOG_NOWAYOUT;
module_param(nowayout, bool, 0);
MODULE_PARM_DESC(nowayout,
		"Watchdog cannot be stopped once started (default="
				__stringify(WATCHDOG_NOWAYOUT) ")");

/* Reset type for CPUs that have none set yet */
static u32 booke_wdt_wrc = TCR_WRC(WRC_CHIP);

/*
 * A watchdog event is a 0 to 1 transition of the time base bit selected by
 * the period. The first event after a ping comes up to one period later and
 * only sets TSR[ENW], the second one sets TSR[WIS] and raises the watchdog
 * exception, and the third one resets the board. The exception thus comes
 * one to two periods after the last ping, and the reset two to three
 * periods.
 *
 * Use one period as the hardware timeout: a ping within it always comes
 * before the second event, so neither the watchdog core nor userspace
 * pinging in time raises the exception, and the board resets two to three
 * timeouts after the last ping.
 */
#ifdef CONFIG_PPC_E500

/*
 * The period is the time base bit counted from the most significant one,
 * so the event comes every 2^(64 - period) time base clocks. Period 0
 * practically never expires and is only used to stop the watchdog.
 */
#define MIN_WDT_PERIOD		1
#define MAX_WDT_PERIOD		63
#define SHORTEST_WDT_PERIOD	MAX_WDT_PERIOD
#define LONGEST_WDT_PERIOD	MIN_WDT_PERIOD

static u64 period_to_ticks(unsigned int period)
{
	return 1ULL << (64 - period);
}

#else /* CONFIG_PPC_E500 */

/*
 * TCR[WP] selects time base bit 2^(21 + 4 * WP), so the event comes every
 * 2^21, 2^25, 2^29 or 2^33 time base clocks.
 */
#define MIN_WDT_PERIOD		0
#define MAX_WDT_PERIOD		3
#define SHORTEST_WDT_PERIOD	MIN_WDT_PERIOD
#define LONGEST_WDT_PERIOD	MAX_WDT_PERIOD

static u64 period_to_ticks(unsigned int period)
{
	return 1ULL << (21 + 4 * period);
}

#endif /* !CONFIG_PPC_E500 */

/* The watchdog core works in unsigned int milliseconds */
static unsigned int period_to_ms(unsigned int period)
{
	u64 ms = mul_u64_u32_div(period_to_ticks(period), 1000, ppc_tb_freq);

	return min_t(u64, ms, UINT_MAX);
}

static unsigned int period_to_sec(unsigned int period)
{
	return period_to_ms(period) / 1000;
}

/* Shortest period with a hardware timeout of at least secs */
static unsigned int sec_to_period(unsigned int secs)
{
	unsigned int period = SHORTEST_WDT_PERIOD;

	while (period != LONGEST_WDT_PERIOD &&
	       period_to_ms(period) < secs * 1000ULL)
		period = IS_ENABLED(CONFIG_PPC_E500) ? period - 1 : period + 1;

	return period;
}

/* Longer timeouts are handled by the watchdog core */
#define MAX_HW_HEARTBEAT_MS	period_to_ms(LONGEST_WDT_PERIOD)

static void __booke_wdt_set(void *data)
{
	u32 val;
	struct watchdog_device *wdog = data;

	val = mfspr(SPRN_TCR);
	val &= ~WDTP_MASK;
	val |= WDTP(sec_to_period(wdog->timeout));

	mtspr(SPRN_TCR, val);
}

static void booke_wdt_set(void *data)
{
	on_each_cpu(__booke_wdt_set, data, 1);
}

static void __booke_wdt_ping(void *data)
{
	mtspr(SPRN_TSR, TSR_ENW|TSR_WIS);
}

static int booke_wdt_ping(struct watchdog_device *wdog)
{
	on_each_cpu(__booke_wdt_ping, NULL, 1);

	return 0;
}

static void __booke_wdt_enable(void *data)
{
	u32 val;
	struct watchdog_device *wdog = data;

	/* clear status before enabling watchdog */
	__booke_wdt_ping(NULL);
	val = mfspr(SPRN_TCR);
	val &= ~WDTP_MASK;
	val |= TCR_WIE | WDTP(sec_to_period(wdog->timeout));
	/*
	 * Keep the reset type set by the bootloader or a previous kernel,
	 * and use it on the CPUs where none is set yet.
	 */
	if (!(val & TCR_WRC_MASK))
		val |= booke_wdt_wrc;

	mtspr(SPRN_TCR, val);
}

/**
 * __booke_wdt_disable - disable the watchdog on the given CPU
 * @data: unused
 *
 * This function is called on each CPU.  It disables the watchdog on that CPU.
 *
 * Only used when WDT_CAN_STOP: setting period 0 effectively disables the
 * watchdog, as TCR[WRC] cannot be cleared.
 */
static void __booke_wdt_disable(void *data)
{
	u32 val;

	val = mfspr(SPRN_TCR);
	val &= ~(TCR_WIE | WDTP_MASK);
	mtspr(SPRN_TCR, val);

	/* clear status to make sure nothing is pending */
	__booke_wdt_ping(NULL);

}

static int booke_wdt_start(struct watchdog_device *wdog)
{
	on_each_cpu(__booke_wdt_enable, wdog, 1);
	pr_debug("watchdog enabled (timeout = %u sec)\n", wdog->timeout);

	return 0;
}

static int booke_wdt_stop(struct watchdog_device *wdog)
{
	/*
	 * Without a period that practically never expires, the disable
	 * sequence would reset the board: keep the watchdog running and let
	 * the watchdog core ping it. Ping it now, as the core's first ping
	 * only comes half a heartbeat later.
	 */
	if (!WDT_CAN_STOP) {
		booke_wdt_ping(wdog);
		set_bit(WDOG_HW_RUNNING, &wdog->status);
		return 0;
	}

	on_each_cpu(__booke_wdt_disable, NULL, 1);
	pr_debug("watchdog disabled\n");

	return 0;
}

static int booke_wdt_set_timeout(struct watchdog_device *wdt_dev,
				 unsigned int timeout)
{
	/* Report the hardware timeout if the core does not handle it */
	if (timeout * 1000ULL <= wdt_dev->max_hw_heartbeat_ms)
		timeout = period_to_sec(sec_to_period(timeout));

	wdt_dev->timeout = timeout;
	/*
	 * On e500 a stopped watchdog keeps TCR[WRC] set, so writing the
	 * period would start it again. booke_wdt_start() sets the period.
	 */
	if (watchdog_active(wdt_dev) || watchdog_hw_running(wdt_dev))
		booke_wdt_set(wdt_dev);

	return 0;
}

static struct watchdog_info booke_wdt_info __ro_after_init = {
	.options = WDIOF_SETTIMEOUT | WDIOF_KEEPALIVEPING,
	.identity = "PowerPC Book-E Watchdog",
};

static const struct watchdog_ops booke_wdt_ops = {
	.owner = THIS_MODULE,
	.start = booke_wdt_start,
	.stop = booke_wdt_stop,
	.ping = booke_wdt_ping,
	.set_timeout = booke_wdt_set_timeout,
};

static struct watchdog_device booke_wdt_dev = {
	.info = &booke_wdt_info,
	.ops = &booke_wdt_ops,
	.min_timeout = 1,
};

/*
 * TSR[WRS] reports a reset forced by the watchdog. It is only cleared by
 * software, so clear it to not report the same reset again after the next
 * reboot.
 */
static void __booke_wdt_clear_reset(void *data)
{
	bool *reset = data;

	if (mfspr(SPRN_TSR) & TSR_WRS(3)) {
		mtspr(SPRN_TSR, TSR_WRS(3));
		WRITE_ONCE(*reset, true);
	}
}

/*
 * TCR[WRC] cannot be cleared once set, so a set TCR[WRC] means the watchdog
 * was started, by the bootloader, a previous kernel or this driver before it
 * was reloaded. Where WDT_CAN_STOP, a stopped watchdog has period 0, which
 * practically never expires.
 *
 * Early boot on e500 clears TCR[WPEXT] (32-bit) or all of TCR (64-bit), so
 * a watchdog started before the kernel is left with a period of 3 or less,
 * at least 2^61 time base clocks, and no longer resets the board. Periods 1
 * to 3 practically never expire either, and the driver never sets them, so
 * on e500 the watchdog only counts as running with a nonzero TCR[WPEXT].
 *
 * Also note the reset type, so that CPUs without one get the same.
 */
static void __booke_wdt_check_running(void *data)
{
	bool *running = data;
	u32 val = mfspr(SPRN_TCR);

	if (!(val & TCR_WRC_MASK))
		return;

	WRITE_ONCE(booke_wdt_wrc, val & TCR_WRC_MASK);
	if (!WDT_CAN_STOP || (val & WDTP(0x3c)))
		WRITE_ONCE(*running, true);
}

static void __exit booke_wdt_exit(void)
{
	watchdog_unregister_device(&booke_wdt_dev);
}

static int __init booke_wdt_init(void)
{
	bool running = false;
	int ret = 0;

	pr_info("powerpc book-e watchdog driver loaded\n");
	booke_wdt_info.firmware_version = cur_cpu_spec->pvr_value;

	/*
	 * 64-bit Book3E clears TSR, and with it TSR[WRS], early during boot.
	 * TSR is per CPU, so check all of them.
	 */
	if (!IS_ENABLED(CONFIG_PPC_BOOK3E_64)) {
		bool reset = false;

		booke_wdt_info.options |= WDIOF_CARDRESET;
		on_each_cpu(__booke_wdt_clear_reset, &reset, 1);
		if (reset)
			booke_wdt_dev.bootstatus = WDIOF_CARDRESET;
	}

	/* TCR is per CPU, and a bootloader may only start it on one of them */
	on_each_cpu(__booke_wdt_check_running, &running, 1);

	booke_wdt_dev.max_hw_heartbeat_ms = MAX_HW_HEARTBEAT_MS;
	booke_wdt_dev.timeout = CONFIG_BOOKE_WDT_DEFAULT_TIMEOUT;
	if (booke_wdt_period >= MIN_WDT_PERIOD &&
	    booke_wdt_period <= MAX_WDT_PERIOD)
		booke_wdt_dev.timeout = max(period_to_sec(booke_wdt_period), 1U);
	else if (booke_wdt_period != -1)
		pr_warn("invalid booke_wdt_period %d, ignored\n",
			booke_wdt_period);
	watchdog_init_timeout(&booke_wdt_dev, timeout, NULL);
	booke_wdt_set_timeout(&booke_wdt_dev, booke_wdt_dev.timeout);
	watchdog_set_nowayout(&booke_wdt_dev, nowayout);

	/*
	 * Start a running watchdog again, to set it up the same way on all
	 * CPUs, and let the watchdog core ping it until it is opened.
	 */
	if (booke_wdt_enabled || running) {
		booke_wdt_start(&booke_wdt_dev);
		set_bit(WDOG_HW_RUNNING, &booke_wdt_dev.status);
	}

	ret = watchdog_register_device(&booke_wdt_dev);
	if (ret && test_bit(WDOG_HW_RUNNING, &booke_wdt_dev.status) &&
	    WDT_CAN_STOP)
		booke_wdt_stop(&booke_wdt_dev);

	return ret;
}

module_init(booke_wdt_init);
module_exit(booke_wdt_exit);

MODULE_ALIAS("booke_wdt");
MODULE_DESCRIPTION("PowerPC Book-E watchdog driver");
MODULE_LICENSE("GPL");
