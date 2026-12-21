// SPDX-License-Identifier: GPL-2.0
/* Manage affinity to optimize IPIs inside the kernel perf API. */
#define _GNU_SOURCE 1
#include <errno.h>
#include <sched.h>
#include <stdlib.h>
#include <linux/bitmap.h>
#include <linux/zalloc.h>
#include <perf/cpumap.h>
#include "perf.h"
#include "cpumap.h"
#include "affinity.h"

static size_t get_cpu_set_bits(void)
{
	int max_cpu = cpu__max_cpu().cpu;
	size_t bits = max_cpu > 0 ? (size_t)max_cpu : 0;

	/*
	 * sched_getaffinity doesn't like masks smaller than the kernel.
	 * Start at >= 4096 bits, aligned to BITS_PER_LONG so bitmap_zalloc()
	 * matches the exact byte size passed to sched_{get,set}affinity().
	 */
	if (bits < 4096)
		bits = 4096;
	return BITS_TO_LONGS(bits) * BITS_PER_LONG;
}

int affinity__setup(struct affinity *a)
{
	size_t bits = get_cpu_set_bits();

	*a = (struct affinity){};
	for (;;) {
		unsigned long *orig = bitmap_zalloc(bits);
		int err;

		if (!orig)
			return -1;
		if (sched_getaffinity(0, bits / 8, (cpu_set_t *)orig) == 0) {
			a->orig_cpus = orig;
			break;
		}
		err = errno;
		zfree(&orig);
		if (err != EINVAL || bits >= (1U << 20))
			return -1;
		bits <<= 1;
	}

	a->sched_cpus = bitmap_zalloc(bits);
	if (!a->sched_cpus) {
		zfree(&a->orig_cpus);
		return -1;
	}
	a->cpu_set_bits = bits;
	return 0;
}

bool affinity__has_cpu(const struct affinity *a, int cpu)
{
	return a && a->orig_cpus && cpu >= 0 &&
	       (size_t)cpu < a->cpu_set_bits && test_bit(cpu, a->orig_cpus);
}

/*
 * perf_event_open does an IPI internally to the target CPU.
 * It is more efficient to change perf's affinity to the target
 * CPU and then set up all events on that CPU, so we amortize
 * CPU communication.
 */
int affinity__set(struct affinity *a, int cpu)
{
	int err;

	/*
	 * Return:
	 * - if cpu is < 0 (e.g. -1)
	 * - restrict out of bound access to sched_cpus
	 */
	if (!a || !a->sched_cpus || cpu < 0 || (size_t)cpu >= a->cpu_set_bits)
		return -1;

	__set_bit(cpu, a->sched_cpus);
	/*
	 * Callers such as evlist ignore errors because affinity is just an
	 * optimization (for example with isolated CPUs or cpusets, where IPIs
	 * inside the kernel's perf API still work), while tests may check the
	 * return value.
	 */
	err = sched_setaffinity(0, a->cpu_set_bits / 8, (cpu_set_t *)a->sched_cpus);
	__clear_bit(cpu, a->sched_cpus);
	if (err)
		return -1;

	a->changed = true;
	return 0;
}

static void __affinity__cleanup(struct affinity *a)
{
	if (a->changed && a->orig_cpus)
		sched_setaffinity(0, a->cpu_set_bits / 8, (cpu_set_t *)a->orig_cpus);
	zfree(&a->sched_cpus);
	zfree(&a->orig_cpus);
	a->cpu_set_bits = 0;
	a->changed = false;
}

void affinity__cleanup(struct affinity *a)
{
	if (a != NULL)
		__affinity__cleanup(a);
}

void cpu_map__set_affinity(const struct perf_cpu_map *cpumap)
{
	size_t bits = get_cpu_set_bits();
	unsigned long *cpuset;
	struct perf_cpu cpu;
	unsigned int idx;

	perf_cpu_map__for_each_cpu_skip_any(cpu, idx, cpumap) {
		if (cpu.cpu >= 0 && (size_t)cpu.cpu >= bits)
			bits = BITS_TO_LONGS((size_t)cpu.cpu + 1) * BITS_PER_LONG;
	}

	cpuset = bitmap_zalloc(bits);
	if (!cpuset)
		return;

	perf_cpu_map__for_each_cpu_skip_any(cpu, idx, cpumap) {
		if (cpu.cpu >= 0)
			__set_bit(cpu.cpu, cpuset);
	}

	sched_setaffinity(0, bits / 8, (cpu_set_t *)cpuset);
	zfree(&cpuset);
}
