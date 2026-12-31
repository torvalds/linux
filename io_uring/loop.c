/* SPDX-License-Identifier: GPL-2.0 */
#include <linux/hrtimer.h>

#include "io_uring.h"
#include "wait.h"
#include "loop.h"
#include "tctx.h"

static inline int io_loop_nr_cqes(const struct io_ring_ctx *ctx,
				  const struct iou_loop_params *lp)
{
	return lp->cq_wait_idx - READ_ONCE(ctx->rings->cq.tail);
}

static inline void io_loop_wait_finish(struct io_ring_ctx *ctx)
{
	__set_current_state(TASK_RUNNING);
	atomic_set(&ctx->cq_wait_nr, IO_CQ_WAKE_INIT);
}

static void io_loop_wait(struct io_ring_ctx *ctx, struct iou_loop_params *lp,
			 unsigned nr_wait)
{
	clockid_t clockid = ctx->clockid;
	ktime_t expires;
	int ret = -EINTR;

	io_cq_wait_arm(ctx, nr_wait);

	if (unlikely(io_local_work_pending(ctx) ||
		     io_loop_nr_cqes(ctx, lp) <= 0 ||
		     READ_ONCE(ctx->check_cq) ||
		     task_work_pending(current))) {
		io_loop_wait_finish(ctx);
		return;
	}

	if (lp->timeout_ns) {
		expires = ns_to_ktime(min_t(u64, lp->timeout_ns, KTIME_MAX));
		if (ktime_compare(io_get_time(ctx), expires) >= 0) {
			io_loop_wait_finish(ctx);
			lp->wait_res = -ETIME;
			return;
		}
	}

	mutex_unlock(&ctx->uring_lock);
	if (lp->timeout_ns)
		ret = schedule_hrtimeout_range_clock(&expires, 0,
						     HRTIMER_MODE_ABS, clockid);
	else
		schedule();
	io_loop_wait_finish(ctx);
	mutex_lock(&ctx->uring_lock);

	if (!ret)
		lp->wait_res = -ETIME;
}

static int __io_run_loop(struct io_ring_ctx *ctx)
{
	struct iou_loop_params lp = {};

	while (true) {
		int nr_wait, step_res;

		if (unlikely(!ctx->loop_step))
			return -EFAULT;

		step_res = ctx->loop_step(io_loop_mangle_ctx(ctx), &lp);
		if (step_res == IOU_LOOP_STOP)
			break;
		if (step_res != IOU_LOOP_CONTINUE)
			return -EINVAL;

		if (unlikely(lp.flags & ~IOU_LOOP_F_MASK))
			return -EINVAL;

		lp.wait_res = 0;
		nr_wait = io_loop_nr_cqes(ctx, &lp);
		if (nr_wait > 0)
			io_loop_wait(ctx, &lp, nr_wait);
		else
			nr_wait = 0;

		if (task_work_pending(current)) {
			mutex_unlock(&ctx->uring_lock);
			io_run_task_work();
			mutex_lock(&ctx->uring_lock);
		}
		if (unlikely(task_sigpending(current)))
			return -EINTR;
		io_run_local_work_locked(ctx, nr_wait);

		if (READ_ONCE(ctx->check_cq) & BIT(IO_CHECK_CQ_OVERFLOW_BIT))
			io_cqring_overflow_flush_locked(ctx);
	}

	return 0;
}

int io_run_loop(struct io_ring_ctx *ctx)
{
	int ret;

	ret = io_uring_add_tctx_node(ctx);
	if (unlikely(ret))
		return ret;

	if (!io_allowed_run_tw(ctx))
		return -EEXIST;

	mutex_lock(&ctx->uring_lock);
	ret = __io_run_loop(ctx);
	mutex_unlock(&ctx->uring_lock);
	return ret;
}
