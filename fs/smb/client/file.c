// SPDX-License-Identifier: LGPL-2.1
/*
 *
 *   vfs operations that deal with files
 *
 *   Copyright (C) International Business Machines  Corp., 2002,2010
 *   Author(s): Steve French (sfrench@us.ibm.com)
 *              Jeremy Allison (jra@samba.org)
 *
 */
#include <linux/cleanup.h>
#include <linux/fs.h>
#include <linux/fs_struct.h>
#include <linux/filelock.h>
#include <linux/backing-dev.h>
#include <linux/stat.h>
#include <linux/fcntl.h>
#include <linux/pagemap.h>
#include <linux/writeback.h>
#include <linux/task_io_accounting_ops.h>
#include <linux/delay.h>
#include <linux/mount.h>
#include <linux/slab.h>
#include <linux/swap_ops.h>
#include <linux/mm.h>
#include <asm/div64.h>
#include "cifsfs.h"
#include "cifsglob.h"
#include "cifsproto.h"
#include "smb2proto.h"
#include "cifs_unicode.h"
#include "cifs_debug.h"
#include "cifs_fs_sb.h"
#include "fscache.h"
#include "smbdirect.h"
#include "fs_context.h"
#include "cifs_ioctl.h"
#include "cached_dir.h"
#include <trace/events/netfs.h>

/* flags for cifs_reopen_file() */
#define CIFS_REOPEN_BOUND	BIT(0)	/* caller bounds the retries */
#define CIFS_REOPEN_NOWAIT	BIT(1)	/* fail fast, skip reconnect wait */

static int cifs_reopen_file(struct cifsFileInfo *cfile, bool can_flush,
			    unsigned int flags);

bool cifs_io_stopped(struct cifs_io_subrequest *subreq)
{
	struct super_block *sb = subreq->rreq->inode->i_sb;
	struct cifs_sb_info *cifs_sb = CIFS_SB(sb);
	int aborts;

	if (cifs_forced_shutdown(cifs_sb) || READ_ONCE(cifs_sb->exiting))
		return true;
	aborts = atomic_read(&cifs_sb->umount_aborts);
	if (aborts != subreq->req->umount_aborts)
		return true;
	return aborts && rwsem_is_contended(&sb->s_umount);
}

static bool cifs_writeback_retry_expired(struct cifs_io_subrequest *subreq,
					 struct cifs_tcon *tcon)
{
	struct TCP_Server_Info *server = tcon->ses->server;
	unsigned long window;

	if (tcon->retry)
		return false;
	if (!subreq->retry_deadline) {
		window = max(3U, server->retrans) * server->echo_interval;
		subreq->retry_deadline = (jiffies + window) | 1;
	}
	return time_after(jiffies, subreq->retry_deadline);
}

bool cifs_io_should_replay(struct cifs_io_subrequest *subreq)
{
	struct cifs_tcon *tcon = tlink_tcon(subreq->req->cfile->tlink);

	if (cifs_io_stopped(subreq))
		return false;
	if (subreq->rreq->origin == NETFS_WRITEBACK) {
		if (cifs_writeback_retry_expired(subreq, tcon))
			return false;
		smb2_replay_backoff(&subreq->cur_sleep);
		return true;
	}
	return smb2_should_replay(tcon, &subreq->retries, &subreq->cur_sleep);
}

static bool cifs_io_aborted(struct cifs_io_subrequest *subreq)
{
	struct cifs_tcon *tcon = tlink_tcon(subreq->req->cfile->tlink);

	if (!cifs_io_stopped(subreq))
		return false;
	return subreq->subreq.retry_count || subreq->replay ||
	       READ_ONCE(subreq->server->tcpStatus) == CifsNeedReconnect ||
	       tcon->need_reconnect;
}

static bool cifs_writeback_transient(int rc)
{
	if (is_replayable_error(rc) || is_interrupt_error(rc))
		return true;

	switch (rc) {
	case -ENOMEM:
	case -EHOSTDOWN:
	case -ENETRESET:
	case -ESHUTDOWN:
	case -EREMCHG:
	case -EBADF:
		return true;
	}
	return false;
}

static int cifs_writeback_error(struct netfs_io_subrequest *subreq, int rc)
{
	if (subreq->rreq->origin == NETFS_WRITEBACK &&
	    cifs_writeback_transient(rc))
		return -EIO;
	return rc;
}

static bool cifs_writeback_dying(struct netfs_io_subrequest *subreq)
{
	return subreq->rreq->origin == NETFS_WRITEBACK &&
		fatal_signal_pending(current);
}

static unsigned int cifs_ses_reconnects(struct cifs_ses *ses)
{
	unsigned int n = 0;

	guard(spinlock)(&ses->chan_lock);
	for (size_t i = 0; i < ses->chan_count; i++) {
		struct TCP_Server_Info *server = ses->chans[i].server;

		if (server)
			n += READ_ONCE(server->reconnect_instance);
	}
	return n;
}

static bool cifs_tcon_reconnecting(struct cifs_tcon *tcon)
{
	struct cifs_ses *ses = tcon->ses;

	if (tcon->need_reconnect)
		return true;

	guard(spinlock)(&ses->chan_lock);
	for (size_t i = 0; i < ses->chan_count; i++) {
		struct TCP_Server_Info *server = ses->chans[i].server;

		if (server && READ_ONCE(server->tcpStatus) == CifsNeedReconnect)
			return true;
	}
	return false;
}

static int cifs_reopen_file_retry(struct cifsFileInfo *cfile, bool can_flush,
				  struct cifs_io_subrequest *subreq)
{
	struct cifs_tcon *tcon = tlink_tcon(cfile->tlink);
	struct cifs_ses *ses = tcon->ses;
	unsigned int reconnects;
	bool free_retry = true;
	bool retrying = false;
	int rc;

	for (;;) {
		if ((retrying && cifs_io_stopped(subreq)) ||
		    cifs_io_aborted(subreq))
			return -EIO;
		retrying = true;
		reconnects = cifs_ses_reconnects(ses);
		rc = cifs_reopen_file(cfile, can_flush, CIFS_REOPEN_BOUND);
		if (!rc || !is_replayable_error(rc))
			return rc;
		if (free_retry && !cifs_io_stopped(subreq) &&
		    (cifs_ses_reconnects(ses) != reconnects ||
		     cifs_tcon_reconnecting(tcon))) {
			free_retry = false;
			continue;
		}
		if (!cifs_io_should_replay(subreq))
			return rc;
		msleep(subreq->cur_sleep);
	}
}

/*
 * Record, as generation + 1 (0 means none), the newest reopen generation of a
 * handle that a writeback subrequest found bad (-EBADF).  Subrequests of the
 * same request can fail concurrently on different channels, so keep the newest.
 */
static void cifs_mark_bad_handle(struct cifs_io_request *req, unsigned int gen)
{
	int cur = atomic_read(&req->bad_reopens);
	int want = gen + 1;

	while (want > cur && !atomic_try_cmpxchg(&req->bad_reopens, &cur, want))
		;
}

static bool cifs_bad_handle_pending(struct cifs_io_request *req)
{
	unsigned int bad = atomic_read(&req->bad_reopens);

	return bad && bad - 1 == READ_ONCE(req->cfile->reopens);
}

static void __cifs_invalidate_bad_handle(struct cifs_io_request *req)
{
	unsigned int bad = atomic_read(&req->bad_reopens);
	struct cifsFileInfo *cfile = req->cfile;

	lockdep_assert_held(&cfile->fh_mutex);
	if (bad && bad - 1 == cfile->reopens)
		cfile->invalidHandle = true;
}

static void cifs_invalidate_bad_handle(struct cifs_io_request *req)
{
	if (!cifs_bad_handle_pending(req))
		return;
	guard(mutex)(&req->cfile->fh_mutex);
	__cifs_invalidate_bad_handle(req);
}

static bool cifs_try_invalidate_bad_handle(struct cifs_io_request *req)
{
	if (!cifs_bad_handle_pending(req))
		return true;
	if (!mutex_trylock(&req->cfile->fh_mutex))
		return false;
	__cifs_invalidate_bad_handle(req);
	mutex_unlock(&req->cfile->fh_mutex);
	return true;
}

static int cifs_reopen_failed(struct cifs_io_request *req)
{
	if (READ_ONCE(req->reopen_gave_up))
		return -EIO;
	return READ_ONCE(req->reopen_err);
}

static int cifs_reopen_writeback(struct cifs_io_subrequest *wdata)
{
	struct cifs_io_request *req = wdata->req;
	struct cifsFileInfo *cfile = req->cfile;
	int rc;

	if (cifs_io_aborted(wdata))
		return -EIO;

	guard(mutex)(&req->reopen_lock);
	if (!cifs_bad_handle_pending(req) && !cfile->invalidHandle)
		return 0;

	rc = cifs_reopen_failed(req);
	if (rc)
		return rc;

	rc = req->reopen_pass_err;
	if (!rc) {
		if (!cifs_try_invalidate_bad_handle(req))
			rc = -EAGAIN;
		else if (cfile->invalidHandle)
			rc = cifs_reopen_file(cfile, false,
					      CIFS_REOPEN_BOUND |
					      CIFS_REOPEN_NOWAIT);
		if (!rc)
			return 0;
		if (!cifs_writeback_transient(rc)) {
			WRITE_ONCE(req->reopen_err, rc);
			return rc;
		}
		req->reopen_pass_err = rc;
	}

	if (!cifs_io_should_replay(wdata)) {
		WRITE_ONCE(req->reopen_gave_up, true);
		return -EIO;
	}

	trace_netfs_sreq(&wdata->subreq, netfs_sreq_trace_io_retry_needed);
	__set_bit(NETFS_SREQ_NEED_RETRY, &wdata->subreq.flags);
	return rc;
}

/*
 * Prepare a subrequest to upload to the server.  We need to allocate credits
 * so that we know the maximum amount of data that we can include in it.
 */
static void cifs_prepare_write(struct netfs_io_subrequest *subreq)
{
	struct cifs_io_subrequest *wdata =
		container_of(subreq, struct cifs_io_subrequest, subreq);
	struct cifs_io_request *req = wdata->req;
	struct netfs_io_stream *stream = &req->rreq.io_streams[subreq->stream_nr];
	struct TCP_Server_Info *server;
	struct cifsFileInfo *open_file = req->cfile;
	struct cifs_sb_info *cifs_sb = CIFS_SB(wdata->rreq->inode->i_sb);
	bool writeback = subreq->rreq->origin == NETFS_WRITEBACK;
	bool reprepared = wdata->have_xid;
	size_t wsize = req->rreq.wsize;
	int rc;

	if (!wdata->have_xid) {
		wdata->xid = get_xid();
		wdata->have_xid = true;
	}

	server = cifs_pick_channel(tlink_tcon(open_file->tlink)->ses);
	wdata->server = server;
	wdata->deferred = false;

	if (reprepared) {
		req->retry_deadline = wdata->retry_deadline;
		req->cur_sleep = wdata->cur_sleep;
		req->replay = wdata->replay;
	} else if (subreq->retry_count) {
		wdata->retry_deadline = req->retry_deadline;
		wdata->cur_sleep = req->cur_sleep;
		wdata->replay = req->replay;
	}

	if (cifs_io_aborted(wdata) ||
	    (reprepared && cifs_io_stopped(wdata))) {
		subreq->error = -EIO;
		return netfs_prepare_write_failed(subreq);
	}

	if (cifs_sb->ctx->wsize == 0)
		cifs_negotiate_wsize(server, cifs_sb->ctx,
				     tlink_tcon(req->cfile->tlink));

	if (writeback &&
	    (cifs_bad_handle_pending(req) || open_file->invalidHandle)) {
		rc = cifs_reopen_failed(req);
		if (rc) {
			subreq->error = rc;
			return netfs_prepare_write_failed(subreq);
		}
		goto defer;
	}

	if (cifs_writeback_dying(subreq))
		goto defer;

	if (!writeback) {
		cifs_invalidate_bad_handle(req);
		if (open_file->invalidHandle) {
			rc = cifs_reopen_file_retry(open_file, false, wdata);
			if (rc < 0) {
				subreq->error = rc;
				return netfs_prepare_write_failed(subreq);
			}
		}
	}

	rc = server->ops->wait_mtu_credits(server, wsize, &stream->sreq_max_len,
					   &wdata->credits, writeback);
	if (rc < 0) {
		if (cifs_writeback_dying(subreq) ||
		    (writeback && rc == -EAGAIN))
			goto defer;
		subreq->error = cifs_writeback_error(subreq, rc);
		return netfs_prepare_write_failed(subreq);
	}
	goto out;

defer:
	wdata->deferred = true;
	wdata->credits = (struct cifs_credits){};
	stream->sreq_max_len = min_t(size_t, wsize, SMB2_MAX_BUFFER_SIZE);
out:
	wdata->credits.rreq_debug_id = subreq->rreq->debug_id;
	wdata->credits.rreq_debug_index = subreq->debug_index;
	wdata->credits.in_flight_check = 1;
	trace_smb3_rw_credits(wdata->rreq->debug_id,
			      wdata->subreq.debug_index,
			      wdata->credits.value,
			      server->credits, server->in_flight,
			      wdata->credits.value,
			      cifs_trace_rw_credits_write_prepare);

#ifdef CONFIG_CIFS_SMB_DIRECT
	if (server->smbd_conn) {
		struct smbdirect_socket_parameters sp;

		if (smbd_get_parameters(server, &sp) == 0)
			stream->sreq_max_segs = sp.max_frmr_depth;
	}
#endif
}

/**
 * cifs_copy_write_data - Copy the data of a signed unbuffered write
 * @wdata: The write subrequest
 * @rqst: The request to be sent
 *
 * The buffer of an unbuffered write may be changed by userspace while the
 * request is being signed and sent, which would make the signature not match
 * the data that went out and cause the server to reject the write.  Copy the
 * data into a private buffer and repoint @rqst at it so that the signature
 * and the payload are computed from the same bytes.
 *
 * This is done per subrequest, once its size has been fixed by the credits
 * obtained for it, so only the amount being sent is held at any one time.
 * The buffer is left in @rqst->rq_buffer for the caller to free once the
 * request has been sent.  O_DIRECT and swap writes and empty subrequests are
 * left alone.
 *
 * Return: 0 on success or if no copy is needed, -ENOMEM if the buffer cannot
 * be allocated, or -EIO if the data cannot be copied.
 */
int cifs_copy_write_data(struct cifs_io_subrequest *wdata,
			 struct smb_rqst *rqst)
{
	struct netfs_io_request *wreq = wdata->rreq;
	size_t len = iov_iter_count(&rqst->rq_iter);
	unsigned int flags = BVECQ_USE_SUBREQ_POOL;
	struct bvecq *buffer;
	int rc = 0;

	if (wreq->origin != NETFS_UNBUFFERED_WRITE ||
	    IS_SWAPFILE(wreq->inode) || !len)
		return 0;
	buffer = bvecq_alloc_buffer(len, GFP_NOFS, &flags);
	if (!buffer) {
		rc = -ENOMEM;
		goto out;
	}
	rqst->rq_buffer = buffer;
	if (!cifs_copy_iter_to_bvecq(&rqst->rq_iter, len, buffer)) {
		rc = smb_EIO1(smb_eio_trace_tx_copy_iter_to_buf, len);
		goto out;
	}
	iov_iter_bvec_queue(&rqst->rq_iter, ITER_SOURCE, buffer, 0, 0, len);
out:
	bvecq_pool_unlock(&flags);
	return rc;
}

/*
 * Issue a subrequest to upload to the server.
 */
static void __cifs_issue_write(struct netfs_io_subrequest *subreq)
{
	struct cifs_io_subrequest *wdata =
		container_of(subreq, struct cifs_io_subrequest, subreq);
	struct cifs_sb_info *sbi = CIFS_SB(subreq->rreq->inode->i_sb);
	int rc;

	if (cifs_forced_shutdown(sbi)) {
		rc = smb_EIO(smb_eio_trace_forced_shutdown);
		goto fail;
	}

	rc = -EIO;
	if (cifs_io_aborted(wdata))
		goto fail;

	rc = adjust_credits(wdata->server, wdata, cifs_trace_rw_credits_issue_write_adjust);
	if (rc)
		goto fail;

	rc = -EAGAIN;
	if (wdata->req->cfile->invalidHandle ||
	    (wdata->credits.value &&
	     wdata->credits.instance !=
	     READ_ONCE(wdata->server->reconnect_instance)))
		goto fail;

	/* pairs with smp_store_release() in cifs_reopen_file() */
	wdata->reopens = smp_load_acquire(&wdata->req->cfile->reopens);
	wdata->server->ops->async_writev(wdata);
out:
	return;

fail:
	if (rc == -EAGAIN) {
		trace_netfs_sreq(subreq, netfs_sreq_trace_retry);
		__set_bit(NETFS_SREQ_NEED_RETRY, &subreq->flags);
	} else {
		trace_netfs_sreq(subreq, netfs_sreq_trace_fail);
	}
	add_credits_and_wake_if(wdata->server, &wdata->credits, 0);
	cifs_write_subrequest_terminated(wdata, rc);
	goto out;
}

static void cifs_issue_write_worker(struct work_struct *work)
{
	struct cifs_io_subrequest *wdata;
	struct cifsFileInfo *cfile;
	int rc = 0;

	wdata = container_of(work, struct cifs_io_subrequest, subreq.work);
	cfile = wdata->req->cfile;
	if (cifs_bad_handle_pending(wdata->req) || cfile->invalidHandle)
		rc = cifs_reopen_writeback(wdata);
	if (rc) {
		add_credits_and_wake_if(wdata->server, &wdata->credits, 0);
		cifs_write_subrequest_terminated(wdata, rc);
		return;
	}
	__cifs_issue_write(&wdata->subreq);
}

static void cifs_issue_write(struct netfs_io_subrequest *subreq)
{
	struct cifs_io_subrequest *wdata =
		container_of(subreq, struct cifs_io_subrequest, subreq);
	struct cifs_io_request *req = wdata->req;

	if (wdata->cur_sleep > req->slept) {
		msleep(wdata->cur_sleep - req->slept);
		req->slept = wdata->cur_sleep;
	}

	if (unlikely(wdata->deferred || cifs_writeback_dying(subreq))) {
		subreq->work.func = cifs_issue_write_worker;
		WARN_ON_ONCE(!queue_work(cifs_writeback_wq, &subreq->work));
		return;
	}
	__cifs_issue_write(subreq);
}

static void cifs_share_retry_state(struct netfs_io_subrequest *from,
				   struct netfs_io_subrequest *stop,
				   struct list_head *head)
{
	struct netfs_io_subrequest *subreq = from;
	struct cifs_io_subrequest *wdata;
	unsigned long deadline = 0;
	unsigned int sleep = 0;
	bool replay = false;

	list_for_each_entry_from(subreq, head, rreq_link) {
		if (subreq == stop)
			break;
		wdata = container_of(subreq, struct cifs_io_subrequest, subreq);
		if (wdata->retry_deadline &&
		    (!deadline || time_before(wdata->retry_deadline, deadline)))
			deadline = wdata->retry_deadline;
		sleep = max(sleep, wdata->cur_sleep);
		replay |= wdata->replay;
	}

