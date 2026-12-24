// SPDX-License-Identifier: GPL-2.0
#ifndef IOU_LOOP_H
#define IOU_LOOP_H

#include <linux/io_uring_types.h>

#define IOU_LOOP_F_MASK			0U

struct iou_loop_params {
	/*
	 * The CQE index to wait for. Only serves as a hint and can still be
	 * woken up earlier.
	 */
	__u32			cq_wait_idx;
	/*
	 * Wait control flags (must be 0).
	 */
	__u32			flags;
	/*
	 * Optional absolute wait deadline in nanoseconds on the ring's clock
	 * (host time, matching bpf_ktime_get_*). Zero disables the timeout.
	 * Persists across loop_step() iterations until modified by the BPF
	 * program.
	 */
	__u64			timeout_ns;
	/*
	 * Output status from the previous wait (read-only for BPF):
	 * 0 if woken by events/work or no wait occurred, -ETIME if the wait
	 * expired due to @timeout_ns.
	 */
	__s32			wait_res;
};

enum {
	IOU_LOOP_CONTINUE = 0,
	IOU_LOOP_STOP,
};

static inline bool io_has_loop_ops(struct io_ring_ctx *ctx)
{
	return data_race(ctx->loop_step);
}

int io_run_loop(struct io_ring_ctx *ctx);

static inline struct iou_ctx *io_loop_mangle_ctx(struct io_ring_ctx *ctx)
{
	return (struct iou_ctx *)ctx;
}

static inline struct io_ring_ctx *io_loop_demangle_ctx(struct iou_ctx *ctx)
{
	return (struct io_ring_ctx *)ctx;
}

#endif
