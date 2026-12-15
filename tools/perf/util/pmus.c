// SPDX-License-Identifier: GPL-2.0
#include <linux/list.h>
#include <linux/list_sort.h>
#include <linux/string.h>
#include <linux/zalloc.h>
#include <api/io_dir.h>
#include <subcmd/pager.h>
#include <sys/types.h>
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "../perf-sys.h"
#include "cloexec.h"
#include "cpumap.h"
#include "debug.h"
#include "drm_pmu.h"
#include "env.h"
#include "evsel.h"
#include "pmus.h"
#include "pmu.h"
#include "hwmon_pmu.h"
#include "tool_pmu.h"
#include "print-events.h"
#include "strbuf.h"
#include "string2.h"

/*
 * core_pmus:  A PMU belongs to core_pmus if it's name is "cpu" or it's sysfs
 *             directory contains "cpus" file. All PMUs belonging to core_pmus
 *             must have pmu->is_core=1. If there are more than one PMU in
 *             this list, perf interprets it as a heterogeneous platform.
 *             (FWIW, certain ARM platforms having heterogeneous cores uses
 *             homogeneous PMU, and thus they are treated as homogeneous
 *             platform by perf because core_pmus will have only one entry)
 * other_pmus: All other PMUs which are not part of core_pmus list. It doesn't
 *             matter whether PMU is present per SMT-thread or outside of the
 *             core in the hw. For e.g., an instance of AMD ibs_fetch// and
 *             ibs_op// PMUs is present in each hw SMT thread, however they
 *             are captured under other_pmus. PMUs belonging to other_pmus
 *             must have pmu->is_core=0 but pmu->is_uncore could be 0 or 1.
 */
enum perf_tool_pmu_type {
	PERF_TOOL_PMU_TYPE_PE_CORE,
	PERF_TOOL_PMU_TYPE_PE_OTHER,
	PERF_TOOL_PMU_TYPE_TOOL,
	PERF_TOOL_PMU_TYPE_HWMON,
	PERF_TOOL_PMU_TYPE_DRM,

#define PERF_TOOL_PMU_TYPE_PE_CORE_MASK (1 << PERF_TOOL_PMU_TYPE_PE_CORE)
#define PERF_TOOL_PMU_TYPE_PE_OTHER_MASK (1 << PERF_TOOL_PMU_TYPE_PE_OTHER)
#define PERF_TOOL_PMU_TYPE_TOOL_MASK (1 << PERF_TOOL_PMU_TYPE_TOOL)
#define PERF_TOOL_PMU_TYPE_HWMON_MASK (1 << PERF_TOOL_PMU_TYPE_HWMON)
#define PERF_TOOL_PMU_TYPE_DRM_MASK (1 << PERF_TOOL_PMU_TYPE_DRM)

#define PERF_TOOL_PMU_TYPE_ALL_MASK (PERF_TOOL_PMU_TYPE_PE_CORE_MASK |	\
					PERF_TOOL_PMU_TYPE_PE_OTHER_MASK | \
					PERF_TOOL_PMU_TYPE_TOOL_MASK |	\
					PERF_TOOL_PMU_TYPE_HWMON_MASK | \
					PERF_TOOL_PMU_TYPE_DRM_MASK)
};

static void pmu_read_sysfs(struct perf_pmus *pmus, unsigned int to_read_pmus);

size_t pmu_name_len_no_suffix(const char *str)
{
	int orig_len, len;
	bool has_hex_digits = false;
	const char *rc = strstr(str, "_rc_");

	if (strstarts(str, "nvidia_") && rc && isdigit(rc[-1])) {
		/* NVIDIA PMU with a non-ABI suffix of nvidia_..._[0-9]+_rc_[0-9]+. */
		while (isdigit(rc[-1]))
			rc--;
		if (rc[-1] == '_')
			return rc - str - 1;
	}

	orig_len = len = strlen(str);

	/* Count trailing digits. */
	while (len > 0 && isxdigit(str[len - 1])) {
		if (!isdigit(str[len - 1]))
			has_hex_digits = true;
		len--;
	}

	if (len > 0 && len != orig_len && str[len - 1] == '_') {
		/*
		 * There is a '_{num}' suffix. For decimal suffixes any length
		 * will do, for hexadecimal ensure more than 2 hex digits so
		 * that S390's cpum_cf PMU doesn't match.
		 */
		if (!has_hex_digits || (orig_len - len) > 2)
			return len - 1;
	}
	/* Use the full length. */
	return orig_len;
}

