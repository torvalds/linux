// SPDX-License-Identifier: GPL-2.0
/*
 * Verify that the BPF verifier rejects rq-lock-sensitive and dump kfuncs from
 * ops.sub_caps_updated(), while still allowing sub-scheduler cap propagation
 * and context-free kfuncs there (and scx_bpf_cidperf_set() from
 * ops.sub_ecaps_updated()).
 *
 * Copyright (c) 2026 Google LLC.
 */
#include <bpf/bpf.h>
#include <errno.h>
#include <scx/common.h>
#include "scx_test.h"

/* opaque to userspace, must match the size in sub_caps_kfunc.bpf.c */
#define MAX_CIDS	1024
struct sub_caps_kfunc_cmask {
	__u64 words[(MAX_CIDS + 63) / 64 + 1 + 2];
};

#include "sub_caps_kfunc.bpf.skel.h"
#include "sub_caps_kfunc_fail.bpf.skel.h"

struct fail_case {
	const char *name;
	size_t map_off;
	size_t prog_off;
};

#define FAIL_CASE(id) {							\
	.name = #id,							\
	.map_off = offsetof(struct sub_caps_kfunc_fail, maps.id##_ops),	\
	.prog_off = offsetof(struct sub_caps_kfunc_fail, progs.id##_cb), \
}

static const struct fail_case fail_cases[] = {
	FAIL_CASE(fail_cidperf),
	FAIL_CASE(fail_locked_rq),
	FAIL_CASE(fail_dsq_nr_queued),
	FAIL_CASE(fail_dsq_reenq),
	FAIL_CASE(fail_reenq_local),
	FAIL_CASE(fail_dsq_iter),
	FAIL_CASE(fail_dump),
	{},
};

static struct bpf_map *case_map(struct sub_caps_kfunc_fail *skel, size_t off)
{
	return *(struct bpf_map **)((char *)skel + off);
}

static struct bpf_program *case_prog(struct sub_caps_kfunc_fail *skel, size_t off)
{
	return *(struct bpf_program **)((char *)skel + off);
}

static enum scx_test_status run(void *ctx)
{
	struct sub_caps_kfunc *skel;
	int err, i, j;

	if (!__COMPAT_struct_has_field("sched_ext_ops_cid", "sub_caps_updated") ||
	    !__COMPAT_has_ksym("scx_bpf_sub_grant"))
		return SCX_TEST_SKIP;

	skel = sub_caps_kfunc__open();
	SCX_FAIL_IF(!skel, "Failed to open sub_caps_kfunc");
	SCX_ENUM_INIT(skel);
	err = sub_caps_kfunc__load(skel);
	sub_caps_kfunc__destroy(skel);
	SCX_FAIL_IF(err, "Failed to load sub_caps_kfunc (%d)", err);

	for (i = 0; fail_cases[i].name; i++) {
		struct sub_caps_kfunc_fail *fail_skel;

		fail_skel = sub_caps_kfunc_fail__open();
		SCX_FAIL_IF(!fail_skel, "Failed to open %s", fail_cases[i].name);
		SCX_ENUM_INIT(fail_skel);

		for (j = 0; fail_cases[j].name; j++) {
			if (j == i)
				continue;
			bpf_map__set_autocreate(case_map(fail_skel, fail_cases[j].map_off),
						false);
			bpf_program__set_autoload(case_prog(fail_skel, fail_cases[j].prog_off),
						  false);
		}

		err = sub_caps_kfunc_fail__load(fail_skel);
		sub_caps_kfunc_fail__destroy(fail_skel);
		SCX_FAIL_IF(!err, "%s loaded when it should have been rejected",
			    fail_cases[i].name);
		SCX_FAIL_IF(err != -EACCES,
			    "Expected -EACCES loading %s, got %d",
			    fail_cases[i].name, err);
	}

	return SCX_TEST_PASS;
}

struct scx_test sub_caps_kfunc = {
	.name = "sub_caps_kfunc",
	.description = "Verify verifier kfunc restrictions on ops.sub_caps_updated()",
	.run = run,
};

REGISTER_SCX_TEST(&sub_caps_kfunc)
