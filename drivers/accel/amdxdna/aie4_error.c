// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2026, Advanced Micro Devices, Inc.
 */

#include <drm/drm_cache.h>
#include <drm/drm_print.h>
#include <linux/bitfield.h>
#include <linux/io.h>
#include <linux/minmax.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#include "aie.h"
#include "aie4_msg_priv.h"
#include "aie4_pci.h"
#include "amdxdna_ctx.h"
#include "amdxdna_error.h"
#include "amdxdna_mailbox.h"
#include "amdxdna_pci_drv.h"

/*
 * struct aie4_async_event - one async event report slice
 * @ndev: device handle
 * @events: owning pool
 * @work: worker that reports the event and registers the slice again
 * @buf: CPU address of the slice
 * @addr: DMA address of the slice
 * @resp: last response; status is MAX_AIE4_MSG_STATUS_CODE when none
 * @resp_gen: @gen when the last response arrived
 * @resp_ctx_gen: device context generation when the last response arrived
 */
struct aie4_async_event {
	struct amdxdna_dev_hdl			*ndev;
	struct aie4_async_events		*events;
	struct work_struct			work;
	void					*buf;
	dma_addr_t				addr;
	struct aie4_msg_async_event_config_resp	resp;
	u32					resp_gen;
	u64					resp_ctx_gen;
};

/*
 * struct aie4_async_events - async event work and report buffers
 * @wq: ordered workqueue for async event work
 * @buf: one buffer holding AIE4_ASYNC_BUF_SIZE per event; empty without events
 * @gen: bumped when the mailbox channel stops
 * @event_cnt: number of slices, 0 when no buffer is allocated
 * @event: per slice state
 */
struct aie4_async_events {
	struct workqueue_struct		*wq;
	struct aie4_msg_buf		buf;
	u32				gen;
	u32				event_cnt;
	struct aie4_async_event		event[];
};

static int aie4_async_event_cb(void *handle, void __iomem *data, size_t size)
{
	struct aie4_async_event *e = handle;

	/* The channel calls back with data == NULL when it stops; skip it. */
	if (!data)
		return 0;

	/* Tag the response with the channel it arrived on. */
	e->resp_gen = READ_ONCE(e->events->gen);
	/* Contexts created after this event are not the one it reports. */
	e->resp_ctx_gen = READ_ONCE(e->ndev->ctx_gen);
	e->resp.type = readl(data +
		offsetof(struct aie4_msg_async_event_config_resp, type));
	wmb(); /* Update status last; the worker reads it first */
	WRITE_ONCE(e->resp.status, readl(data +
		offsetof(struct aie4_msg_async_event_config_resp, status)));
	queue_work(e->events->wq, &e->work);
	return 0;
}

static int aie4_async_event_send(struct aie4_async_event *e)
{
	/* Firmware may write a short report; do not leave an older one behind. */
	memset(e->buf, 0, AIE4_ASYNC_BUF_SIZE);
	drm_clflush_virt_range(e->buf, AIE4_ASYNC_BUF_SIZE); /* device can access */
	return aie4_register_async_event_msg(e->ndev, e->addr, AIE4_ASYNC_BUF_SIZE,
					     e, aie4_async_event_cb);
}

static const char *aie4_ctx_error_str(u32 error_type)
{
	switch (error_type) {
	case AIE4_ASYNC_EVENT_CTX_ERR_HWSCH_FAILURE:
		return "HWSCH_FAILURE";
	case AIE4_ASYNC_EVENT_CTX_ERR_STOP_FAILURE:
		return "STOP_FAILURE";
	case AIE4_ASYNC_EVENT_CTX_ERR_AIE_FAILURE:
		return "AIE_FAILURE";
	case AIE4_ASYNC_EVENT_CTX_ERR_PREEMPTION_TIMEOUT:
		return "PREEMPTION_TIMEOUT";
	case AIE4_ASYNC_EVENT_CTX_ERR_NEW_PROCESS_FAILURE:
		return "NEW_PROCESS_FAILURE";
	case AIE4_ASYNC_EVENT_CTX_ERR_UC_CRITICAL_ERROR:
		return "UC_CRITICAL_ERROR";
	case AIE4_ASYNC_EVENT_CTX_ERR_UC_COMPLETION_TIMEOUT:
		return "UC_COMPLETION_TIMEOUT";
	default:
		return "UNKNOWN";
	}
}

/* TDR: the context timed out rather than failed. */
static bool aie4_tdr_detected(u32 error_type)
{
	return error_type == AIE4_ASYNC_EVENT_CTX_ERR_UC_COMPLETION_TIMEOUT ||
	       error_type == AIE4_ASYNC_EVENT_CTX_ERR_PREEMPTION_TIMEOUT;
}

