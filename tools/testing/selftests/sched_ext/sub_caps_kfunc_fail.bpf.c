// SPDX-License-Identifier: GPL-2.0
/*
 * Verify that the BPF verifier rejects rq-lock-sensitive and dump kfuncs from
 * ops.sub_caps_updated().
 *
 * Copyright (c) 2026 Google LLC.
 */

#include <scx/common.bpf.h>
#include <scx/compat.bpf.h>

char _license[] SEC("license") = "GPL";

struct {
	__uint(type, BPF_MAP_TYPE_ARENA);
	__uint(map_flags, BPF_F_MMAPABLE);
	__uint(max_entries, 1 << 4);
} arena SEC(".maps");

static __always_inline void assoc_arena(void)
{
	/*
	 * ops.sub_caps_updated() takes an arena pointer (@cmask), so
	 * check_attach_btf_id() rejects the program with -EINVAL before
	 * scx_kfunc_context_filter() runs unless an arena map is associated.
	 * Reference the arena so verification reaches the kfunc context check
	 * and fails with -EACCES.
	 */
	asm volatile("" :: "r"(&arena));
}

void BPF_STRUCT_OPS(fail_cidperf_cb, const struct scx_cmask *cmask, u64 caps)
{
	assoc_arena();
	scx_bpf_cidperf_set(0, SCX_CPUPERF_ONE);
}

SCX_OPS_CID_DEFINE(fail_cidperf_ops,
		   .sub_caps_updated	= (void *)fail_cidperf_cb,
		   .name		= "sub_caps_fail_cidperf");

void BPF_STRUCT_OPS(fail_locked_rq_cb, const struct scx_cmask *cmask, u64 caps)
{
	assoc_arena();
	if (scx_bpf_locked_rq())
		bpf_printk("locked rq\n");
}

SCX_OPS_CID_DEFINE(fail_locked_rq_ops,
		   .sub_caps_updated	= (void *)fail_locked_rq_cb,
		   .name		= "sub_caps_fail_locked_rq");

void BPF_STRUCT_OPS(fail_dsq_nr_queued_cb, const struct scx_cmask *cmask, u64 caps)
{
	assoc_arena();
	if (scx_bpf_dsq_nr_queued(SCX_DSQ_LOCAL) > 0)
		bpf_printk("queued\n");
}

SCX_OPS_CID_DEFINE(fail_dsq_nr_queued_ops,
		   .sub_caps_updated	= (void *)fail_dsq_nr_queued_cb,
		   .name		= "sub_caps_fail_dsq_nr_queued");

void BPF_STRUCT_OPS(fail_dsq_reenq_cb, const struct scx_cmask *cmask, u64 caps)
{
	assoc_arena();
	scx_bpf_dsq_reenq(SCX_DSQ_LOCAL, 0);
}

SCX_OPS_CID_DEFINE(fail_dsq_reenq_ops,
		   .sub_caps_updated	= (void *)fail_dsq_reenq_cb,
		   .name		= "sub_caps_fail_dsq_reenq");

void BPF_STRUCT_OPS(fail_reenq_local_cb, const struct scx_cmask *cmask, u64 caps)
{
	assoc_arena();
	scx_bpf_reenqueue_local___v2___compat();
}

SCX_OPS_CID_DEFINE(fail_reenq_local_ops,
		   .sub_caps_updated	= (void *)fail_reenq_local_cb,
		   .name		= "sub_caps_fail_reenq_local");

void BPF_STRUCT_OPS(fail_dsq_iter_cb, const struct scx_cmask *cmask, u64 caps)
{
	struct task_struct *p;

	assoc_arena();
	bpf_rcu_read_lock();
	bpf_for_each(scx_dsq, p, 0, 0) {
		if (p)
			break;
	}
	bpf_rcu_read_unlock();
}

SCX_OPS_CID_DEFINE(fail_dsq_iter_ops,
		   .sub_caps_updated	= (void *)fail_dsq_iter_cb,
		   .name		= "sub_caps_fail_dsq_iter");

void BPF_STRUCT_OPS(fail_dump_cb, const struct scx_cmask *cmask, u64 caps)
{
	assoc_arena();
	scx_bpf_dump("caps=0x%llx\n", caps);
}

SCX_OPS_CID_DEFINE(fail_dump_ops,
		   .sub_caps_updated	= (void *)fail_dump_cb,
		   .name		= "sub_caps_fail_dump");