int pmu_name_cmp(const char *lhs_pmu_name, const char *rhs_pmu_name)
{
	unsigned long long lhs_num = 0, rhs_num = 0;
	size_t lhs_pmu_name_len = pmu_name_len_no_suffix(lhs_pmu_name);
	size_t rhs_pmu_name_len = pmu_name_len_no_suffix(rhs_pmu_name);
	int ret = strncmp(lhs_pmu_name, rhs_pmu_name,
			lhs_pmu_name_len < rhs_pmu_name_len ? lhs_pmu_name_len : rhs_pmu_name_len);

	if (lhs_pmu_name_len != rhs_pmu_name_len || ret != 0 || lhs_pmu_name_len == 0)
		return ret;

	if (lhs_pmu_name_len + 1 < strlen(lhs_pmu_name))
		lhs_num = strtoull(&lhs_pmu_name[lhs_pmu_name_len + 1], NULL, 16);
	if (rhs_pmu_name_len + 1 < strlen(rhs_pmu_name))
		rhs_num = strtoull(&rhs_pmu_name[rhs_pmu_name_len + 1], NULL, 16);

	if (lhs_num == rhs_num && strstarts(lhs_pmu_name, "nvidia_")) {
		/*
		 * NVIDIA PMU with a non-ABI suffix of nvidia_..._[0-9]+_rc_[0-9]+:
		 * compare the RC too.
		 */
		const char *lhs_rc = strstr(lhs_pmu_name, "_rc_");
		const char *rhs_rc = strstr(rhs_pmu_name, "_rc_");

		if (lhs_rc && rhs_rc && isdigit(lhs_rc[-1]) && isdigit(rhs_rc[-1])) {
			lhs_num = strtoull(lhs_rc + 4, NULL, 10);
			rhs_num = strtoull(rhs_rc + 4, NULL, 10);
		}
	}

	return lhs_num < rhs_num ? -1 : (lhs_num > rhs_num ? 1 : 0);
}

void perf_pmus__init(struct perf_pmus *pmus)
{
	INIT_LIST_HEAD(&pmus->core_pmus);
	INIT_LIST_HEAD(&pmus->other_pmus);
	atomic_init(&pmus->read_pmu_types, 0);
	atomic_init(&pmus->num_core_pmus, 0);
	atomic_init(&pmus->extended_type, PERF_PMUS_EXTENDED_TYPE_UNKNOWN);
	mutex_init(&pmus->lock);
}

void perf_pmus__clear(struct perf_pmus *pmus)
{
	struct perf_pmu *pmu, *tmp;

	if (!pmus->core_pmus.next || !pmus->other_pmus.next) {
		perf_pmus__init(pmus);
		return;
	}
	list_for_each_entry_safe(pmu, tmp, &pmus->core_pmus, list) {
		list_del(&pmu->list);

		perf_pmu__delete(pmu);
	}
	list_for_each_entry_safe(pmu, tmp, &pmus->other_pmus, list) {
		list_del(&pmu->list);

		perf_pmu__delete(pmu);
	}
	atomic_store_explicit(&pmus->read_pmu_types, 0, memory_order_release);
	atomic_store_explicit(&pmus->num_core_pmus, 0, memory_order_release);
	atomic_store_explicit(&pmus->extended_type, PERF_PMUS_EXTENDED_TYPE_UNKNOWN,
			      memory_order_relaxed);
}

void perf_pmus__exit(struct perf_pmus *pmus)
{
	if (!pmus->core_pmus.next || !pmus->other_pmus.next)
		return;

	perf_pmus__clear(pmus);
	mutex_destroy(&pmus->lock);
	pmus->core_pmus.next = NULL;
	pmus->core_pmus.prev = NULL;
	pmus->other_pmus.next = NULL;
	pmus->other_pmus.prev = NULL;
}

static struct perf_pmu *pmu_find(struct perf_pmus *pmus, const char *name)
{
	struct perf_pmu *pmu;

	list_for_each_entry(pmu, &pmus->core_pmus, list) {
		if (!strcmp(pmu->name, name) ||
		    (pmu->alias_name && !strcmp(pmu->alias_name, name)))
			return pmu;
	}
	list_for_each_entry(pmu, &pmus->other_pmus, list) {
		if (!strcmp(pmu->name, name) ||
		    (pmu->alias_name && !strcmp(pmu->alias_name, name)))
			return pmu;
	}

	return NULL;
}

static struct perf_pmu *__perf_pmus__find(struct perf_pmus *pmus, const char *name)
{
	struct perf_pmu *pmu;
	int dirfd;
	bool core_pmu;
	unsigned int read_types;
	unsigned int to_read_pmus = 0;

	if (!strcmp(name, "default_core"))
		return perf_pmus__find_core_pmu();
	/*
	 * Once PMU is loaded it stays in the list,
	 * so we keep us from multiple reading/parsing
	 * the pmu format definitions.
	 */
	pmu = pmu_find(pmus, name);
	if (pmu)
		return pmu;

	read_types = atomic_load_explicit(&pmus->read_pmu_types, memory_order_acquire);
	if (read_types == PERF_TOOL_PMU_TYPE_ALL_MASK)
		return NULL;

	core_pmu = is_pmu_core(name);
	if (core_pmu && (read_types & PERF_TOOL_PMU_TYPE_PE_CORE_MASK))
		return NULL;

	dirfd = perf_pmu__event_source_devices_fd();
	pmu = perf_pmu__lookup(core_pmu ? &pmus->core_pmus : &pmus->other_pmus, dirfd, name,
			       /*eager_load=*/false);
	close(dirfd);

	if (pmu) {
		pmu->pmus = pmus;
		return pmu;
	}

	/* Looking up an individual perf event PMU failed, check if a tool PMU should be read. */
	if (!strncmp(name, "hwmon_", 6))
		to_read_pmus |= PERF_TOOL_PMU_TYPE_HWMON_MASK;
	else if (!strncmp(name, "drm_", 4))
		to_read_pmus |= PERF_TOOL_PMU_TYPE_DRM_MASK;
	else if (!strcmp(name, "tool"))
		to_read_pmus |= PERF_TOOL_PMU_TYPE_TOOL_MASK;

