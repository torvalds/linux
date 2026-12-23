/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __PMUS_H
#define __PMUS_H

#include <linux/list.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include "mutex.h"

struct perf_event_attr;
struct perf_pmu;
struct print_callbacks;

/**
 * enum perf_pmus_extended_type - Tri-state cache for extended PMU type support.
 * @PERF_PMUS_EXTENDED_TYPE_UNKNOWN: Support has not been checked yet.
 * @PERF_PMUS_EXTENDED_TYPE_SUPPORTED: Multiple core PMUs / extended type supported.
 * @PERF_PMUS_EXTENDED_TYPE_NOT_SUPPORTED: Extended type not supported.
 */
enum perf_pmus_extended_type {
	PERF_PMUS_EXTENDED_TYPE_UNKNOWN = 0,
	PERF_PMUS_EXTENDED_TYPE_SUPPORTED,
	PERF_PMUS_EXTENDED_TYPE_NOT_SUPPORTED,
};

/**
 * struct perf_pmus - Collection of core and non-core PMUs for an environment.
 *
 * PMU discovery/scanning mutates @core_pmus and @other_pmus and is not
 * concurrently mutated with active scanners (matching the previous global
 * PMU lists). @read_pmu_types is updated with acquire/release ordering so
 * perf_env__pmus() can locklessly observe whether an environment's PMU lists
 * have been populated, @num_core_pmus uses acquire/release ordering for lazy
 * caching, and @lock protects lazy probing of @extended_type.
 */
struct perf_pmus {
	/**
	 * @core_pmus: In-order list of core PMUs (e.g. "cpu", "cpu_core",
	 * "cpu_atom").
	 */
	struct list_head core_pmus;
	/**
	 * @other_pmus: In-order list of non-core PMUs (uncore, software,
	 * tracepoint, tool, hwmon, drm, etc.).
	 */
	struct list_head other_pmus;
	/**
	 * @read_pmu_types: Bitmask of enum perf_tool_pmu_type values whose PMU
	 * lists have been populated.
	 */
	_Atomic unsigned int read_pmu_types;
	/** @num_core_pmus: Cached count of entries in @core_pmus. */
	_Atomic int num_core_pmus;
	/**
	 * @extended_type: Cached result of checking whether extended PMU type
	 * encoding in perf_event_attr::config is supported.
	 */
	_Atomic enum perf_pmus_extended_type extended_type;
	/** @lock: Protects lazy initialization of @extended_type. */
	struct mutex lock;
};

/**
 * host_pmus() - Return the singleton struct perf_pmus for the live host.
 *
 * Return: Pointer to host_env()'s struct perf_pmus.
 */
struct perf_pmus *host_pmus(void);

size_t pmu_name_len_no_suffix(const char *str);
/* Exposed for testing only. */
int pmu_name_cmp(const char *lhs_pmu_name, const char *rhs_pmu_name);

/**
 * perf_pmus__init() - Initialize an empty struct perf_pmus.
 * @pmus: The PMU collection to initialize.
 */
void perf_pmus__init(struct perf_pmus *pmus);

/**
 * perf_pmus__clear() - Free all PMUs in @pmus and reset its state for reuse.
 * @pmus: The PMU collection to clear (keeping @pmus->lock intact).
 */
void perf_pmus__clear(struct perf_pmus *pmus);

/**
 * perf_pmus__exit() - Free all PMUs in @pmus and destroy its lock.
 * @pmus: The PMU collection to clean up.
 */
void perf_pmus__exit(struct perf_pmus *pmus);

/**
 * perf_pmus__find() - Find a PMU by name in @pmus.
 * @pmus: The PMU collection to search.
 * @name: Name of the PMU to look up.
 *
 * Return: Pointer to the matching struct perf_pmu, or NULL if not found.
 */
struct perf_pmu *perf_pmus__find(struct perf_pmus *pmus, const char *name);

/**
 * perf_pmus__find_by_type() - Find a PMU by its perf_event_attr type ID.
 * @pmus: The PMU collection to search.
 * @type: The PMU type identifier (e.g. PERF_TYPE_RAW or dynamic sysfs type).
 *
 * Return: Pointer to the matching struct perf_pmu, or NULL if not found.
 */
struct perf_pmu *perf_pmus__find_by_type(struct perf_pmus *pmus, unsigned int type);

/**
 * perf_pmus__find_by_attr() - Find the PMU corresponding to @attr.
 * @pmus: The PMU collection to search.
 * @attr: The perf_event_attr whose type/config identifies the PMU.
 *
 * Return: Pointer to the matching struct perf_pmu, or NULL if not found.
 */
struct perf_pmu *perf_pmus__find_by_attr(struct perf_pmus *pmus,
					 const struct perf_event_attr *attr);

/**
 * perf_pmus__scan() - Iterate over all PMUs (core then other) in @pmus.
 * @pmus: The PMU collection to scan.
 * @pmu: Previous PMU returned by perf_pmus__scan(), or NULL to start.
 *
 * Return: Next struct perf_pmu in @pmus, or NULL when iteration completes.
 */
struct perf_pmu *perf_pmus__scan(struct perf_pmus *pmus, struct perf_pmu *pmu);

/**
 * perf_pmus__scan_core() - Iterate over core PMUs in @pmus.
 * @pmus: The PMU collection to scan.
 * @pmu: Previous core PMU returned by perf_pmus__scan_core(), or NULL to start.
 *
 * Return: Next core struct perf_pmu in @pmus, or NULL when iteration completes.
 */
struct perf_pmu *perf_pmus__scan_core(struct perf_pmus *pmus, struct perf_pmu *pmu);

