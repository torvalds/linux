// SPDX-License-Identifier: GPL-2.0
/*
 * Support for async notification of waitid
 */
#include <linux/kernel.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/file.h>
#include <linux/compat.h>
#include <linux/hash.h>
#include <linux/io_uring.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>

#include <uapi/linux/io_uring.h>
#include <uapi/linux/wait.h>

#include "io_uring.h"
#include "cancel.h"
#include "kbuf.h"
#include "waitid.h"
#include "../kernel/exit.h"

static void io_waitid_cb(struct io_tw_req tw_req, io_tw_token_t tw);

#define IO_WAITID_CANCEL_FLAG	BIT(31)
#define IO_WAITID_REF_MASK	GENMASK(30, 0)

struct io_waitid {
	struct file *file;
	int which;
	pid_t upid;
	int options;
	atomic_t refs;
	struct wait_queue_head *head;
	union {
		struct siginfo __user *infop;
		/* multishot has no infop */
		struct io_waitid_mshot *ms;
	};
	struct waitid_info info;
	unsigned int flags;
	u16 buf_group;
	bool hashed;
};

/* how many woken children multishot keeps track of, grown on demand */
#define IO_WAITID_MIN_WOKEN	256U
#define IO_WAITID_MAX_WOKEN	65536U

/*
 * Multishot notes which children it was woken for, so that they can be reaped
 * by pid rather than by looking at all children. Wakeups add to ->woken,
 * task_work swaps that with ->reap and reaps those. ->scan is set if all
 * children must be looked at, ->dropped is how many didn't fit in ->woken.
 * Protected by the waitqueue lock, except for ->reap.
 */
struct io_waitid_mshot {
	struct pid **woken;
	struct pid **reap;
	struct pid **mem;
	unsigned int nr_woken;
	unsigned int max_woken;
	unsigned int dropped;
	bool scan;
};

/* IORING_WAITID_RUSAGE, ->wo_rusage points to ->ru */
struct io_waitid_ru {
	struct rusage ru;
	struct rusage __user *uru;
};

#define IO_WAITID_FLAGS		(IORING_WAITID_MULTISHOT | IORING_WAITID_CQE32 | \
				 IORING_WAITID_RUSAGE)

/*
 * Requests that wait for a specific pid share a single entry on the
 * ->wait_chldexit waitqueue and are hashed on that pid, so that a child
 * changing state only looks at the requests waiting for it, rather than
 * run a callback for every pending request. A hashed request is linked into
 * its bucket with its own waitqueue entry, which is otherwise unused. There's
 * one of these per waitqueue that the requests of a ring wait on.
 *
 * ->list and ->nr are protected by ->uring_lock, the hash table by the
 * waitqueue lock.
 */
struct io_waitid_pids {
	struct list_head	list;
	struct wait_queue_entry	wqe;
	struct wait_queue_head	*head;
	struct list_head	*hash;
	unsigned int		hash_bits;
	unsigned int		nr;
};

#define IO_WAITID_HASH_MIN_BITS	6
#define IO_WAITID_HASH_MAX_BITS	16

static void io_waitid_wake(struct io_kiocb *req);
static void io_waitid_mshot_wake(struct io_kiocb *req, struct task_struct *p);

static bool io_waitid_is_mshot(struct io_kiocb *req)
{
	struct io_waitid *iw = io_kiocb_to_cmd(req, struct io_waitid);

	return iw->flags & IORING_WAITID_MULTISHOT;
}

static struct list_head *io_waitid_pids_bucket(struct io_waitid_pids *wp,
						struct pid *pid)
{
	return &wp->hash[hash_ptr(pid, wp->hash_bits)];
}

/* all tasks that may issue or complete a request share this */
static struct wait_queue_head *io_waitid_head(struct io_kiocb *req)
{
	return &req->tctx->task->signal->wait_chldexit;
}

static int io_waitid_pids_wake(struct wait_queue_entry *wait,
			       unsigned int mode, int sync, void *key)
{
	struct io_waitid_pids *wp = container_of(wait, struct io_waitid_pids, wqe);
	struct task_struct *p = key;
	struct pid *pid = task_pid(p);
	struct wait_queue_entry *wqe, *tmp;

	list_for_each_entry_safe(wqe, tmp, io_waitid_pids_bucket(wp, pid), entry) {
		struct wait_opts *wo = container_of(wqe, struct wait_opts, child_wait);
		struct io_waitid_async *iwa = container_of(wo, struct io_waitid_async, wo);

		if (wo->wo_pid != pid)
			continue;
		if (!pid_child_should_wake(wo, p))
			continue;
		/* multishot stays hashed until it terminates */
		if (io_waitid_is_mshot(iwa->req)) {
			io_waitid_mshot_wake(iwa->req, p);
			continue;
		}
		list_del_init(&wqe->entry);
		io_waitid_wake(iwa->req);
	}
	return 0;
}

static struct list_head *io_waitid_pids_alloc_hash(unsigned int bits)
{
	struct list_head *hash;
	unsigned int i;