	if (to_read_pmus) {
		pmu_read_sysfs(pmus, to_read_pmus);
		pmu = pmu_find(pmus, name);
		if (pmu)
			return pmu;
	}
	/* Read all necessary PMUs from sysfs and see if the PMU is found. */
	to_read_pmus = PERF_TOOL_PMU_TYPE_PE_CORE_MASK;
	if (!core_pmu)
		to_read_pmus |= PERF_TOOL_PMU_TYPE_PE_OTHER_MASK;
	pmu_read_sysfs(pmus, to_read_pmus);
	return pmu_find(pmus, name);
}

struct perf_pmu *perf_pmus__find(const char *name)
{
	return __perf_pmus__find(host_pmus(), name);
}

static struct perf_pmu *perf_pmu__find2(struct perf_pmus *pmus, int dirfd, const char *name)
{
	struct perf_pmu *pmu;
	bool core_pmu;
	unsigned int read_types;

	/*
	 * Once PMU is loaded it stays in the list,
	 * so we keep us from multiple reading/parsing
	 * the pmu format definitions.
	 */
	pmu = pmu_find(pmus, name);
	if (pmu)
		return pmu;

	read_types = atomic_load_explicit(&pmus->read_pmu_types, memory_order_acquire);
	if (read_types == PERF_TOOL_PMU_TYPE_ALL_MASK)
		return NULL;

	core_pmu = is_pmu_core(name);
	if (core_pmu && (read_types & PERF_TOOL_PMU_TYPE_PE_CORE_MASK))
		return NULL;

	pmu = perf_pmu__lookup(core_pmu ? &pmus->core_pmus : &pmus->other_pmus, dirfd, name,
			       /*eager_load=*/false);
	if (pmu)
		pmu->pmus = pmus;
	return pmu;
}

static int pmus_cmp(void *priv __maybe_unused,
		    const struct list_head *lhs, const struct list_head *rhs)
{
	struct perf_pmu *lhs_pmu = container_of(lhs, struct perf_pmu, list);
	struct perf_pmu *rhs_pmu = container_of(rhs, struct perf_pmu, list);

	return pmu_name_cmp(lhs_pmu->name ?: "", rhs_pmu->name ?: "");
}

/* Add all pmus in sysfs to pmu list: */
static void pmu_read_sysfs(struct perf_pmus *pmus, unsigned int to_read_types)
{
	struct perf_pmu *pmu, *tool_pmu;
	unsigned int read_types = atomic_load_explicit(&pmus->read_pmu_types, memory_order_acquire);

	if ((read_types & to_read_types) == to_read_types) {
		/* All requested PMU types have been read. */
		return;
	}

	if (to_read_types & (PERF_TOOL_PMU_TYPE_PE_CORE_MASK | PERF_TOOL_PMU_TYPE_PE_OTHER_MASK)) {
		int fd = perf_pmu__event_source_devices_fd();
		struct io_dir dir;
		struct io_dirent64 *dent;
		bool core_only = (to_read_types & PERF_TOOL_PMU_TYPE_PE_OTHER_MASK) == 0;

		if (fd < 0)
			goto skip_pe_pmus;

		io_dir__init(&dir, fd);

		while ((dent = io_dir__readdir(&dir)) != NULL) {
			if (!strcmp(dent->d_name, ".") || !strcmp(dent->d_name, ".."))
				continue;
			if (core_only && !is_pmu_core(dent->d_name))
				continue;
			/* add to core_pmus or other_pmus: */
			perf_pmu__find2(pmus, fd, dent->d_name);
		}

		close(fd);
	}
skip_pe_pmus:
	if ((to_read_types & PERF_TOOL_PMU_TYPE_PE_CORE_MASK) && list_empty(&pmus->core_pmus)) {
		pmu = perf_pmu__create_placeholder_core_pmu(&pmus->core_pmus);
		if (!pmu)
			pr_err("Failure to set up any core PMUs\n");
		else
			pmu->pmus = pmus;
	}
	list_sort(NULL, &pmus->core_pmus, pmus_cmp);

	if ((to_read_types & PERF_TOOL_PMU_TYPE_TOOL_MASK) != 0 &&
	    (read_types & PERF_TOOL_PMU_TYPE_TOOL_MASK) == 0) {
		tool_pmu = tool_pmu__new();
		if (tool_pmu) {
			tool_pmu->pmus = pmus;
			list_add_tail(&tool_pmu->list, &pmus->other_pmus);
		}
	}
	if ((to_read_types & PERF_TOOL_PMU_TYPE_HWMON_MASK) != 0 &&
	    (read_types & PERF_TOOL_PMU_TYPE_HWMON_MASK) == 0)
		perf_pmus__read_hwmon_pmus(&pmus->other_pmus);

	if ((to_read_types & PERF_TOOL_PMU_TYPE_DRM_MASK) != 0 &&
	    (read_types & PERF_TOOL_PMU_TYPE_DRM_MASK) == 0)
		perf_pmus__read_drm_pmus(&pmus->other_pmus);

	list_for_each_entry(pmu, &pmus->other_pmus, list)
		pmu->pmus = pmus;

	list_sort(NULL, &pmus->other_pmus, pmus_cmp);

	atomic_store_explicit(&pmus->read_pmu_types, read_types | to_read_types,
			      memory_order_release);
}

static struct perf_pmu *__perf_pmus__find_by_type(struct perf_pmus *pmus, unsigned int type)
{
	struct perf_pmu *pmu;

