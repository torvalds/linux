// SPDX-License-Identifier: GPL-2.0
/*
 * Common time service routines for parisc machines.
 * based on arch/loongarch/kernel/time.c
 *
 * Copyright (C) 2024 Helge Deller <deller@gmx.de>
 */
#include <linux/clockchips.h>
#include <linux/cpu.h>
#include <linux/cpuhotplug.h>
#include <linux/delay.h>
#include <linux/export.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/kernel.h>
#include <linux/mutex.h>
#include <linux/percpu.h>
#include <linux/sched_clock.h>
#include <linux/smp.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>
#include <linux/rtc.h>
#include <linux/platform_device.h>
#include <asm/processor.h>
#include <asm/pdcpat.h>

static u64 cr16_clock_freq;
static unsigned long clocktick;

int time_keeper_id;	/* CPU used for timekeeping */

static DEFINE_PER_CPU(struct clock_event_device, parisc_clockevent_device);

static void parisc_event_handler(struct clock_event_device *dev)
{
}

static int parisc_timer_next_event(unsigned long delta, struct clock_event_device *evt)
{
	unsigned long new_cr16;

	new_cr16 = mfctl(16) + delta;
	mtctl(new_cr16, 16);

	return 0;
}

irqreturn_t timer_interrupt(int irq, void *data)
{
	struct clock_event_device *cd;
	int cpu = smp_processor_id();

	cd = &per_cpu(parisc_clockevent_device, cpu);

	if (clockevent_state_periodic(cd))
		parisc_timer_next_event(clocktick, cd);

	if (clockevent_state_periodic(cd) || clockevent_state_oneshot(cd))
		cd->event_handler(cd);

	return IRQ_HANDLED;
}

static int parisc_set_state_oneshot(struct clock_event_device *evt)
{
	parisc_timer_next_event(clocktick, evt);

	return 0;
}

static int parisc_set_state_periodic(struct clock_event_device *evt)
{
	parisc_timer_next_event(clocktick, evt);

	return 0;
}

static int parisc_set_state_shutdown(struct clock_event_device *evt)
{
	return 0;
}

void parisc_clockevent_init(void)
{
	unsigned int cpu = smp_processor_id();
	unsigned long min_delta = 0x600;	/* XXX */
	unsigned long max_delta = (1UL << (BITS_PER_LONG - 1));
	struct clock_event_device *cd;

	cd = &per_cpu(parisc_clockevent_device, cpu);

	cd->name = "cr16_clockevent";
	cd->features = CLOCK_EVT_FEAT_ONESHOT | CLOCK_EVT_FEAT_PERIODIC |
			CLOCK_EVT_FEAT_PERCPU;

	cd->irq = TIMER_IRQ;
	cd->rating = 320;
	cd->cpumask = cpumask_of(cpu);
	cd->set_state_oneshot = parisc_set_state_oneshot;
	cd->set_state_oneshot_stopped = parisc_set_state_shutdown;
	cd->set_state_periodic = parisc_set_state_periodic;
	cd->set_state_shutdown = parisc_set_state_shutdown;
	cd->set_next_event = parisc_timer_next_event;
	cd->event_handler = parisc_event_handler;

	clockevents_config_and_register(cd, cr16_clock_freq, min_delta, max_delta);
}

static void parisc_find_64bit_counter(void)
{
#ifdef CONFIG_64BIT
	uint64_t *pclock;
	unsigned long freq, unique;
	int ret;

	ret = pdc_pat_pd_get_platform_counter(&pclock, &freq, &unique);
	if (ret == PDC_OK)
		pr_info("64-bit counter found at %px, freq: %lu, unique: %lu\n",
			pclock, freq, unique);
	else
		pr_info("64-bit counter not found.\n");
#endif
}

unsigned long notrace profile_pc(struct pt_regs *regs)
{
	unsigned long pc = instruction_pointer(regs);

	if (regs->gr[0] & PSW_N)
		pc -= 4;

#ifdef CONFIG_SMP
	if (in_lock_functions(pc))
		pc = regs->gr[2];
#endif

	return pc;
}
EXPORT_SYMBOL(profile_pc);

#if IS_ENABLED(CONFIG_RTC_DRV_GENERIC)
static int rtc_generic_get_time(struct device *dev, struct rtc_time *tm)
{
	struct pdc_tod tod_data;

	memset(tm, 0, sizeof(*tm));
	if (pdc_tod_read(&tod_data) < 0)
		return -EOPNOTSUPP;

	/* we treat tod_sec as unsigned, so this can work until year 2106 */
	rtc_time64_to_tm(tod_data.tod_sec, tm);
	return 0;
}

static int rtc_generic_set_time(struct device *dev, struct rtc_time *tm)
{
	time64_t secs = rtc_tm_to_time64(tm);
	int ret;

	/* hppa has Y2K38 problem: pdc_tod_set() takes an u32 value! */
	ret = pdc_tod_set(secs, 0);
	if (ret != 0) {
		pr_warn("pdc_tod_set(%lld) returned error %d\n", secs, ret);
		if (ret == PDC_INVALID_ARG)
			return -EINVAL;
		return -EOPNOTSUPP;
	}

	return 0;
}