	hash = kvmalloc_array(1U << bits, sizeof(*hash), GFP_KERNEL_ACCOUNT);
	if (hash) {
		for (i = 0; i < (1U << bits); i++)
			INIT_LIST_HEAD(&hash[i]);
	}
	return hash;
}

/* double the table if there are more requests than buckets, best effort */
static void io_waitid_pids_grow(struct io_waitid_pids *wp)
{
	unsigned int i, bits = wp->hash_bits + 1;
	struct list_head *hash, *old;

	if (wp->nr <= (1U << wp->hash_bits) || bits > IO_WAITID_HASH_MAX_BITS)
		return;
	hash = io_waitid_pids_alloc_hash(bits);
	if (!hash)
		return;

	spin_lock_irq(&wp->head->lock);
	for (i = 0; i < (1U << wp->hash_bits); i++) {
		struct wait_queue_entry *wqe, *tmp;

		list_for_each_entry_safe(wqe, tmp, &wp->hash[i], entry) {
			struct wait_opts *wo;

			wo = container_of(wqe, struct wait_opts, child_wait);
			list_move(&wqe->entry,
				  &hash[hash_ptr(wo->wo_pid, bits)]);
		}
	}
	old = wp->hash;
	wp->hash = hash;
	wp->hash_bits = bits;
	spin_unlock_irq(&wp->head->lock);
	kvfree(old);
}

static struct io_waitid_pids *io_waitid_pids_find(struct io_kiocb *req)
{
	struct wait_queue_head *head = io_waitid_head(req);
	struct io_waitid_pids *wp;

	lockdep_assert_held(&req->ctx->uring_lock);

	list_for_each_entry(wp, &req->ctx->waitid_pids, list) {
		if (wp->head == head)
			return wp;
	}
	return NULL;
}

/* returns false on failure, the request then uses an entry of its own */
static bool io_waitid_pids_get(struct io_kiocb *req)
{
	struct io_waitid_pids *wp;

	wp = io_waitid_pids_find(req);
	if (wp)
		goto found;

	wp = kzalloc_obj(*wp, GFP_KERNEL_ACCOUNT);
	if (!wp)
		return false;
	wp->hash_bits = IO_WAITID_HASH_MIN_BITS;
	wp->hash = io_waitid_pids_alloc_hash(wp->hash_bits);
	if (!wp->hash) {
		kfree(wp);
		return false;
	}
	wp->head = io_waitid_head(req);
	init_waitqueue_func_entry(&wp->wqe, io_waitid_pids_wake);
	list_add(&wp->list, &req->ctx->waitid_pids);
	add_wait_queue(wp->head, &wp->wqe);
found:
	wp->nr++;
	io_waitid_pids_grow(wp);
	return true;
}

static void io_waitid_pids_put(struct io_kiocb *req)
{
	struct io_waitid_pids *wp = io_waitid_pids_find(req);

	if (WARN_ON_ONCE(!wp) || --wp->nr)
		return;
	remove_wait_queue(wp->head, &wp->wqe);
	list_del(&wp->list);
	kvfree(wp->hash);
	kfree(wp);
}

/* set up at prep time, must be freed for a request that is never issued too */
void io_waitid_cleanup(struct io_kiocb *req)
{
	struct io_waitid *iw = io_kiocb_to_cmd(req, struct io_waitid);
	struct io_waitid_async *iwa = req->async_data;

	if (iwa->wo.wo_rusage) {
		kfree(container_of(iwa->wo.wo_rusage, struct io_waitid_ru, ru));
		iwa->wo.wo_rusage = NULL;
	}
	if ((iw->flags & IORING_WAITID_MULTISHOT) && iw->ms) {
		struct io_waitid_mshot *ms = iw->ms;
		unsigned int i;

		for (i = 0; i < ms->nr_woken; i++)
			put_pid(ms->woken[i]);
		kvfree(ms->mem);
		kfree(ms);
		iw->ms = NULL;
	}
}

static void io_waitid_free(struct io_kiocb *req)
{
	struct io_waitid *iw = io_kiocb_to_cmd(req, struct io_waitid);
	struct io_waitid_async *iwa = req->async_data;

	if (iw->hashed)
		io_waitid_pids_put(req);
	io_waitid_cleanup(req);
	io_req_clear_flags(req, REQ_F_NEED_CLEANUP);
	put_pid(iwa->wo.wo_pid);
	io_req_async_data_free(req);
}

static void io_waitid_arm(struct io_kiocb *req)
{
	struct io_waitid *iw = io_kiocb_to_cmd(req, struct io_waitid);
	struct io_waitid_async *iwa = req->async_data;
	struct io_waitid_pids *wp;

	iw->head = io_waitid_head(req);
	if (!iw->hashed) {
		add_wait_queue(iw->head, &iwa->wo.child_wait);
		return;
	}

	wp = io_waitid_pids_find(req);
	spin_lock_irq(&iw->head->lock);
	list_add(&iwa->wo.child_wait.entry,
		 io_waitid_pids_bucket(wp, iwa->wo.wo_pid));
	spin_unlock_irq(&iw->head->lock);
}