	list_for_each_entry(pmu, &pmus->core_pmus, list) {
		if (pmu->type == type)
			return pmu;
	}

	list_for_each_entry(pmu, &pmus->other_pmus, list) {
		if (pmu->type == type)
			return pmu;
	}
	return NULL;
}

static struct perf_pmu *pmu_find_by_type(struct perf_pmus *pmus, unsigned int type)
{
	unsigned int to_read_pmus;
	struct perf_pmu *pmu = __perf_pmus__find_by_type(pmus, type);

	if (pmu ||
	    atomic_load_explicit(&pmus->read_pmu_types, memory_order_acquire) ==
	    PERF_TOOL_PMU_TYPE_ALL_MASK)
		return pmu;

	if (type >= PERF_PMU_TYPE_PE_START && type <= PERF_PMU_TYPE_PE_END) {
		to_read_pmus = PERF_TOOL_PMU_TYPE_PE_CORE_MASK |
			PERF_TOOL_PMU_TYPE_PE_OTHER_MASK;
	} else if (type >= PERF_PMU_TYPE_DRM_START && type <= PERF_PMU_TYPE_DRM_END) {
		to_read_pmus = PERF_TOOL_PMU_TYPE_DRM_MASK;
	} else if (type >= PERF_PMU_TYPE_HWMON_START && type <= PERF_PMU_TYPE_HWMON_END) {
		to_read_pmus = PERF_TOOL_PMU_TYPE_HWMON_MASK;
	} else {
		to_read_pmus = PERF_TOOL_PMU_TYPE_TOOL_MASK;
	}
	pmu_read_sysfs(pmus, to_read_pmus);
	pmu = __perf_pmus__find_by_type(pmus, type);
	return pmu;
}

struct perf_pmu *perf_pmus__find_by_type(unsigned int type)
{
	return pmu_find_by_type(host_pmus(), type);
}

/*
 * pmu iterator: If pmu is NULL, we start at the begin, otherwise return the
 * next pmu. Returns NULL on end.
 */
static struct perf_pmu *pmu_scan(struct perf_pmus *pmus, struct perf_pmu *pmu)
{
	bool use_core_pmus = !pmu || pmu->is_core;

	if (!pmu) {
		pmu_read_sysfs(pmus, PERF_TOOL_PMU_TYPE_ALL_MASK);
		pmu = list_prepare_entry(pmu, &pmus->core_pmus, list);
	}
	if (use_core_pmus) {
		list_for_each_entry_continue(pmu, &pmus->core_pmus, list)
			return pmu;

		pmu = NULL;
		pmu = list_prepare_entry(pmu, &pmus->other_pmus, list);
	}
	list_for_each_entry_continue(pmu, &pmus->other_pmus, list)
		return pmu;
	return NULL;
}

struct perf_pmu *perf_pmus__scan(struct perf_pmu *pmu)
{
	return pmu_scan(host_pmus(), pmu);
}

static struct perf_pmu *pmu_scan_core(struct perf_pmus *pmus, struct perf_pmu *pmu)
{
	if (!pmu) {
		pmu_read_sysfs(pmus, PERF_TOOL_PMU_TYPE_PE_CORE_MASK);
		return list_first_entry_or_null(&pmus->core_pmus, typeof(*pmu), list);
	}
	list_for_each_entry_continue(pmu, &pmus->core_pmus, list)
		return pmu;

	return NULL;
}

struct perf_pmu *perf_pmus__scan_core(struct perf_pmu *pmu)
{
	return pmu_scan_core(host_pmus(), pmu);
}

struct perf_pmu *perf_pmus__scan_for_event(struct perf_pmus *pmus,
					   struct perf_pmu *pmu, const char *event)
{
	bool use_core_pmus = !pmu || pmu->is_core;

	if (!pmu) {
		/* Hwmon filename values that aren't used. */
		enum hwmon_type type;
		int number;
		/*
		 * Core PMUs, other sysfs PMUs and tool PMU can take all event
		 * types or aren't wother optimizing for.
		 */
		unsigned int to_read_pmus =  PERF_TOOL_PMU_TYPE_PE_CORE_MASK |
			PERF_TOOL_PMU_TYPE_PE_OTHER_MASK |
			PERF_TOOL_PMU_TYPE_TOOL_MASK;

		/* Could the event be a hwmon event? */
		if (parse_hwmon_filename(event, &type, &number, /*item=*/NULL, /*alarm=*/NULL))
			to_read_pmus |= PERF_TOOL_PMU_TYPE_HWMON_MASK;

		/* Could the event be a DRM event? */
		if (strlen(event) > 4 && strncmp("drm-", event, 4) == 0)
			to_read_pmus |= PERF_TOOL_PMU_TYPE_DRM_MASK;

		pmu_read_sysfs(pmus, to_read_pmus);
		pmu = list_prepare_entry(pmu, &pmus->core_pmus, list);
	}
	if (use_core_pmus) {
		list_for_each_entry_continue(pmu, &pmus->core_pmus, list)
			return pmu;

		pmu = NULL;
		pmu = list_prepare_entry(pmu, &pmus->other_pmus, list);
	}
	list_for_each_entry_continue(pmu, &pmus->other_pmus, list)
		return pmu;
	return NULL;
}

