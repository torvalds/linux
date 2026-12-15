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

#include <uapi/linux/io_uring.h>
#include <uapi/linux/wait.h>

#include "io_uring.h"
#include "cancel.h"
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
	struct siginfo __user *infop;
	struct waitid_info info;
	bool hashed;
};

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

static void io_waitid_free(struct io_kiocb *req)
{
	struct io_waitid *iw = io_kiocb_to_cmd(req, struct io_waitid);
	struct io_waitid_async *iwa = req->async_data;

	if (iw->hashed)
		io_waitid_pids_put(req);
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

static int io_waitid_finish(struct io_kiocb *req, int ret)
{
	struct io_waitid *iw = io_kiocb_to_cmd(req, struct io_waitid);
	int signo = 0;

	if (ret > 0) {
		signo = SIGCHLD;
		ret = 0;
	}

	if (!io_waitid_copy_si(req, iw->infop, signo))
		ret = -EFAULT;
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

static void io_waitid_complete(struct io_kiocb *req, int ret)
{
	struct io_waitid *iw = io_kiocb_to_cmd(req, struct io_waitid);

	/* anyone completing better be holding a reference */
	WARN_ON_ONCE(!(atomic_read(&iw->refs) & IO_WAITID_REF_MASK));

	lockdep_assert_held(&req->ctx->uring_lock);

	hlist_del_init(&req->hash_node);
	io_waitid_remove_wq(req);

	if (ret != -ECANCELED)
		ret = io_waitid_finish(req, ret);
	else
		io_waitid_free(req);
	if (ret < 0)
		req_set_fail(req);
	io_req_set_res(req, ret, 0);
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

	io_waitid_complete(req, -ECANCELED);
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

static void io_waitid_cb(struct io_tw_req tw_req, io_tw_token_t tw)
{
	struct io_kiocb *req = tw_req.req;
	struct io_waitid_async *iwa = req->async_data;
	struct io_ring_ctx *ctx = req->ctx;
	int ret;

	io_tw_lock(ctx, tw);
	if (unlikely(tw.cancel)) {
		io_waitid_complete(req, -ECANCELED);
		io_req_task_complete(tw_req, tw);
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
		struct io_waitid *iw = io_kiocb_to_cmd(req, struct io_waitid);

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

	io_waitid_complete(req, ret);
	io_req_task_complete(tw_req, tw);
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

	list_del_init(&wait->entry);
	io_waitid_wake(iwa->req);
	return 1;
}

int io_waitid_prep(struct io_kiocb *req, const struct io_uring_sqe *sqe)
{
	struct io_waitid *iw = io_kiocb_to_cmd(req, struct io_waitid);
	struct io_waitid_async *iwa;

	if (sqe->addr || sqe->buf_index || sqe->addr3 || sqe->waitid_flags)
		return -EINVAL;

	iwa = io_uring_alloc_async_data(req);
	if (unlikely(!iwa))
		return -ENOMEM;
	iwa->req = req;
	iw->hashed = false;

	iw->which = READ_ONCE(sqe->len);
	iw->upid = READ_ONCE(sqe->fd);
	iw->options = READ_ONCE(sqe->file_index);
	iw->head = NULL;
	iw->infop = u64_to_user_ptr(READ_ONCE(sqe->addr2));
	memset(&iw->info, 0, sizeof(iw->info));
	return 0;
}

int io_waitid(struct io_kiocb *req, unsigned int issue_flags)
{
	struct io_waitid *iw = io_kiocb_to_cmd(req, struct io_waitid);
	struct io_waitid_async *iwa = req->async_data;
	struct io_ring_ctx *ctx = req->ctx;
	int ret;

	ret = kernel_waitid_prepare(&iwa->wo, iw->which, iw->upid, &iw->info,
					iw->options, NULL);
	if (ret)
		goto done;

	/*
	 * Mark the request as busy upfront, in case we're racing with the
	 * wakeup. If we are, then we'll notice when we drop this initial
	 * reference again after arming.
	 */
	atomic_set(&iw->refs, 1);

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
	ret = io_waitid_finish(req, ret);

	io_ring_submit_unlock(ctx, issue_flags);
done:
	io_req_set_res(req, ret, 0);
	return IOU_COMPLETE;
}