static bool io_waitid_compat_copy_si(struct io_waitid *iw, void __user *uinfo,
				     int signo)
{
	struct compat_siginfo __user *infop = uinfo;
	bool ret;

	if (!user_write_access_begin(infop, sizeof(*infop)))
		return false;

	unsafe_put_user(signo, &infop->si_signo, Efault);
	unsafe_put_user(0, &infop->si_errno, Efault);
	unsafe_put_user(iw->info.cause, &infop->si_code, Efault);
	unsafe_put_user(iw->info.pid, &infop->si_pid, Efault);
	unsafe_put_user(iw->info.uid, &infop->si_uid, Efault);
	unsafe_put_user(iw->info.status, &infop->si_status, Efault);
	ret = true;
done:
	user_write_access_end();
	return ret;
Efault:
	ret = false;
	goto done;
}

static bool io_waitid_copy_si(struct io_kiocb *req,
			      struct siginfo __user *infop, int signo)
{
	struct io_waitid *iw = io_kiocb_to_cmd(req, struct io_waitid);
	bool ret;

	if (!infop)
		return true;

	if (io_is_compat(req->ctx))
		return io_waitid_compat_copy_si(iw, infop, signo);

	if (!user_write_access_begin(infop, sizeof(*infop)))
		return false;

	unsafe_put_user(signo, &infop->si_signo, Efault);
	unsafe_put_user(0, &infop->si_errno, Efault);
	unsafe_put_user(iw->info.cause, &infop->si_code, Efault);
	unsafe_put_user(iw->info.pid, &infop->si_pid, Efault);
	unsafe_put_user(iw->info.uid, &infop->si_uid, Efault);
	unsafe_put_user(iw->info.status, &infop->si_status, Efault);
	ret = true;
done:
	user_write_access_end();
	return ret;
Efault:
	ret = false;
	goto done;
}

static bool io_waitid_copy_ru(struct io_kiocb *req, const struct rusage *ru,
			      void __user *uru)
{
#ifdef CONFIG_COMPAT
	if (io_is_compat(req->ctx))
		return !put_compat_rusage(ru, uru);
#endif
	return !copy_to_user(uru, ru, sizeof(*ru));
}

/* returns the flags that the CQE must be posted with */
static u32 io_waitid_fill_cqe32(struct io_kiocb *req,
				struct io_uring_waitid_info *wi)
{
	struct io_waitid *iw = io_kiocb_to_cmd(req, struct io_waitid);

	wi->pid = iw->info.pid;
	wi->uid = iw->info.uid;
	wi->status = iw->info.status;
	wi->code = iw->info.cause;
	if (req->ctx->flags & IORING_SETUP_CQE_MIXED)
		return IORING_CQE_F_32;
	return 0;
}

static int io_waitid_finish(struct io_kiocb *req, int ret, u32 *cflags)
{
	struct io_waitid *iw = io_kiocb_to_cmd(req, struct io_waitid);
	struct io_waitid_async *iwa = req->async_data;
	int signo = 0;

	if (ret > 0) {
		signo = SIGCHLD;
		ret = 0;
		if (iwa->wo.wo_rusage) {
			struct io_waitid_ru *wr;

			wr = container_of(iwa->wo.wo_rusage, struct io_waitid_ru, ru);
			if (!io_waitid_copy_ru(req, &wr->ru, wr->uru)) {
				ret = -EFAULT;
				goto out;
			}
		}
	}

	if (!ret && (iw->flags & IORING_WAITID_CQE32)) {
		struct io_uring_waitid_info wi;

		/* ->pid is 0 if WNOHANG didn't find anything */
		*cflags = io_waitid_fill_cqe32(req, &wi);
		memcpy(&req->big_cqe, &wi, sizeof(wi));
	} else if (!io_waitid_copy_si(req, iw->infop, signo)) {
		ret = -EFAULT;
	}
out:
	io_waitid_free(req);
	return ret;
}

static void io_waitid_remove_wq(struct io_kiocb *req)
{
	struct io_waitid *iw = io_kiocb_to_cmd(req, struct io_waitid);
	struct wait_queue_head *head;

	head = smp_load_acquire(&iw->head);
	if (head) {
		struct io_waitid_async *iwa = req->async_data;

		smp_store_release(&iw->head, NULL);
		spin_lock_irq(&head->lock);
		list_del_init(&iwa->wo.child_wait.entry);
		spin_unlock_irq(&head->lock);
	}
}

static void io_waitid_complete(struct io_kiocb *req, int ret, u32 cflags)
{
	struct io_waitid *iw = io_kiocb_to_cmd(req, struct io_waitid);

	/* anyone completing better be holding a reference */
	WARN_ON_ONCE(!(atomic_read(&iw->refs) & IO_WAITID_REF_MASK));

	lockdep_assert_held(&req->ctx->uring_lock);

	hlist_del_init(&req->hash_node);
	io_waitid_remove_wq(req);

	/* multishot has already copied out whatever it's completing with */
	if (ret != -ECANCELED && !(iw->flags & IORING_WAITID_MULTISHOT))
		ret = io_waitid_finish(req, ret, &cflags);
	else
		io_waitid_free(req);
	if (ret < 0)
		req_set_fail(req);
	io_req_set_res(req, ret, cflags);
}