	subreq = from;
	list_for_each_entry_from(subreq, head, rreq_link) {
		if (subreq == stop)
			break;
		wdata = container_of(subreq, struct cifs_io_subrequest, subreq);
		wdata->retry_deadline = deadline;
		wdata->cur_sleep = sleep;
		wdata->replay = replay;
	}
}

static void cifs_retry_request(struct netfs_io_request *wreq,
			       struct netfs_io_stream *stream)
{
	struct netfs_io_subrequest *subreq, *from = NULL;
	struct cifs_io_request *req =
		container_of(wreq, struct cifs_io_request, rreq);
	uoff_t end = 0;

	req->slept = 0;
	req->reopen_pass_err = 0;
	if (!stream)
		return;

	guard(spinlock)(&wreq->lock);
	list_for_each_entry(subreq, &stream->subrequests, rreq_link) {
		if (from && test_bit(NETFS_SREQ_NEED_RETRY, &subreq->flags) &&
		    !test_bit(NETFS_SREQ_BOUNDARY, &subreq->flags) &&
		    subreq->start + subreq->transferred == end) {
			end += subreq->len;
			continue;
		}
		if (from)
			cifs_share_retry_state(from, subreq,
					       &stream->subrequests);
		from = NULL;
		if (test_bit(NETFS_SREQ_NEED_RETRY, &subreq->flags)) {
			from = subreq;
			end = subreq->start + subreq->len;
		}
	}
	if (from)
		cifs_share_retry_state(from, NULL, &stream->subrequests);
}

static void cifs_netfs_invalidate_cache(struct netfs_io_request *wreq)
{
	cifs_invalidate_cache(wreq->inode, 0);
}

/*
 * Negotiate the size of a read operation on behalf of the netfs library.
 */
static int cifs_prepare_read(struct netfs_io_subrequest *subreq)
{
	struct netfs_io_request *rreq = subreq->rreq;
	struct cifs_io_subrequest *rdata = container_of(subreq, struct cifs_io_subrequest, subreq);
	struct cifs_io_request *req = container_of(subreq->rreq, struct cifs_io_request, rreq);
	struct TCP_Server_Info *server;
	struct cifs_sb_info *cifs_sb = CIFS_SB(rreq->inode->i_sb);
	bool reprepared = rdata->have_xid;
	size_t size;
	int rc = 0;

	if (!rdata->have_xid) {
		rdata->xid = get_xid();
		rdata->have_xid = true;
	}

	server = cifs_pick_channel(tlink_tcon(req->cfile->tlink)->ses);
	rdata->server = server;

	if (cifs_io_aborted(rdata) ||
	    (reprepared && cifs_io_stopped(rdata)))
		return -EIO;

	if (cifs_sb->ctx->rsize == 0)
		cifs_negotiate_rsize(server, cifs_sb->ctx,
				     tlink_tcon(req->cfile->tlink));

	if (req->cfile->invalidHandle) {
		rc = cifs_reopen_file_retry(req->cfile, true, rdata);
		if (rc)
			return rc;
	}

	rc = server->ops->wait_mtu_credits(server, cifs_sb->ctx->rsize,
					   &size, &rdata->credits, false);
	if (rc)
		return rc;

	rreq->io_streams[0].sreq_max_len = size;

	rdata->credits.in_flight_check = 1;
	rdata->credits.rreq_debug_id = rreq->debug_id;
	rdata->credits.rreq_debug_index = subreq->debug_index;

	trace_smb3_rw_credits(rdata->rreq->debug_id,
			      rdata->subreq.debug_index,
			      rdata->credits.value,
			      server->credits, server->in_flight, 0,
			      cifs_trace_rw_credits_read_submit);

#ifdef CONFIG_CIFS_SMB_DIRECT
	if (server->smbd_conn) {
		struct smbdirect_socket_parameters sp;

		if (smbd_get_parameters(server, &sp) == 0)
			rreq->io_streams[0].sreq_max_segs = sp.max_frmr_depth;
	}
#endif
	return 0;
}

/*
 * Issue a read operation on behalf of the netfs helper functions.  We're asked
 * to make a read of a certain size at a point in the file.  We are permitted
 * to only read a portion of that, but as long as we read something, the netfs
 * helper will call us again so that we can issue another read.
 */
static void cifs_issue_read(struct netfs_io_subrequest *subreq)
{
	struct netfs_io_request *rreq = subreq->rreq;
	struct cifs_io_subrequest *rdata = container_of(subreq, struct cifs_io_subrequest, subreq);
	struct cifs_io_request *req = container_of(subreq->rreq, struct cifs_io_request, rreq);
	struct TCP_Server_Info *server = rdata->server;
	int rc = 0;

	cifs_dbg(FYI, "%s: op=%08x[%x] mapping=%p len=%zu/%zu\n",
		 __func__, rreq->debug_id, subreq->debug_index, rreq->mapping,
		 subreq->transferred, subreq->len);

	rc = -EIO;
	if (cifs_io_aborted(rdata))
		goto failed;

	rc = adjust_credits(server, rdata, cifs_trace_rw_credits_issue_read_adjust);
	if (rc)
		goto not_sent;

	if (rdata->replay && rdata->cur_sleep) {
		msleep(rdata->cur_sleep);
		rc = -EIO;
		if (cifs_io_aborted(rdata))
			goto failed;
	}

	rc = -EAGAIN;
	if (req->cfile->invalidHandle ||
	    (rdata->credits.value &&
	     rdata->credits.instance != READ_ONCE(server->reconnect_instance)))
		goto not_sent;

	if (subreq->rreq->origin != NETFS_UNBUFFERED_READ &&
	    subreq->rreq->origin != NETFS_DIO_READ)
		__set_bit(NETFS_SREQ_CLEAR_TAIL, &subreq->flags);

	trace_netfs_sreq(subreq, netfs_sreq_trace_submit);
	rc = rdata->server->ops->async_readv(rdata);
	if (rc)
		goto failed;
	return;

not_sent:
	if (rc == -EAGAIN) {
		trace_netfs_sreq(subreq, netfs_sreq_trace_retry);
		__set_bit(NETFS_SREQ_NEED_RETRY, &subreq->flags);
	}
failed:
	add_credits_and_wake_if(rdata->server, &rdata->credits, 0);
	subreq->error = rc;
	netfs_read_subreq_terminated(subreq);
}

/*
 * Writeback calls this when it finds a folio that needs uploading.  This isn't
 * called if writeback only has copy-to-cache to deal with.
 */
static void cifs_begin_writeback(struct netfs_io_request *wreq)
{
	struct cifs_io_request *req = container_of(wreq, struct cifs_io_request, rreq);
	int ret;

	ret = cifs_get_writable_file(CIFS_I(wreq->inode),
				     FIND_NO_REOPEN | FIND_NO_DIRECT,
				     &req->cfile);
	if (ret) {
		ret = cifs_get_writable_file(CIFS_I(wreq->inode),
					     FIND_NO_REOPEN, &req->cfile);
	}
	if (ret) {
		cifs_dbg(VFS, "%s: couldn't find writable handle: %d\n",
			 __func__, ret);
		mapping_set_error(wreq->mapping, -EIO);
		return;
	}

	wreq->io_streams[0].avail = true;
}

/*
 * Initialise a request.
 */
static int cifs_init_request(struct netfs_io_request *rreq, struct file *file)
{
	struct cifs_io_request *req = container_of(rreq, struct cifs_io_request, rreq);
	struct cifs_sb_info *cifs_sb = CIFS_SB(rreq->inode);
	struct cifsFileInfo *open_file = NULL;

	rreq->rsize = cifs_sb->ctx->rsize;
	rreq->wsize = cifs_sb->ctx->wsize;
	req->pid = current->tgid; // Ummm...  This may be a workqueue
	req->umount_aborts = atomic_read(&cifs_sb->umount_aborts);
	mutex_init(&req->reopen_lock);

	if (file) {
		open_file = file->private_data;
		rreq->netfs_priv = file->private_data;
		req->cfile = cifsFileInfo_get(open_file);
		if (cifs_sb_flags(cifs_sb) & CIFS_MOUNT_RWPIDFORWARD)
			req->pid = req->cfile->pid;
	} else if (rreq->origin != NETFS_WRITEBACK) {
		WARN_ON_ONCE(1);
		return smb_EIO1(smb_eio_trace_not_netfs_writeback, rreq->origin);
	}

	atomic_inc(&cifs_sb->outstanding_rreq);
	return 0;
}

/*
 * Completion of a request operation.
 */
static void cifs_rreq_done(struct netfs_io_request *rreq)
{
	struct timespec64 atime, mtime;
	struct inode *inode = rreq->inode;

	/* we do not want atime to be less than mtime, it broke some apps */
	atime = inode_set_atime_to_ts(inode, current_time(inode));
	mtime = inode_get_mtime(inode);
	if (timespec64_compare(&atime, &mtime) < 0)
		inode_set_atime_to_ts(inode, inode_get_mtime(inode));
}

static void cifs_free_request(struct netfs_io_request *rreq)
{
	struct cifs_io_request *req = container_of(rreq, struct cifs_io_request, rreq);
	struct cifs_sb_info *cifs_sb = CIFS_SB(rreq->inode->i_sb);

	if (req->cfile)
		cifsFileInfo_put(req->cfile);

	if (atomic_dec_and_test(&cifs_sb->outstanding_rreq))
		wake_up_var(&cifs_sb->outstanding_rreq);
}

static void cifs_free_subrequest(struct netfs_io_subrequest *subreq)
{
	struct cifs_io_subrequest *rdata =
		container_of(subreq, struct cifs_io_subrequest, subreq);
	int rc = subreq->error;

	if (rdata->subreq.source == NETFS_DOWNLOAD_FROM_SERVER) {
#ifdef CONFIG_CIFS_SMB_DIRECT
		if (rdata->mr) {
			smbd_deregister_mr(rdata->mr);
			rdata->mr = NULL;
		}
#endif
	}

	if (rdata->credits.value != 0) {
		trace_smb3_rw_credits(rdata->rreq->debug_id,
				      rdata->subreq.debug_index,
				      rdata->credits.value,
				      rdata->server ? rdata->server->credits : 0,
				      rdata->server ? rdata->server->in_flight : 0,
				      -rdata->credits.value,
				      cifs_trace_rw_credits_free_subreq);
		if (rdata->server)
			add_credits_and_wake_if(rdata->server, &rdata->credits, 0);
		else
			rdata->credits.value = 0;
	}

	if (rdata->have_xid)
		free_xid(rdata->xid);
}

const struct netfs_request_ops cifs_req_ops = {
	.request_pool		= &cifs_io_request_pool,
	.subrequest_pool	= &cifs_io_subrequest_pool,
	.init_request		= cifs_init_request,
	.free_request		= cifs_free_request,
	.free_subrequest	= cifs_free_subrequest,
	.prepare_read		= cifs_prepare_read,
	.issue_read		= cifs_issue_read,
	.done			= cifs_rreq_done,
	.begin_writeback	= cifs_begin_writeback,
	.prepare_write		= cifs_prepare_write,
	.issue_write		= cifs_issue_write,
	.retry_request		= cifs_retry_request,
	.invalidate_cache	= cifs_netfs_invalidate_cache,
};

/*
 * Mark as invalid, all open files on tree connections since they
 * were closed when session to server was lost.
 */
void
cifs_mark_open_files_invalid(struct cifs_tcon *tcon)
{
	struct cifsFileInfo *open_file = NULL;
	struct list_head *tmp;
	struct list_head *tmp1;

	/* only send once per connect */
	spin_lock(&tcon->tc_lock);
	if (tcon->need_reconnect)
		tcon->status = TID_NEED_RECON;

	if (tcon->status != TID_NEED_RECON) {
		spin_unlock(&tcon->tc_lock);
		return;
	}
	tcon->status = TID_IN_FILES_INVALIDATE;
	spin_unlock(&tcon->tc_lock);

	/* list all files open on tree connection and mark them invalid */
	spin_lock(&tcon->open_file_lock);
	list_for_each_safe(tmp, tmp1, &tcon->openFileList) {
		open_file = list_entry(tmp, struct cifsFileInfo, tlist);
		open_file->invalidHandle = true;
		open_file->oplock_break_cancelled = true;
	}
	spin_unlock(&tcon->open_file_lock);

	invalidate_all_cached_dirs(tcon, true);
	spin_lock(&tcon->tc_lock);
	if (tcon->status == TID_IN_FILES_INVALIDATE)
		tcon->status = TID_NEED_TCON;
	spin_unlock(&tcon->tc_lock);

	/*
	 * BB Add call to evict_inodes(sb) for all superblocks mounted
	 * to this tcon.
	 */
}

static inline int cifs_convert_flags(unsigned int oflags, int rdwr_for_fscache)
{
	int flags = 0;

	if (oflags & O_TMPFILE)
		flags |= DELETE;

	if ((oflags & O_ACCMODE) == O_RDONLY)
		return flags | GENERIC_READ;
	if ((oflags & O_ACCMODE) == O_WRONLY) {
		return flags | (rdwr_for_fscache == 1 ?
				(GENERIC_READ | GENERIC_WRITE) : GENERIC_WRITE);
	}
	if ((oflags & O_ACCMODE) == O_RDWR) {
		/* GENERIC_ALL is too much permission to request
		   can cause unnecessary access denied on create */
		/* return GENERIC_ALL; */
		return flags | GENERIC_READ | GENERIC_WRITE;
	}

	return flags | READ_CONTROL | FILE_WRITE_ATTRIBUTES |
		FILE_READ_ATTRIBUTES | FILE_WRITE_EA | FILE_APPEND_DATA |
		FILE_WRITE_DATA | FILE_READ_DATA;
}

#ifdef CONFIG_CIFS_ALLOW_INSECURE_LEGACY
static u32 cifs_posix_convert_flags(unsigned int flags)
{
	u32 posix_flags = 0;

	if ((flags & O_ACCMODE) == O_RDONLY)
		posix_flags = SMB_O_RDONLY;
	else if ((flags & O_ACCMODE) == O_WRONLY)
		posix_flags = SMB_O_WRONLY;
	else if ((flags & O_ACCMODE) == O_RDWR)
		posix_flags = SMB_O_RDWR;

	if (flags & O_CREAT) {
		posix_flags |= SMB_O_CREAT;
		if (flags & O_EXCL)
			posix_flags |= SMB_O_EXCL;
	} else if (flags & O_EXCL)
		cifs_dbg(FYI, "Application %s pid %d has incorrectly set O_EXCL flag but not O_CREAT on file open. Ignoring O_EXCL\n",
			 current->comm, current->tgid);

	if (flags & O_TRUNC)
		posix_flags |= SMB_O_TRUNC;
	/* be safe and imply O_SYNC for O_DSYNC */
	if (flags & O_DSYNC)
		posix_flags |= SMB_O_SYNC;
	if (flags & O_DIRECTORY)
		posix_flags |= SMB_O_DIRECTORY;
	if (flags & O_NOFOLLOW)
		posix_flags |= SMB_O_NOFOLLOW;
	if (flags & O_DIRECT)
		posix_flags |= SMB_O_DIRECT;

	return posix_flags;
}
#endif /* CONFIG_CIFS_ALLOW_INSECURE_LEGACY */

static inline int cifs_get_disposition(unsigned int flags)
{
	if ((flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL))
		return FILE_CREATE;
	else if ((flags & (O_CREAT | O_TRUNC)) == (O_CREAT | O_TRUNC))
		return FILE_OVERWRITE_IF;
	else if ((flags & O_CREAT) == O_CREAT)
		return FILE_OPEN_IF;
	else if ((flags & O_TRUNC) == O_TRUNC)
		return FILE_OVERWRITE;
	else
		return FILE_OPEN;
}

#ifdef CONFIG_CIFS_ALLOW_INSECURE_LEGACY
int cifs_posix_open(const char *full_path, struct inode **pinode,
			struct super_block *sb, int mode, unsigned int f_flags,
			__u32 *poplock, __u16 *pnetfid, unsigned int xid)
{
	int rc;
	FILE_UNIX_BASIC_INFO *presp_data;
	__u32 posix_flags = 0;
	struct cifs_sb_info *cifs_sb = CIFS_SB(sb);
	struct cifs_fattr fattr;
	struct tcon_link *tlink;
	struct cifs_tcon *tcon;

	cifs_dbg(FYI, "posix open %s\n", full_path);

	presp_data = kzalloc_obj(FILE_UNIX_BASIC_INFO);
	if (presp_data == NULL)
		return -ENOMEM;

	tlink = cifs_sb_tlink(cifs_sb);
	if (IS_ERR(tlink)) {
		rc = PTR_ERR(tlink);
		goto posix_open_ret;
	}

	tcon = tlink_tcon(tlink);
	mode &= ~current_umask();

	posix_flags = cifs_posix_convert_flags(f_flags);
	rc = CIFSPOSIXCreate(xid, tcon, posix_flags, mode, pnetfid, presp_data,
			     poplock, full_path, cifs_remap(cifs_sb));
	cifs_put_tlink(tlink);

	if (rc)
		goto posix_open_ret;

	if (presp_data->Type == cpu_to_le32(-1))
		goto posix_open_ret; /* open ok, caller does qpathinfo */

	if (!pinode)
		goto posix_open_ret; /* caller does not need info */

	cifs_unix_basic_to_fattr(&fattr, presp_data, cifs_sb);

	/* get new inode and set it up */
	if (*pinode == NULL) {
		cifs_fill_uniqueid(sb, &fattr);
		*pinode = cifs_iget(sb, &fattr);
		if (!*pinode) {
			rc = -ENOMEM;
			goto posix_open_ret;
		}
	} else {
		cifs_revalidate_mapping(*pinode);
		rc = cifs_fattr_to_inode(*pinode, &fattr, false);
	}

posix_open_ret:
	kfree(presp_data);
	return rc;
}
#endif /* CONFIG_CIFS_ALLOW_INSECURE_LEGACY */

static int cifs_nt_open(const char *full_path, struct inode *inode, struct cifs_sb_info *cifs_sb,
			struct cifs_tcon *tcon, unsigned int f_flags, __u32 *oplock,
			struct cifs_fid *fid, unsigned int xid, struct cifs_open_info_data *buf)
{
	int rc;
	int desired_access;
	int disposition;
	int create_options = CREATE_NOT_DIR;
	struct TCP_Server_Info *server = tcon->ses->server;
	struct cifs_open_parms oparms;
	int rdwr_for_fscache = 0;

	if (!server->ops->open)
		return -ENOSYS;

	/* If we're caching, we need to be able to fill in around partial writes. */
	if (cifs_fscache_enabled(inode) && (f_flags & O_ACCMODE) == O_WRONLY)
		rdwr_for_fscache = 1;