struct perf_pmu *perf_pmus__scan_matching_wildcard(struct perf_pmus *pmus,
						   struct perf_pmu *pmu, const char *wildcard)
{
	bool use_core_pmus = !pmu || pmu->is_core;

	if (!pmu) {
		/*
		 * Core PMUs, other sysfs PMUs and tool PMU can have any name or
		 * aren't worth optimizing for.
		 */
		unsigned int to_read_pmus =  PERF_TOOL_PMU_TYPE_PE_CORE_MASK |
			PERF_TOOL_PMU_TYPE_PE_OTHER_MASK |
			PERF_TOOL_PMU_TYPE_TOOL_MASK;

		/*
		 * Hwmon PMUs have an alias from a sysfs name like hwmon0,
		 * hwmon1, etc. or have a name of hwmon_<name>. They therefore
		 * can only have a wildcard match if the wildcard begins with
		 * "hwmon". Similarly drm PMUs must start "drm_", avoid reading
		 * such events unless the PMU could match.
		 */
		if (strisglob(wildcard)) {
			to_read_pmus |= PERF_TOOL_PMU_TYPE_HWMON_MASK |
				PERF_TOOL_PMU_TYPE_DRM_MASK;
		} else if (strlen(wildcard) >= 4 && strncmp("drm_", wildcard, 4) == 0) {
			to_read_pmus |= PERF_TOOL_PMU_TYPE_DRM_MASK;
		} else if (strlen(wildcard) >= 5 && strncmp("hwmon", wildcard, 5) == 0) {
			to_read_pmus |= PERF_TOOL_PMU_TYPE_HWMON_MASK;
		}

		pmu_read_sysfs(pmus, to_read_pmus);
		pmu = list_prepare_entry(pmu, &pmus->core_pmus, list);
	}
	if (use_core_pmus) {
		list_for_each_entry_continue(pmu, &pmus->core_pmus, list) {
			if (perf_pmu__wildcard_match(pmu, wildcard))
				return pmu;
		}
		pmu = NULL;
		pmu = list_prepare_entry(pmu, &pmus->other_pmus, list);
	}
	list_for_each_entry_continue(pmu, &pmus->other_pmus, list) {
		if (perf_pmu__wildcard_match(pmu, wildcard))
			return pmu;
	}
	return NULL;
}

static struct perf_pmu *pmu_scan_skip_duplicates(struct perf_pmus *pmus, struct perf_pmu *pmu)
{
	bool use_core_pmus = !pmu || pmu->is_core;
	int last_pmu_name_len = 0;
	const char *last_pmu_name = (pmu && pmu->name) ? pmu->name : "";

	if (!pmu) {
		pmu_read_sysfs(pmus, PERF_TOOL_PMU_TYPE_ALL_MASK);
		pmu = list_prepare_entry(pmu, &pmus->core_pmus, list);
	} else
		last_pmu_name_len = pmu_name_len_no_suffix(pmu->name ?: "");

	if (use_core_pmus) {
		/*
		 * Core PMUs, such as armv8_cortex_a53 and armv8_cortex_a57,
		 * may differ only by a suffix but have different events, so
		 * they are never duplicates.
		 */
		list_for_each_entry_continue(pmu, &pmus->core_pmus, list)
			return pmu;

		pmu = NULL;
		pmu = list_prepare_entry(pmu, &pmus->other_pmus, list);
	}
	list_for_each_entry_continue(pmu, &pmus->other_pmus, list) {
		int pmu_name_len = pmu_name_len_no_suffix(pmu->name ?: "");

		if (last_pmu_name_len == pmu_name_len &&
		    !strncmp(last_pmu_name, pmu->name ?: "", pmu_name_len))
			continue;

		return pmu;
	}
	return NULL;
}

struct perf_pmu *perf_pmus__scan_for_uncore_id(struct perf_pmus *pmus,
					       struct perf_pmu *pmu, const char *compat)
{
	if (!pmu) {
		/* Only uncore PMUs can have identifiers. */
		unsigned int to_read_pmus = PERF_TOOL_PMU_TYPE_PE_OTHER_MASK;

		pmu_read_sysfs(pmus, to_read_pmus);
		pmu = list_prepare_entry(pmu, &pmus->other_pmus, list);
	}
	list_for_each_entry_continue(pmu, &pmus->other_pmus, list) {
		if (pmu->id && pmu_uncore_identifier_match(compat, pmu->id))
			return pmu;
	}
	return NULL;
}

const struct perf_pmu *perf_pmus__pmu_for_pmu_filter(struct perf_pmus *pmus, const char *str)
{
	struct perf_pmu *pmu = NULL;

	while ((pmu = pmu_scan(pmus, pmu)) != NULL) {
		if (!strcmp(pmu->name, str))
			return pmu;
		/* Ignore "uncore_" prefix. */
		if (!strncmp(pmu->name, "uncore_", 7)) {
			if (!strcmp(pmu->name + 7, str))
				return pmu;
		}
		/* Ignore "cpu_" prefix on Intel hybrid PMUs. */
		if (!strncmp(pmu->name, "cpu_", 4)) {
			if (!strcmp(pmu->name + 4, str))
				return pmu;
		}
	}
	return NULL;
}

/** Struct for ordering events as output in perf list. */
struct sevent {
	/** PMU for event. */
	const struct perf_pmu *pmu;
	const char *name;
	const char* alias;
	const char *scale_unit;
	const char *desc;
	const char *long_desc;
	const char *encoding_desc;
	const char *topic;
	const char *pmu_name;
	const char *event_type_desc;
	bool deprecated;
};