static bool __io_waitid_cancel(struct io_kiocb *req)
{
	struct io_waitid *iw = io_kiocb_to_cmd(req, struct io_waitid);

	lockdep_assert_held(&req->ctx->uring_lock);

	/*
	 * Mark us canceled regardless of ownership. This will prevent a
	 * potential retry from a spurious wakeup. Only the first cancel
	 * attempt should take a reference for the ownership handoff.
	 */
	if (atomic_fetch_or(IO_WAITID_CANCEL_FLAG, &iw->refs) &
	    IO_WAITID_CANCEL_FLAG)
		return false;

	/* claim ownership */
	if (atomic_fetch_inc(&iw->refs) & IO_WAITID_REF_MASK)
		return false;

	io_waitid_complete(req, -ECANCELED, 0);
	io_req_queue_tw_complete(req, -ECANCELED);
	return true;
}

int io_waitid_cancel(struct io_ring_ctx *ctx, struct io_cancel_data *cd,
		     unsigned int issue_flags)
{
	return io_cancel_remove(ctx, cd, issue_flags, &ctx->waitid_list, __io_waitid_cancel);
}

bool io_waitid_remove_all(struct io_ring_ctx *ctx, struct io_uring_task *tctx,
			  bool cancel_all)
{
	return io_cancel_remove_all(ctx, tctx, &ctx->waitid_list, cancel_all,
				    __io_waitid_cancel);
}

static inline bool io_waitid_drop_issue_ref(struct io_kiocb *req)
{
	struct io_waitid *iw = io_kiocb_to_cmd(req, struct io_waitid);

	if (!atomic_sub_return(1, &iw->refs))
		return false;

	io_waitid_remove_wq(req);

	/*
	 * Wakeup triggered, racing with us. It was prevented from
	 * completing because of that, queue up the tw to do that.
	 */
	req->io_task_work.func = io_waitid_cb;
	io_req_task_work_add(req);
	return true;
}

static size_t io_waitid_si_len(struct io_kiocb *req)
{
	if (io_is_compat(req->ctx))
		return sizeof(struct compat_siginfo);
	return sizeof(struct siginfo);
}

static size_t io_waitid_ru_len(struct io_kiocb *req)
{
#ifdef CONFIG_COMPAT
	if (io_is_compat(req->ctx))
		return sizeof(struct compat_rusage);
#endif
	return sizeof(struct rusage);
}

enum {
	/* nothing further to reap, request stays armed */
	IO_WAITID_MSHOT_ARMED,
	/* request is done, complete it with *res and *cflags */
	IO_WAITID_MSHOT_DONE,
};

enum {
	/* reaped a child and posted a CQE for it */
	IO_WAITID_ONE_POSTED,
	/* no child was ready, *res holds what __do_wait() returned */
	IO_WAITID_ONE_NONE,
	/* request must be terminated with *res and *cflags */
	IO_WAITID_ONE_DONE,
};

/* reap one child, passing back its state in a 32b CQE */
static int io_waitid_mshot_one_cqe32(struct io_kiocb *req, struct wait_opts *wo,
				     int *res, u32 *cflags)
{
	struct io_uring_cqe cqe[2] = { };
	struct io_uring_waitid_info wi;
	int ret;

	ret = __do_wait(wo);
	if (ret <= 0) {
		*res = ret;
		return IO_WAITID_ONE_NONE;
	}

	*cflags = io_waitid_fill_cqe32(req, &wi);
	*res = sizeof(wi);
	cqe[0].res = *res;
	cqe[0].flags = *cflags | IORING_CQE_F_MORE;
	memcpy(&cqe[1], &wi, sizeof(wi));
	if (io_req_post_cqe32(req, cqe))
		return IO_WAITID_ONE_POSTED;

	memcpy(&req->big_cqe, &wi, sizeof(wi));
	return IO_WAITID_ONE_DONE;
}

/*
 * Reap one child. With provided buffers, the buffer is peeked before reaping
 * as a reaped child can't be put back.
 */