static enum amdxdna_error_num aie4_ctx_error_num(u32 error_type)
{
	switch (error_type) {
	case AIE4_ASYNC_EVENT_CTX_ERR_HWSCH_FAILURE:
	case AIE4_ASYNC_EVENT_CTX_ERR_STOP_FAILURE:
		return AMDXDNA_ERROR_NUM_KDS_CU;
	case AIE4_ASYNC_EVENT_CTX_ERR_AIE_FAILURE:
	case AIE4_ASYNC_EVENT_CTX_ERR_PREEMPTION_TIMEOUT:
	case AIE4_ASYNC_EVENT_CTX_ERR_NEW_PROCESS_FAILURE:
	case AIE4_ASYNC_EVENT_CTX_ERR_UC_CRITICAL_ERROR:
	case AIE4_ASYNC_EVENT_CTX_ERR_UC_COMPLETION_TIMEOUT:
		return AMDXDNA_ERROR_NUM_KDS_EXEC;
	default:
		return AMDXDNA_ERROR_NUM_UNKNOWN;
	}
}

/* Keep the error for the DRM_AMDXDNA_HW_LAST_ASYNC_ERR query. */
static void aie4_record_async_error(struct amdxdna_dev_hdl *ndev,
				    enum amdxdna_error_num err_num,
				    u32 ctx_status, u32 ctx_id)
{
	struct amdxdna_async_error *rec = &ndev->last_async_err;

	drm_WARN_ON(&ndev->aie.xdna->ddev, !mutex_is_locked(&ndev->aie.xdna->dev_lock));
	rec->err_code = AMDXDNA_ERROR_ENCODE(err_num, AMDXDNA_ERROR_MODULE_AIE_CORE);
	rec->ts_us = ktime_to_us(ktime_get_real());
	rec->ex_err_code = AMDXDNA_EXTRA_ERR_CTX_ENCODE(ctx_status, ctx_id);
}

/* Reset the context with firmware ID ctx_id that existed at generation gen. */
static void aie4_reset_hwctx_by_id(struct amdxdna_dev_hdl *ndev, u32 ctx_id,
				   u64 gen, bool timeout, u64 seq,
				   const struct aie4_async_ctx_error *ctx_err)
{
	struct amdxdna_dev *xdna = ndev->aie.xdna;
	bool found = false;
	struct amdxdna_client *client;
	struct amdxdna_hwctx *hwctx;
	unsigned long hwctx_id;
	int idx;

	drm_WARN_ON(&xdna->ddev, !mutex_is_locked(&xdna->dev_lock));

	amdxdna_for_each_client(xdna, client) {
		idx = srcu_read_lock(&client->hwctx_srcu);
		amdxdna_for_each_hwctx(client, hwctx_id, hwctx) {
			if (!hwctx->priv || hwctx->priv->hw_ctx_id != ctx_id ||
			    hwctx->priv->gen > gen)
				continue;
			found = true;
			if (timeout && !aie4_hwctx_job_hung(hwctx, seq))
				break;
			if (timeout)
				aie4_record_async_error(ndev, AMDXDNA_ERROR_NUM_KDS_EXEC,
							0, ctx_id);
			aie4_hwctx_reset(hwctx, ctx_err);
			break;
		}
		srcu_read_unlock(&client->hwctx_srcu, idx);
		if (found)
			break;
	}

	if (!found)
		XDNA_DBG(xdna, "Context %u was already reset or destroyed", ctx_id);
}

static void aie4_log_health_report(struct amdxdna_dev *xdna,
				   struct aie4_msg_app_health_report *health)
{
	u32 num_uc, i;

	if (!health->version) {
		XDNA_ERR(xdna, "No app health report from firmware");
		return;
	}

	num_uc = FIELD_GET(AIE4_APP_HEALTH_NUM_UC, health->ctx_num_uc);
	XDNA_ERR(xdna, "App health report version %u.%u:",
		 (u32)FIELD_GET(AIE4_APP_HEALTH_MAJOR_VER, health->version),
		 (u32)FIELD_GET(AIE4_APP_HEALTH_MINOR_VER, health->version));
	XDNA_ERR(xdna, "\tContext status: %u",
		 (u32)FIELD_GET(AIE4_APP_HEALTH_CTX_STATUS, health->ctx_num_uc));
	XDNA_ERR(xdna, "\tActive uC count: %u", num_uc);
	XDNA_ERR(xdna, "\tCurrent run list index: %u", health->runlist_read_idx);