static int cmp_sevent(const void *a, const void *b)
{
	const struct sevent *as = a;
	const struct sevent *bs = b;
	bool a_iscpu, b_iscpu;
	int ret;

	/* Put extra events last. */
	if (!!as->desc != !!bs->desc)
		return !!as->desc - !!bs->desc;

	/* Order by topics. */
	ret = strcmp(as->topic ?: "", bs->topic ?: "");
	if (ret)
		return ret;

	/* Order CPU core events to be first */
	a_iscpu = as->pmu ? as->pmu->is_core : true;
	b_iscpu = bs->pmu ? bs->pmu->is_core : true;
	if (a_iscpu != b_iscpu)
		return a_iscpu ? -1 : 1;

	/* Order by PMU name. */
	if (as->pmu != bs->pmu) {
		ret = strcmp(as->pmu_name ?: "", bs->pmu_name ?: "");
		if (ret)
			return ret;
	}

	/* Order by event name. */
	return strcmp(as->name ?: "", bs->name ?: "");
}

static bool pmu_alias_is_duplicate(struct sevent *a, struct sevent *b)
{
	/* Different names -> never duplicates */
	if (strcmp(a->name ?: "//", b->name ?: "//"))
		return false;

	/* Don't remove duplicates for different PMUs */
	return strcmp(a->pmu_name ?: "", b->pmu_name ?: "") == 0;
}

struct events_callback_state {
	struct sevent *aliases;
	size_t aliases_len;
	size_t index;
};

static int perf_pmus__print_pmu_events__callback(void *vstate,
						struct pmu_event_info *info)
{
	struct events_callback_state *state = vstate;
	struct sevent *s;

	if (state->index >= state->aliases_len) {
		size_t new_len = max_t(size_t, 16, state->aliases_len * 2);
		struct sevent *new_aliases;

		new_aliases = realloc(state->aliases, new_len * sizeof(struct sevent));
		if (!new_aliases) {
			pr_err("Unexpected event %s/%s/\n", info->pmu->name, info->name);
			return 1;
		}
		memset(&new_aliases[state->aliases_len], 0,
		       (new_len - state->aliases_len) * sizeof(struct sevent));
		state->aliases = new_aliases;
		state->aliases_len = new_len;
	}
	assert(info->pmu != NULL || info->name != NULL);
	s = &state->aliases[state->index];
	s->pmu = info->pmu;
#define COPY_STR(str) s->str = info->str ? strdup(info->str) : NULL
	COPY_STR(name);
	COPY_STR(alias);
	COPY_STR(scale_unit);
	COPY_STR(desc);
	COPY_STR(long_desc);
	COPY_STR(encoding_desc);
	COPY_STR(topic);
	COPY_STR(pmu_name);
	COPY_STR(event_type_desc);
#undef COPY_STR
	s->deprecated = info->deprecated;
	state->index++;
	return 0;
}

void perf_pmus__print_pmu_events(struct perf_pmus *pmus,
				 const struct print_callbacks *print_cb, void *print_state)
{
	struct perf_pmu *pmu;
	int printed = 0;
	int len;
	struct sevent *aliases;
	struct events_callback_state state;
	bool skip_duplicate_pmus = print_cb->skip_duplicate_pmus(print_state);
	struct perf_pmu *(*scan_fn)(struct perf_pmus *p, struct perf_pmu *cur);

	if (skip_duplicate_pmus)
		scan_fn = pmu_scan_skip_duplicates;
	else
		scan_fn = pmu_scan;

	pmu = NULL;
	len = 0;
	while ((pmu = scan_fn(pmus, pmu)) != NULL)
		len += perf_pmu__num_events(pmu);

	aliases = calloc(len, sizeof(struct sevent));
	if (!aliases) {
		pr_err("FATAL: not enough memory to print PMU events\n");
		return;
	}
	pmu = NULL;
	state = (struct events_callback_state) {
		.aliases = aliases,
		.aliases_len = len,
		.index = 0,
	};
	while ((pmu = scan_fn(pmus, pmu)) != NULL) {
		perf_pmu__for_each_event(pmu, skip_duplicate_pmus, &state,
					 perf_pmus__print_pmu_events__callback);
	}
	aliases = state.aliases;
	len = state.index;
	qsort(aliases, len, sizeof(struct sevent), cmp_sevent);
	for (int j = 0; j < len; j++) {
		/* Skip duplicates */
		if (j < len - 1 && pmu_alias_is_duplicate(&aliases[j], &aliases[j + 1]))
			goto free;

		print_cb->print_event(print_state,
				aliases[j].topic,
				aliases[j].pmu_name,
				aliases[j].pmu->type,
				aliases[j].name,
				aliases[j].alias,
				aliases[j].scale_unit,
				aliases[j].deprecated,
				aliases[j].event_type_desc,
				aliases[j].desc,
				aliases[j].long_desc,
				aliases[j].encoding_desc);
free:
		zfree(&aliases[j].name);
		zfree(&aliases[j].alias);
		zfree(&aliases[j].scale_unit);
		zfree(&aliases[j].desc);
		zfree(&aliases[j].long_desc);
		zfree(&aliases[j].encoding_desc);
		zfree(&aliases[j].topic);
		zfree(&aliases[j].pmu_name);
		zfree(&aliases[j].event_type_desc);
	}
	if (printed && pager_in_use())
		printf("\n");

	zfree(&aliases);
}

