// SPDX-License-Identifier: GPL-2.0
/*
 * A cid-form scheduler that calls allowed kfuncs from ops.sub_caps_updated()
 * and calls scx_bpf_cidperf_set() from ops.sub_ecaps_updated().
 *
 * Copyright (c) 2026 Google LLC.
 */

#include <scx/common.bpf.h>

#define SHARED_DSQ	0
#define MAX_CIDS	1024

char _license[] SEC("license") = "GPL";

struct {
	__uint(type, BPF_MAP_TYPE_ARENA);
	__uint(map_flags, BPF_F_MMAPABLE);
	__uint(max_entries, 1 << 4);
} arena SEC(".maps");

struct sub_caps_kfunc_cmask {
	union {
		struct scx_cmask mask;
		u64 words[CMASK_NR_WORDS(MAX_CIDS) + 2];
	};
};

struct sub_caps_kfunc_cmask __arena_global caps_mask;

void BPF_STRUCT_OPS(sub_caps_kfunc_sub_caps_updated, const struct scx_cmask *cmask, u64 caps)
{
	struct task_struct *p;

	/* @cmask is an arena pointer, associate the arena */
	asm volatile("" :: "r"(&arena));

	if (scx_bpf_nr_cids() > MAX_CIDS) {
		scx_bpf_error("too many cids");
		return;
	}

	scx_bpf_sub_caps(0, SCX_CAP_ENQ, &caps_mask.mask);
	scx_bpf_sub_grant(0, SCX_CAP_ENQ, &caps_mask.mask, NULL);
	scx_bpf_sub_revoke(0, SCX_CAP_ENQ, &caps_mask.mask);
	scx_bpf_sub_kill(0, "sub_caps_kfunc");
	scx_bpf_kick_cid(0, 0);

	bpf_rcu_read_lock();
	p = scx_bpf_dsq_peek(SHARED_DSQ);
	if (p)
		scx_bpf_task_set_slice(p, SCX_SLICE_DFL);
	bpf_rcu_read_unlock();

	scx_bpf_destroy_dsq(SHARED_DSQ);
}

void BPF_STRUCT_OPS(sub_caps_kfunc_sub_ecaps_updated, s32 cid, u64 before, u64 after)
{
	scx_bpf_cidperf_set(cid, SCX_CPUPERF_ONE);
}

SCX_OPS_CID_DEFINE(sub_caps_kfunc_ops,
		   .sub_caps_updated	= (void *)sub_caps_kfunc_sub_caps_updated,
		   .sub_ecaps_updated	= (void *)sub_caps_kfunc_sub_ecaps_updated,
		   .name		= "sub_caps_kfunc");