static const struct rtc_class_ops rtc_generic_ops = {
	.read_time = rtc_generic_get_time,
	.set_time = rtc_generic_set_time,
};

static int __init rtc_init(void)
{
	struct platform_device *pdev;

	pdev = platform_device_register_data(NULL, "rtc-generic", -1,
					     &rtc_generic_ops,
					     sizeof(rtc_generic_ops));

	return PTR_ERR_OR_ZERO(pdev);
}
device_initcall(rtc_init);
#endif

void read_persistent_clock64(struct timespec64 *ts)
{
	static struct pdc_tod tod_data;
	if (pdc_tod_read(&tod_data) == 0) {
		ts->tv_sec = tod_data.tod_sec;
		ts->tv_nsec = tod_data.tod_usec * 1000;
	} else {
		printk(KERN_ERR "Error reading tod clock\n");
	        ts->tv_sec = 0;
		ts->tv_nsec = 0;
	}
}

static u64 notrace read_cr16_sched_clock(void)
{
	return get_cycles();
}

#ifdef CONFIG_SMP
/*
 * Firmware does not synchronize the CPUs' cr16 counters, and writing cr16
 * sets the comparator rather than the counter. Instead, keep a per-CPU
 * offset that aligns each CPU's cr16 with a reference CPU's, and measure it
 * again periodically. Only the clocksource applies it; sched_clock() and the
 * clockevents use the raw counter.
 */
static DEFINE_PER_CPU(long, cr16_offset);

static inline long cr16_this_cpu_offset(void)
{
	return __this_cpu_read(cr16_offset);
}

#define CR16_SYNC_ROUNDS	64
#define CR16_RESYNC_INTERVAL	(60 * HZ)

/*
 * One measurement at a time, serialized by cr16_sync_mutex. The target CPU
 * asks for a timestamp by setting @go, and the reference CPU replies with
 * its adjusted cr16 in @ref_time (never 0). The target takes the reply as
 * having been read halfway through its round trip and keeps the round with
 * the shortest round trip.
 *
 * Each flag is set with a release store and polled with an acquire load, so
 * that a CPU clearing @go or @ref_time for the next round, or writing
 * its new offset before @done, is seen to do so before the flag it then sets.
 */
static struct {
	unsigned long go;
	unsigned long ref_time;
	unsigned long done;
	unsigned long rtt;
} cr16_sync ____cacheline_aligned_in_smp;

static DEFINE_MUTEX(cr16_sync_mutex);

static void cr16_sync_target(void *unused)
{
	unsigned long t0, t1, tm, rtt;
	unsigned long best_rtt = ULONG_MAX, best_mid = 0, best_tm = 0;
	int i;

	for (i = 0; i < CR16_SYNC_ROUNDS; i++) {
		t0 = get_cycles();
		/* Orders the clearing of @ref_time before the request. */
		smp_store_release(&cr16_sync.go, 1);
		/* Pairs with the release of @ref_time in cr16_sync_cpu(). */
		while (!(tm = smp_load_acquire(&cr16_sync.ref_time)))
			cpu_relax();
		/* Do not let the read of cr16 pass the load above. */
		mb();
		t1 = get_cycles();
		WRITE_ONCE(cr16_sync.ref_time, 0);

		rtt = t1 - t0;
		if (rtt < best_rtt) {
			best_rtt = rtt;
			best_mid = t0 + rtt / 2;
			best_tm = tm;
		}
	}

	cr16_sync.rtt = best_rtt;
	__this_cpu_write(cr16_offset, best_tm - best_mid);

	/* Publishes the results above; pairs with cr16_sync_cpu(). */
	smp_store_release(&cr16_sync.done, 1);
}

static void cr16_sync_wait(unsigned long *flag)
{
	/* Pairs with the release of @flag in cr16_sync_target(). */
	while (!smp_load_acquire(flag))
		cpu_relax();
}

/*
 * Align @cpu's cr16 with this CPU's. Called with cr16_sync_mutex held, CPU
 * hotplug excluded and migration disabled.
 */