struct build_format_string_args {
	struct strbuf short_string;
	struct strbuf long_string;
	int num_formats;
};

static int build_format_string(void *state, const char *name, int config,
			       const unsigned long *bits)
{
	struct build_format_string_args *args = state;
	unsigned int num_bits;
	int ret1, ret2 = 0;

	(void)config;
	args->num_formats++;
	if (args->num_formats > 1) {
		strbuf_addch(&args->long_string, ',');
		if (args->num_formats < 4)
			strbuf_addch(&args->short_string, ',');
	}
	num_bits = bits ? bitmap_weight(bits, PERF_PMU_FORMAT_BITS) : 0;
	if (num_bits <= 1) {
		ret1 = strbuf_addf(&args->long_string, "%s", name);
		if (args->num_formats < 4)
			ret2 = strbuf_addf(&args->short_string, "%s", name);
	} else if (num_bits > 8) {
		ret1 = strbuf_addf(&args->long_string, "%s=0..0x%llx", name,
				   ULLONG_MAX >> (64 - num_bits));
		if (args->num_formats < 4) {
			ret2 = strbuf_addf(&args->short_string, "%s=0..0x%llx", name,
					   ULLONG_MAX >> (64 - num_bits));
		}
	} else {
		ret1 = strbuf_addf(&args->long_string, "%s=0..%llu", name,
				  ULLONG_MAX >> (64 - num_bits));
		if (args->num_formats < 4) {
			ret2 = strbuf_addf(&args->short_string, "%s=0..%llu", name,
					   ULLONG_MAX >> (64 - num_bits));
		}
	}
	return ret1 < 0 ? ret1 : (ret2 < 0 ? ret2 : 0);
}

void perf_pmus__print_raw_pmu_events(struct perf_pmus *pmus,
				     const struct print_callbacks *print_cb, void *print_state)
{
	bool skip_duplicate_pmus = print_cb->skip_duplicate_pmus(print_state);
	struct perf_pmu *(*scan_fn)(struct perf_pmus *p, struct perf_pmu *cur);
	struct perf_pmu *pmu = NULL;

	if (skip_duplicate_pmus)
		scan_fn = pmu_scan_skip_duplicates;
	else
		scan_fn = pmu_scan;

	while ((pmu = scan_fn(pmus, pmu)) != NULL) {
		struct build_format_string_args format_args = {
			.short_string = STRBUF_INIT,
			.long_string = STRBUF_INIT,
			.num_formats = 0,
		};
		/* Core PMUs aren't duplicates so keep their suffix. */
		int len = pmu->is_core ? (int)strlen(pmu->name)
				       : (int)pmu_name_len_no_suffix(pmu->name);
		const char *desc = "(see 'man perf-list' or 'man perf-record' on how to encode it)";

		if (!pmu->is_core)
			desc = NULL;

		strbuf_addf(&format_args.short_string, "%.*s/", len, pmu->name);
		strbuf_addf(&format_args.long_string, "%.*s/", len, pmu->name);
		perf_pmu__for_each_format(pmu, &format_args, build_format_string);

		if (format_args.num_formats > 3)
			strbuf_addf(&format_args.short_string, ",.../modifier");
		else
			strbuf_addf(&format_args.short_string, "/modifier");

		strbuf_addf(&format_args.long_string, "/modifier");
		print_cb->print_event(print_state,
				/*topic=*/NULL,
				/*pmu_name=*/NULL,
				pmu->type,
				format_args.short_string.buf,
				/*event_alias=*/NULL,
				/*scale_unit=*/NULL,
				/*deprecated=*/false,
				"Raw event descriptor",
				desc,
				/*long_desc=*/NULL,
				format_args.long_string.buf);

		strbuf_release(&format_args.short_string);
		strbuf_release(&format_args.long_string);
	}
}

bool perf_pmus__have_event(struct perf_pmus *pmus, const char *pname, const char *name)
{
	struct perf_pmu *pmu = __perf_pmus__find(pmus, pname);

	return pmu && perf_pmu__have_event(pmu, name);
}

int perf_pmus__num_core_pmus(struct perf_pmus *pmus)
{
	int num = atomic_load_explicit(&pmus->num_core_pmus, memory_order_acquire);

	if (!num) {
		struct perf_pmu *pmu = NULL;

		while ((pmu = pmu_scan_core(pmus, pmu)) != NULL)
			num++;
		atomic_store_explicit(&pmus->num_core_pmus, num, memory_order_release);
	}
	return num;
}

/*
 * Probe extended PMU type support directly via sys_perf_event_open() rather
 * than is_event_supported()/evsel__open() so missing-feature detection cannot
 * re-enter perf_pmus__find_by_attr() -> perf_pmus__supports_extended_type()
 * while pmus->lock is held.
 */