	desired_access = cifs_convert_flags(f_flags, rdwr_for_fscache);

/*********************************************************************
 *  open flag mapping table:
 *
 *	POSIX Flag            CIFS Disposition
 *	----------            ----------------
 *	O_CREAT               FILE_OPEN_IF
 *	O_CREAT | O_EXCL      FILE_CREATE
 *	O_CREAT | O_TRUNC     FILE_OVERWRITE_IF
 *	O_TRUNC               FILE_OVERWRITE
 *	none of the above     FILE_OPEN
 *
 *	Note that there is not a direct match between disposition
 *	FILE_SUPERSEDE (ie create whether or not file exists although
 *	O_CREAT | O_TRUNC is similar but truncates the existing
 *	file rather than creating a new file as FILE_SUPERSEDE does
 *	(which uses the attributes / metadata passed in on open call)
 *?
 *?  O_SYNC is a reasonable match to CIFS writethrough flag
 *?  and the read write flags match reasonably.  O_LARGEFILE
 *?  is irrelevant because largefile support is always used
 *?  by this client. Flags O_APPEND, O_DIRECT, O_DIRECTORY,
 *	 O_FASYNC, O_NOFOLLOW, O_NONBLOCK need further investigation
 *********************************************************************/

	disposition = cifs_get_disposition(f_flags);
	/* BB pass O_SYNC flag through on file attributes .. BB */
	create_options |= cifs_open_create_options(f_flags, create_options);

retry_open:
	oparms = (struct cifs_open_parms) {
		.tcon = tcon,
		.cifs_sb = cifs_sb,
		.desired_access = desired_access,
		.create_options = cifs_create_options(cifs_sb, create_options),
		.disposition = disposition,
		.path = full_path,
		.fid = fid,
	};

	rc = server->ops->open(xid, &oparms, oplock, buf);
	if (rc) {
		if (rc == -EACCES && rdwr_for_fscache == 1) {
			desired_access = cifs_convert_flags(f_flags, 0);
			rdwr_for_fscache = 2;
			goto retry_open;
		}
		return rc;
	}
	if (rdwr_for_fscache == 2)
		cifs_invalidate_cache(inode, FSCACHE_INVAL_DIO_WRITE);

	if (server->vals->protocol_id > SMB20_PROT_ID &&
	    *oplock != SMB2_OPLOCK_LEVEL_NONE)
		CIFS_I(inode)->lease_granted = true;

	/* TODO: Add support for calling posix query info but with passing in fid */
	if (tcon->unix_ext)
		rc = cifs_get_inode_info_unix(&inode, full_path, inode->i_sb,
					      xid);
	else
		rc = cifs_get_inode_info(&inode, full_path, buf, inode->i_sb,
					 xid, fid);

	if (rc) {
		server->ops->close(xid, tcon, fid);
		if (rc == -ESTALE)
			rc = -EOPENSTALE;
	}

	return rc;
}

static bool
cifs_has_mand_locks(struct cifsInodeInfo *cinode)
{
	struct cifs_fid_locks *cur;
	bool has_locks = false;

	down_read(&cinode->lock_sem);
	list_for_each_entry(cur, &cinode->llist, llist) {
		if (!list_empty(&cur->locks)) {
			has_locks = true;
			break;
		}
	}
	up_read(&cinode->lock_sem);
	return has_locks;
}

void
cifs_down_write(struct rw_semaphore *sem)
{
	while (!down_write_trylock(sem))
		msleep(10);
}

static void cifsFileInfo_put_work(struct work_struct *work);
void serverclose_work(struct work_struct *work);

struct cifsFileInfo *cifs_new_fileinfo(struct cifs_fid *fid, struct file *file,
				       struct tcon_link *tlink, __u32 oplock,
				       const char *symlink_target)
{
	struct dentry *dentry = file_dentry(file);
	struct inode *inode = d_inode(dentry);
	struct cifsInodeInfo *cinode = CIFS_I(inode);
	struct cifsFileInfo *cfile;
	struct cifs_fid_locks *fdlocks;
	struct cifs_tcon *tcon = tlink_tcon(tlink);
	struct TCP_Server_Info *server = tcon->ses->server;

	cfile = kzalloc_obj(struct cifsFileInfo);
	if (cfile == NULL)
		return cfile;

	fdlocks = kzalloc_obj(struct cifs_fid_locks);
	if (!fdlocks) {
		kfree(cfile);
		return NULL;
	}

	if (symlink_target) {
		cfile->symlink_target = kstrdup(symlink_target, GFP_KERNEL);
		if (!cfile->symlink_target) {
			kfree(fdlocks);
			kfree(cfile);
			return NULL;
		}
	}

	INIT_LIST_HEAD(&fdlocks->locks);
	fdlocks->cfile = cfile;
	cfile->llist = fdlocks;

	cfile->count = 1;
	cfile->pid = current->tgid;
	cfile->uid = current_fsuid();
	cfile->dentry = dget(dentry);
	cfile->f_flags = file->f_flags;
	cfile->invalidHandle = false;
	cfile->deferred_close_scheduled = false;
	cfile->status_file_deleted = file->f_flags & O_TMPFILE;
	cfile->tlink = cifs_get_tlink(tlink);
	INIT_WORK(&cfile->oplock_break, cifs_oplock_break);
	INIT_WORK(&cfile->put, cifsFileInfo_put_work);
	INIT_WORK(&cfile->serverclose, serverclose_work);
	INIT_DELAYED_WORK(&cfile->deferred, smb2_deferred_work_close);
	mutex_init(&cfile->fh_mutex);
	spin_lock_init(&cfile->file_info_lock);

	/*
	 * If the server returned a read oplock and we have mandatory brlocks,
	 * set oplock level to None.
	 */
	if (server->ops->is_read_op(oplock) && cifs_has_mand_locks(cinode)) {
		cifs_dbg(FYI, "Reset oplock val from read to None due to mand locks\n");
		oplock = 0;
	}

	cifs_down_write(&cinode->lock_sem);
	list_add(&fdlocks->llist, &cinode->llist);
	up_write(&cinode->lock_sem);

	spin_lock(&tcon->open_file_lock);
	if (fid->pending_open->oplock != CIFS_OPLOCK_NO_CHANGE && oplock)
		oplock = fid->pending_open->oplock;
	list_del(&fid->pending_open->olist);

	list_add(&cfile->tlist, &tcon->openFileList);
	atomic_inc(&tcon->num_local_opens);

	/* if readable file instance put first in list*/
	spin_lock(&cinode->open_file_lock);
	if (file->f_flags & O_TMPFILE)
		set_bit(CIFS_INO_TMPFILE, &cinode->flags);
	fid->purge_cache = false;
	server->ops->set_fid(cfile, fid, oplock);

	if (file->f_mode & FMODE_READ)
		list_add(&cfile->flist, &cinode->openFileList);
	else
		list_add_tail(&cfile->flist, &cinode->openFileList);
	spin_unlock(&cinode->open_file_lock);
	spin_unlock(&tcon->open_file_lock);

	if (fid->purge_cache)
		cifs_zap_mapping(inode);

	file->private_data = cfile;
	return cfile;
}

struct cifsFileInfo *
cifsFileInfo_get(struct cifsFileInfo *cifs_file)
{
	spin_lock(&cifs_file->file_info_lock);
	cifsFileInfo_get_locked(cifs_file);
	spin_unlock(&cifs_file->file_info_lock);
	return cifs_file;
}

static void cifsFileInfo_put_final(struct cifsFileInfo *cifs_file)
{
	struct inode *inode = d_inode(cifs_file->dentry);
	struct cifsInodeInfo *cifsi = CIFS_I(inode);
	struct cifsLockInfo *li, *tmp;

	/*
	 * Delete any outstanding lock records. We'll lose them when the file
	 * is closed anyway.
	 */
	cifs_down_write(&cifsi->lock_sem);
	list_for_each_entry_safe(li, tmp, &cifs_file->llist->locks, llist) {
		list_del(&li->llist);
		cifs_del_lock_waiters(li);
		kfree(li);
	}
	list_del(&cifs_file->llist->llist);
	kfree(cifs_file->llist);
	up_write(&cifsi->lock_sem);

	cifs_put_tlink(cifs_file->tlink);
	dput(cifs_file->dentry);
	kfree(cifs_file->symlink_target);
	kfree(cifs_file);
}

static void cifsFileInfo_put_work(struct work_struct *work)
{
	struct cifsFileInfo *cifs_file = container_of(work,
			struct cifsFileInfo, put);

	cifsFileInfo_put_final(cifs_file);
}

void serverclose_work(struct work_struct *work)
{
	struct cifsFileInfo *cifs_file = container_of(work,
			struct cifsFileInfo, serverclose);

	struct cifs_tcon *tcon = tlink_tcon(cifs_file->tlink);

	struct TCP_Server_Info *server = tcon->ses->server;
	int rc = 0;
	int retries = 0;
	int MAX_RETRIES = 4;

	do {
		if (server->ops->close_getattr)
			rc = server->ops->close_getattr(0, tcon, cifs_file);
		else if (server->ops->close)
			rc = server->ops->close(0, tcon, &cifs_file->fid);

		if (rc == -EBUSY || rc == -EAGAIN) {
			retries++;
			msleep(250);
		}
	} while ((rc == -EBUSY || rc == -EAGAIN) && (retries < MAX_RETRIES)
	);

	if (retries == MAX_RETRIES)
		pr_warn("Serverclose failed %d times, giving up\n", MAX_RETRIES);

	if (cifs_file->offload)
		queue_work(fileinfo_put_wq, &cifs_file->put);
	else
		cifsFileInfo_put_final(cifs_file);
}

/**
 * cifsFileInfo_put - release a reference of file priv data
 *
 * Always potentially wait for oplock handler. See _cifsFileInfo_put().
 *
 * @cifs_file:	cifs/smb3 specific info (eg refcounts) for an open file
 */
void cifsFileInfo_put(struct cifsFileInfo *cifs_file)
{
	_cifsFileInfo_put(cifs_file, true, true);
}

/**
 * _cifsFileInfo_put - release a reference of file priv data
 *
 * This may involve closing the filehandle @cifs_file out on the
 * server. Must be called without holding tcon->open_file_lock,
 * cinode->open_file_lock and cifs_file->file_info_lock.
 *
 * If @wait_for_oplock_handler is true and we are releasing the last
 * reference, wait for any running oplock break handler of the file
 * and cancel any pending one.
 *
 * @cifs_file:	cifs/smb3 specific info (eg refcounts) for an open file
 * @wait_oplock_handler: must be false if called from oplock_break_handler
 * @offload:	not offloaded on close and oplock breaks
 *
 */
void _cifsFileInfo_put(struct cifsFileInfo *cifs_file,
		       bool wait_oplock_handler, bool offload)
{
	struct inode *inode = d_inode(cifs_file->dentry);
	struct cifs_tcon *tcon = tlink_tcon(cifs_file->tlink);
	struct TCP_Server_Info *server = tcon->ses->server;
	struct cifsInodeInfo *cifsi = CIFS_I(inode);
	struct super_block *sb = inode->i_sb;
	struct cifs_sb_info *cifs_sb = CIFS_SB(sb);
	struct cifs_fid fid = {};
	struct cifs_pending_open open;
	bool oplock_break_cancelled;
	bool serverclose_offloaded = false;

	spin_lock(&tcon->open_file_lock);
	spin_lock(&cifsi->open_file_lock);
	spin_lock(&cifs_file->file_info_lock);

	cifs_file->offload = offload;
	if (--cifs_file->count > 0) {
		spin_unlock(&cifs_file->file_info_lock);
		spin_unlock(&cifsi->open_file_lock);
		spin_unlock(&tcon->open_file_lock);
		return;
	}
	spin_unlock(&cifs_file->file_info_lock);

	if (server->ops->get_lease_key)
		server->ops->get_lease_key(inode, &fid);

	/* store open in pending opens to make sure we don't miss lease break */
	cifs_add_pending_open_locked(&fid, cifs_file->tlink, &open);

	/* remove it from the lists */
	list_del(&cifs_file->flist);
	list_del(&cifs_file->tlist);
	atomic_dec(&tcon->num_local_opens);

	if (list_empty(&cifsi->openFileList)) {
		cifs_dbg(FYI, "closing last open instance for inode %p\n",
			 d_inode(cifs_file->dentry));
		/*
		 * In strict cache mode we need invalidate mapping on the last
		 * close  because it may cause a error when we open this file
		 * again and get at least level II oplock.
		 */
		if (cifs_sb_flags(cifs_sb) & CIFS_MOUNT_STRICT_IO)
			set_bit(CIFS_INO_INVALID_MAPPING, &cifsi->flags);
		cifs_set_oplock_level(cifsi, 0);
	}

	if (OPEN_FMODE(cifs_file->f_flags) & FMODE_WRITE) {
		/* Stamp while open_file_lock is held; covers all close paths
		 * including background I/O. Pairs with smp_load_acquire() in
		 * is_size_safe_to_change().
		 */
		smp_store_release(&cifsi->time_last_write, jiffies);
	}

	spin_unlock(&cifsi->open_file_lock);
	spin_unlock(&tcon->open_file_lock);

	oplock_break_cancelled = wait_oplock_handler ?
		cancel_work_sync(&cifs_file->oplock_break) : false;

	if (!tcon->need_reconnect && !cifs_file->invalidHandle) {
		struct TCP_Server_Info *server = tcon->ses->server;
		unsigned int xid;
		int rc = 0;

		xid = get_xid();
		if (server->ops->close_getattr)
			rc = server->ops->close_getattr(xid, tcon, cifs_file);
		else if (server->ops->close)
			rc = server->ops->close(xid, tcon, &cifs_file->fid);
		_free_xid(xid);

		if (rc == -EBUSY || rc == -EAGAIN) {
			// Server close failed, hence offloading it as an async op
			queue_work(serverclose_wq, &cifs_file->serverclose);
			serverclose_offloaded = true;
		}
	}

	if (oplock_break_cancelled)
		cifs_done_oplock_break(cifsi);

	cifs_del_pending_open(&open);

	// if serverclose has been offloaded to wq (on failure), it will
	// handle offloading put as well. If serverclose not offloaded,
	// we need to handle offloading put here.
	if (!serverclose_offloaded) {
		if (offload)
			queue_work(fileinfo_put_wq, &cifs_file->put);
		else
			cifsFileInfo_put_final(cifs_file);
	}
}

int cifs_file_flush(const unsigned int xid, struct inode *inode,
		    struct cifsFileInfo *cfile)
{
	struct cifs_sb_info *cifs_sb = CIFS_SB(inode);
	struct cifs_tcon *tcon;
	int rc;

	if (cifs_sb_flags(cifs_sb) & CIFS_MOUNT_NOSSYNC)
		return 0;

	if (cfile && (OPEN_FMODE(cfile->f_flags) & FMODE_WRITE)) {
		tcon = tlink_tcon(cfile->tlink);
		return tcon->ses->server->ops->flush(xid, tcon,
						     &cfile->fid);
	}
	rc = cifs_get_writable_file(CIFS_I(inode), FIND_ANY, &cfile);
	if (!rc) {
		tcon = tlink_tcon(cfile->tlink);
		rc = tcon->ses->server->ops->flush(xid, tcon, &cfile->fid);
		cifsFileInfo_put(cfile);
	} else if (rc == -EBADF) {
		rc = 0;
	}
	return rc;
}

static int cifs_do_truncate(const unsigned int xid, struct dentry *dentry)
{
	struct cifsInodeInfo *cinode = CIFS_I(d_inode(dentry));
	struct inode *inode = d_inode(dentry);
	struct cifsFileInfo *cfile = NULL;
	struct TCP_Server_Info *server;
	struct cifs_tcon *tcon;
	int rc;

	rc = inode_lock_killable(inode);
	if (rc)
		return -ERESTARTSYS;

	filemap_invalidate_lock(inode->i_mapping);

	rc = filemap_write_and_wait(inode->i_mapping);
	if (is_interrupt_error(rc)) {
		rc = -ERESTARTSYS;
		goto out;
	}
	mapping_set_error(inode->i_mapping, rc);

	netfs_wait_for_outstanding_io(inode);

	cfile = find_writable_file(cinode, FIND_FSUID_ONLY);
	rc = cifs_file_flush(xid, inode, cfile);
	if (!rc) {
		if (cfile) {
			struct netfs_inode *ictx = netfs_inode(inode);
			loff_t old_size = i_size_read(inode);

			tcon = tlink_tcon(cfile->tlink);
			server = tcon->ses->server;
			netfs_wb_begin(ictx, false);
			rc = server->ops->set_file_size(xid, tcon,
							cfile, 0, false);
			if (!rc) {
				netfs_resize_file(&cinode->netfs, 0, true);
				cifs_setsize(inode, old_size, 0);
				cifs_invalidate_cache(inode, 0);
			}
			netfs_wb_end(ictx);
		} else {
			/*
			 * No cached handle; evict stale pages so they can't
			 * be served after the file is later extended; let
			 * the server's O_TRUNC open response set the i_size
			 */
			truncate_inode_pages(inode->i_mapping, 0);
			cifs_invalidate_cache(inode, 0);
		}
	}

out:
	filemap_invalidate_unlock(inode->i_mapping);
	inode_unlock(inode);
	if (cfile)
		cifsFileInfo_put(cfile);
	return rc;
}

int cifs_open(struct inode *inode, struct file *file)

