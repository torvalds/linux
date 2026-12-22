// SPDX-License-Identifier: GPL-2.0-or-later
/*
 *   Copyright (C) 2019 Samsung Electronics Co., Ltd.
 */

#include <linux/list.h>
#include <linux/mm.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#include "server.h"
#include "connection.h"
#include "ksmbd_work.h"
#include "ksmbd_netlink.h"
#include "vfs_cache.h"
#include "mgmt/ksmbd_ida.h"

static struct kmem_cache *work_cache;
static struct workqueue_struct *ksmbd_wq;
static struct workqueue_struct *ksmbd_break_wq;
static struct workqueue_struct *ksmbd_unbound_wq;
static struct workqueue_struct *ksmbd_req_wq;

static int ksmbd_reserve_iov(struct ksmbd_work *work, int need_iov_cnt)
{
	struct kvec *new;
	int new_alloc_cnt = work->iov_alloc_cnt;

	if (work->iov_alloc_cnt >= work->iov_cnt + need_iov_cnt)
		return 0;

	do {
		new_alloc_cnt += KSMBD_WORK_INLINE_IOVS;
	} while (new_alloc_cnt < work->iov_cnt + need_iov_cnt);

	if (work->iov == work->iov_inline) {
		new = kzalloc_objs(*new, new_alloc_cnt, KSMBD_DEFAULT_GFP);
		if (!new)
			return -ENOMEM;

		memcpy(new, work->iov_inline, sizeof(work->iov_inline));
	} else {
		new = krealloc(work->iov, sizeof(*new) * new_alloc_cnt,
			       KSMBD_DEFAULT_GFP | __GFP_ZERO);
		if (!new)
			return -ENOMEM;
	}

	work->iov = new;
	work->iov_alloc_cnt = new_alloc_cnt;
	return 0;
}

struct ksmbd_work *ksmbd_alloc_work_struct(void)
{
	struct ksmbd_work *work = kmem_cache_zalloc(work_cache, KSMBD_DEFAULT_GFP);

	if (work) {
		work->compound_fid = KSMBD_NO_FID;
		work->compound_pfid = KSMBD_NO_FID;
		INIT_LIST_HEAD(&work->request_entry);
		INIT_LIST_HEAD(&work->async_request_entry);
		INIT_LIST_HEAD(&work->fp_entry);
		INIT_LIST_HEAD(&work->aux_read_list);
		work->iov_alloc_cnt = ARRAY_SIZE(work->iov_inline);
		work->iov = work->iov_inline;
	}
	return work;
}

void ksmbd_free_read_buf(void *buf, struct folio *folio)
{
	if (folio)
		folio_put(folio);
	else
		kvfree(buf);
}

void ksmbd_free_work_struct(struct ksmbd_work *work)
{
	struct aux_read *ar, *tmp;

	WARN_ON(work->saved_cred != NULL);

	kvfree(work->response_buf);

	list_for_each_entry_safe(ar, tmp, &work->aux_read_list, entry) {
		ksmbd_free_read_buf(ar->buf, ar->folio);
		list_del(&ar->entry);
		kfree(ar);
	}

	kfree(work->tr_buf);
	kvfree(work->compress_buf);
	kvfree(work->request_buf);
	if (work->iov != work->iov_inline)
		kfree(work->iov);

	if (work->async_id)
		ksmbd_release_id(&work->conn->async_ida, work->async_id);
	ksmbd_fd_put(work, work->request_open);
	kmem_cache_free(work_cache, work);
}

void ksmbd_work_pool_destroy(void)
{
	kmem_cache_destroy(work_cache);
}

int ksmbd_work_pool_init(void)
{
	work_cache = kmem_cache_create("ksmbd_work_cache",
				       sizeof(struct ksmbd_work), 0,
				       SLAB_HWCACHE_ALIGN, NULL);
	if (!work_cache)
		return -ENOMEM;
	return 0;
}

static int ksmbd_init_unbound_wq(void)
{
	struct workqueue_struct *wq;
	struct workqueue_attrs *attrs;
	int ret = -ENOMEM;

	/* Reuse the queue on subsequent server starts. */
	if (ksmbd_unbound_wq)
		return 0;

	wq = alloc_workqueue("ksmbd-io-unbound", WQ_UNBOUND, 0);
	if (!wq)
		return -ENOMEM;
	attrs = alloc_workqueue_attrs();
	if (!attrs)
		goto destroy_unbound_wq;
	attrs->affn_scope = WQ_AFFN_CPU;
	attrs->affn_strict = false;
	ret = apply_workqueue_attrs(wq, attrs);
	free_workqueue_attrs(attrs);
	if (ret)
		goto destroy_unbound_wq;

	/* Set the initial policy before exposing writable sysfs attributes. */
	ret = workqueue_sysfs_register(wq);
	if (ret)
		goto destroy_unbound_wq;
	ksmbd_unbound_wq = wq;
	return 0;

destroy_unbound_wq:
	destroy_workqueue(wq);
	return ret;
}