static bool pmu_supports_extended_type(const struct perf_pmu *pmu)
{
	struct perf_event_attr attr = {
		.size = sizeof(attr),
		.type = PERF_TYPE_HARDWARE,
		.config = PERF_COUNT_HW_CPU_CYCLES |
			  ((__u64)pmu->type << PERF_PMU_TYPE_SHIFT),
		.disabled = 1,
	};
	unsigned long flags = perf_event_open_cloexec_flag();
	int fd;

	fd = sys_perf_event_open(&attr, /*pid=*/0, /*cpu=*/-1, /*group_fd=*/-1, flags);
	if (fd < 0) {
		attr.exclude_kernel = 1;
		fd = sys_perf_event_open(&attr, /*pid=*/0, /*cpu=*/-1, /*group_fd=*/-1, flags);
	}
	if (fd < 0) {
		attr.exclude_guest = 1;
		fd = sys_perf_event_open(&attr, /*pid=*/0, /*cpu=*/-1, /*group_fd=*/-1, flags);
	}
	if (fd < 0)
		return false;

	close(fd);
	return true;
}

static bool __perf_pmus__supports_extended_type(struct perf_pmus *pmus)
{
	struct perf_pmu *pmu = NULL;

	if (perf_pmus__num_core_pmus(pmus) <= 1)
		return false;

	while ((pmu = pmu_scan_core(pmus, pmu)) != NULL) {
		if (!pmu->from_env && !pmu_supports_extended_type(pmu))
			return false;
	}

	return true;
}

bool perf_pmus__supports_extended_type(struct perf_pmus *pmus)
{
	enum perf_pmus_extended_type extended_type =
		atomic_load_explicit(&pmus->extended_type, memory_order_acquire);

	if (extended_type == PERF_PMUS_EXTENDED_TYPE_UNKNOWN) {
		mutex_lock(&pmus->lock);
		extended_type = atomic_load_explicit(&pmus->extended_type, memory_order_relaxed);
		if (extended_type == PERF_PMUS_EXTENDED_TYPE_UNKNOWN) {
			extended_type = __perf_pmus__supports_extended_type(pmus)
				? PERF_PMUS_EXTENDED_TYPE_SUPPORTED
				: PERF_PMUS_EXTENDED_TYPE_NOT_SUPPORTED;
			atomic_store_explicit(&pmus->extended_type, extended_type,
					      memory_order_release);
		}
		mutex_unlock(&pmus->lock);
	}

	return extended_type == PERF_PMUS_EXTENDED_TYPE_SUPPORTED;
}

bool perf_pmus__host_supports_extended_type(void)
{
	return perf_pmus__supports_extended_type(host_pmus());
}

struct perf_pmu *perf_pmus__find_by_attr(struct perf_pmus *pmus,
					 const struct perf_event_attr *attr)
{
	struct perf_pmu *pmu = pmu_find_by_type(pmus, attr->type);
	u32 type = attr->type;
	bool legacy_core_type = type == PERF_TYPE_HARDWARE || type == PERF_TYPE_HW_CACHE;

	if (!pmu && legacy_core_type && perf_pmus__supports_extended_type(pmus)) {
		type = attr->config >> PERF_PMU_TYPE_SHIFT;

		pmu = pmu_find_by_type(pmus, type);
	}
	if (!pmu && (legacy_core_type || type == PERF_TYPE_RAW)) {
		/*
		 * For legacy events, if there was no extended type info then
		 * assume the PMU is the first core PMU.
		 *
		 * On architectures like ARM there is no sysfs PMU with type
		 * PERF_TYPE_RAW, assume the RAW events are going to be handled
		 * by the first core PMU.
		 */
		pmu = pmu_scan_core(pmus, NULL);
	}
	return pmu;
}

struct perf_pmu *evsel__find_pmu(const struct evsel *evsel)
{
	struct perf_pmu *pmu = evsel->pmu;

	if (pmu)
		return pmu;

	pmu = perf_pmus__find_by_attr(perf_env__pmus(evsel__env((struct evsel *)evsel)),
				      &evsel->core.attr);
	((struct evsel *)evsel)->pmu = pmu;
	return pmu;
}

struct perf_pmu *perf_pmus__find_core_pmu(void)
{
	return perf_pmus__scan_core(NULL);
}

struct perf_pmu *perf_pmus__add_test_pmu(struct perf_pmus *pmus,
					 int test_sysfs_dirfd, const char *name)
{
	struct perf_pmu *pmu;

	if (!pmus->core_pmus.next || !pmus->other_pmus.next)
		perf_pmus__init(pmus);
	/*
	 * Some PMU functions read from the sysfs mount point, so care is
	 * needed, hence passing the eager_load flag to load things like the
	 * format files.
	 */
	pmu = perf_pmu__lookup(&pmus->other_pmus, test_sysfs_dirfd, name, /*eager_load=*/true);
	if (pmu)
		pmu->pmus = pmus;
	return pmu;
}

struct perf_pmu *perf_pmus__add_test_hwmon_pmu(struct perf_pmus *pmus,
					       const char *hwmon_dir,
					       const char *sysfs_name,
					       const char *name)
{
	struct perf_pmu *pmu;

	if (!pmus->core_pmus.next || !pmus->other_pmus.next)
		perf_pmus__init(pmus);
	pmu = hwmon_pmu__new(&pmus->other_pmus, hwmon_dir, sysfs_name, name);
	if (pmu)
		pmu->pmus = pmus;
	return pmu;
}

struct perf_pmu *perf_pmus__fake_pmu(void)
{
	static struct perf_pmu fake = {
		.name = "fake",
		.type = PERF_PMU_TYPE_FAKE,
		.format = LIST_HEAD_INIT(fake.format),
	};

	return &fake;
}