{
	struct cifs_sb_info *cifs_sb = CIFS_SB(inode);
	struct cifs_open_info_data data = {};
	struct cifsFileInfo *cfile = NULL;
	struct TCP_Server_Info *server;
	struct cifs_pending_open open;
	bool posix_open_ok = false;
	struct cifs_fid fid = {};
	struct tcon_link *tlink;
	struct cifs_tcon *tcon;
	const char *full_path;
	unsigned int sbflags;
	int rc = -EACCES;
	unsigned int xid;
	__u32 oplock;
	void *page;

	xid = get_xid();

	if (unlikely(cifs_forced_shutdown(cifs_sb))) {
		free_xid(xid);
		return smb_EIO(smb_eio_trace_forced_shutdown);
	}

	tlink = cifs_sb_tlink(cifs_sb);
	if (IS_ERR(tlink)) {
		free_xid(xid);
		return PTR_ERR(tlink);
	}
	tcon = tlink_tcon(tlink);
	server = tcon->ses->server;

	page = alloc_dentry_path();
	full_path = build_path_from_dentry(file_dentry(file), page);
	if (IS_ERR(full_path)) {
		rc = PTR_ERR(full_path);
		goto out;
	}

	cifs_dbg(FYI, "inode = 0x%p file flags are 0x%x for %s\n",
		 inode, file->f_flags, full_path);

	sbflags = cifs_sb_flags(cifs_sb);
	if ((file->f_flags & O_DIRECT) && (sbflags & CIFS_MOUNT_STRICT_IO)) {
		if (sbflags & CIFS_MOUNT_NO_BRL)
			file->f_op = &cifs_file_direct_nobrl_ops;
		else
			file->f_op = &cifs_file_direct_ops;
	}

	if (file->f_flags & O_TRUNC) {
		rc = cifs_do_truncate(xid, file_dentry(file));
		if (rc)
			goto out;
	}

	/* Get the cached handle as SMB2 close is deferred */
	if (OPEN_FMODE(file->f_flags) & FMODE_WRITE) {
		rc = __cifs_get_writable_file(CIFS_I(inode),
					      FIND_FSUID_ONLY |
					      FIND_NO_PENDING_DELETE |
					      FIND_OPEN_FLAGS,
					      file->f_flags, &cfile);
	} else {
		cfile = __find_readable_file(CIFS_I(inode),
					     FIND_NO_PENDING_DELETE |
					     FIND_OPEN_FLAGS,
					     file->f_flags);
		rc = cfile ? 0 : -ENOENT;
	}
	if (rc == 0) {
		trace_smb3_open_cached(xid, tcon->tid, tcon->ses->Suid,
				       cfile->fid.persistent_fid,
				       file->f_flags, cfile->f_flags);
		file->private_data = cfile;
		spin_lock(&CIFS_I(inode)->deferred_lock);
		cifs_del_deferred_close(cfile);
		spin_unlock(&CIFS_I(inode)->deferred_lock);
		goto use_cache;
	}
	/* hard link on the deferred close file */
	rc = cifs_get_hardlink_path(tcon, inode, file);
	if (rc)
		cifs_close_deferred_file(CIFS_I(inode));

	if (server->oplocks)
		oplock = REQ_OPLOCK;
	else
		oplock = 0;

#ifdef CONFIG_CIFS_ALLOW_INSECURE_LEGACY
	if (!tcon->broken_posix_open && tcon->unix_ext &&
	    cap_unix(tcon->ses) && (CIFS_UNIX_POSIX_PATH_OPS_CAP &
				le64_to_cpu(tcon->fsUnixInfo.Capability))) {
		/* can not refresh inode info since size could be stale */
		rc = cifs_posix_open(full_path, &inode, inode->i_sb,
				cifs_sb->ctx->file_mode /* ignored */,
				file->f_flags, &oplock, &fid.netfid, xid);
		if (rc == 0) {
			cifs_dbg(FYI, "posix open succeeded\n");
			posix_open_ok = true;
		} else if ((rc == -EINVAL) || (rc == -EOPNOTSUPP)) {
			scoped_guard(spinlock, &tcon->ses->ses_lock) {
				if (tcon->ses->serverNOS) {
					cifs_dbg(VFS, "server %s of type %s returned unexpected error on SMB posix open, disabling posix open support. Check if server update available.\n",
						 tcon->ses->ip_addr,
						 tcon->ses->serverNOS);
				}
			}
			tcon->broken_posix_open = true;
		} else if ((rc != -EIO) && (rc != -EREMOTE) &&
			 (rc != -EOPNOTSUPP)) /* path not found or net err */
			goto out;
		/*
		 * Else fallthrough to retry open the old way on network i/o
		 * or DFS errors.
		 */
	}
#endif /* CONFIG_CIFS_ALLOW_INSECURE_LEGACY */

	if (server->ops->get_lease_key)
		server->ops->get_lease_key(inode, &fid);

	cifs_add_pending_open(&fid, tlink, &open);

	if (!posix_open_ok) {
		if (server->ops->get_lease_key)
			server->ops->get_lease_key(inode, &fid);

		rc = cifs_nt_open(full_path, inode, cifs_sb, tcon, file->f_flags, &oplock, &fid,
				  xid, &data);
		if (rc) {
			cifs_del_pending_open(&open);
			goto out;
		}
	}

	cfile = cifs_new_fileinfo(&fid, file, tlink, oplock, data.symlink_target);
	if (cfile == NULL) {
		if (server->ops->close)
			server->ops->close(xid, tcon, &fid);
		cifs_del_pending_open(&open);
		rc = -ENOMEM;
		goto out;
	}

#ifdef CONFIG_CIFS_ALLOW_INSECURE_LEGACY
	if ((oplock & CIFS_CREATE_ACTION) && !posix_open_ok && tcon->unix_ext) {
		/*
		 * Time to set mode which we can not set earlier due to
		 * problems creating new read-only files.
		 */
		struct cifs_unix_set_info_args args = {
			.mode	= inode->i_mode,
			.uid	= INVALID_UID, /* no change */
			.gid	= INVALID_GID, /* no change */
			.ctime	= NO_CHANGE_64,
			.atime	= NO_CHANGE_64,
			.mtime	= NO_CHANGE_64,
			.device	= 0,
		};
		CIFSSMBUnixSetFileInfo(xid, tcon, &args, fid.netfid,
				       cfile->pid);
	}
#endif /* CONFIG_CIFS_ALLOW_INSECURE_LEGACY */

use_cache:
	fscache_use_cookie(cifs_inode_cookie(file_inode(file)),
			   file->f_mode & FMODE_WRITE);
	if (!(file->f_flags & O_DIRECT))
		goto out;
	if ((file->f_flags & (O_ACCMODE | O_APPEND)) == O_RDONLY)
		goto out;
	cifs_invalidate_cache(file_inode(file), FSCACHE_INVAL_DIO_WRITE);

out:
	free_dentry_path(page);
	free_xid(xid);
	cifs_put_tlink(tlink);
	cifs_free_open_info(&data);
	return rc;
}

#ifdef CONFIG_CIFS_ALLOW_INSECURE_LEGACY
static int cifs_push_posix_locks(struct cifsFileInfo *cfile);
#endif /* CONFIG_CIFS_ALLOW_INSECURE_LEGACY */

/*
 * Try to reacquire byte range locks that were released when session
 * to server was lost.
 */
static int
cifs_relock_file(struct cifsFileInfo *cfile)
{
	struct cifsInodeInfo *cinode = CIFS_I(d_inode(cfile->dentry));
	struct cifs_tcon *tcon = tlink_tcon(cfile->tlink);
	int rc = 0;
#ifdef CONFIG_CIFS_ALLOW_INSECURE_LEGACY
	struct cifs_sb_info *cifs_sb = CIFS_SB(cinode);
#endif /* CONFIG_CIFS_ALLOW_INSECURE_LEGACY */

	down_read_nested(&cinode->lock_sem, SINGLE_DEPTH_NESTING);
	if (cinode->can_cache_brlcks) {
		/* can cache locks - no need to relock */
		up_read(&cinode->lock_sem);
		return rc;
	}

#ifdef CONFIG_CIFS_ALLOW_INSECURE_LEGACY
	if (cap_unix(tcon->ses) &&
	    (CIFS_UNIX_FCNTL_CAP & le64_to_cpu(tcon->fsUnixInfo.Capability)) &&
	    ((cifs_sb_flags(cifs_sb) & CIFS_MOUNT_NOPOSIXBRL) == 0))
		rc = cifs_push_posix_locks(cfile);
	else
#endif /* CONFIG_CIFS_ALLOW_INSECURE_LEGACY */
		rc = tcon->ses->server->ops->push_mand_locks(cfile);

	up_read(&cinode->lock_sem);
	return rc;
}

static bool reopen_aborted(struct cifs_tcon *tcon, int aborts)
{
	struct TCP_Server_Info *server;

	if (atomic_read(&tcon->umount_aborts) == aborts)
		return false;
	server = cifs_pick_channel(tcon->ses);
	return server && READ_ONCE(server->tcpStatus) == CifsNeedReconnect;
}

static int
cifs_reopen_file(struct cifsFileInfo *cfile, bool can_flush, unsigned int flags)
{
	int rc = -EACCES;
	unsigned int xid;
	__u32 oplock;
	struct cifs_sb_info *cifs_sb;
	struct cifs_tcon *tcon;
	struct TCP_Server_Info *server;
	struct cifsInodeInfo *cinode;
	struct inode *inode;
	void *page;
	const char *full_path;
	int desired_access;
	int disposition = FILE_OPEN;
	int create_options = CREATE_NOT_DIR;
	struct cifs_open_parms oparms;
	int rdwr_for_fscache = 0;
	int aborts;
	bool fresh;

	tcon = tlink_tcon(cfile->tlink);
	aborts = atomic_read(&tcon->umount_aborts);
	xid = get_xid();
	if (!(flags & CIFS_REOPEN_NOWAIT)) {
		mutex_lock(&cfile->fh_mutex);
	} else if (!mutex_trylock(&cfile->fh_mutex)) {
		free_xid(xid);
		return -EAGAIN;
	}
	if (!cfile->invalidHandle) {
		mutex_unlock(&cfile->fh_mutex);
		free_xid(xid);
		return 0;
	}
	if (reopen_aborted(tcon, aborts)) {
		mutex_unlock(&cfile->fh_mutex);
		free_xid(xid);
		return -EHOSTDOWN;
	}

	inode = d_inode(cfile->dentry);
	cifs_sb = CIFS_SB(inode->i_sb);
	server = tcon->ses->server;

	/*
	 * Can not grab rename sem here because various ops, including those
	 * that already have the rename sem can end up causing writepage to get
	 * called and if the server was down that means we end up here, and we
	 * can never tell if the caller already has the rename_sem.
	 */
	page = alloc_dentry_path();
	full_path = build_path_from_dentry(cfile->dentry, page);
	if (IS_ERR(full_path)) {
		mutex_unlock(&cfile->fh_mutex);
		free_dentry_path(page);
		free_xid(xid);
		return PTR_ERR(full_path);
	}

	cifs_dbg(FYI, "inode = 0x%p file flags 0x%x for %s\n",
		 inode, cfile->f_flags, full_path);

	if (tcon->ses->server->oplocks)
		oplock = REQ_OPLOCK;
	else
		oplock = 0;

#ifdef CONFIG_CIFS_ALLOW_INSECURE_LEGACY
	if (tcon->unix_ext && cap_unix(tcon->ses) &&
	    (CIFS_UNIX_POSIX_PATH_OPS_CAP &
				le64_to_cpu(tcon->fsUnixInfo.Capability))) {
		/*
		 * O_CREAT, O_EXCL and O_TRUNC already had their effect on the
		 * original open. Must mask them off for a reopen.
		 */
		unsigned int oflags = cfile->f_flags &
						~(O_CREAT | O_EXCL | O_TRUNC);

		rc = cifs_posix_open(full_path, NULL, inode->i_sb,
				     cifs_sb->ctx->file_mode /* ignored */,
				     oflags, &oplock, &cfile->fid.netfid, xid);
		if (rc == 0) {
			cifs_dbg(FYI, "posix reopen succeeded\n");
			oparms.reconnect = true;
			goto reopen_success;
		}
		/*
		 * fallthrough to retry open the old way on errors, especially
		 * in the reconnect path it is important to retry hard
		 */
	}
#endif /* CONFIG_CIFS_ALLOW_INSECURE_LEGACY */

	/* If we're caching, we need to be able to fill in around partial writes. */
	if (cifs_fscache_enabled(inode) && (cfile->f_flags & O_ACCMODE) == O_WRONLY)
		rdwr_for_fscache = 1;

	if (cfile->reopen_replay && rdwr_for_fscache == 1 &&
	    !(cfile->reopen_access & GENERIC_READ))
		rdwr_for_fscache = 2;

	desired_access = cifs_convert_flags(cfile->f_flags, rdwr_for_fscache);
	create_options |= cifs_open_create_options(cfile->f_flags,
						   create_options);

	if (server->ops->get_lease_key)
		server->ops->get_lease_key(inode, &cfile->fid);

retry_open:
	fresh = cfile->reopen_fresh;
	oparms = (struct cifs_open_parms) {
		.tcon = tcon,
		.cifs_sb = cifs_sb,
		.desired_access = cfile->reopen_replay ?
				  cfile->reopen_access : desired_access,
		.create_options = cifs_create_options(cifs_sb, create_options),
		.disposition = disposition,
		.path = full_path,
		.fid = &cfile->fid,
		.reconnect = !fresh,
		.replay = cfile->reopen_replay,
		.pending = cfile->reopen_replay,
		.no_replay = !!(flags & CIFS_REOPEN_BOUND),
		.no_reconnect_wait = !!(flags & CIFS_REOPEN_NOWAIT),
	};

	/*
	 * Can not refresh inode by passing in file_info buf to be returned by
	 * ops->open and then calling get_inode_info with returned buf since
	 * file might have write behind data that needs to be flushed and server
	 * version of file size can be stale. If we knew for sure that inode was
	 * not dirty locally we could do this.
	 */
	if (reopen_aborted(tcon, aborts))
		rc = -EHOSTDOWN;
	else
		rc = server->ops->open(xid, &oparms, &oplock, NULL);
	if (rc == -ENOENT && !fresh && !oparms.reconnect && !oparms.pending) {
		/* durable handle timeout is expired - open the file again */
		fresh = true;
		oparms.desired_access = desired_access;
		oparms.replay = false;
		if (reopen_aborted(tcon, aborts))
			rc = -EHOSTDOWN;
		else
			rc = server->ops->open(xid, &oparms, &oplock, NULL);
	}
	cfile->reopen_fresh = rc && fresh;
	cfile->reopen_replay = rc && oparms.pending;
	if (cfile->reopen_replay)
		cfile->reopen_access = oparms.desired_access;
	/* indicate that we need to relock the file */
	if (fresh)
		oparms.reconnect = true;
	if (rc == -EACCES && rdwr_for_fscache == 1 && !oparms.pending) {
		desired_access = cifs_convert_flags(cfile->f_flags, 0);
		rdwr_for_fscache = 2;
		goto retry_open;
	}

	if (rc) {
		mutex_unlock(&cfile->fh_mutex);
		cifs_dbg(FYI, "cifs_reopen returned 0x%x\n", rc);
		cifs_dbg(FYI, "oplock: %d\n", oplock);
		goto reopen_error_exit;
	}

	if (rdwr_for_fscache == 2)
		cifs_invalidate_cache(inode, FSCACHE_INVAL_DIO_WRITE);

#ifdef CONFIG_CIFS_ALLOW_INSECURE_LEGACY
reopen_success:
#endif /* CONFIG_CIFS_ALLOW_INSECURE_LEGACY */
	/* pairs with smp_load_acquire() in __cifs_issue_write() */
	smp_store_release(&cfile->reopens, cfile->reopens + 1);
	cfile->invalidHandle = false;
	mutex_unlock(&cfile->fh_mutex);
	cinode = CIFS_I(inode);

	if (can_flush) {
		rc = filemap_write_and_wait(inode->i_mapping);
		if (!is_interrupt_error(rc))
			mapping_set_error(inode->i_mapping, rc);

		if (tcon->posix_extensions) {
			rc = smb311_posix_get_inode_info(&inode, full_path,
							 NULL, inode->i_sb, xid);
		} else if (tcon->unix_ext) {
			rc = cifs_get_inode_info_unix(&inode, full_path,
						      inode->i_sb, xid);
		} else {
			rc = cifs_get_inode_info(&inode, full_path, NULL,
						 inode->i_sb, xid, NULL);
		}
	}
	/*
	 * Else we are writing out data to server already and could deadlock if
	 * we tried to flush data, and since we do not know if we have data that
	 * would invalidate the current end of file on the server we can not go
	 * to the server to get the new inode info.
	 */

	/*
	 * If the server returned a read oplock and we have mandatory brlocks,
	 * set oplock level to None.
	 */
	if (server->ops->is_read_op(oplock) && cifs_has_mand_locks(cinode)) {
		cifs_dbg(FYI, "Reset oplock val from read to None due to mand locks\n");
		oplock = 0;
	}

	scoped_guard(spinlock, &cinode->open_file_lock)
		server->ops->set_fid(cfile, &cfile->fid, oplock);
	if (oparms.reconnect)
		cifs_relock_file(cfile);

reopen_error_exit:
	free_dentry_path(page);
	free_xid(xid);
	return rc;
}

void smb2_deferred_work_close(struct work_struct *work)
{
	struct cifsFileInfo *cfile = container_of(work,
			struct cifsFileInfo, deferred.work);
	struct cifsInodeInfo *cinode = CIFS_I(d_inode(cfile->dentry));

	spin_lock(&cinode->deferred_lock);
	cifs_del_deferred_close(cfile);
	cfile->deferred_close_scheduled = false;
	spin_unlock(&cinode->deferred_lock);
	_cifsFileInfo_put(cfile, true, false);
}

static bool
smb2_can_defer_close(struct inode *inode, struct cifs_deferred_close *dclose)
{
	struct cifs_sb_info *cifs_sb = CIFS_SB(inode->i_sb);
	struct cifsInodeInfo *cinode = CIFS_I(inode);
	unsigned int oplock = READ_ONCE(cinode->oplock);

	return cifs_sb->ctx->closetimeo && cinode->lease_granted && dclose &&
		(oplock == CIFS_CACHE_RHW_FLG || oplock == CIFS_CACHE_RH_FLG) &&
		!test_bit(CIFS_INO_CLOSE_ON_LOCK, &cinode->flags);

}

int cifs_close(struct inode *inode, struct file *file)
{
	struct cifsFileInfo *cfile;
	struct cifsInodeInfo *cinode = CIFS_I(inode);
	struct cifs_sb_info *cifs_sb = CIFS_SB(inode->i_sb);
	struct cifs_deferred_close *dclose;
	struct cifs_tcon *tcon;

	cifs_fscache_unuse_inode_cookie(inode, file->f_mode & FMODE_WRITE);

	if (file->private_data != NULL) {
		cfile = file->private_data;
		file->private_data = NULL;
		dclose = kmalloc_obj(struct cifs_deferred_close);
		if ((cfile->status_file_deleted == false) &&
		    (smb2_can_defer_close(inode, dclose))) {
			if (test_and_clear_bit(NETFS_ICTX_MODIFIED_ATTR, &cinode->netfs.flags)) {
				inode_set_mtime_to_ts(inode,
						      inode_set_ctime_current(inode));
			}
			spin_lock(&cinode->deferred_lock);
			cifs_add_deferred_close(cfile, dclose);
			if (cfile->deferred_close_scheduled &&
			    delayed_work_pending(&cfile->deferred)) {
				/*
				 * If there is no pending work, mod_delayed_work queues new work.
				 * So, Increase the ref count to avoid use-after-free.
				 */
				if (!mod_delayed_work(deferredclose_wq,
						&cfile->deferred, cifs_sb->ctx->closetimeo))
					cifsFileInfo_get(cfile);
			} else {
				/* Deferred close for files */
				tcon = tlink_tcon(cfile->tlink);
				trace_smb3_close_cached(tcon->tid, tcon->ses->Suid,
						cfile->fid.persistent_fid,
						cifs_sb->ctx->closetimeo);
				/*
				 * Each queued execution owns one reference.
				 * If nothing was queued, the reference of
				 * the closing file is dropped below.
				 */
				if (queue_delayed_work(deferredclose_wq,
						       &cfile->deferred,
						       cifs_sb->ctx->closetimeo)) {
					cfile->deferred_close_scheduled = true;
					spin_unlock(&cinode->deferred_lock);
					return 0;
				}
			}
			spin_unlock(&cinode->deferred_lock);
			_cifsFileInfo_put(cfile, true, false);
		} else {
			_cifsFileInfo_put(cfile, true, false);
			kfree(dclose);
		}
	}

	/* return code from the ->release op is always ignored */
	return 0;
}