/* Called under ctrl_lock before starting listeners. */
int ksmbd_prepare_request_wq(void)
{
	struct workqueue_struct *wq = ksmbd_wq;
	int ret;

	if (READ_ONCE(server_conf.request_wq_mode) == KSMBD_WQ_UNBOUND) {
		ret = ksmbd_init_unbound_wq();
		if (ret)
			return ret;
		wq = ksmbd_unbound_wq;
	}
	WRITE_ONCE(ksmbd_req_wq, wq);
	return 0;
}

int ksmbd_workqueue_init(void)
{
	ksmbd_wq = alloc_workqueue("ksmbd-io", WQ_PERCPU, 0);
	if (!ksmbd_wq)
		return -ENOMEM;
	ksmbd_break_wq = alloc_workqueue("ksmbd-break", WQ_UNBOUND, 0);
	if (!ksmbd_break_wq) {
		destroy_workqueue(ksmbd_wq);
		ksmbd_wq = NULL;
		return -ENOMEM;
	}
	WRITE_ONCE(ksmbd_req_wq, ksmbd_wq);
	return 0;
}

void ksmbd_workqueue_destroy(void)
{
	WRITE_ONCE(ksmbd_req_wq, NULL);
	if (ksmbd_unbound_wq) {
		destroy_workqueue(ksmbd_unbound_wq);
		ksmbd_unbound_wq = NULL;
	}
	destroy_workqueue(ksmbd_wq);
	ksmbd_wq = NULL;
	destroy_workqueue(ksmbd_break_wq);
	ksmbd_break_wq = NULL;
}

bool ksmbd_queue_request(struct ksmbd_work *work)
{
	return queue_work(READ_ONCE(ksmbd_req_wq), &work->work);
}

void ksmbd_queue_io_work(struct work_struct *work)
{
	queue_work(ksmbd_wq, work);
}

void ksmbd_queue_break_work(struct work_struct *work)
{
	queue_work(ksmbd_break_wq, work);
}

static inline void __ksmbd_iov_pin(struct ksmbd_work *work, void *ib,
				   unsigned int ib_len)
{
	work->iov[++work->iov_idx].iov_base = ib;
	work->iov[work->iov_idx].iov_len = ib_len;
	work->iov_cnt++;
}

int ksmbd_iov_pin_rsp_read(struct ksmbd_work *work, void *ib, int len,
			   void *aux_buf, unsigned int aux_size,
			   struct folio *folio)
{
	struct aux_read *ar = NULL;
	int need_iov_cnt = 1;

	if (aux_size) {
		need_iov_cnt++;
		ar = kmalloc_obj(struct aux_read, KSMBD_DEFAULT_GFP);
		if (!ar)
			return -ENOMEM;
	}

	if (ksmbd_reserve_iov(work, need_iov_cnt)) {
		kfree(ar);
		return -ENOMEM;
	}

	/* Plus rfc_length size on first iov */
	if (!work->iov_idx) {
		work->iov[work->iov_idx].iov_base = work->response_buf;
		*(__be32 *)work->iov[0].iov_base = 0;
		work->iov[work->iov_idx].iov_len = 4;
		work->iov_cnt++;
	}

	__ksmbd_iov_pin(work, ib, len);
	inc_rfc1001_len(work->iov[0].iov_base, len);

	if (aux_size) {
		__ksmbd_iov_pin(work, aux_buf, aux_size);
		inc_rfc1001_len(work->iov[0].iov_base, aux_size);

		ar->buf = aux_buf;
		ar->folio = folio;
		list_add(&ar->entry, &work->aux_read_list);
	}

	return 0;
}

int ksmbd_iov_pin_rsp(struct ksmbd_work *work, void *ib, int len)
{
	return ksmbd_iov_pin_rsp_read(work, ib, len, NULL, 0, NULL);
}

int allocate_interim_rsp_buf(struct ksmbd_work *work)
{
	work->response_buf = kzalloc(MAX_CIFS_SMALL_BUFFER_SIZE, KSMBD_DEFAULT_GFP);
	if (!work->response_buf)
		return -ENOMEM;
	work->response_sz = MAX_CIFS_SMALL_BUFFER_SIZE;
	return 0;
}