static int io_waitid_mshot_one(struct io_kiocb *req, struct wait_opts *wo,
			       int *res, u32 *cflags)
{
	struct io_waitid *iw = io_kiocb_to_cmd(req, struct io_waitid);
	size_t si_len = io_waitid_si_len(req);
	struct io_br_sel sel = { };
	struct buf_sel_arg arg = { };
	size_t len = si_len;
	struct iovec iov;
	int ret;

	*cflags = 0;
	if (iw->flags & IORING_WAITID_CQE32)
		return io_waitid_mshot_one_cqe32(req, wo, res, cflags);
	if (iw->flags & IORING_WAITID_RUSAGE)
		len += io_waitid_ru_len(req);

	arg.iovs = &iov;
	arg.nr_iovs = 1;
	arg.max_len = len;
	arg.buf_group = iw->buf_group;
	ret = io_buffers_peek(req, &arg, &sel);
	if (ret != 1) {
		*res = ret == -EFAULT ? ret : -ENOBUFS;
		return IO_WAITID_ONE_DONE;
	}
	if (iov.iov_len < len) {
		io_kbuf_recycle(req, sel.buf_list, 0);
		*res = -ENOBUFS;
		return IO_WAITID_ONE_DONE;
	}

	ret = __do_wait(wo);
	if (ret <= 0) {
		io_kbuf_recycle(req, sel.buf_list, 0);
		*res = ret;
		return IO_WAITID_ONE_NONE;
	}

	if (!io_waitid_copy_si(req, iov.iov_base, SIGCHLD) ||
	    (wo->wo_rusage &&
	     !io_waitid_copy_ru(req, wo->wo_rusage, iov.iov_base + si_len))) {
		io_kbuf_recycle(req, sel.buf_list, 0);
		*res = -EFAULT;
		return IO_WAITID_ONE_DONE;
	}

	*res = len;
	*cflags = io_put_kbuf(req, len, sel.buf_list);
	/* if the CQ ring is full, the final CQE reports this child */
	if (io_req_post_cqe(req, *res, *cflags | IORING_CQE_F_MORE))
		return IO_WAITID_ONE_POSTED;
	return IO_WAITID_ONE_DONE;
}

/*
 * Reap the child that a wakeup told us about. Must not modify the wait_opts
 * of the request, io_waitid_wait() may be looking at those.
 */
static int io_waitid_mshot_pid(struct io_kiocb *req, struct pid *pid, int *res,
			       u32 *cflags)
{
	struct io_waitid_async *iwa = req->async_data;
	struct wait_opts wo = {
		.wo_type	= PIDTYPE_PID,
		.wo_pid		= pid,
		.wo_flags	= iwa->wo.wo_flags,
		.wo_info	= iwa->wo.wo_info,
		.wo_rusage	= iwa->wo.wo_rusage,
	};

	return io_waitid_mshot_one(req, &wo, res, cflags);
}

/*
 * Cheap check for nothing being left to wait for. Unlike __do_wait(), this
 * doesn't notice if only children that the wait options exclude are left.
 */
static bool io_waitid_no_children(struct wait_opts *wo)
{
	struct task_struct *tsk = current;
	bool ret = true;

	if (wo->wo_type < PIDTYPE_MAX)
		return !wo->wo_pid || !pid_has_task(wo->wo_pid, wo->wo_type);

	read_lock(&tasklist_lock);
	do {
		if (!list_empty(&tsk->children) || !list_empty(&tsk->ptraced)) {
			ret = false;
			break;
		}
		if (wo->wo_flags & __WNOTHREAD)
			break;
	} while_each_thread(current, tsk);
	read_unlock(&tasklist_lock);
	return ret;
}

/* make room for a burst of the size that just overflowed ->woken */
static void io_waitid_mshot_grow(struct io_kiocb *req, unsigned int dropped)
{
	struct io_waitid *iw = io_kiocb_to_cmd(req, struct io_waitid);
	struct io_waitid_mshot *ms = iw->ms;
	struct pid **mem, **old;
	unsigned int max;

	if (ms->max_woken >= IO_WAITID_MAX_WOKEN)
		return;
	dropped = min(dropped, IO_WAITID_MAX_WOKEN - ms->max_woken);
	max = 2 * roundup_pow_of_two(ms->max_woken + dropped);
	max = min(max, IO_WAITID_MAX_WOKEN);
	mem = kvmalloc_array(2 * max, sizeof(struct pid *), GFP_KERNEL_ACCOUNT);
	if (!mem)
		return;

	spin_lock_irq(&iw->head->lock);
	memcpy(mem, ms->woken, ms->nr_woken * sizeof(struct pid *));
	old = ms->mem;
	ms->mem = ms->woken = mem;
	ms->reap = mem + max;
	ms->max_woken = max;
	spin_unlock_irq(&iw->head->lock);
	kvfree(old);
}