	for (i = 0; i < min(num_uc, AIE4_MPNPUFW_MAX_UC_COUNT); i++) {
		struct aie4_uc_health_info *uc = &health->uc_info[i];

		XDNA_ERR(xdna, "\tuC %u: fw_state %u idle 0x%x misc 0x%x page %u offset 0x%x",
			 uc->uc_idx, uc->fw_state, uc->uc_idle_status,
			 uc->misc_status, uc->page_idx, uc->offset);
		XDNA_ERR(xdna, "\t\tPC 0x%x EAR 0x%x ESR 0x%x",
			 uc->uc_pc, uc->uc_ear, uc->uc_esr);
	}
}

static void aie4_async_ctx_error(struct aie4_async_event *e)
{
	struct aie4_async_ctx_error *ctx_err = e->buf;
	struct aie4_msg_app_health_report *health = &ctx_err->app_health_report;
	struct amdxdna_dev_hdl *ndev = e->ndev;
	struct amdxdna_dev *xdna = ndev->aie.xdna;
	u32 ctx_id = ctx_err->ctx_id;
	u32 ctx_status = 0;

	if (aie4_tdr_detected(ctx_err->error_type))
		XDNA_ERR(xdna, "TDR on context %u: %s", ctx_id,
			 aie4_ctx_error_str(ctx_err->error_type));
	else
		XDNA_ERR(xdna, "Firmware reported context %u event: %s", ctx_id,
			 aie4_ctx_error_str(ctx_err->error_type));
	aie4_log_health_report(xdna, health);

	if (health->version)
		ctx_status = FIELD_GET(AIE4_APP_HEALTH_CTX_STATUS, health->ctx_num_uc);
	aie4_record_async_error(ndev, aie4_ctx_error_num(ctx_err->error_type),
				ctx_status, ctx_id);

	aie4_reset_hwctx_by_id(ndev, ctx_id, e->resp_ctx_gen, false, 0, ctx_err);
}

static void aie4_async_event_report(struct aie4_async_event *e)
{
	struct amdxdna_dev *xdna = e->ndev->aie.xdna;

	switch (e->resp.type) {
	case AIE4_ASYNC_EVENT_TYPE_AIE_ERROR:
		XDNA_ERR(xdna, "Firmware reported an AIE event");
		break;
	case AIE4_ASYNC_EVENT_TYPE_CTX_ERROR:
		aie4_async_ctx_error(e);
		break;
	default:
		XDNA_WARN(xdna, "Unknown async event type %u", e->resp.type);
		break;
	}
}

static void aie4_async_event_worker(struct work_struct *work)
{
	struct aie4_async_event *e = container_of(work, struct aie4_async_event, work);
	struct amdxdna_dev *xdna = e->ndev->aie.xdna;
	u32 status;

	/*
	 * Stop and register also hold dev_lock, so the slice is not reused
	 * while read.
	 */
	guard(mutex)(&xdna->dev_lock);

	status = READ_ONCE(e->resp.status);
	/* Nothing to report, or the slice was registered again. */
	if (status == MAX_AIE4_MSG_STATUS_CODE)
		return;
	smp_rmb(); /* Read type after status; pairs with wmb() in the callback */
	e->resp.status = MAX_AIE4_MSG_STATUS_CODE;

	/* Skip an event left over from a previous channel. */
	if (e->resp_gen != e->events->gen)
		return;

	/* Firmware rejected the buffer, so stop sending it. */
	if (status != AIE4_MSG_STATUS_SUCCESS) {
		if (status == AIE4_MSG_STATUS_ASYNC_EVENT_MSGS_FULL)
			XDNA_DBG(xdna, "Async event buffer not taken, firmware is full");
		else
			XDNA_WARN(xdna, "Firmware did not take async event buffer, status %u",
				  status);
		return;
	}

	/* Read what firmware wrote, not cached data. */
	drm_clflush_virt_range(e->buf, AIE4_ASYNC_BUF_SIZE);
	print_hex_dump_debug("AIE4 async event: ", DUMP_PREFIX_OFFSET, 16, 4,
			     e->buf, 0x100, false);
	aie4_async_event_report(e);

	if (aie4_async_event_send(e))
		XDNA_WARN(xdna, "Failed to register async event buffer again");
}