/**
 * perf_pmus__scan_for_event() - Iterate over candidate PMUs in @pmus for @event.
 * @pmus: The PMU collection to scan.
 * @pmu: Previous PMU returned, or NULL to start.
 * @event: Event name used to avoid lazily loading hwmon/DRM PMUs unless @event
 *         matches their naming.
 *
 * Yields all loaded PMUs without checking perf_pmu__have_event(); callers must
 * still verify whether each returned PMU provides @event.
 *
 * Return: Next candidate struct perf_pmu, or NULL when done.
 */
struct perf_pmu *perf_pmus__scan_for_event(struct perf_pmus *pmus,
					   struct perf_pmu *pmu, const char *event);

/**
 * perf_pmus__scan_matching_wildcard() - Iterate over PMUs matching @wildcard.
 * @pmus: The PMU collection to scan.
 * @pmu: Previous matching PMU returned, or NULL to start.
 * @wildcard: Wildcard/prefix pattern to match against PMU names.
 *
 * Return: Next matching struct perf_pmu, or NULL when done.
 */
struct perf_pmu *perf_pmus__scan_matching_wildcard(struct perf_pmus *pmus,
						   struct perf_pmu *pmu, const char *wildcard);

/**
 * perf_pmus__scan_for_uncore_id() - Iterate over uncore PMUs matching @compat.
 * @pmus: The PMU collection to scan.
 * @pmu: Previous matching PMU returned, or NULL to start.
 * @compat: Uncore identifier string to match.
 *
 * Return: Next matching uncore struct perf_pmu, or NULL when done.
 */
struct perf_pmu *perf_pmus__scan_for_uncore_id(struct perf_pmus *pmus,
					       struct perf_pmu *pmu, const char *compat);

/**
 * perf_pmus__pmu_for_pmu_filter() - Find PMU matching a pmu_filter string.
 * @pmus: The PMU collection to search.
 * @str: Filter string to match against PMU names.
 *
 * Return: Matching struct perf_pmu, or NULL if none matches.
 */
const struct perf_pmu *perf_pmus__pmu_for_pmu_filter(struct perf_pmus *pmus, const char *str);

/**
 * perf_pmus__print_pmu_events() - Print formatted PMU events via @print_cb.
 * @pmus: The PMU collection whose events to print.
 * @print_cb: Callbacks for printing event entries.
 * @print_state: Caller state passed to @print_cb.
 */
void perf_pmus__print_pmu_events(struct perf_pmus *pmus,
				 const struct print_callbacks *print_cb, void *print_state);

/**
 * perf_pmus__print_raw_pmu_events() - Print raw PMU event descriptors.
 * @pmus: The PMU collection whose raw events to print.
 * @print_cb: Callbacks for printing event entries.
 * @print_state: Caller state passed to @print_cb.
 */
void perf_pmus__print_raw_pmu_events(struct perf_pmus *pmus,
				     const struct print_callbacks *print_cb, void *print_state);

/**
 * perf_pmus__have_event() - Check whether @pname in @pmus has event @name.
 * @pmus: The PMU collection to search.
 * @pname: PMU name.
 * @name: Event name.
 *
 * Return: true if the PMU exists and has @name, false otherwise.
 */
bool perf_pmus__have_event(struct perf_pmus *pmus, const char *pname, const char *name);

/**
 * perf_pmus__num_core_pmus() - Return the number of core PMUs in @pmus.
 * @pmus: The PMU collection to query.
 *
 * Return: Number of core PMUs.
 */
int perf_pmus__num_core_pmus(struct perf_pmus *pmus);

/**
 * perf_pmus__supports_extended_type() - Check whether extended PMU type
 *                                       encoding is supported in @pmus.
 * @pmus: The PMU collection to query.
 *
 * Return: true if extended type encoding is supported, false otherwise.
 */
bool perf_pmus__supports_extended_type(struct perf_pmus *pmus);

/**
 * perf_pmus__host_supports_extended_type() - Check whether extended PMU type
 *                                            encoding is supported on the host.
 *
 * Return: true if extended type encoding is supported on the live host.
 */
bool perf_pmus__host_supports_extended_type(void);

/**
 * perf_pmus__add_test_pmu() - Add a sysfs-backed test PMU to @pmus.
 * @pmus: The PMU collection to add the test PMU to.
 * @test_sysfs_dirfd: Directory fd of the synthetic sysfs root.
 * @name: Name of the test PMU.
 *
 * Return: Pointer to the created struct perf_pmu, or NULL on failure.
 */
struct perf_pmu *perf_pmus__add_test_pmu(struct perf_pmus *pmus,
					 int test_sysfs_dirfd, const char *name);

/**
 * perf_pmus__add_test_hwmon_pmu() - Add a synthetic hwmon test PMU to @pmus.
 * @pmus: The PMU collection to add the test hwmon PMU to.
 * @hwmon_dir: Path to the synthetic hwmon directory.
 * @sysfs_name: Directory entry name (e.g. "hwmon0").
 * @name: Logical name of the hwmon device.
 *
 * Return: Pointer to the created struct perf_pmu, or NULL on failure.
 */
struct perf_pmu *perf_pmus__add_test_hwmon_pmu(struct perf_pmus *pmus,
					       const char *hwmon_dir,
					       const char *sysfs_name,
					       const char *name);

/**
 * perf_pmus__fake_pmu() - Return the singleton fake PMU used for metric tests.
 *
 * Return: Pointer to the fake struct perf_pmu.
 */
struct perf_pmu *perf_pmus__fake_pmu(void);
/**
 * perf_pmus__find_core_pmu() - Return the first core PMU in @pmus.
 * @pmus: The PMU collection to search.
 *
 * Return: Pointer to the first core struct perf_pmu, or NULL if none exists.
 */
struct perf_pmu *perf_pmus__find_core_pmu(struct perf_pmus *pmus);

#endif /* __PMUS_H */