static void cr16_sync_cpu(unsigned int cpu, bool verbose)
{
	long old = per_cpu(cr16_offset, cpu);
	unsigned long flags, tm;
	int i;

	cr16_sync.go = 0;
	cr16_sync.ref_time = 0;
	cr16_sync.done = 0;

	preempt_disable();
	if (smp_call_function_single(cpu, cr16_sync_target, NULL, 0)) {
		preempt_enable();
		return;
	}

	/*
	 * Wait for the first request with interrupts enabled: the target CPU
	 * may be waiting for this one to answer an IPI before it can run
	 * cr16_sync_target(). That only lengthens the first round trip.
	 */
	cr16_sync_wait(&cr16_sync.go);
	local_irq_save(flags);
	for (i = 0; i < CR16_SYNC_ROUNDS; i++) {
		if (i)
			cr16_sync_wait(&cr16_sync.go);
		WRITE_ONCE(cr16_sync.go, 0);
		/* Do not let the read of cr16 pass the load above. */
		mb();
		tm = get_cycles() + cr16_this_cpu_offset();
		/* Orders the clearing of @go before the reply. */
		smp_store_release(&cr16_sync.ref_time, tm ?: 1);
	}
	local_irq_restore(flags);

	cr16_sync_wait(&cr16_sync.done);
	preempt_enable();

	if (verbose)
		pr_info("cr16: CPU%u offset %ld cycles (reference CPU%u, round trip %lu cycles)\n",
			cpu, per_cpu(cr16_offset, cpu), smp_processor_id(),
			cr16_sync.rtt);
	else
		pr_debug("cr16: CPU%u adjusted by %ld cycles (round trip %lu cycles)\n",
			 cpu, per_cpu(cr16_offset, cpu) - old, cr16_sync.rtt);
}

/* Align every online CPU's cr16 with this one's. Caller excludes hotplug. */
static void cr16_sync_all(bool verbose)
{
	unsigned int cpu;

	mutex_lock(&cr16_sync_mutex);
	migrate_disable();
	for_each_online_cpu(cpu) {
		if (cpu != smp_processor_id())
			cr16_sync_cpu(cpu, verbose);
	}
	migrate_enable();
	mutex_unlock(&cr16_sync_mutex);
}

static void cr16_resync_fn(struct work_struct *work);
static DECLARE_DELAYED_WORK(cr16_resync_work, cr16_resync_fn);

static void cr16_resync_fn(struct work_struct *work)
{
	cpus_read_lock();
	cr16_sync_all(false);
	cpus_read_unlock();

	schedule_delayed_work(&cr16_resync_work,
			      round_jiffies_relative(CR16_RESYNC_INTERVAL));
}

static long cr16_sync_from(void *arg)
{
	unsigned int cpu = (unsigned long)arg;

	mutex_lock(&cr16_sync_mutex);
	migrate_disable();
	cr16_sync_cpu(cpu, true);
	migrate_enable();
	mutex_unlock(&cr16_sync_mutex);

	return 0;
}

/*
 * Runs on a CPU that has just come online, with hotplug excluded. Until it
 * does, that CPU's clocksource reads use the offset it had before.
 */
static int cr16_cpu_online(unsigned int cpu)
{
	unsigned int other = cpumask_any_but(cpu_online_mask, cpu);

	if (other < nr_cpu_ids)
		work_on_cpu(other, cr16_sync_from, (void *)(unsigned long)cpu);

	return 0;
}

static void __init cr16_sync_init(void)
{
	/* QEMU derives every vCPU's cr16 from the same host clock. */
	if (running_on_qemu)
		return;

	cpus_read_lock();
	cr16_sync_all(true);
	cpuhp_setup_state_nocalls_cpuslocked(CPUHP_AP_ONLINE_DYN,
					     "parisc/cr16:online",
					     cr16_cpu_online, NULL);
	cpus_read_unlock();

	schedule_delayed_work(&cr16_resync_work,
			      round_jiffies_relative(CR16_RESYNC_INTERVAL));
}
#else
static inline long cr16_this_cpu_offset(void)
{
	return 0;
}

static inline void cr16_sync_init(void)
{
}
#endif /* CONFIG_SMP */

static u64 notrace read_cr16(struct clocksource *cs)
{
	u64 now;

	preempt_disable_notrace();
	now = get_cycles() + cr16_this_cpu_offset();
	preempt_enable_notrace();

	return now;
}

static struct clocksource clocksource_cr16 = {
	.name			= "cr16",
	.rating			= 300,
	.read			= read_cr16,
	.mask			= CLOCKSOURCE_MASK(BITS_PER_LONG),
	.flags			= CLOCK_SOURCE_IS_CONTINUOUS |
				  CLOCK_SOURCE_VALID_FOR_HRES,
};

/*
 * timer interrupt and sched_clock() initialization
 */

void __init time_init(void)
{
	cr16_clock_freq = 100 * PAGE0->mem_10msec;  /* Hz */
	clocktick = cr16_clock_freq / HZ;

	/* register as sched_clock source */
	sched_clock_register(read_cr16_sched_clock, BITS_PER_LONG, cr16_clock_freq);

	parisc_clockevent_init();

	/* check for free-running 64-bit platform counter */
	parisc_find_64bit_counter();
}

/*
 * Registered once the secondary CPUs are up, so that their cr16 offsets are
 * measured first.
 */
static int __init init_cr16_clocksource(void)
{
	cr16_sync_init();

	clocksource_register_hz(&clocksource_cr16, cr16_clock_freq);

	return 0;
}
device_initcall(init_cr16_clocksource);