/* Allocate at probe; register at each hardware start. */
int aie4_async_events_alloc(struct amdxdna_dev_hdl *ndev, u32 num_events)
{
	struct amdxdna_dev *xdna = ndev->aie.xdna;
	struct aie4_async_events *events;
	u32 i;
	int ret;

	events = kzalloc_flex(*events, event, num_events);
	if (!events)
		return -ENOMEM;
	events->event_cnt = num_events;

	events->wq = alloc_ordered_workqueue("aie4_async_wq", 0);
	if (!events->wq) {
		ret = -ENOMEM;
		goto free_events;
	}

	/* A VF uses only the workqueue and registers no buffers. */
	if (!num_events)
		goto done;

	ret = aie4_alloc_msg_buffer(xdna, &events->buf,
				    AIE4_ASYNC_BUF_SIZE * num_events);
	if (ret) {
		XDNA_ERR(xdna, "Failed to alloc async event buffers, ret %d", ret);
		goto destroy_wq;
	}

	for (i = 0; i < num_events; i++) {
		struct aie4_async_event *e = &events->event[i];
		u32 offset = i * AIE4_ASYNC_BUF_SIZE;

		e->ndev = ndev;
		e->events = events;
		e->buf = events->buf.vaddr + offset;
		e->addr = events->buf.dma_addr + offset;
		e->resp.status = MAX_AIE4_MSG_STATUS_CODE;
		INIT_WORK(&e->work, aie4_async_event_worker);
	}

done:
	ndev->async_events = events;
	return 0;

destroy_wq:
	destroy_workqueue(events->wq);
free_events:
	kfree(events);
	return ret;
}

/* Called after hw stop, when firmware has released the buffers. */
void aie4_async_events_free(struct amdxdna_dev_hdl *ndev)
{
	struct amdxdna_dev *xdna = ndev->aie.xdna;
	struct aie4_async_events *events = ndev->async_events;

	drm_WARN_ON(&xdna->ddev, !mutex_is_locked(&xdna->dev_lock));

	if (!events)
		return;

	ndev->async_events = NULL;

	/* Workers take dev_lock; let them finish without it. */
	mutex_unlock(&xdna->dev_lock);
	destroy_workqueue(events->wq);
	mutex_lock(&xdna->dev_lock);

	aie4_free_msg_buffer(xdna, &events->buf);
	kfree(events);
}

/*
 * Register the slices on the current channel. If this does not succeed,
 * the caller stops the channel.
 */
int aie4_async_events_register(struct amdxdna_dev_hdl *ndev, u32 num_events)
{
	struct aie4_async_events *events = ndev->async_events;
	struct amdxdna_dev *xdna = ndev->aie.xdna;
	u32 i, cnt;
	int ret;

	drm_WARN_ON(&xdna->ddev, !mutex_is_locked(&xdna->dev_lock));

	cnt = min(num_events, events->event_cnt);
	for (i = 0; i < cnt; i++) {
		struct aie4_async_event *e = &events->event[i];

		/* Clear any event the previous channel left. */
		e->resp.status = MAX_AIE4_MSG_STATUS_CODE;
		ret = aie4_async_event_send(e);
		if (ret) {
			XDNA_ERR(xdna, "Failed to register async event buffer %u, ret %d",
				 i, ret);
			return ret;
		}
	}

	XDNA_DBG(xdna, "Registered %u async event buffers", cnt);
	return 0;
}

/* Bump @gen so workers skip events from the destroyed channel. */
void aie4_async_events_stop(struct amdxdna_dev_hdl *ndev)
{
	struct aie4_async_events *events = ndev->async_events;

	if (events)
		WRITE_ONCE(events->gen, events->gen + 1);
}

/*
 * struct aie4_async_note - context error notification from firmware
 * @work: worker that resets the context
 * @ndev: device handle
 * @events: pool owning the workqueue
 * @gen: @events gen when the notification arrived
 * @ctx_gen: device context generation when the notification arrived
 * @ctx_id: firmware context ID
 */
struct aie4_async_note {
	struct work_struct		work;
	struct amdxdna_dev_hdl		*ndev;
	struct aie4_async_events	*events;
	u32				gen;
	u64				ctx_gen;
	u32				ctx_id;
};

static void aie4_async_note_worker(struct work_struct *work)
{
	struct aie4_async_note *note = container_of(work, struct aie4_async_note, work);
	struct amdxdna_dev_hdl *ndev = note->ndev;
	struct amdxdna_dev *xdna = ndev->aie.xdna;

	mutex_lock(&xdna->dev_lock);
	/* Skip a notification left over from a previous channel. */
	if (note->gen != note->events->gen)
		goto unlock;

	/* There is no report, so record it like a job timeout. */
	aie4_record_async_error(ndev, AMDXDNA_ERROR_NUM_KDS_EXEC, 0, note->ctx_id);
	aie4_reset_hwctx_by_id(ndev, note->ctx_id, note->ctx_gen, false, 0, NULL);

unlock:
	mutex_unlock(&xdna->dev_lock);
	kfree(note);
}