/* called with the request armed and owned, hence no wakeup can queue it */
static int io_waitid_mshot(struct io_kiocb *req, int *res, u32 *cflags)
{
	struct io_waitid *iw = io_kiocb_to_cmd(req, struct io_waitid);
	struct io_waitid_async *iwa = req->async_data;
	struct io_waitid_mshot *ms = iw->ms;
	int i, nr, ret, state = IO_WAITID_MSHOT_ARMED;
	unsigned int dropped;
	bool scan;

	spin_lock_irq(&iw->head->lock);
	swap(ms->woken, ms->reap);
	nr = ms->nr_woken;
	ms->nr_woken = 0;
	scan = ms->scan;
	ms->scan = false;
	dropped = ms->dropped;
	ms->dropped = 0;
	spin_unlock_irq(&iw->head->lock);

	/* nothing cheap tells if a process group has gone away, look */
	if (iwa->wo.wo_type == PIDTYPE_PGID)
		scan = true;

	for (i = 0; i < nr; i++) {
		struct pid *pid = ms->reap[i];

		/* done by pid even if scanning, that leaves less to find */
		if (state != IO_WAITID_MSHOT_DONE) {
			ret = io_waitid_mshot_pid(req, pid, res, cflags);
			if (ret == IO_WAITID_ONE_DONE)
				state = IO_WAITID_MSHOT_DONE;
		}
		put_pid(pid);
	}
	if (state == IO_WAITID_MSHOT_DONE)
		return state;
	if (dropped)
		io_waitid_mshot_grow(req, dropped);

	if (!scan) {
		if (!io_waitid_no_children(&iwa->wo))
			return IO_WAITID_MSHOT_ARMED;
		*res = -ECHILD;
		*cflags = 0;
		return IO_WAITID_MSHOT_DONE;
	}

	/* first run or overflow, look at all children */
	do {
		ret = io_waitid_mshot_one(req, &iwa->wo, res, cflags);
		if (ret == IO_WAITID_ONE_DONE)
			return IO_WAITID_MSHOT_DONE;
		if (ret == IO_WAITID_ONE_NONE) {
			if (*res == -ERESTARTSYS)
				return IO_WAITID_MSHOT_ARMED;
			/* a non-blocking pidfd implies WNOHANG, as in io_waitid() */
			if (!*res && !(iw->options & WNOHANG))
				*res = -EAGAIN;
			return IO_WAITID_MSHOT_DONE;
		}
	} while (!need_resched());

	/* not done, make sure that the scan continues on the next run */
	spin_lock_irq(&iw->head->lock);
	ms->scan = true;
	spin_unlock_irq(&iw->head->lock);
	return IO_WAITID_MSHOT_ARMED;
}

/*
 * Drop ownership, unless more children changed state meanwhile. The waitqueue
 * lock serializes this with io_waitid_mshot_wake().
 */
static bool io_waitid_mshot_release(struct io_kiocb *req)
{
	struct io_waitid *iw = io_kiocb_to_cmd(req, struct io_waitid);
	struct io_waitid_mshot *ms = iw->ms;
	bool released = false;

	spin_lock_irq(&iw->head->lock);
	if (!ms->nr_woken && !ms->scan) {
		atomic_andnot(IO_WAITID_REF_MASK, &iw->refs);
		released = true;
	}
	spin_unlock_irq(&iw->head->lock);
	return released;
}

static void io_waitid_mshot_cb(struct io_tw_req tw_req, io_tw_token_t tw)
{
	struct io_kiocb *req = tw_req.req;
	struct io_waitid *iw = io_kiocb_to_cmd(req, struct io_waitid);
	int ret = -ECANCELED;
	u32 cflags = 0;

	if (atomic_read(&iw->refs) & IO_WAITID_CANCEL_FLAG)
		goto done;

	/* armed on the first run, and stays armed until it terminates */
	if (!iw->head)
		io_waitid_arm(req);

	do {
		if (io_waitid_mshot(req, &ret, &cflags) == IO_WAITID_MSHOT_DONE)
			goto done;
		if (io_waitid_mshot_release(req))
			return;
	} while (!need_resched());

	/* still owned, hence no wakeup will queue this */
	req->io_task_work.func = io_waitid_cb;
	io_req_task_work_add(req);
	return;
done:
	io_waitid_complete(req, ret, cflags);
	io_req_task_complete(tw_req, tw);
}

static void io_waitid_cb(struct io_tw_req tw_req, io_tw_token_t tw)
{
	struct io_kiocb *req = tw_req.req;
	struct io_waitid *iw = io_kiocb_to_cmd(req, struct io_waitid);
	struct io_waitid_async *iwa = req->async_data;
	struct io_ring_ctx *ctx = req->ctx;
	int ret;

	io_tw_lock(ctx, tw);
	if (unlikely(tw.cancel)) {
		io_waitid_complete(req, -ECANCELED, 0);
		io_req_task_complete(tw_req, tw);
		return;
	}

	if (iw->flags & IORING_WAITID_MULTISHOT) {
		io_waitid_mshot_cb(tw_req, tw);
		return;
	}

	ret = __do_wait(&iwa->wo);

	/*
	 * If we get -ERESTARTSYS here, we need to re-arm and check again
	 * to ensure we get another callback. If the retry works, then we can
	 * just remove ourselves from the waitqueue again and finish the
	 * request.
	 */
	if (unlikely(ret == -ERESTARTSYS)) {
		/* Don't retry if cancel found it meanwhile */
		ret = -ECANCELED;
		if (!(atomic_read(&iw->refs) & IO_WAITID_CANCEL_FLAG)) {
			io_waitid_arm(req);
			ret = __do_wait(&iwa->wo);
			if (ret == -ERESTARTSYS) {
				/* retry armed, drop our ref */
				io_waitid_drop_issue_ref(req);
				return;
			}
			/* fall through to complete, will kill waitqueue */
		}
	}

	io_waitid_complete(req, ret, 0);
	io_req_task_complete(tw_req, tw);
}