bool
cifs_reopen_persistent_handles(struct cifs_tcon *tcon)
{
	struct cifsFileInfo *open_file, *tmp;
	struct cifs_sb_info *cifs_sb;
	LIST_HEAD(tmp_list);
	bool retry = false;
	int rc;

	if (!tcon->use_persistent || !tcon->need_reopen_files)
		return false;

	tcon->need_reopen_files = false;

	cifs_dbg(FYI, "Reopen persistent handles\n");

	/* list all files open on tree connection, reopen resilient handles  */
	spin_lock(&tcon->open_file_lock);
	list_for_each_entry(open_file, &tcon->openFileList, tlist) {
		if (!open_file->invalidHandle)
			continue;
		cifs_sb = CIFS_SB(open_file->dentry);
		cifsFileInfo_get(open_file);
		atomic_inc(&cifs_sb->outstanding_rreq);
		list_add_tail(&open_file->rlist, &tmp_list);
	}
	spin_unlock(&tcon->open_file_lock);

	list_for_each_entry_safe(open_file, tmp, &tmp_list, rlist) {
		cifs_sb = CIFS_SB(open_file->dentry);
		/* do not flush */
		rc = cifs_reopen_file(open_file, false,
				      CIFS_REOPEN_BOUND | CIFS_REOPEN_NOWAIT);
		if (rc) {
			tcon->need_reopen_files = true;
			retry |= is_replayable_error(rc);
		}
		list_del_init(&open_file->rlist);
		cifsFileInfo_put(open_file);
		if (atomic_dec_and_test(&cifs_sb->outstanding_rreq))
			wake_up_var(&cifs_sb->outstanding_rreq);
	}
	return retry;
}

int cifs_closedir(struct inode *inode, struct file *file)
{
	int rc = 0;
	unsigned int xid;
	struct cifsFileInfo *cfile = file->private_data;
	struct cifs_tcon *tcon;
	struct TCP_Server_Info *server;
	char *buf;

	cifs_dbg(FYI, "Closedir inode = 0x%p\n", inode);

	if (cfile == NULL)
		return rc;

	xid = get_xid();
	tcon = tlink_tcon(cfile->tlink);
	server = tcon->ses->server;

	cifs_dbg(FYI, "Freeing private data in close dir\n");
	spin_lock(&cfile->file_info_lock);
	if (server->ops->dir_needs_close(cfile)) {
		cfile->invalidHandle = true;
		spin_unlock(&cfile->file_info_lock);
		if (server->ops->close_dir)
			rc = server->ops->close_dir(xid, tcon, &cfile->fid);
		else
			rc = -ENOSYS;
		cifs_dbg(FYI, "Closing uncompleted readdir with rc %d\n", rc);
		/* not much we can do if it fails anyway, ignore rc */
		rc = 0;
	} else
		spin_unlock(&cfile->file_info_lock);

	buf = cfile->srch_inf.ntwrk_buf_start;
	if (buf) {
		cifs_dbg(FYI, "closedir free smb buf in srch struct\n");
		cfile->srch_inf.ntwrk_buf_start = NULL;
		if (cfile->srch_inf.smallBuf)
			cifs_small_buf_release(buf);
		else if (cfile->srch_inf.is_dynamic_buf)
			kfree(buf);
		else
			cifs_buf_release(buf);
	}

	cifs_put_tlink(cfile->tlink);
	kfree(file->private_data);
	file->private_data = NULL;
	/* BB can we lock the filestruct while this is going on? */
	free_xid(xid);
	return rc;
}

static struct cifsLockInfo *
cifs_lock_init(__u64 offset, __u64 length, __u8 type, __u16 flags,
	       fl_owner_t owner)
{
	struct cifsLockInfo *lock =
		kmalloc_obj(struct cifsLockInfo);
	if (!lock)
		return lock;
	lock->offset = offset;
	lock->length = length;
	lock->type = type;
	lock->pid = current->tgid;
	lock->owner = owner;
	lock->flags = flags;
	INIT_LIST_HEAD(&lock->blist);
	init_waitqueue_head(&lock->block_q);
	return lock;
}

void
cifs_del_lock_waiters(struct cifsLockInfo *lock)
{
	struct cifsLockInfo *li, *tmp;
	list_for_each_entry_safe(li, tmp, &lock->blist, blist) {
		list_del_init(&li->blist);
		wake_up(&li->block_q);
	}
}

#define CIFS_LOCK_OP	0
#define CIFS_READ_OP	1
#define CIFS_WRITE_OP	2

static inline bool may_stack_lock(struct cifsLockInfo *li, fl_owner_t owner,
				  __u16 flags, int rw_check)
{
	if (current->tgid != li->pid)
		return false;
	return rw_check != CIFS_LOCK_OP || li->owner == owner ||
	       ((li->flags ^ flags) & FL_FLOCK);
}

/* @rw_check : 0 - no op, 1 - read, 2 - write */
static bool
cifs_find_fid_lock_conflict(struct cifs_fid_locks *fdlocks, __u64 offset,
			    __u64 length, __u8 type, __u16 flags,
			    fl_owner_t owner, struct cifsFileInfo *cfile,
			    struct cifsLockInfo **conf_lock, int rw_check)
{
	struct cifsLockInfo *li;
	struct cifsFileInfo *cur_cfile = fdlocks->cfile;
	struct TCP_Server_Info *server = tlink_tcon(cfile->tlink)->ses->server;

	list_for_each_entry(li, &fdlocks->locks, llist) {
		if (offset + length <= li->offset ||
		    offset >= li->offset + li->length)
			continue;
		if (rw_check != CIFS_LOCK_OP && current->tgid == li->pid &&
		    server->ops->compare_fids(cfile, cur_cfile)) {
			/* shared lock prevents write op through the same fid */
			if (!(li->type & server->vals->shared_lock_type) ||
			    rw_check != CIFS_WRITE_OP)
				continue;
		}
		if ((type & server->vals->shared_lock_type) &&
		    ((server->ops->compare_fids(cfile, cur_cfile) &&
		      may_stack_lock(li, owner, flags, rw_check)) ||
		     type == li->type))
			continue;
		if (rw_check == CIFS_LOCK_OP &&
		    (flags & FL_OFDLCK) && (li->flags & FL_OFDLCK) &&
		    li->owner == owner &&
		    server->ops->compare_fids(cfile, cur_cfile))
			continue;
		if (conf_lock)
			*conf_lock = li;
		trace_smb3_lock_conflict(cfile->fid.persistent_fid,
					 offset, length, type,
					 li->offset, li->length, li->type, li->pid);
		return true;
	}
	return false;
}

bool
cifs_find_lock_conflict(struct cifsFileInfo *cfile, __u64 offset, __u64 length,
			__u8 type, __u16 flags, fl_owner_t owner,
			struct cifsLockInfo **conf_lock, int rw_check)
{
	bool rc = false;
	struct cifs_fid_locks *cur;
	struct cifsInodeInfo *cinode = CIFS_I(d_inode(cfile->dentry));

	list_for_each_entry(cur, &cinode->llist, llist) {
		rc = cifs_find_fid_lock_conflict(cur, offset, length, type,
						 flags, owner, cfile,
						 conf_lock, rw_check);
		if (rc)
			break;
	}

	return rc;
}

/*
 * Check if there is another lock that prevents us to set the lock (mandatory
 * style). If such a lock exists, update the flock structure with its
 * properties. Otherwise, set the flock type to F_UNLCK if we can cache brlocks
 * or leave it the same if we can't. Returns 0 if we don't need to request to
 * the server or 1 otherwise.
 */
static int
cifs_lock_test(struct cifsFileInfo *cfile, __u64 offset, __u64 length,
	       __u8 type, struct file_lock *flock)
{
	int rc = 0;
	struct cifsLockInfo *conf_lock;
	struct cifsInodeInfo *cinode = CIFS_I(d_inode(cfile->dentry));
	struct TCP_Server_Info *server = tlink_tcon(cfile->tlink)->ses->server;
	bool exist;

	down_read(&cinode->lock_sem);

	exist = cifs_find_lock_conflict(cfile, offset, length, type,
					flock->c.flc_flags, flock->c.flc_owner,
					&conf_lock, CIFS_LOCK_OP);
	if (exist) {
		flock->fl_start = conf_lock->offset;
		flock->fl_end = conf_lock->offset + conf_lock->length - 1;
		flock->c.flc_pid = conf_lock->pid;
		if (conf_lock->type & server->vals->shared_lock_type)
			flock->c.flc_type = F_RDLCK;
		else
			flock->c.flc_type = F_WRLCK;
	} else if (!cinode->can_cache_brlcks)
		rc = 1;
	else
		flock->c.flc_type = F_UNLCK;

	up_read(&cinode->lock_sem);
	return rc;
}

static void
cifs_lock_add(struct cifsFileInfo *cfile, struct cifsLockInfo *lock)
{
	struct cifsInodeInfo *cinode = CIFS_I(d_inode(cfile->dentry));
	cifs_down_write(&cinode->lock_sem);
	list_add_tail(&lock->llist, &cfile->llist->locks);
	up_write(&cinode->lock_sem);
}

/*
 * Set the byte-range lock (mandatory style). Returns:
 * 1) 0, if we set the lock and don't need to request to the server;
 * 2) 1, if no locks prevent us but we need to request to the server;
 * 3) -EACCES, if there is a lock that prevents us and wait is false.
 */
static int
cifs_lock_add_if(struct cifsFileInfo *cfile, struct cifsLockInfo *lock,
		 bool wait, unsigned int xid)
{
	struct cifsLockInfo *conf_lock;
	struct cifsInodeInfo *cinode = CIFS_I(d_inode(cfile->dentry));
	bool exist;
	int rc = 0;

try_again:
	exist = false;
	cifs_down_write(&cinode->lock_sem);

	exist = cifs_find_lock_conflict(cfile, lock->offset, lock->length,
					lock->type, lock->flags, lock->owner,
					&conf_lock, CIFS_LOCK_OP);
	if (!exist && cinode->can_cache_brlcks) {
		struct cifs_tcon *tcon = tlink_tcon(cfile->tlink);

		list_add_tail(&lock->llist, &cfile->llist->locks);
		trace_smb3_lock_cached(xid, cfile->fid.persistent_fid,
				       tcon->tid, tcon->ses->Suid,
				       lock->offset, lock->length,
				       lock->type, 1, 0);
		up_write(&cinode->lock_sem);
		return rc;
	}

	if (!exist)
		rc = 1;
	else if (!wait)
		rc = -EACCES;
	else {
		list_add_tail(&lock->blist, &conf_lock->blist);
		up_write(&cinode->lock_sem);
		rc = wait_event_interruptible(lock->block_q,
					(lock->blist.prev == &lock->blist) &&
					(lock->blist.next == &lock->blist));
		if (!rc)
			goto try_again;
		cifs_down_write(&cinode->lock_sem);
		list_del_init(&lock->blist);
	}

	up_write(&cinode->lock_sem);
	return rc;
}

#ifdef CONFIG_CIFS_ALLOW_INSECURE_LEGACY
/*
 * Check if there is another lock that prevents us to set the lock (posix
 * style). If such a lock exists, update the flock structure with its
 * properties. Otherwise, set the flock type to F_UNLCK if we can cache brlocks
 * or leave it the same if we can't. Returns 0 if we don't need to request to
 * the server or 1 otherwise.
 */
static int
cifs_posix_lock_test(struct file *file, struct file_lock *flock)
{
	int rc = 0;
	struct cifsInodeInfo *cinode = CIFS_I(file_inode(file));
	unsigned char saved_type = flock->c.flc_type;

	if ((flock->c.flc_flags & FL_POSIX) == 0)
		return 1;

	down_read(&cinode->lock_sem);
	posix_test_lock(file, flock);

	if (lock_is_unlock(flock) && !cinode->can_cache_brlcks) {
		flock->c.flc_type = saved_type;
		rc = 1;
	}

	up_read(&cinode->lock_sem);
	return rc;
}

/*
 * Set the byte-range lock (posix style). Returns:
 * 1) <0, if the error occurs while setting the lock;
 * 2) 0, if we set the lock and don't need to request to the server;
 * 3) FILE_LOCK_DEFERRED, if we will wait for some other file_lock;
 * 4) FILE_LOCK_DEFERRED + 1, if we need to request to the server.
 */
static int
cifs_posix_lock_set(struct file *file, struct file_lock *flock)
{
	struct cifsInodeInfo *cinode = CIFS_I(file_inode(file));
	int rc = FILE_LOCK_DEFERRED + 1;

	if ((flock->c.flc_flags & FL_POSIX) == 0)
		return rc;

	cifs_down_write(&cinode->lock_sem);
	if (!cinode->can_cache_brlcks) {
		up_write(&cinode->lock_sem);
		return rc;
	}

	rc = posix_lock_file(file, flock, NULL);
	up_write(&cinode->lock_sem);
	return rc;
}

int
cifs_push_mandatory_locks(struct cifsFileInfo *cfile)
{
	unsigned int xid;
	int rc = 0, stored_rc;
	struct cifsLockInfo *li, *tmp;
	struct cifs_tcon *tcon;
	unsigned int num, max_num, max_buf;
	LOCKING_ANDX_RANGE *buf, *cur;
	static const int types[] = {
		LOCKING_ANDX_LARGE_FILES,
		LOCKING_ANDX_SHARED_LOCK | LOCKING_ANDX_LARGE_FILES
	};
	int i;

	xid = get_xid();
	tcon = tlink_tcon(cfile->tlink);

	/*
	 * Accessing maxBuf is racy with cifs_reconnect - need to store value
	 * and check it before using.
	 */
	max_buf = tcon->ses->server->maxBuf;
	if (max_buf < (sizeof(struct smb_hdr) + sizeof(LOCKING_ANDX_RANGE))) {
		free_xid(xid);
		return -EINVAL;
	}

	BUILD_BUG_ON(sizeof(struct smb_hdr) + sizeof(LOCKING_ANDX_RANGE) >
		     PAGE_SIZE);
	max_buf = min_t(unsigned int, max_buf - sizeof(struct smb_hdr),
			PAGE_SIZE);
	max_num = (max_buf - sizeof(struct smb_hdr)) /
						sizeof(LOCKING_ANDX_RANGE);
	buf = kzalloc_objs(LOCKING_ANDX_RANGE, max_num);
	if (!buf) {
		free_xid(xid);
		return -ENOMEM;
	}

	for (i = 0; i < 2; i++) {
		cur = buf;
		num = 0;
		list_for_each_entry_safe(li, tmp, &cfile->llist->locks, llist) {
			if (li->type != types[i])
				continue;
			cur->Pid = cpu_to_le16(li->pid);
			cur->LengthLow = cpu_to_le32((u32)li->length);
			cur->LengthHigh = cpu_to_le32((u32)(li->length>>32));
			cur->OffsetLow = cpu_to_le32((u32)li->offset);
			cur->OffsetHigh = cpu_to_le32((u32)(li->offset>>32));
			if (++num == max_num) {
				stored_rc = cifs_lockv(xid, tcon,
						       cfile->fid.netfid,
						       (__u8)li->type, 0, num,
						       buf);
				if (stored_rc)
					rc = stored_rc;
				cur = buf;
				num = 0;
			} else
				cur++;
		}

		if (num) {
			stored_rc = cifs_lockv(xid, tcon, cfile->fid.netfid,
					       (__u8)types[i], 0, num, buf);
			if (stored_rc)
				rc = stored_rc;
		}
	}

	kfree(buf);
	free_xid(xid);
	return rc;
}

static __u32
hash_lockowner(fl_owner_t owner)
{
	return cifs_lock_secret ^ hash32_ptr((const void *)owner);
}
#endif /* CONFIG_CIFS_ALLOW_INSECURE_LEGACY */

struct lock_to_push {
	struct list_head llist;
	__u64 offset;
	__u64 length;
	__u32 pid;
	__u16 netfid;
	__u8 type;
};

#ifdef CONFIG_CIFS_ALLOW_INSECURE_LEGACY
static int
cifs_push_posix_locks(struct cifsFileInfo *cfile)
{
	struct inode *inode = d_inode(cfile->dentry);
	struct cifs_tcon *tcon = tlink_tcon(cfile->tlink);
	struct file_lock *flock;
	struct file_lock_context *flctx = locks_inode_context(inode);
	unsigned int count = 0, i;
	int rc = 0, xid, type;
	struct list_head locks_to_send, *el;
	struct lock_to_push *lck, *tmp;
	__u64 length;

	xid = get_xid();

	if (!flctx)
		goto out;

	spin_lock(&flctx->flc_lock);
	list_for_each(el, &flctx->flc_posix) {
		count++;
	}
	spin_unlock(&flctx->flc_lock);

	INIT_LIST_HEAD(&locks_to_send);

	/*
	 * Allocating count locks is enough because no FL_POSIX locks can be
	 * added to the list while we are holding cinode->lock_sem that
	 * protects locking operations of this inode.
	 */
	for (i = 0; i < count; i++) {
		lck = kmalloc_obj(struct lock_to_push);
		if (!lck) {
			rc = -ENOMEM;
			goto err_out;
		}
		list_add_tail(&lck->llist, &locks_to_send);
	}

	el = locks_to_send.next;
	spin_lock(&flctx->flc_lock);
	for_each_file_lock(flock, &flctx->flc_posix) {
		unsigned char ftype = flock->c.flc_type;

		if (el == &locks_to_send) {
			/*
			 * The list ended. We don't have enough allocated
			 * structures - something is really wrong.
			 */
			cifs_dbg(VFS, "Can't push all brlocks!\n");
			break;
		}
		length = cifs_flock_len(flock);
		if (ftype == F_RDLCK || ftype == F_SHLCK)
			type = CIFS_RDLCK;
		else
			type = CIFS_WRLCK;
		lck = list_entry(el, struct lock_to_push, llist);
		lck->pid = hash_lockowner(flock->c.flc_owner);
		lck->netfid = cfile->fid.netfid;
		lck->length = length;
		lck->type = type;
		lck->offset = flock->fl_start;
	}
	spin_unlock(&flctx->flc_lock);

	list_for_each_entry_safe(lck, tmp, &locks_to_send, llist) {
		int stored_rc;

		stored_rc = CIFSSMBPosixLock(xid, tcon, lck->netfid, lck->pid,
					     lck->offset, lck->length, NULL,
					     lck->type, 0);
		if (stored_rc)
			rc = stored_rc;
		list_del(&lck->llist);
		kfree(lck);
	}

out:
	free_xid(xid);
	return rc;
err_out:
	list_for_each_entry_safe(lck, tmp, &locks_to_send, llist) {
		list_del(&lck->llist);
		kfree(lck);
	}
	goto out;
}
#endif /* CONFIG_CIFS_ALLOW_INSECURE_LEGACY */

static int
cifs_push_locks(struct cifsFileInfo *cfile)
{
	struct cifsInodeInfo *cinode = CIFS_I(d_inode(cfile->dentry));
	struct cifs_tcon *tcon = tlink_tcon(cfile->tlink);
	int rc = 0;
#ifdef CONFIG_CIFS_ALLOW_INSECURE_LEGACY
	struct cifs_sb_info *cifs_sb = CIFS_SB(cinode);
#endif /* CONFIG_CIFS_ALLOW_INSECURE_LEGACY */

	/* we are going to update can_cache_brlcks here - need a write access */
	cifs_down_write(&cinode->lock_sem);
	if (!cinode->can_cache_brlcks) {
		up_write(&cinode->lock_sem);
		return rc;
	}

#ifdef CONFIG_CIFS_ALLOW_INSECURE_LEGACY
	if (cap_unix(tcon->ses) &&
	    (CIFS_UNIX_FCNTL_CAP & le64_to_cpu(tcon->fsUnixInfo.Capability)) &&
	    ((cifs_sb_flags(cifs_sb) & CIFS_MOUNT_NOPOSIXBRL) == 0))
		rc = cifs_push_posix_locks(cfile);
	else
#endif /* CONFIG_CIFS_ALLOW_INSECURE_LEGACY */
		rc = tcon->ses->server->ops->push_mand_locks(cfile);

	cinode->can_cache_brlcks = false;
	up_write(&cinode->lock_sem);
	return rc;
}

