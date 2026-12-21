// SPDX-License-Identifier: GPL-2.0
#ifndef PERF_AFFINITY_H
#define PERF_AFFINITY_H 1

#include <stdbool.h>
#include <stddef.h>

struct perf_cpu_map;
struct affinity {
	unsigned long *orig_cpus;
	unsigned long *sched_cpus;
	size_t cpu_set_bits;
	bool changed;
};

void affinity__cleanup(struct affinity *a);
bool affinity__has_cpu(const struct affinity *a, int cpu);
int affinity__set(struct affinity *a, int cpu);
int affinity__setup(struct affinity *a);
void cpu_map__set_affinity(const struct perf_cpu_map *cpumap);

#endif // PERF_AFFINITY_H