/* multishot stays on the waitqueue, and notes which child woke it */
static void io_waitid_mshot_wake(struct io_kiocb *req, struct task_struct *p)
{
	struct io_waitid *iw = io_kiocb_to_cmd(req, struct io_waitid);
	struct io_waitid_async *iwa = req->async_data;
	struct io_waitid_mshot *ms = iw->ms;

	/*
	 * A child may change process group before task_work runs, so pgid
	 * waiters must scan through iwa->wo rather than reap by pid. Single-pid
	 * waiters also scan directly via do_wait_pid() in O(1), which avoids
	 * pid refcount churn and lets __do_wait() report -ECHILD if the child
	 * exits as a zombie while WEXITED is not set.
	 */
	if (iwa->wo.wo_type != PIDTYPE_MAX) {
		ms->scan = true;
	} else if (ms->nr_woken < ms->max_woken) {
		ms->woken[ms->nr_woken++] = get_pid(task_pid(p));
	} else {
		ms->dropped++;
		ms->scan = true;
	}

	/* if owned, io_waitid_mshot_release() will see the above */
	if ((atomic_read(&iw->refs) & IO_WAITID_REF_MASK) ||
	    (atomic_fetch_inc(&iw->refs) & IO_WAITID_REF_MASK))
		return;
	req->io_task_work.func = io_waitid_cb;
	__io_req_task_work_add(req, IOU_F_TWQ_IN_WAKE);
}

/* called with the waitqueue lock held and the request off the waitqueue */
static void io_waitid_wake(struct io_kiocb *req)
{
	struct io_waitid *iw = io_kiocb_to_cmd(req, struct io_waitid);

	/*
	 * Cancel or issue is in progress. Leave ->head alone, so that whoever
	 * owns the request has to take the wait queue lock, which we hold,
	 * before it can complete and free it.
	 */
	if (atomic_fetch_inc(&iw->refs) & IO_WAITID_REF_MASK)
		return;

	/* pairs with the smp_load_acquire() in io_waitid_remove_wq() */
	smp_store_release(&iw->head, NULL);

	req->io_task_work.func = io_waitid_cb;
	__io_req_task_work_add(req, IOU_F_TWQ_IN_WAKE);
}

static int io_waitid_wait(struct wait_queue_entry *wait, unsigned mode,
			  int sync, void *key)
{
	struct wait_opts *wo = container_of(wait, struct wait_opts, child_wait);
	struct io_waitid_async *iwa = container_of(wo, struct io_waitid_async, wo);
	struct task_struct *p = key;

	if (!pid_child_should_wake(wo, p))
		return 0;

	if (io_waitid_is_mshot(iwa->req)) {
		io_waitid_mshot_wake(iwa->req, p);
		return 1;
	}

	list_del_init(&wait->entry);
	io_waitid_wake(iwa->req);
	return 1;
}

int io_waitid_prep(struct io_kiocb *req, const struct io_uring_sqe *sqe)
{
	struct io_waitid *iw = io_kiocb_to_cmd(req, struct io_waitid);
	struct siginfo __user *infop;
	struct rusage __user *uru;
	struct io_waitid_async *iwa;

	BUILD_BUG_ON(sizeof(struct io_uring_waitid_info) !=
		     sizeof(struct io_big_cqe));

	if (sqe->addr3)
		return -EINVAL;
	iw->flags = READ_ONCE(sqe->waitid_flags);
	if (iw->flags & ~IO_WAITID_FLAGS)
		return -EINVAL;
	iw->options = READ_ONCE(sqe->file_index);
	infop = u64_to_user_ptr(READ_ONCE(sqe->addr2));
	uru = u64_to_user_ptr(READ_ONCE(sqe->addr));

	if (iw->flags & IORING_WAITID_CQE32) {
		/* no room for the rusage in the CQE */
		if (!(req->ctx->flags & (IORING_SETUP_CQE32 | IORING_SETUP_CQE_MIXED)))
			return -EINVAL;
		if ((req->flags & REQ_F_BUFFER_SELECT) || infop ||
		    (iw->flags & IORING_WAITID_RUSAGE))
			return -EINVAL;
	}
	if (iw->flags & IORING_WAITID_MULTISHOT) {
		/* WNOWAIT would report the same child over and over */
		if (infop || uru || (iw->options & WNOWAIT))
			return -EINVAL;
		if (!(iw->flags & IORING_WAITID_CQE32) &&
		    !(req->flags & REQ_F_BUFFER_SELECT))
			return -EINVAL;
	} else {
		/* single shot stores the rusage at sqe->addr */
		if (req->flags & REQ_F_BUFFER_SELECT)
			return -EINVAL;
		if (!uru != !(iw->flags & IORING_WAITID_RUSAGE))
			return -EINVAL;
	}
	if (req->flags & REQ_F_BUFFER_SELECT)
		iw->buf_group = req->buf_index;
	else if (sqe->buf_index)
		return -EINVAL;

	iwa = io_uring_alloc_async_data(req);
	if (unlikely(!iwa))
		return -ENOMEM;
	iwa->req = req;
	iwa->wo.wo_rusage = NULL;
	iw->hashed = false;
	iw->infop = infop;

	iw->which = READ_ONCE(sqe->len);
	iw->upid = READ_ONCE(sqe->fd);
	iw->head = NULL;
	memset(&iw->info, 0, sizeof(iw->info));

	/* io_waitid_cleanup() frees these if the request is never issued */
	if (iw->flags & IORING_WAITID_MULTISHOT) {
		struct io_waitid_mshot *ms;

		iw->ms = ms = kzalloc_obj(*ms, GFP_KERNEL_ACCOUNT);
		io_req_set_flags(req, REQ_F_NEED_CLEANUP);
		if (!ms)
			return -ENOMEM;
		ms->max_woken = IO_WAITID_MIN_WOKEN;
		ms->mem = kvmalloc_array(2 * ms->max_woken,
					 sizeof(struct pid *),
					 GFP_KERNEL_ACCOUNT);
		if (!ms->mem)
			return -ENOMEM;
		ms->woken = ms->mem;
		ms->reap = ms->mem + ms->max_woken;
		/* first run must look at all children */
		ms->scan = true;
	}
	if (iw->flags & IORING_WAITID_RUSAGE) {
		struct io_waitid_ru *wr;

		wr = kmalloc_obj(*wr, GFP_KERNEL_ACCOUNT);
		if (!wr)
			return -ENOMEM;
		wr->uru = uru;
		iwa->wo.wo_rusage = &wr->ru;
		io_req_set_flags(req, REQ_F_NEED_CLEANUP);
	}
	return 0;
}