static void
cifs_read_flock(struct file_lock *flock, __u32 *type, int *lock, int *unlock,
		bool *wait_flag, struct TCP_Server_Info *server)
{
	if (flock->c.flc_flags & FL_POSIX)
		cifs_dbg(FYI, "Posix\n");
	if (flock->c.flc_flags & FL_FLOCK)
		cifs_dbg(FYI, "Flock\n");
	if (flock->c.flc_flags & FL_SLEEP) {
		cifs_dbg(FYI, "Blocking lock\n");
		*wait_flag = true;
	}
	if (flock->c.flc_flags & FL_ACCESS)
		cifs_dbg(FYI, "Process suspended by mandatory locking - not implemented yet\n");
	if (flock->c.flc_flags & FL_LEASE)
		cifs_dbg(FYI, "Lease on file - not implemented yet\n");
	if (flock->c.flc_flags &
	    (~(FL_POSIX | FL_FLOCK | FL_SLEEP |
	       FL_ACCESS | FL_LEASE | FL_CLOSE | FL_OFDLCK)))
		cifs_dbg(FYI, "Unknown lock flags 0x%x\n",
		         flock->c.flc_flags);

	*type = server->vals->large_lock_type;
	if (lock_is_write(flock)) {
		cifs_dbg(FYI, "F_WRLCK\n");
		*type |= server->vals->exclusive_lock_type;
		*lock = 1;
	} else if (lock_is_unlock(flock)) {
		cifs_dbg(FYI, "F_UNLCK\n");
		*type |= server->vals->unlock_lock_type;
		*unlock = 1;
		/* Check if unlock includes more than one lock range */
	} else if (lock_is_read(flock)) {
		cifs_dbg(FYI, "F_RDLCK\n");
		*type |= server->vals->shared_lock_type;
		*lock = 1;
	} else if (flock->c.flc_type == F_EXLCK) {
		cifs_dbg(FYI, "F_EXLCK\n");
		*type |= server->vals->exclusive_lock_type;
		*lock = 1;
	} else if (flock->c.flc_type == F_SHLCK) {
		cifs_dbg(FYI, "F_SHLCK\n");
		*type |= server->vals->shared_lock_type;
		*lock = 1;
	} else
		cifs_dbg(FYI, "Unknown type of lock\n");
}

static int
cifs_getlk(struct file *file, struct file_lock *flock, __u32 type,
	   bool wait_flag, bool posix_lck, unsigned int xid)
{
	int rc = 0;
	__u64 length = cifs_flock_len(flock);
	struct cifsFileInfo *cfile = (struct cifsFileInfo *)file->private_data;
	struct cifs_tcon *tcon = tlink_tcon(cfile->tlink);
	struct TCP_Server_Info *server = tcon->ses->server;
#ifdef CONFIG_CIFS_ALLOW_INSECURE_LEGACY
	__u16 netfid = cfile->fid.netfid;

	if (posix_lck) {
		int posix_lock_type;

		rc = cifs_posix_lock_test(file, flock);
		if (!rc)
			return rc;

		if (type & server->vals->shared_lock_type)
			posix_lock_type = CIFS_RDLCK;
		else
			posix_lock_type = CIFS_WRLCK;
		rc = CIFSSMBPosixLock(xid, tcon, netfid,
				      hash_lockowner(flock->c.flc_owner),
				      flock->fl_start, length, flock,
				      posix_lock_type, wait_flag);
		return rc;
	}
#endif /* CONFIG_CIFS_ALLOW_INSECURE_LEGACY */

	rc = cifs_lock_test(cfile, flock->fl_start, length, type, flock);
	if (!rc)
		return rc;

	/* BB we could chain these into one lock request BB */
	rc = server->ops->mand_lock(xid, cfile, flock->fl_start, length, type,
				    1, 0, false);
	if (rc == 0) {
		rc = server->ops->mand_lock(xid, cfile, flock->fl_start, length,
					    type, 0, 1, false);
		flock->c.flc_type = F_UNLCK;
		if (rc != 0)
			cifs_dbg(VFS, "Error unlocking previously locked range %d during test of lock\n",
				 rc);
		return 0;
	}

	if (type & server->vals->shared_lock_type) {
		flock->c.flc_type = F_WRLCK;
		return 0;
	}

	type &= ~server->vals->exclusive_lock_type;

	rc = server->ops->mand_lock(xid, cfile, flock->fl_start, length,
				    type | server->vals->shared_lock_type,
				    1, 0, false);
	if (rc == 0) {
		rc = server->ops->mand_lock(xid, cfile, flock->fl_start, length,
			type | server->vals->shared_lock_type, 0, 1, false);
		flock->c.flc_type = F_RDLCK;
		if (rc != 0)
			cifs_dbg(VFS, "Error unlocking previously locked range %d during test of lock\n",
				 rc);
	} else
		flock->c.flc_type = F_WRLCK;

	return 0;
}

void
cifs_move_llist(struct list_head *source, struct list_head *dest)
{
	struct list_head *li, *tmp;
	list_for_each_safe(li, tmp, source)
		list_move(li, dest);
}

int
cifs_get_hardlink_path(struct cifs_tcon *tcon, struct inode *inode,
				struct file *file)
{
	struct cifsFileInfo *open_file = NULL;
	struct cifsInodeInfo *cinode = CIFS_I(inode);
	int rc = 0;

	spin_lock(&tcon->open_file_lock);
	spin_lock(&cinode->open_file_lock);

	list_for_each_entry(open_file, &cinode->openFileList, flist) {
		if (open_file->dentry != file_dentry(file)) {
			rc = -EINVAL;
			break;
		}
	}

	spin_unlock(&cinode->open_file_lock);
	spin_unlock(&tcon->open_file_lock);
	return rc;
}

void
cifs_free_llist(struct list_head *llist)
{
	struct cifsLockInfo *li, *tmp;
	list_for_each_entry_safe(li, tmp, llist, llist) {
		cifs_del_lock_waiters(li);
		list_del(&li->llist);
		kfree(li);
	}
}

#ifdef CONFIG_CIFS_ALLOW_INSECURE_LEGACY
int
cifs_unlock_range(struct cifsFileInfo *cfile, struct file_lock *flock,
		  unsigned int xid)
{
	int rc = 0, stored_rc;
	static const int types[] = {
		LOCKING_ANDX_LARGE_FILES,
		LOCKING_ANDX_SHARED_LOCK | LOCKING_ANDX_LARGE_FILES
	};
	unsigned int i;
	unsigned int max_num, num, max_buf;
	LOCKING_ANDX_RANGE *buf, *cur;
	struct cifs_tcon *tcon = tlink_tcon(cfile->tlink);
	struct cifsInodeInfo *cinode = CIFS_I(d_inode(cfile->dentry));
	struct cifsLockInfo *li, *tmp;
	__u64 length = cifs_flock_len(flock);
	LIST_HEAD(tmp_llist);

	/*
	 * Accessing maxBuf is racy with cifs_reconnect - need to store value
	 * and check it before using.
	 */
	max_buf = tcon->ses->server->maxBuf;
	if (max_buf < (sizeof(struct smb_hdr) + sizeof(LOCKING_ANDX_RANGE)))
		return -EINVAL;

	BUILD_BUG_ON(sizeof(struct smb_hdr) + sizeof(LOCKING_ANDX_RANGE) >
		     PAGE_SIZE);
	max_buf = min_t(unsigned int, max_buf - sizeof(struct smb_hdr),
			PAGE_SIZE);
	max_num = (max_buf - sizeof(struct smb_hdr)) /
						sizeof(LOCKING_ANDX_RANGE);
	buf = kzalloc_objs(LOCKING_ANDX_RANGE, max_num);
	if (!buf)
		return -ENOMEM;

	cifs_down_write(&cinode->lock_sem);
	for (i = 0; i < 2; i++) {
		cur = buf;
		num = 0;
		list_for_each_entry_safe(li, tmp, &cfile->llist->locks, llist) {
			if (flock->fl_start > li->offset ||
			    (flock->fl_start + length) <
			    (li->offset + li->length))
				continue;
			if (li->owner != flock->c.flc_owner)
				continue;
			if ((li->flags ^ flock->c.flc_flags) &
			    (FL_POSIX | FL_FLOCK))
				continue;
			if (types[i] != li->type)
				continue;
			if (cinode->can_cache_brlcks) {
				/*
				 * We can cache brlock requests - simply remove
				 * a lock from the file's list.
				 */
				list_del(&li->llist);
				cifs_del_lock_waiters(li);
				kfree(li);
				continue;
			}
			cur->Pid = cpu_to_le16(li->pid);
			cur->LengthLow = cpu_to_le32((u32)li->length);
			cur->LengthHigh = cpu_to_le32((u32)(li->length>>32));
			cur->OffsetLow = cpu_to_le32((u32)li->offset);
			cur->OffsetHigh = cpu_to_le32((u32)(li->offset>>32));
			/*
			 * We need to save a lock here to let us add it again to
			 * the file's list if the unlock range request fails on
			 * the server.
			 */
			list_move(&li->llist, &tmp_llist);
			if (++num == max_num) {
				stored_rc = cifs_lockv(xid, tcon,
						       cfile->fid.netfid,
						       li->type, num, 0, buf);
				if (stored_rc) {
					/*
					 * We failed on the unlock range
					 * request - add all locks from the tmp
					 * list to the head of the file's list.
					 */
					cifs_move_llist(&tmp_llist,
							&cfile->llist->locks);
					rc = stored_rc;
				} else
					/*
					 * The unlock range request succeed -
					 * free the tmp list.
					 */
					cifs_free_llist(&tmp_llist);
				cur = buf;
				num = 0;
			} else
				cur++;
		}
		if (num) {
			stored_rc = cifs_lockv(xid, tcon, cfile->fid.netfid,
					       types[i], num, 0, buf);
			if (stored_rc) {
				cifs_move_llist(&tmp_llist,
						&cfile->llist->locks);
				rc = stored_rc;
			} else
				cifs_free_llist(&tmp_llist);
		}
	}

	up_write(&cinode->lock_sem);
	kfree(buf);
	return rc;
}
#endif /* CONFIG_CIFS_ALLOW_INSECURE_LEGACY */

static int
cifs_setlk(struct file *file, struct file_lock *flock, __u32 type,
	   bool wait_flag, bool posix_lck, int lock, int unlock,
	   unsigned int xid)
{
	int rc = 0;
	__u64 length = cifs_flock_len(flock);
	struct cifsFileInfo *cfile = (struct cifsFileInfo *)file->private_data;
	struct cifs_tcon *tcon = tlink_tcon(cfile->tlink);
	struct TCP_Server_Info *server = tcon->ses->server;
	struct inode *inode = d_inode(cfile->dentry);

#ifdef CONFIG_CIFS_ALLOW_INSECURE_LEGACY
	if (posix_lck) {
		int posix_lock_type;

		rc = cifs_posix_lock_set(file, flock);
		if (rc <= FILE_LOCK_DEFERRED)
			return rc;

		if (type & server->vals->shared_lock_type)
			posix_lock_type = CIFS_RDLCK;
		else
			posix_lock_type = CIFS_WRLCK;

		if (unlock == 1)
			posix_lock_type = CIFS_UNLCK;

		rc = CIFSSMBPosixLock(xid, tcon, cfile->fid.netfid,
				      hash_lockowner(flock->c.flc_owner),
				      flock->fl_start, length,
				      NULL, posix_lock_type, wait_flag);
		goto out;
	}
#endif /* CONFIG_CIFS_ALLOW_INSECURE_LEGACY */
	if (lock) {
		struct cifsLockInfo *lock;

		lock = cifs_lock_init(flock->fl_start, length, type,
				      flock->c.flc_flags, flock->c.flc_owner);
		if (!lock)
			return -ENOMEM;

		rc = cifs_lock_add_if(cfile, lock, wait_flag, xid);
		if (rc < 0) {
			kfree(lock);
			return rc;
		}
		if (!rc)
			goto out;

		/*
		 * Windows 7 server can delay breaking lease from read to None
		 * if we set a byte-range lock on a file - break it explicitly
		 * before sending the lock to the server to be sure the next
		 * read won't conflict with non-overlapted locks due to
		 * pagereading.
		 */
		if (!CIFS_CACHE_WRITE(CIFS_I(inode)) &&
					CIFS_CACHE_READ(CIFS_I(inode))) {
			cifs_zap_mapping(inode);
			cifs_dbg(FYI, "Set no oplock for inode=%p due to mand locks\n",
				 inode);
			cifs_reset_oplock(CIFS_I(inode));
		}

		rc = server->ops->mand_lock(xid, cfile, flock->fl_start, length,
					    type, 1, 0, wait_flag);
		if (rc) {
			kfree(lock);
			return rc;
		}

		cifs_lock_add(cfile, lock);
	} else if (unlock)
		rc = server->ops->mand_unlock_range(cfile, flock, xid);

out:
	if ((flock->c.flc_flags & FL_POSIX) || (flock->c.flc_flags & FL_FLOCK)) {
		/*
		 * If this is a request to remove all locks because we
		 * are closing the file, it doesn't matter if the
		 * unlocking failed as both cifs.ko and the SMB server
		 * remove the lock on file close
		 */
		if (rc) {
			cifs_dbg(VFS, "%s failed rc=%d\n", __func__, rc);
			if (!(flock->c.flc_flags & FL_CLOSE))
				return rc;
		}
		rc = locks_lock_file_wait(file, flock);
	}
	return rc;
}

int cifs_flock(struct file *file, int cmd, struct file_lock *fl)
{
	int rc, xid;
	int lock = 0, unlock = 0;
	bool wait_flag = false;
	bool posix_lck = false;
	struct cifs_sb_info *cifs_sb;
	struct cifs_tcon *tcon;
	struct cifsFileInfo *cfile;
	__u32 type;

	xid = get_xid();

	if (!(fl->c.flc_flags & FL_FLOCK)) {
		rc = -ENOLCK;
		free_xid(xid);
		return rc;
	}

	cfile = (struct cifsFileInfo *)file->private_data;
	tcon = tlink_tcon(cfile->tlink);

	cifs_read_flock(fl, &type, &lock, &unlock, &wait_flag,
			tcon->ses->server);
	cifs_sb = CIFS_SB(file);

	if (cap_unix(tcon->ses) &&
	    (CIFS_UNIX_FCNTL_CAP & le64_to_cpu(tcon->fsUnixInfo.Capability)) &&
	    ((cifs_sb_flags(cifs_sb) & CIFS_MOUNT_NOPOSIXBRL) == 0))
		posix_lck = true;

	if (!lock && !unlock) {
		/*
		 * if no lock or unlock then nothing to do since we do not
		 * know what it is
		 */
		rc = -EOPNOTSUPP;
		free_xid(xid);
		return rc;
	}

	rc = cifs_setlk(file, fl, type, wait_flag, posix_lck, lock, unlock,
			xid);
	free_xid(xid);
	return rc;


}

int cifs_lock(struct file *file, int cmd, struct file_lock *flock)
{
	struct cifs_sb_info *cifs_sb = CIFS_SB(file);
	struct cifsFileInfo *cfile;
	int lock = 0, unlock = 0;
	bool wait_flag = false;
	bool posix_lck = false;
	struct cifs_tcon *tcon;
	__u32 type;
	int rc, xid;

	rc = -EACCES;
	xid = get_xid();

	cifs_dbg(FYI, "%s: %pD2 cmd=0x%x type=0x%x flags=0x%x r=%lld:%lld\n", __func__, file, cmd,
		 flock->c.flc_flags, flock->c.flc_type,
		 (long long)flock->fl_start,
		 (long long)flock->fl_end);

	cfile = (struct cifsFileInfo *)file->private_data;
	tcon = tlink_tcon(cfile->tlink);

	cifs_read_flock(flock, &type, &lock, &unlock, &wait_flag,
			tcon->ses->server);
	set_bit(CIFS_INO_CLOSE_ON_LOCK, &CIFS_I(d_inode(cfile->dentry))->flags);

	if (cap_unix(tcon->ses) &&
	    (CIFS_UNIX_FCNTL_CAP & le64_to_cpu(tcon->fsUnixInfo.Capability)) &&
	    ((cifs_sb_flags(cifs_sb) & CIFS_MOUNT_NOPOSIXBRL) == 0))
		posix_lck = true;
	/*
	 * BB add code here to normalize offset and length to account for
	 * negative length which we can not accept over the wire.
	 */
	if (IS_GETLK(cmd)) {
		rc = cifs_getlk(file, flock, type, wait_flag, posix_lck, xid);
		free_xid(xid);
		return rc;
	}

	if (!lock && !unlock) {
		/*
		 * if no lock or unlock then nothing to do since we do not
		 * know what it is
		 */
		free_xid(xid);
		return -EOPNOTSUPP;
	}

	rc = cifs_setlk(file, flock, type, wait_flag, posix_lck, lock, unlock,
			xid);
	free_xid(xid);
	return rc;
}

static void cifs_update_i_blocks_for_write(struct inode *inode, loff_t start,
					     loff_t end)
{
	struct cifsInodeInfo *cinode = CIFS_I(inode);
	u64 allocated_end = CIFS_INO_BYTES(inode->i_blocks);
	u64 blocks;

	if (cinode->cifsAttrs & FILE_ATTRIBUTE_SPARSE_FILE)
		return;

	/*
	 * Grow the local estimate only across the currently known allocated
	 * prefix. A write beyond that may leave a hole.
	 */
	if ((u64)start > allocated_end)
		return;

	blocks = CIFS_INO_BLOCKS(end);
	if ((u64)inode->i_blocks < blocks)
		inode->i_blocks = blocks;
}

static void cifs_update_i_blocks_after_write(struct kiocb *iocb,
						ssize_t written)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	loff_t end = iocb->ki_pos;

	if (written <= 0)
		return;

	spin_lock(&inode->i_lock);
	cifs_update_i_blocks_for_write(inode, end - written, end);
	spin_unlock(&inode->i_lock);
}

