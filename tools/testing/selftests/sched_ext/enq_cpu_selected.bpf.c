// SPDX-License-Identifier: GPL-2.0
/*
 * Verify that SCX_ENQ_CPU_SELECTED is set on a wakeup ops.enqueue() if and
 * only if ops.select_cpu() was called for that wakeup. The scheduler sets
 * SCX_OPS_ALLOW_QUEUED_WAKEUP so that the wakeups which are delivered through
 * the ttwu wakelist (and thus enqueued on a CPU other than the one that ran
 * ops.select_cpu()) are covered too.
 *
 * Tasks stay on prev_cpu and run from its local DSQ, so a wakeup crosses CPUs
 * whenever the waker and the wakee have disjoint affinities, which the
 * userspace part of the test arranges.
 */

#include <scx/common.bpf.h>

char _license[] SEC("license") = "GPL";

UEI_DEFINE(uei);

struct task_ctx {
	bool	select_cpu_called;
	s32	select_cpu_on;
};

struct {
	__uint(type, BPF_MAP_TYPE_TASK_STORAGE);
	__uint(map_flags, BPF_F_NO_PREALLOC);
	__type(key, int);
	__type(value, struct task_ctx);
} task_ctx_stor SEC(".maps");

/*
 * nr_selected: wakeup enqueues preceded by ops.select_cpu()
 * nr_queued:   of those, enqueues on a CPU other than the one which ran
 *		ops.select_cpu(), i.e. delivered through the wakelist
 * nr_missing:  ops.select_cpu() was called, SCX_ENQ_CPU_SELECTED is clear
 * nr_spurious: ops.select_cpu() wasn't called, SCX_ENQ_CPU_SELECTED is set
 */
u64 nr_selected, nr_queued, nr_missing, nr_spurious;

s32 BPF_STRUCT_OPS(enq_cpu_selected_select_cpu, struct task_struct *p,
		   s32 prev_cpu, u64 wake_flags)
{
	struct task_ctx *tctx;

	/* fork enqueues don't carry SCX_ENQ_WAKEUP, only track ttwu */
	if (!(wake_flags & SCX_WAKE_TTWU))
		return prev_cpu;

	tctx = bpf_task_storage_get(&task_ctx_stor, p, 0, 0);
	if (tctx) {
		tctx->select_cpu_called = true;
		tctx->select_cpu_on = bpf_get_smp_processor_id();
	}

	return prev_cpu;
}

void BPF_STRUCT_OPS(enq_cpu_selected_enqueue, struct task_struct *p,
		    u64 enq_flags)
{
	struct task_ctx *tctx;

	tctx = bpf_task_storage_get(&task_ctx_stor, p, 0, 0);
	if (tctx) {
		bool called = tctx->select_cpu_called;
		bool flagged = enq_flags & SCX_ENQ_CPU_SELECTED;

		tctx->select_cpu_called = false;

		if (enq_flags & SCX_ENQ_WAKEUP) {
			if (called) {
				__sync_fetch_and_add(&nr_selected, 1);
				if (bpf_get_smp_processor_id() != tctx->select_cpu_on)
					__sync_fetch_and_add(&nr_queued, 1);
			}
			if (called && !flagged)
				__sync_fetch_and_add(&nr_missing, 1);
			if (!called && flagged)
				__sync_fetch_and_add(&nr_spurious, 1);
		}
	}

	scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, SCX_SLICE_DFL, enq_flags);
}

s32 BPF_STRUCT_OPS(enq_cpu_selected_init_task, struct task_struct *p,
		   struct scx_init_task_args *args)
{
	if (!bpf_task_storage_get(&task_ctx_stor, p, 0,
				  BPF_LOCAL_STORAGE_GET_F_CREATE))
		return -ENOMEM;

	return 0;
}

void BPF_STRUCT_OPS(enq_cpu_selected_exit, struct scx_exit_info *ei)
{
	UEI_RECORD(uei, ei);
}

SEC(".struct_ops.link")
struct sched_ext_ops enq_cpu_selected_ops = {
	.select_cpu		= (void *)enq_cpu_selected_select_cpu,
	.enqueue		= (void *)enq_cpu_selected_enqueue,
	.init_task		= (void *)enq_cpu_selected_init_task,
	.exit			= (void *)enq_cpu_selected_exit,
	.flags			= SCX_OPS_ALLOW_QUEUED_WAKEUP,
	.name			= "enq_cpu_selected",
	.timeout_ms		= 1000U,
};