/*
 * Called from the mailbox receive worker for each message firmware sends on
 * its own, so defer the context reset to the async event workqueue.
 */
int aie4_async_note_cb(void *handle, u32 opcode, void __iomem *data, size_t size)
{
	struct amdxdna_dev_hdl *ndev = handle;
	struct aie4_async_events *events = ndev->async_events;
	struct amdxdna_dev *xdna = ndev->aie.xdna;
	struct aie4_async_note *note;
	u32 event_id, type, ctx_id;

	if (opcode != AIE4_MSG_OP_ASYNC_EVENT_NOTE ||
	    size < sizeof(struct aie4_msg_async_note))
		return -EINVAL;

	event_id = readl(data + offsetof(struct aie4_msg_async_note, event_id));
	switch (event_id) {
	case AIE4_ASYNC_NOTE_CONTEXT_ERROR:
		ctx_id = readl(data + offsetof(struct aie4_msg_async_note,
					       context_error.ctx_id));
		XDNA_ERR(xdna, "Firmware reported context %u error", ctx_id);
		break;
	case AIE4_ASYNC_NOTE_REPORT_DROPPED:
		type = readl(data + offsetof(struct aie4_msg_async_note,
					     report_dropped.async_event_type));
		ctx_id = readl(data + offsetof(struct aie4_msg_async_note,
					       report_dropped.ctx_id));
		/* An AIE error also sends CONTEXT_ERROR; reset only for this one. */
		if (type != AIE4_ASYNC_EVENT_TYPE_CTX_ERROR) {
			XDNA_ERR(xdna, "Firmware had no async event buffer, type %u context %u",
				 type, ctx_id);
			return 0;
		}
		XDNA_ERR(xdna,
			 "TDR or uC error on context %u without a report",
			 ctx_id);
		break;
	case AIE4_ASYNC_NOTE_POWER_ERROR:
		XDNA_ERR(xdna, "Firmware reported a power sequencing error");
		return 0;
	default:
		XDNA_DBG(xdna, "Firmware notification %u ignored", event_id);
		return 0;
	}

	/* The PF runs no contexts. */
	if (!events)
		return 0;

	/* Called from the mailbox receive worker, which must not block. */
	note = kzalloc_obj(*note, GFP_NOWAIT);
	if (!note)
		return -ENOMEM;

	note->ndev = ndev;
	note->events = events;
	note->gen = READ_ONCE(events->gen);
	/* Contexts created after this notification are not the one it reports. */
	note->ctx_gen = READ_ONCE(ndev->ctx_gen);
	note->ctx_id = ctx_id;
	INIT_WORK(&note->work, aie4_async_note_worker);
	queue_work(events->wq, &note->work);
	return 0;
}

struct aie4_ctx_hung_work {
	struct work_struct	work;
	struct amdxdna_dev_hdl	*ndev;
	u32			ctx_id;
	u64			ctx_gen;
	u64			seq;
};

static void aie4_ctx_hung_worker(struct work_struct *work)
{
	struct aie4_ctx_hung_work *tw = container_of(work, struct aie4_ctx_hung_work, work);
	struct amdxdna_dev *xdna = tw->ndev->aie.xdna;

	mutex_lock(&xdna->dev_lock);
	aie4_reset_hwctx_by_id(tw->ndev, tw->ctx_id, tw->ctx_gen, true, tw->seq, NULL);
	mutex_unlock(&xdna->dev_lock);

	kfree(tw);
}

void aie4_ctx_hung_queue(struct amdxdna_hwctx *hwctx, u64 seq)
{
	struct amdxdna_dev_hdl *ndev = hwctx->client->xdna->dev_handle;
	struct aie4_ctx_hung_work *tw;

	if (!ndev->async_events)
		return;

	/* Runs on the fence-signalling path under dev_lock; do not reclaim. */
	tw = kzalloc_obj(*tw, GFP_NOWAIT);
	if (!tw)
		return;

	tw->ndev = ndev;
	tw->ctx_id = READ_ONCE(hwctx->priv->hw_ctx_id);
	tw->ctx_gen = READ_ONCE(hwctx->priv->gen);
	tw->seq = seq;
	INIT_WORK(&tw->work, aie4_ctx_hung_worker);
	queue_work(ndev->async_events->wq, &tw->work);
}