void cifs_write_subrequest_terminated(struct cifs_io_subrequest *wdata, ssize_t result)
{
	struct netfs_io_request *wreq = wdata->rreq;
	struct inode *inode = wreq->inode;
	struct netfs_inode *ictx = netfs_inode(inode);
	loff_t wrend;

	if (result > 0) {
		spin_lock(&inode->i_lock);

		wrend = wdata->subreq.start + wdata->subreq.transferred + result;

		if (wrend > ictx->_zero_point &&
		    (wdata->rreq->origin == NETFS_UNBUFFERED_WRITE ||
		     wdata->rreq->origin == NETFS_DIO_WRITE))
			netfs_write_zero_point(inode, wrend);
		if (wrend > ictx->_remote_i_size)
			netfs_resize_file(ictx, wrend, true);
		cifs_update_i_blocks_for_write(inode, wdata->subreq.start,
						 wrend);

		spin_unlock(&inode->i_lock);
	}

	if (wreq->origin == NETFS_WRITEBACK &&
	    !test_bit(NETFS_SREQ_NEED_RETRY, &wdata->subreq.flags) &&
	    cifs_writeback_transient(result) && cifs_io_should_replay(wdata)) {
		if (result == -EBADF)
			cifs_mark_bad_handle(wdata->req, wdata->reopens);
		wdata->replay = true;
		trace_netfs_sreq(&wdata->subreq,
				 netfs_sreq_trace_io_retry_needed);
		__set_bit(NETFS_SREQ_NEED_RETRY, &wdata->subreq.flags);
	}

	if (result < 0 &&
	    !test_bit(NETFS_SREQ_NEED_RETRY, &wdata->subreq.flags))
		result = cifs_writeback_error(&wdata->subreq, result);
	netfs_write_subrequest_terminated(&wdata->subreq, result);
}

static bool open_flags_match(struct cifsInodeInfo *cinode,
			     unsigned int oflags, unsigned int cflags)
{
	struct inode *inode = &cinode->netfs.inode;
	int crw = 0, orw = 0;

	oflags &= ~(O_CREAT | O_EXCL | O_TRUNC);
	cflags &= ~(O_CREAT | O_EXCL | O_TRUNC);

	if (cifs_fscache_enabled(inode)) {
		if (OPEN_FMODE(cflags) & FMODE_WRITE)
			crw = 1;
		if (OPEN_FMODE(oflags) & FMODE_WRITE)
			orw = 1;
	}
	if (cifs_convert_flags(oflags, orw) != cifs_convert_flags(cflags, crw))
		return false;

	return (oflags & (O_SYNC | O_DIRECT)) == (cflags & (O_SYNC | O_DIRECT));
}

struct cifsFileInfo *__find_readable_file(struct cifsInodeInfo *cifs_inode,
					  unsigned int find_flags,
					  unsigned int open_flags)
{
	struct cifs_sb_info *cifs_sb = CIFS_SB(cifs_inode);
	bool fsuid_only = find_flags & FIND_FSUID_ONLY;
	struct cifsFileInfo *open_file = NULL;

	/* only filter by fsuid on multiuser mounts */
	if (!(cifs_sb_flags(cifs_sb) & CIFS_MOUNT_MULTIUSER))
		fsuid_only = false;

	spin_lock(&cifs_inode->open_file_lock);
	/* we could simply get the first_list_entry since write-only entries
	   are always at the end of the list but since the first entry might
	   have a close pending, we go through the whole list */
	list_for_each_entry(open_file, &cifs_inode->openFileList, flist) {
		if (fsuid_only && !uid_eq(open_file->uid, current_fsuid()))
			continue;
		if ((find_flags & FIND_NO_PENDING_DELETE) &&
		    open_file->status_file_deleted)
			continue;
		if ((find_flags & FIND_OPEN_FLAGS) &&
		    !open_flags_match(cifs_inode, open_flags,
				      open_file->f_flags))
			continue;
		if (OPEN_FMODE(open_file->f_flags) & FMODE_READ) {
			if ((!open_file->invalidHandle)) {
				/* found a good file */
				/* lock it so it will not be closed on us */
				cifsFileInfo_get(open_file);
				spin_unlock(&cifs_inode->open_file_lock);
				return open_file;
			} /* else might as well continue, and look for
			     another, or simply have the caller reopen it
			     again rather than trying to fix this handle */
		} else /* write only file */
			break; /* write only files are last so must be done */
	}
	spin_unlock(&cifs_inode->open_file_lock);
	return NULL;
}

/* Return -EBADF if no handle is found and general rc otherwise */
int __cifs_get_writable_file(struct cifsInodeInfo *cifs_inode,
			     unsigned int find_flags, unsigned int open_flags,
			     struct cifsFileInfo **ret_file)
{
	struct cifsFileInfo *open_file, *inv_file = NULL;
	bool fsuid_only, with_delete;
	struct cifs_sb_info *cifs_sb;
	bool any_available = false;
	unsigned int refind = 0;
	*ret_file = NULL;
	int rc = -EBADF;

	/*
	 * Having a null inode here (because mapping->host was set to zero by
	 * the VFS or MM) should not happen but we had reports of on oops (due
	 * to it being zero) during stress testcases so we need to check for it
	 */

	if (cifs_inode == NULL) {
		cifs_dbg(VFS, "Null inode passed to cifs_writeable_file\n");
		dump_stack();
		return rc;
	}

	if (test_bit(CIFS_INO_TMPFILE, &cifs_inode->flags))
		find_flags &= FIND_NO_REOPEN | FIND_NO_DIRECT;

	cifs_sb = CIFS_SB(cifs_inode);

	with_delete = find_flags & FIND_WITH_DELETE;
	fsuid_only = find_flags & FIND_FSUID_ONLY;
	/* only filter by fsuid on multiuser mounts */
	if (!(cifs_sb_flags(cifs_sb) & CIFS_MOUNT_MULTIUSER))
		fsuid_only = false;

	spin_lock(&cifs_inode->open_file_lock);
refind_writable:
	if (refind > MAX_REOPEN_ATT) {
		spin_unlock(&cifs_inode->open_file_lock);
		return rc;
	}
	list_for_each_entry(open_file, &cifs_inode->openFileList, flist) {
		if (!any_available && open_file->pid != current->tgid)
			continue;
		if (fsuid_only && !uid_eq(open_file->uid, current_fsuid()))
			continue;
		if (with_delete && !(open_file->fid.access & DELETE))
			continue;
		if ((find_flags & FIND_NO_PENDING_DELETE) &&
		    open_file->status_file_deleted)
			continue;
		if ((find_flags & FIND_OPEN_FLAGS) &&
		    !open_flags_match(cifs_inode, open_flags,
				      open_file->f_flags))
			continue;
		if ((find_flags & FIND_NO_DIRECT) &&
		    (open_file->f_flags & O_DIRECT))
			continue;
		if (OPEN_FMODE(open_file->f_flags) & FMODE_WRITE) {
			if (!open_file->invalidHandle) {
				/* found a good writable file */
				cifsFileInfo_get(open_file);
				spin_unlock(&cifs_inode->open_file_lock);
				*ret_file = open_file;
				return 0;
			} else {
				if (!inv_file)
					inv_file = open_file;
			}
		}
	}
	/* couldn't find usable FH with same pid, try any available */
	if (!any_available) {
		any_available = true;
		goto refind_writable;
	}

	if (inv_file) {
		any_available = false;
		cifsFileInfo_get(inv_file);
	}

	spin_unlock(&cifs_inode->open_file_lock);

	if (inv_file) {
		if (find_flags & FIND_NO_REOPEN) {
			*ret_file = inv_file;
			return 0;
		}
		rc = cifs_reopen_file(inv_file, false, 0);
		if (!rc) {
			*ret_file = inv_file;
			return 0;
		}

		spin_lock(&cifs_inode->open_file_lock);
		list_move_tail(&inv_file->flist, &cifs_inode->openFileList);
		spin_unlock(&cifs_inode->open_file_lock);
		cifsFileInfo_put(inv_file);
		++refind;
		inv_file = NULL;
		spin_lock(&cifs_inode->open_file_lock);
		goto refind_writable;
	}

	return rc;
}

struct cifsFileInfo *
find_writable_file(struct cifsInodeInfo *cifs_inode, int flags)
{
	struct cifsFileInfo *cfile;
	int rc;

	rc = cifs_get_writable_file(cifs_inode, flags, &cfile);
	if (rc)
		cifs_dbg(FYI, "Couldn't find writable handle rc=%d\n", rc);

	return cfile;
}

int cifs_get_writable_path(struct cifs_tcon *tcon, const char *name,
			   struct inode *inode, int flags,
			   struct cifsFileInfo **ret_file)
{
	struct cifsFileInfo *cfile;
	void *page;

	*ret_file = NULL;

	if (inode)
		return cifs_get_writable_file(CIFS_I(inode), flags, ret_file);

	page = alloc_dentry_path();
	spin_lock(&tcon->open_file_lock);
	list_for_each_entry(cfile, &tcon->openFileList, tlist) {
		struct cifsInodeInfo *cinode;
		const char *full_path = build_path_from_dentry(cfile->dentry, page);
		if (IS_ERR(full_path)) {
			spin_unlock(&tcon->open_file_lock);
			free_dentry_path(page);
			return PTR_ERR(full_path);
		}
		if (strcmp(full_path, name))
			continue;

		cinode = CIFS_I(d_inode(cfile->dentry));
		spin_unlock(&tcon->open_file_lock);
		free_dentry_path(page);
		return cifs_get_writable_file(cinode, flags, ret_file);
	}

	spin_unlock(&tcon->open_file_lock);
	free_dentry_path(page);
	return -ENOENT;
}

int
cifs_get_readable_path(struct cifs_tcon *tcon, const char *name,
		       struct cifsFileInfo **ret_file)
{
	struct cifsFileInfo *cfile;
	void *page = alloc_dentry_path();

	*ret_file = NULL;

	spin_lock(&tcon->open_file_lock);
	list_for_each_entry(cfile, &tcon->openFileList, tlist) {
		struct cifsInodeInfo *cinode;
		const char *full_path = build_path_from_dentry(cfile->dentry, page);
		if (IS_ERR(full_path)) {
			spin_unlock(&tcon->open_file_lock);
			free_dentry_path(page);
			return PTR_ERR(full_path);
		}
		if (strcmp(full_path, name))
			continue;

		cinode = CIFS_I(d_inode(cfile->dentry));
		spin_unlock(&tcon->open_file_lock);
		free_dentry_path(page);
		*ret_file = find_readable_file(cinode, FIND_ANY);
		return *ret_file ? 0 : -ENOENT;
	}

	spin_unlock(&tcon->open_file_lock);
	free_dentry_path(page);
	return -ENOENT;
}

static int cifs_wait_writeback_killable(struct address_space *mapping,
					loff_t start, loff_t end)
{
	pgoff_t end_index = end >> PAGE_SHIFT;
	pgoff_t index = start >> PAGE_SHIFT;
	struct folio_batch fbatch;
	int rc = 0;

	folio_batch_init(&fbatch);
	while (!rc &&
	       filemap_get_folios_tag(mapping, &index, end_index,
				      PAGECACHE_TAG_WRITEBACK, &fbatch)) {
		for (unsigned int i = 0;
		     !rc && i < folio_batch_count(&fbatch); i++)
			rc = folio_wait_writeback_killable(fbatch.folios[i]);
		folio_batch_release(&fbatch);
		cond_resched();
	}
	return rc;
}

static int cifs_file_write_and_wait_killable(struct file *file,
					     loff_t start, loff_t end)
{
	struct address_space *mapping = file->f_mapping;
	int rc, rc2;

	if (end < start)
		return 0;

	rc = filemap_fdatawrite_range(mapping, start, end);
	if (cifs_wait_writeback_killable(mapping, start, end))
		return -EINTR;
	rc2 = file_check_and_advance_wb_err(file);
	if (!rc)
		rc = rc2;
	return rc;
}

/*
 * Flush data on a strict file.
 */
int cifs_strict_fsync(struct file *file, loff_t start, loff_t end,
		      int datasync)
{
	struct cifsFileInfo *smbfile = file->private_data;
	struct inode *inode = file_inode(file);
	unsigned int xid;
	int rc;

	rc = cifs_file_write_and_wait_killable(file, start, end);
	if (rc) {
		trace_cifs_fsync_err(inode->i_ino, rc);
		return rc;
	}

	cifs_dbg(FYI, "%s: name=%pD datasync=0x%x\n", __func__, file, datasync);

	if (!CIFS_CACHE_READ(CIFS_I(inode))) {
		rc = cifs_zap_mapping(inode);
		cifs_dbg(FYI, "%s: invalidate mapping: rc = %d\n", __func__, rc);
	}

	xid = get_xid();
	rc = cifs_file_flush(xid, inode, smbfile);
	free_xid(xid);
	return rc;
}

/*
 * Flush data on a non-strict data.
 */
int cifs_fsync(struct file *file, loff_t start, loff_t end, int datasync)
{
	unsigned int xid;
	int rc = 0;
	struct cifs_tcon *tcon;
	struct TCP_Server_Info *server;
	struct cifsFileInfo *smbfile = file->private_data;
	struct inode *inode = file_inode(file);
	struct cifs_sb_info *cifs_sb = CIFS_SB(file);

	rc = cifs_file_write_and_wait_killable(file, start, end);
	if (rc) {
		trace_cifs_fsync_err(file_inode(file)->i_ino, rc);
		return rc;
	}

	xid = get_xid();

	cifs_dbg(FYI, "Sync file - name: %pD datasync: 0x%x\n",
		 file, datasync);

	tcon = tlink_tcon(smbfile->tlink);
	if (!(cifs_sb_flags(cifs_sb) & CIFS_MOUNT_NOSSYNC)) {
		server = tcon->ses->server;
		if (server->ops->flush == NULL) {
			rc = -ENOSYS;
			goto fsync_exit;
		}

		if ((OPEN_FMODE(smbfile->f_flags) & FMODE_WRITE) == 0) {
			smbfile = find_writable_file(CIFS_I(inode), FIND_ANY);
			if (smbfile) {
				rc = server->ops->flush(xid, tcon, &smbfile->fid);
				cifsFileInfo_put(smbfile);
			} else
				cifs_dbg(FYI, "ignore fsync for file not open for write\n");
		} else
			rc = server->ops->flush(xid, tcon, &smbfile->fid);
	}

fsync_exit:
	free_xid(xid);
	return rc;
}

/*
 * As file closes, flush all cached write data for this inode checking
 * for write behind errors.
 */
int cifs_flush(struct file *file, fl_owner_t id)
{
	struct address_space *mapping = file->f_mapping;
	struct inode *inode = file_inode(file);
	int rc = 0, rc2;

	if (file->f_mode & FMODE_WRITE) {
		rc = filemap_fdatawrite(mapping);
		if (fatal_signal_pending(current) ||
		    cifs_wait_writeback_killable(mapping, 0, LLONG_MAX))
			return 0;
		rc2 = filemap_check_errors(mapping);
		if (!rc)
			rc = rc2;
	}

	cifs_dbg(FYI, "Flush inode %p file %p rc %d\n", inode, file, rc);
	if (rc) {
		/* get more nuanced writeback errors */
		rc = filemap_check_wb_err(file->f_mapping, 0);
		trace_cifs_flush_err(inode->i_ino, rc);
	}
	return rc;
}

static ssize_t
cifs_writev(struct kiocb *iocb, struct iov_iter *from)
{
	struct file *file = iocb->ki_filp;
	struct cifsFileInfo *cfile = (struct cifsFileInfo *)file->private_data;
	struct inode *inode = file->f_mapping->host;
	struct cifsInodeInfo *cinode = CIFS_I(inode);
	struct TCP_Server_Info *server = tlink_tcon(cfile->tlink)->ses->server;
	struct cifs_sb_info *cifs_sb = CIFS_SB(inode);
	ssize_t rc;

	rc = netfs_start_io_write(inode);
	if (rc < 0)
		return rc;

	/*
	 * We need to hold the sem to be sure nobody modifies lock list
	 * with a brlock that prevents writing.
	 */
	down_read(&cinode->lock_sem);

	rc = generic_write_checks(iocb, from);
	if (rc <= 0)
		goto out;

	if ((cifs_sb_flags(cifs_sb) & CIFS_MOUNT_NOPOSIXBRL) &&
	    (cifs_find_lock_conflict(cfile, iocb->ki_pos, iov_iter_count(from),
				     server->vals->exclusive_lock_type, 0,
				     NULL, NULL, CIFS_WRITE_OP))) {
		rc = -EACCES;
		goto out;
	}

	rc = netfs_buffered_write_iter_locked(iocb, from, NULL);
	cifs_update_i_blocks_after_write(iocb, rc);

out:
	up_read(&cinode->lock_sem);
	netfs_end_io_write(inode);
	if (rc > 0)
		rc = generic_write_sync(iocb, rc);
	return rc;
}

ssize_t
cifs_strict_writev(struct kiocb *iocb, struct iov_iter *from)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	struct cifsInodeInfo *cinode = CIFS_I(inode);
	struct cifs_sb_info *cifs_sb = CIFS_SB(inode);
	struct cifsFileInfo *cfile = (struct cifsFileInfo *)
						iocb->ki_filp->private_data;
	struct cifs_tcon *tcon = tlink_tcon(cfile->tlink);
	struct kiocb sync_iocb;
	ssize_t written;

	written = cifs_get_writer(cinode);
	if (written)
		return written;

	if (CIFS_CACHE_WRITE(cinode)) {
		if (cap_unix(tcon->ses) &&
		    (CIFS_UNIX_FCNTL_CAP & le64_to_cpu(tcon->fsUnixInfo.Capability)) &&
		    ((cifs_sb_flags(cifs_sb) & CIFS_MOUNT_NOPOSIXBRL) == 0)) {
			written = netfs_file_write_iter(iocb, from);
			cifs_update_i_blocks_after_write(iocb, written);
			goto out;
		}
		written = cifs_writev(iocb, from);
		goto out;
	}
	/*
	 * For non-oplocked files in strict cache mode we need to write the data
	 * to the server exactly from the pos to pos+len-1 rather than flush all
	 * affected pages because it may cause a error with mandatory locks on
	 * these pages but not on the region from pos to ppos+len-1.
	 */
	if (iocb_is_dsync(iocb) || CIFS_CACHE_READ(cinode)) {
		kiocb_clone(&sync_iocb, iocb, iocb->ki_filp);
		written = netfs_unbuffered_write_iter(&sync_iocb, from);
		iocb->ki_pos = sync_iocb.ki_pos;
	} else {
		written = netfs_unbuffered_write_iter(iocb, from);
	}
	if (written > 0) {
		cifs_update_i_blocks_after_write(iocb, written);
		written = generic_write_sync(iocb, written);
	}
	if (written != -EIOCBQUEUED && CIFS_CACHE_READ(cinode)) {
		/*
		 * We have read level caching and we have just sent a write
		 * request to the server thus making data in the cache stale.
		 * Zap the cache and set oplock/lease level to NONE to avoid
		 * reading stale data from the cache. All subsequent read
		 * operations will read new data from the server.
		 */
		cifs_zap_mapping(inode);
		cifs_dbg(FYI, "Set Oplock/Lease to NONE for inode=%p after write\n",
			 inode);
		cifs_reset_oplock(cinode);
	}
out:
	cifs_put_writer(cinode);
	return written;
}

ssize_t cifs_direct_write_iter(struct kiocb *iocb, struct iov_iter *from)
{
	ssize_t written;

	written = netfs_file_write_iter(iocb, from);
	cifs_update_i_blocks_after_write(iocb, written);
	return written;
}

ssize_t cifs_loose_read_iter(struct kiocb *iocb, struct iov_iter *iter)
{
	ssize_t rc;
	struct inode *inode = file_inode(iocb->ki_filp);

	if (iocb->ki_flags & IOCB_DIRECT)
		return netfs_unbuffered_read_iter(iocb, iter);

	rc = cifs_revalidate_mapping(inode);
	if (rc)
		return rc;

	return netfs_file_read_iter(iocb, iter);
}