int io_waitid(struct io_kiocb *req, unsigned int issue_flags)
{
	struct io_waitid *iw = io_kiocb_to_cmd(req, struct io_waitid);
	struct io_waitid_async *iwa = req->async_data;
	struct io_ring_ctx *ctx = req->ctx;
	struct rusage *ru = iwa->wo.wo_rusage;
	u32 cflags = 0;
	int ret;

	ret = kernel_waitid_prepare(&iwa->wo, iw->which, iw->upid, &iw->info,
					iw->options, ru);
	if (ret)
		goto done;

	/*
	 * Mark the request as busy upfront, in case we're racing with the
	 * wakeup. If we are, then we'll notice when we drop this initial
	 * reference again after arming.
	 */
	atomic_set(&iw->refs, 1);

	/* multishot is driven from task_work, CQEs can't be posted from io-wq */
	if (iw->flags & IORING_WAITID_MULTISHOT) {
		io_ring_submit_lock(ctx, issue_flags);
		hlist_add_head(&req->hash_node, &ctx->waitid_list);
		init_waitqueue_func_entry(&iwa->wo.child_wait, io_waitid_wait);
		iwa->wo.child_wait.private = req->tctx->task;
		if (iwa->wo.wo_type == PIDTYPE_PID && iwa->wo.wo_pid)
			iw->hashed = io_waitid_pids_get(req);
		if (io_wq_cancel_seen(req, issue_flags))
			atomic_or(IO_WAITID_CANCEL_FLAG, &iw->refs);
		io_ring_submit_unlock(ctx, issue_flags);
		req->io_task_work.func = io_waitid_cb;
		io_req_task_work_add(req);
		return IOU_ISSUE_SKIP_COMPLETE;
	}

	/*
	 * Cancel must hold the ctx lock, so there's no risk of cancelation
	 * finding us until a) we remain on the list, and b) the lock is
	 * dropped. We only need to worry about racing with the wakeup
	 * callback.
	 */
	io_ring_submit_lock(ctx, issue_flags);

	/*
	 * iw->head is valid under the ring lock, and as long as the request
	 * is on the waitid_list where cancelations may find it.
	 */
	hlist_add_head(&req->hash_node, &ctx->waitid_list);

	init_waitqueue_func_entry(&iwa->wo.child_wait, io_waitid_wait);
	iwa->wo.child_wait.private = req->tctx->task;
	if (iwa->wo.wo_type == PIDTYPE_PID && iwa->wo.wo_pid)
		iw->hashed = io_waitid_pids_get(req);
	io_waitid_arm(req);

	ret = __do_wait(&iwa->wo);
	if (ret == -ERESTARTSYS) {
		/*
		 * Nobody else grabbed a reference, it'll complete when we get
		 * a waitqueue callback, or if someone cancels it.
		 */
		if (!io_waitid_drop_issue_ref(req)) {
			if (io_wq_cancel_seen(req, issue_flags))
				__io_waitid_cancel(req);
			io_ring_submit_unlock(ctx, issue_flags);
			return IOU_ISSUE_SKIP_COMPLETE;
		}

		/*
		 * Wakeup triggered, racing with us. It was prevented from
		 * completing because of that, queue up the tw to do that.
		 */
		io_ring_submit_unlock(ctx, issue_flags);
		return IOU_ISSUE_SKIP_COMPLETE;
	}

	hlist_del_init(&req->hash_node);
	io_waitid_remove_wq(req);
	/* a non-blocking pidfd implies WNOHANG, report it as waitid(2) does */
	if (!ret && !(iw->options & WNOHANG) && (iwa->wo.wo_flags & WNOHANG))
		ret = -EAGAIN;
	ret = io_waitid_finish(req, ret, &cflags);

	io_ring_submit_unlock(ctx, issue_flags);
done:
	io_req_set_res(req, ret, cflags);
	return IOU_COMPLETE;
}