ssize_t cifs_file_write_iter(struct kiocb *iocb, struct iov_iter *from)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	struct cifsInodeInfo *cinode = CIFS_I(inode);
	ssize_t written;
	int rc;

	if (iocb->ki_filp->f_flags & O_DIRECT) {
		written = netfs_unbuffered_write_iter(iocb, from);
		cifs_update_i_blocks_after_write(iocb, written);
		if (written > 0 && CIFS_CACHE_READ(cinode)) {
			cifs_zap_mapping(inode);
			cifs_dbg(FYI,
				 "Set no oplock for inode=%p after a write operation\n",
				 inode);
			cifs_reset_oplock(cinode);
		}
		return written;
	}

	written = cifs_get_writer(cinode);
	if (written)
		return written;

	written = netfs_file_write_iter(iocb, from);
	cifs_update_i_blocks_after_write(iocb, written);

	if (!CIFS_CACHE_WRITE(CIFS_I(inode))) {
		rc = filemap_fdatawrite(inode->i_mapping);
		if (rc)
			cifs_dbg(FYI, "cifs_file_write_iter: %d rc on %p inode\n",
				 rc, inode);
	}

	cifs_put_writer(cinode);
	return written;
}

ssize_t
cifs_strict_readv(struct kiocb *iocb, struct iov_iter *to)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	struct cifsInodeInfo *cinode = CIFS_I(inode);
	struct cifs_sb_info *cifs_sb = CIFS_SB(inode);
	struct cifsFileInfo *cfile = (struct cifsFileInfo *)
						iocb->ki_filp->private_data;
	struct cifs_tcon *tcon = tlink_tcon(cfile->tlink);
	int rc = -EACCES;

	/*
	 * In strict cache mode we need to read from the server all the time
	 * if we don't have level II oplock because the server can delay mtime
	 * change - so we can't make a decision about inode invalidating.
	 * And we can also fail with pagereading if there are mandatory locks
	 * on pages affected by this read but not on the region from pos to
	 * pos+len-1.
	 */
	if (!CIFS_CACHE_READ(cinode))
		return netfs_unbuffered_read_iter(iocb, to);

	if ((cifs_sb_flags(cifs_sb) & CIFS_MOUNT_NOPOSIXBRL) == 0) {
		if (iocb->ki_flags & IOCB_DIRECT)
			return netfs_unbuffered_read_iter(iocb, to);
		return netfs_buffered_read_iter(iocb, to);
	}

	/*
	 * We need to hold the sem to be sure nobody modifies lock list
	 * with a brlock that prevents reading.
	 */
	if (iocb->ki_flags & IOCB_DIRECT) {
		rc = netfs_start_io_direct(inode);
		if (rc < 0)
			goto out;
		rc = -EACCES;
		down_read(&cinode->lock_sem);
		if (!cifs_find_lock_conflict(
			    cfile, iocb->ki_pos, iov_iter_count(to),
			    tcon->ses->server->vals->shared_lock_type,
			    0, NULL, NULL, CIFS_READ_OP))
			rc = netfs_unbuffered_read_iter_locked(iocb, to);
		up_read(&cinode->lock_sem);
		netfs_end_io_direct(inode);
	} else {
		rc = netfs_start_io_read(inode);
		if (rc < 0)
			goto out;
		rc = -EACCES;
		down_read(&cinode->lock_sem);
		if (!cifs_find_lock_conflict(
			    cfile, iocb->ki_pos, iov_iter_count(to),
			    tcon->ses->server->vals->shared_lock_type,
			    0, NULL, NULL, CIFS_READ_OP))
			rc = filemap_read(iocb, to, 0);
		up_read(&cinode->lock_sem);
		netfs_end_io_read(inode);
	}
out:
	return rc;
}

ssize_t cifs_strict_splice_read(struct file *in, loff_t *ppos,
				struct pipe_inode_info *pipe, size_t len,
				unsigned int flags)
{
	struct inode *inode = file_inode(in);
	struct cifs_sb_info *cifs_sb = CIFS_SB(inode);
	struct cifsInodeInfo *cinode = CIFS_I(inode);
	ssize_t rc;

	if (!CIFS_CACHE_READ(cinode))
		return copy_splice_read(in, ppos, pipe, len, flags);

	rc = netfs_start_io_read(inode);
	if (rc < 0)
		return rc;

	if (!CIFS_CACHE_READ(cinode)) {
		netfs_end_io_read(inode);
		return copy_splice_read(in, ppos, pipe, len, flags);
	}

	if (cifs_sb_flags(cifs_sb) & CIFS_MOUNT_NOPOSIXBRL) {
		struct cifsFileInfo *cfile = in->private_data;
		struct cifs_tcon *tcon = tlink_tcon(cfile->tlink);
		struct TCP_Server_Info *server = tcon->ses->server;

		down_read(&cinode->lock_sem);
		if (!CIFS_CACHE_READ(cinode)) {
			up_read(&cinode->lock_sem);
			netfs_end_io_read(inode);
			return copy_splice_read(in, ppos, pipe, len, flags);
		}
		if (cifs_find_lock_conflict(cfile, *ppos, len,
					    server->vals->shared_lock_type,
					    0, NULL, NULL, CIFS_READ_OP))
			rc = -EACCES;
		else
			rc = filemap_splice_read(in, ppos, pipe, len, flags);
		up_read(&cinode->lock_sem);
	} else {
		rc = filemap_splice_read(in, ppos, pipe, len, flags);
	}
	netfs_end_io_read(inode);
	return rc;
}

static vm_fault_t cifs_page_mkwrite(struct vm_fault *vmf)
{
	return netfs_page_mkwrite(vmf, NULL);
}

static const struct vm_operations_struct cifs_file_vm_ops = {
	.fault = filemap_fault,
	.map_pages = filemap_map_pages,
	.page_mkwrite = cifs_page_mkwrite,
};

int cifs_file_strict_mmap_prepare(struct vm_area_desc *desc)
{
	int xid, rc = 0;
	struct inode *inode = file_inode(desc->file);

	xid = get_xid();

	if (!CIFS_CACHE_READ(CIFS_I(inode)))
		rc = cifs_zap_mapping(inode);
	if (!rc)
		rc = generic_file_mmap_prepare(desc);
	if (!rc)
		desc->vm_ops = &cifs_file_vm_ops;

	free_xid(xid);
	return rc;
}

int cifs_file_mmap_prepare(struct vm_area_desc *desc)
{
	int rc, xid;

	xid = get_xid();

	rc = cifs_revalidate_file(desc->file);
	if (rc)
		cifs_dbg(FYI, "Validation prior to mmap failed, error=%d\n",
			 rc);
	if (!rc)
		rc = generic_file_mmap_prepare(desc);
	if (!rc)
		desc->vm_ops = &cifs_file_vm_ops;

	free_xid(xid);
	return rc;
}

static int is_inode_writable(struct cifsInodeInfo *cifs_inode)
{
	struct cifsFileInfo *open_file;

	spin_lock(&cifs_inode->open_file_lock);
	list_for_each_entry(open_file, &cifs_inode->openFileList, flist) {
		if (OPEN_FMODE(open_file->f_flags) & FMODE_WRITE) {
			spin_unlock(&cifs_inode->open_file_lock);
			return 1;
		}
	}
	spin_unlock(&cifs_inode->open_file_lock);
	return 0;
}

/* We do not want to update the file size from server for inodes
   open for write - to avoid races with writepage extending
   the file - in the future we could consider allowing
   refreshing the inode only on increases in the file size
   but this is tricky to do without racing with writebehind
   page caching in the current Linux kernel design */
bool is_size_safe_to_change(struct cifsInodeInfo *cifsInode, __u64 end_of_file,
			    bool from_readdir)
{
	struct cifs_sb_info *cifs_sb;
	unsigned long tlw;

	if (!cifsInode)
		return true;

	cifs_sb = CIFS_SB(cifsInode);

	if (is_inode_writable(cifsInode) ||
		((cifsInode->oplock & CIFS_CACHE_RW_FLG) != 0 && from_readdir)) {
		/* This inode is open for write at least once */

		/*
		 * Readdir data is unreliable when we have writable handles or
		 * an exclusive lease -- never allow it to change i_size, even
		 * on direct-IO mounts where the server's directory metadata
		 * can still lag behind the actual file state.
		 */
		if (from_readdir)
			return false;

		if (cifs_sb_flags(cifs_sb) & CIFS_MOUNT_DIRECT_IO) {
			/* since no page cache to corrupt on directio
			we can change size safely */
			return true;
		}

		if (i_size_read(&cifsInode->netfs.inode) < end_of_file)
			return true;

		return false;
	}

	/*
	 * No writable handles open. Check whether we are within the attribute
	 * cache validity window of a recent local modification.
	 *
	 * For the close() path: _cifsFileInfo_put() stamps time_last_write
	 * (via smp_store_release()) before releasing open_file_lock. That
	 * spin_unlock() is a store-release that pairs with the spin_lock()
	 * (load-acquire) in is_inode_writable() above, so if
	 * is_inode_writable() returned false the smp_load_acquire() below is
	 * guaranteed to observe any time_last_write update from a concurrent
	 * close(), covering all close paths including background I/O.
	 *
	 * For the setattr/truncate paths: those callers use smp_store_release()
	 * directly; the smp_load_acquire() below pairs with that store. There
	 * is no shared lock between setattr and readdir, so this relies on
	 * acquire-release semantics alone. The store propagation latency on
	 * weakly-ordered architectures (nanoseconds) is negligible relative to
	 * the acregmax window (seconds) and the readdir RPC round-trip
	 * (milliseconds), making this a sound design choice in practice.
	 *
	 * time_last_write == 0 means the inode has never been written locally;
	 * skip the window check to avoid false positives near boot time when
	 * jiffies is still close to INITIAL_JIFFIES on 32-bit systems.
	 */
	if (from_readdir) {
		/* Pairs with smp_store_release() in _cifsFileInfo_put() and setattr. */
		tlw = smp_load_acquire(&cifsInode->time_last_write);
		if (tlw && time_before(jiffies, tlw + cifs_sb->ctx->acregmax))
			return false;
	}

	return true;
}

void cifs_oplock_break(struct work_struct *work)
{
	struct cifsFileInfo *cfile = container_of(work, struct cifsFileInfo,
						  oplock_break);
	struct inode *inode = d_inode(cfile->dentry);
	struct super_block *sb = inode->i_sb;
	struct cifs_sb_info *cifs_sb = CIFS_SB(sb);
	struct cifsInodeInfo *cinode = CIFS_I(inode);
	bool cache_read, cache_write, cache_handle;
	struct cifs_tcon *tcon;
	struct TCP_Server_Info *server;
	struct tcon_link *tlink;
	unsigned int oplock;
	int rc = 0;
	bool purge_cache = false, oplock_break_cancelled;
	__u64 persistent_fid, volatile_fid;
	__u16 net_fid;

	/*
	 * Dropping the handle reference below also drops the dentry
	 * reference that pins this inode, and cinode is still needed to
	 * acknowledge the break and to report it as complete.  Hold the inode
	 * until that is done.
	 */
	ihold(inode);

	wait_on_bit(&cinode->flags, CIFS_INODE_PENDING_WRITERS,
			TASK_UNINTERRUPTIBLE);

	tlink = cifs_get_tlink(cfile->tlink);
	if (IS_ERR_OR_NULL(tlink)) {
		/* drop the reference taken when the break was queued */
		_cifsFileInfo_put(cfile, false /* do not wait for ourself */, false);
		goto out;
	}
	tcon = tlink_tcon(tlink);
	server = tcon->ses->server;

	scoped_guard(spinlock, &cinode->open_file_lock) {
		unsigned int sbflags = cifs_sb_flags(cifs_sb);

		server->ops->downgrade_oplock(server, cinode, cfile->oplock_level,
					      cfile->oplock_epoch, &purge_cache);
		oplock = READ_ONCE(cinode->oplock);
		cache_read = (oplock & CIFS_CACHE_READ_FLG) ||
			(sbflags & CIFS_MOUNT_RO_CACHE);
		cache_write = (oplock & CIFS_CACHE_WRITE_FLG) ||
			(sbflags & CIFS_MOUNT_RW_CACHE);
		cache_handle = oplock & CIFS_CACHE_HANDLE_FLG;
	}

	if (!cache_write && cache_read && cifs_has_mand_locks(cinode)) {
		cifs_dbg(FYI, "Reset oplock to None for inode=%p due to mand locks\n",
			 inode);
		cifs_reset_oplock(cinode);
		oplock = 0;
		cache_read = cache_write = cache_handle = false;
	}

	if (S_ISREG(inode->i_mode)) {
		if (cache_read)
			break_lease(inode, O_RDONLY);
		else
			break_lease(inode, O_WRONLY);
		rc = filemap_fdatawrite(inode->i_mapping);
		if (!cache_read || purge_cache) {
			rc = filemap_fdatawait(inode->i_mapping);
			mapping_set_error(inode->i_mapping, rc);
			cifs_zap_mapping(inode);
		}
		cifs_dbg(FYI, "Oplock flush inode %p rc %d\n", inode, rc);
		if (cache_write)
			goto oplock_break_ack;
	}

	rc = cifs_push_locks(cfile);
	if (rc)
		cifs_dbg(VFS, "Push locks rc = %d\n", rc);

oplock_break_ack:
	/*
	 * When oplock break is received and there are no active
	 * file handles but cached, then schedule deferred close immediately.
	 * So, new open will not use cached handle.
	 */

	if (!cache_handle && !list_empty(&cinode->deferred_closes))
		cifs_close_deferred_file(cinode);

	persistent_fid = cfile->fid.persistent_fid;
	volatile_fid = cfile->fid.volatile_fid;
	net_fid = cfile->fid.netfid;
	oplock_break_cancelled = cfile->oplock_break_cancelled;

	_cifsFileInfo_put(cfile, false /* do not wait for ourself */, false);
	/*
	 * MS-SMB2 3.2.5.19.1 and 3.2.5.19.2 (and MS-CIFS 3.2.5.42) do not require
	 * an acknowledgment to be sent when the file has already been closed.
	 */
	spin_lock(&cinode->open_file_lock);
	/* check list empty since can race with kill_sb calling tree disconnect */
	if (!oplock_break_cancelled && !list_empty(&cinode->openFileList)) {
		spin_unlock(&cinode->open_file_lock);
		rc = server->ops->oplock_response(tcon, persistent_fid,
						  volatile_fid, net_fid,
						  cinode, oplock);
		cifs_dbg(FYI, "Oplock release rc = %d\n", rc);
	} else
		spin_unlock(&cinode->open_file_lock);

	cifs_put_tlink(tlink);
out:
	cifs_done_oplock_break(cinode);
	iput(inode);
	if (atomic_dec_and_test(&cifs_sb->outstanding_rreq))
		wake_up_var(&cifs_sb->outstanding_rreq);
}

#ifdef CONFIG_SWAP
static void cifs_swap_submit_write(struct swap_io_ctx *ctx)
{
	struct swap_iocb *sio = ctx->sio;
	struct iov_iter iter;
	int ret;

	swap_fs_prepare_rw(ctx, WRITE, &iter);
	ret = netfs_unbuffered_write_iter_locked(&sio->iocb, &iter, NULL);
	if (ret != -EIOCBQUEUED)
		sio->iocb.ki_complete(&sio->iocb, ret);
}

static void cifs_swap_submit_read(struct swap_io_ctx *ctx)
{
	struct swap_iocb *sio = ctx->sio;
	struct iov_iter iter;
	int ret;

	swap_fs_prepare_rw(ctx, READ, &iter);
	ret = netfs_unbuffered_read_iter_locked(&sio->iocb, &iter);
	if (ret != -EIOCBQUEUED)
		sio->iocb.ki_complete(&sio->iocb, ret);
}

static const struct swap_ops cifs_swap_ops = {
	.flags			= SWAP_OPS_F_REQUIRE_NOFS,
	.submit_write		= cifs_swap_submit_write,
	.submit_read		= cifs_swap_submit_read,
	.can_merge		= swap_fs_can_merge,
};

static int cifs_swap_activate(struct swap_info_struct *sis,
			      struct file *swap_file, sector_t *span)
{
	struct cifsFileInfo *cfile = swap_file->private_data;
	struct inode *inode = swap_file->f_mapping->host;
	unsigned long blocks;
	long long isize;

	cifs_dbg(FYI, "swap activate\n");

	if (swap_file->f_mapping->a_ops != &cifs_addr_ops)
		/* Cannot support swap */
		return -EINVAL;

	spin_lock(&inode->i_lock);
	blocks = inode->i_blocks;
	isize = inode->i_size;
	spin_unlock(&inode->i_lock);
	if (blocks*512 < isize) {
		pr_warn("swap activate: swapfile has holes\n");
		return -EINVAL;
	}
	*span = sis->pages;

	pr_warn_once("Swap support over SMB3 is experimental\n");

	/*
	 * TODO: consider adding ACL (or documenting how) to prevent other
	 * users (on this or other systems) from reading it
	 */


	/* TODO: add sk_set_memalloc(inet) or similar */

	if (cfile)
		cfile->swapfile = true;
	/*
	 * TODO: Since file already open, we can't open with DENY_ALL here
	 * but we could add call to grab a byte range lock to prevent others
	 * from reading or writing the file
	 */
	return swap_fs_activate(sis, &cifs_swap_ops);
}

static void cifs_swap_deactivate(struct file *file)
{
	struct cifsFileInfo *cfile = file->private_data;

	cifs_dbg(FYI, "swap deactivate\n");

	/* TODO: undo sk_set_memalloc(inet) will eventually be needed */

	if (cfile)
		cfile->swapfile = false;

	/* do we need to unpin (or unlock) the file */
}
#else
#define cifs_swap_activate	NULL
#define cifs_swap_deactivate	NULL
#endif /* CONFIG_SWAP */

const struct address_space_operations cifs_addr_ops = {
	.read_folio	= netfs_read_folio,
	.readahead	= netfs_readahead,
	.writepages	= netfs_writepages,
	.dirty_folio	= netfs_dirty_folio,
	.release_folio	= netfs_release_folio,
	.direct_IO	= noop_direct_IO,
	.invalidate_folio = netfs_invalidate_folio,
	.migrate_folio	= filemap_migrate_folio,
	/*
	 * TODO: investigate and if useful we could add an is_dirty_writeback
	 * helper if needed
	 */
	.swap_activate	= cifs_swap_activate,
	.swap_deactivate = cifs_swap_deactivate,
};

/*
 * cifs_readahead requires the server to support a buffer large enough to
 * contain the header plus one complete page of data.  Otherwise, we need
 * to leave cifs_readahead out of the address space operations.
 */
const struct address_space_operations cifs_addr_ops_smallbuf = {
	.read_folio	= netfs_read_folio,
	.writepages	= netfs_writepages,
	.dirty_folio	= netfs_dirty_folio,
	.release_folio	= netfs_release_folio,
	.invalidate_folio = netfs_invalidate_folio,
	.migrate_folio	= filemap_migrate_folio,
};
