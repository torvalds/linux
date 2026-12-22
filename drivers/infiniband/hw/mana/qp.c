// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2022, Microsoft Corporation. All rights reserved.
 */

#include "mana_ib.h"

static void mana_ib_qp_error_work(struct work_struct *work);

static int mana_ib_cfg_vport_steering(struct mana_ib_dev *dev,
				      struct net_device *ndev,
				      mana_handle_t default_rxobj,
				      mana_handle_t ind_table[],
				      u32 log_ind_tbl_size, u32 rx_hash_key_len,
				      u8 *rx_hash_key)
{
	struct mana_port_context *mpc = netdev_priv(ndev);
	struct mana_cfg_rx_steer_req_v2 *req;
	struct mana_cfg_rx_steer_resp resp = {};
	struct gdma_context *gc;
	u32 req_buf_size;
	int i, err;

	gc = mdev_to_gc(dev);

	if (rx_hash_key_len > sizeof(req->hashkey))
		return -EINVAL;

	req_buf_size = struct_size(req, indir_tab, MANA_INDIRECT_TABLE_DEF_SIZE);
	req = kzalloc(req_buf_size, GFP_KERNEL);
	if (!req)
		return -ENOMEM;

	mana_gd_init_req_hdr(&req->hdr, MANA_CONFIG_VPORT_RX, req_buf_size,
			     sizeof(resp));

	req->hdr.req.msg_version = GDMA_MESSAGE_V2;

	req->vport = mpc->port_handle;
	req->rx_enable = 1;
	req->update_default_rxobj = 1;
	req->default_rxobj = default_rxobj;
	req->hdr.dev_id = gc->mana.dev_id;

	/* If there are more than 1 entries in indirection table, enable RSS */
	if (log_ind_tbl_size)
		req->rss_enable = true;

	req->num_indir_entries = MANA_INDIRECT_TABLE_DEF_SIZE;
	req->indir_tab_offset = offsetof(struct mana_cfg_rx_steer_req_v2,
					 indir_tab);
	req->update_indir_tab = true;
	req->cqe_coalescing_enable = 1;

	/* The ind table passed to the hardware must have
	 * MANA_INDIRECT_TABLE_DEF_SIZE entries. Adjust the verb
	 * ind_table to MANA_INDIRECT_TABLE_SIZE if required
	 */
	ibdev_dbg(&dev->ib_dev, "ind table size %u\n", 1 << log_ind_tbl_size);
	for (i = 0; i < MANA_INDIRECT_TABLE_DEF_SIZE; i++) {
		req->indir_tab[i] = ind_table[i % (1 << log_ind_tbl_size)];
		ibdev_dbg(&dev->ib_dev, "index %u handle 0x%llx\n", i,
			  req->indir_tab[i]);
	}

	req->update_hashkey = true;
	if (rx_hash_key_len)
		memcpy(req->hashkey, rx_hash_key, rx_hash_key_len);
	else
		netdev_rss_key_fill(req->hashkey, MANA_HASH_KEY_SIZE);

	ibdev_dbg(&dev->ib_dev, "vport handle %llu default_rxobj 0x%llx\n",
		  req->vport, default_rxobj);

	err = mana_gd_send_request(gc, req_buf_size, req, sizeof(resp), &resp);
	kfree(req);
	return err;
}

static int mana_ib_create_qp_rss(struct ib_qp *ibqp, struct ib_pd *pd,
				 struct ib_qp_init_attr *attr,
				 struct ib_udata *udata)
{
	struct mana_ib_pd *mana_pd = container_of(pd, struct mana_ib_pd, ibpd);
	struct mana_ib_qp *qp = container_of(ibqp, struct mana_ib_qp, ibqp);
	struct mana_ib_dev *mdev =
		container_of(pd->device, struct mana_ib_dev, ib_dev);
	struct ib_rwq_ind_table *ind_tbl = attr->rwq_ind_tbl;
	struct mana_ib_create_qp_rss_resp resp = {};
	struct mana_ib_create_qp_rss ucmd;
	mana_handle_t *mana_ind_table;
	struct mana_port_context *mpc;
	unsigned int ind_tbl_size;
	struct net_device *ndev;
	struct mana_ib_cq *cq;
	struct mana_ib_wq *wq;
	struct mana_eq *eq;
	struct ib_cq *ibcq;
	struct ib_wq *ibwq;
	int i = 0;
	u32 port;
	int ret;

	if (!udata)
		return -EINVAL;

	ret = ib_copy_validate_udata_in(udata, ucmd, port);
	if (ret)
		return ret;

	if (attr->cap.max_recv_wr > mdev->adapter_caps.max_qp_wr) {
		ibdev_dbg(&mdev->ib_dev,
			  "Requested max_recv_wr %d exceeding limit\n",
			  attr->cap.max_recv_wr);
		return -EINVAL;
	}

	if (attr->cap.max_recv_sge > MAX_RX_WQE_SGL_ENTRIES) {
		ibdev_dbg(&mdev->ib_dev,
			  "Requested max_recv_sge %d exceeding limit\n",
			  attr->cap.max_recv_sge);
		return -EINVAL;
	}

	ind_tbl_size = 1 << ind_tbl->log_ind_tbl_size;
	if (ind_tbl_size > MANA_INDIRECT_TABLE_DEF_SIZE) {
		ibdev_dbg(&mdev->ib_dev,
			  "Indirect table size %d exceeding limit\n",
			  ind_tbl_size);
		return -EINVAL;
	}

	if (ucmd.rx_hash_function != MANA_IB_RX_HASH_FUNC_TOEPLITZ) {
		ibdev_dbg(&mdev->ib_dev,
			  "RX Hash function is not supported, %d\n",
			  ucmd.rx_hash_function);
		return -EINVAL;
	}

	/* IB ports start with 1, MANA start with 0 */
	port = ucmd.port;
	ndev = mana_ib_get_netdev(pd->device, port);
	if (!ndev) {
		ibdev_dbg(&mdev->ib_dev, "Invalid port %u in creating qp\n",
			  port);
		return -EINVAL;
	}
	mpc = netdev_priv(ndev);

	ibdev_dbg(&mdev->ib_dev, "rx_hash_function %d port %d\n",
		  ucmd.rx_hash_function, port);

	mana_ind_table = kzalloc_objs(mana_handle_t, ind_tbl_size);
	if (!mana_ind_table) {
		ret = -ENOMEM;
		goto fail;
	}

	qp->port = port;

	/* Take a reference on the vport to ensure EQs outlive this QP.
	 * The vport must already be configured by a raw QP on the
	 * same port — cross-port PD sharing is not supported.
	 * Only one RSS QP per vport is allowed because each one
	 * overwrites the steering config and destroy disables RX
	 * globally.
	 */
	mutex_lock(&mana_pd->vport_mutex);
	if (!mana_pd->vport_use_count || mana_pd->vport_port != port) {
		mutex_unlock(&mana_pd->vport_mutex);
		ret = -EINVAL;
		goto fail;
	}
	if (mana_pd->has_rss_qp) {
		mutex_unlock(&mana_pd->vport_mutex);
		ibdev_dbg(&mdev->ib_dev,
			  "Only one RSS QP per vport is supported\n");
		ret = -EBUSY;
		goto fail;
	}
	mana_pd->vport_use_count++;
	mana_pd->has_rss_qp = true;
	mutex_unlock(&mana_pd->vport_mutex);

	for (i = 0; i < ind_tbl_size; i++) {
		struct mana_obj_spec wq_spec = {};
		struct mana_obj_spec cq_spec = {};

		ibwq = ind_tbl->ind_tbl[i];
		wq = container_of(ibwq, struct mana_ib_wq, ibwq);

		ibcq = ibwq->cq;
		cq = container_of(ibcq, struct mana_ib_cq, ibcq);

		wq_spec.gdma_region = wq->queue.gdma_region;
		wq_spec.queue_size = wq->wq_buf_size;

		cq_spec.gdma_region = cq->queue.gdma_region;
		cq_spec.queue_size = cq->cqe * COMP_ENTRY_SIZE;
		cq_spec.modr_ctx_id = 0;
		/* Map comp_vector to a per-vPort EQ. The modulo handles
		 * the case where the RDMA-advertised num_comp_vectors
		 * exceeds this port's num_queues (e.g. after ethtool -L
		 * reduces it), remapping to an available EQ rather than
		 * failing the QP creation.
		 */
		eq = &mpc->eqs[cq->comp_vector % mpc->num_queues];
		cq_spec.attached_eq = eq->eq->id;

		ret = mana_create_wq_obj(mpc, mpc->port_handle, GDMA_RQ,
					 &wq_spec, &cq_spec, &wq->rx_object);
		if (ret)
			goto free_vport;

		/* The GDMA regions are now owned by the WQ object */
		wq->queue.gdma_region = GDMA_INVALID_DMA_REGION;
		cq->queue.gdma_region = GDMA_INVALID_DMA_REGION;

		wq->queue.id = wq_spec.queue_index;
		cq->queue.id = cq_spec.queue_index;

		ibdev_dbg(&mdev->ib_dev,
			  "rx_object 0x%llx wq id %llu cq id %llu\n",
			  wq->rx_object, wq->queue.id, cq->queue.id);

		resp.entries[i].cqid = cq->queue.id;
		resp.entries[i].wqid = wq->queue.id;

		mana_ind_table[i] = wq->rx_object;

		/* Create CQ table entry */
		ret = mana_ib_install_cq_cb(mdev, cq);
		if (ret) {
			mana_destroy_wq_obj(mpc, GDMA_RQ, wq->rx_object);
			goto free_vport;
		}
	}
	resp.num_entries = i;

	ret = mana_ib_cfg_vport_steering(mdev, ndev, wq->rx_object,
					 mana_ind_table,
					 ind_tbl->log_ind_tbl_size,
					 ucmd.rx_hash_key_len,
					 ucmd.rx_hash_key);
	if (ret)
		goto free_vport;

	ret = ib_respond_udata(udata, resp);
	if (ret)
		goto err_disable_vport_rx;

	kfree(mana_ind_table);

	return 0;

err_disable_vport_rx:
	mana_disable_vport_rx(mpc);
free_vport:
	while (i-- > 0) {
		ibwq = ind_tbl->ind_tbl[i];
		ibcq = ibwq->cq;
		wq = container_of(ibwq, struct mana_ib_wq, ibwq);
		cq = container_of(ibcq, struct mana_ib_cq, ibcq);

		mana_ib_remove_cq_cb(mdev, cq);
		mana_destroy_wq_obj(mpc, GDMA_RQ, wq->rx_object);
	}

	mutex_lock(&mana_pd->vport_mutex);
	mana_pd->has_rss_qp = false;
	mutex_unlock(&mana_pd->vport_mutex);

	mana_ib_uncfg_vport(mdev, mana_pd, port);

fail:
	kfree(mana_ind_table);

	return ret;
}

static int mana_ib_create_qp_raw(struct ib_qp *ibqp, struct ib_pd *ibpd,
				 struct ib_qp_init_attr *attr,
				 struct ib_udata *udata)
{
	struct mana_ib_pd *pd = container_of(ibpd, struct mana_ib_pd, ibpd);
	struct mana_ib_qp *qp = container_of(ibqp, struct mana_ib_qp, ibqp);
	struct mana_ib_dev *mdev =
		container_of(ibpd->device, struct mana_ib_dev, ib_dev);
	struct mana_ib_cq *send_cq =
		container_of(attr->send_cq, struct mana_ib_cq, ibcq);
	struct mana_ib_ucontext *mana_ucontext =
		rdma_udata_to_drv_context(udata, struct mana_ib_ucontext,
					  ibucontext);
	struct mana_ib_create_qp_resp resp = {};
	struct mana_ib_create_qp ucmd = {};
	struct mana_obj_spec wq_spec = {};
	struct mana_obj_spec cq_spec = {};
	struct mana_port_context *mpc;
	struct net_device *ndev;
	struct mana_eq *eq;
	int eq_vec;
	u32 port;
	int err;

	if (!mana_ucontext)
		return -EINVAL;

	err = ib_copy_validate_udata_in(udata, ucmd, port);
	if (err)
		return err;

	if (attr->cap.max_send_wr > mdev->adapter_caps.max_qp_wr) {
		ibdev_dbg(&mdev->ib_dev,
			  "Requested max_send_wr %d exceeding limit\n",
			  attr->cap.max_send_wr);
		return -EINVAL;
	}

	if (attr->cap.max_send_sge > MAX_TX_WQE_SGL_ENTRIES) {
		ibdev_dbg(&mdev->ib_dev,
			  "Requested max_send_sge %d exceeding limit\n",
			  attr->cap.max_send_sge);
		return -EINVAL;
	}

	port = ucmd.port;
	ndev = mana_ib_get_netdev(ibpd->device, port);
	if (!ndev) {
		ibdev_dbg(&mdev->ib_dev, "Invalid port %u in creating qp\n",
			  port);
		return -EINVAL;
	}
	mpc = netdev_priv(ndev);
	ibdev_dbg(&mdev->ib_dev, "port %u ndev %p mpc %p\n", port, ndev, mpc);

	err = mana_ib_cfg_vport(mdev, port, pd, mana_ucontext->doorbell);
	if (err)
		return err;

	qp->port = port;

	ibdev_dbg(&mdev->ib_dev, "ucmd sq_buf_addr 0x%llx port %u\n",
		  ucmd.sq_buf_addr, ucmd.port);

	err = mana_ib_create_queue(mdev, ucmd.sq_buf_addr, ucmd.sq_buf_size, &qp->raw_sq,
				   false);
	if (err) {
		ibdev_dbg(&mdev->ib_dev,
			  "Failed to create queue for create qp-raw, err %d\n", err);
		goto err_free_vport;
	}

	/* Create a WQ on the same port handle used by the Ethernet */
	wq_spec.gdma_region = qp->raw_sq.gdma_region;
	wq_spec.queue_size = ucmd.sq_buf_size;

	cq_spec.gdma_region = send_cq->queue.gdma_region;
	cq_spec.queue_size = send_cq->cqe * COMP_ENTRY_SIZE;
	cq_spec.modr_ctx_id = 0;
	eq_vec = send_cq->comp_vector;
	if (!mpc->eqs) {
		err = -EINVAL;
		goto err_destroy_queue;
	}
	/* Map comp_vector to a per-vPort EQ. See comment in
	 * mana_ib_create_qp_rss() for the modulo rationale.
	 */
	eq = &mpc->eqs[eq_vec % mpc->num_queues];
	cq_spec.attached_eq = eq->eq->id;

	err = mana_create_wq_obj(mpc, mpc->port_handle, GDMA_SQ, &wq_spec,
				 &cq_spec, &qp->qp_handle);
	if (err) {
		ibdev_dbg(&mdev->ib_dev,
			  "Failed to create wq for create raw-qp, err %d\n",
			  err);
		goto err_destroy_queue;
	}

	/* The GDMA regions are now owned by the WQ object */
	qp->raw_sq.gdma_region = GDMA_INVALID_DMA_REGION;
	send_cq->queue.gdma_region = GDMA_INVALID_DMA_REGION;

	qp->raw_sq.id = wq_spec.queue_index;
	send_cq->queue.id = cq_spec.queue_index;

	/* Create CQ table entry */
	err = mana_ib_install_cq_cb(mdev, send_cq);
	if (err)
		goto err_destroy_wq_obj;

	ibdev_dbg(&mdev->ib_dev,
		  "qp->qp_handle 0x%llx sq id %llu cq id %llu\n",
		  qp->qp_handle, qp->raw_sq.id, send_cq->queue.id);

	resp.sqid = qp->raw_sq.id;
	resp.cqid = send_cq->queue.id;
	resp.tx_vp_offset = pd->tx_vp_offset;

	err = ib_respond_udata(udata, resp);
	if (err)
		goto err_remove_cq_cb;

	return 0;

err_remove_cq_cb:
	mana_ib_remove_cq_cb(mdev, send_cq);

err_destroy_wq_obj:
	mana_destroy_wq_obj(mpc, GDMA_SQ, qp->qp_handle);

err_destroy_queue:
	mana_ib_destroy_queue(mdev, &qp->raw_sq);

err_free_vport:
	mana_ib_uncfg_vport(mdev, pd, port);

	return err;
}

static u32 mana_ib_wqe_size(u32 sge, u32 oob_size)
{
	u32 wqe_size = sge * sizeof(struct gdma_sge) + sizeof(struct gdma_wqe) + oob_size;

	return ALIGN(wqe_size, GDMA_WQE_BU_SIZE);
}

static u32 mana_ib_fixed_wqe_size(u32 sge, u32 oob_size)
{
	return roundup_pow_of_two(mana_ib_wqe_size(sge, oob_size));
}

static u32 mana_ib_queue_size(struct mana_ib_dev *mdev, struct ib_qp_init_attr *attr,
			      u32 queue_type)
{
	u32 send_wr = max(attr->cap.max_send_wr, 1U);
	u32 recv_wr = max(attr->cap.max_recv_wr, 1U);
	u32 wr, wqe_size, read_sge;
	u32 queue_size;

	switch (attr->qp_type) {
	case IB_QPT_UD:
	case IB_QPT_GSI:
		if (queue_type == MANA_UD_SEND_QUEUE) {
			wr = send_wr;
			wqe_size = mana_ib_wqe_size(attr->cap.max_send_sge, INLINE_OOB_LARGE_SIZE);
		} else {
			wr = recv_wr;
			wqe_size = mana_ib_wqe_size(attr->cap.max_recv_sge, INLINE_OOB_SMALL_SIZE);
		}
		break;
	case IB_QPT_RC:
		switch (queue_type) {
		case MANA_RC_SEND_QUEUE_REQUESTER:
			wr = send_wr;
			wqe_size = mana_ib_fixed_wqe_size(attr->cap.max_send_sge,
							  INLINE_OOB_EXTRA_LARGE_SIZE);
			break;
		case MANA_RC_SEND_QUEUE_MMQ:
			wr = send_wr;
			wqe_size = mana_ib_wqe_size(1U, INLINE_OOB_EXTRA_LARGE_SIZE);
			break;
		case MANA_RC_SEND_QUEUE_RESPONDER:
			return MANA_PAGE_SIZE;
		case MANA_RC_RECV_QUEUE_REQUESTER:
			wr = send_wr;
			read_sge = min(attr->cap.max_send_sge, mdev->ib_dev.attrs.max_sge_rd);
			wqe_size = mana_ib_wqe_size(read_sge, INLINE_OOB_SMALL_SIZE);
			break;
		case MANA_RC_RECV_QUEUE_RESPONDER:
			wr = recv_wr;
			wqe_size = mana_ib_wqe_size(attr->cap.max_recv_sge, INLINE_OOB_SMALL_SIZE);
			break;
		default:
			return 0;
		}
		break;
	default:
		return 0;
	}

	queue_size = wr * wqe_size;

	return MANA_PAGE_ALIGN(roundup_pow_of_two(queue_size));
}

static enum gdma_queue_type mana_ib_queue_type(struct ib_qp_init_attr *attr, u32 queue_type)
{
	enum gdma_queue_type type;

	switch (attr->qp_type) {
	case IB_QPT_UD:
	case IB_QPT_GSI:
		if (queue_type == MANA_UD_SEND_QUEUE)
			type = GDMA_SQ;
		else
			type = GDMA_RQ;
		break;
	case IB_QPT_RC:
		switch (queue_type) {
		case MANA_RC_SEND_QUEUE_REQUESTER:
		case MANA_RC_SEND_QUEUE_RESPONDER:
		case MANA_RC_SEND_QUEUE_MMQ:
			type = GDMA_SQ;
			break;
		case MANA_RC_RECV_QUEUE_REQUESTER:
		case MANA_RC_RECV_QUEUE_RESPONDER:
			type = GDMA_RQ;
			break;
		default:
			type = GDMA_INVALID_QUEUE;
		}
		break;
	default:
		type = GDMA_INVALID_QUEUE;
	}
	return type;
}

static void mana_table_drain_qp_ref(struct mana_ib_qp *qp)
{
	mana_put_qp_ref(qp);
	wait_for_completion(&qp->free);
	flush_work(&qp->error_work);
}

static int mana_table_store_qp_qid(struct mana_ib_dev *mdev, struct mana_ib_qp *qp,
				   u32 qid, bool is_sq)
{
	/* Remove subtype bits */
	qid &= ~MANA_QID_SUBTYPE_MASK;
	if (is_sq)
		qid |= MANA_SENDQ_MASK;

	return xa_insert_irq(&mdev->qp_table_wq, qid, qp, GFP_KERNEL);
}

static void mana_table_remove_qp_qid(struct mana_ib_dev *mdev, u32 qid, bool is_sq)
{
	/* Remove subtype bits */
	qid &= ~MANA_QID_SUBTYPE_MASK;
	if (is_sq)
		qid |= MANA_SENDQ_MASK;

	xa_erase_irq(&mdev->qp_table_wq, qid);
}

static int mana_table_store_qp(struct mana_ib_dev *mdev, struct mana_ib_qp *qp)
{
	struct mana_ib_queue *sq, *rq;
	int err;

	refcount_set(&qp->refcount, 1);
	init_completion(&qp->free);
	sq = mana_qp_get_sq(qp);
	rq = mana_qp_get_rq(qp);

	if (!sq || !rq)
		return -EINVAL;

	err = mana_table_store_qp_qid(mdev, qp, sq->id, true);
	if (err)
		return err;

	err = mana_table_store_qp_qid(mdev, qp, rq->id, false);
	if (err)
		goto err_remove_sq;

	/* GSI QPs are additionally indexed by (port << 24 | MANA_GSI_QPN) so the
	 * per-port GSI SQ drain can find each of them by iterating ports.
	 */
	if (qp->ibqp.qp_type == IB_QPT_GSI) {
		err = mana_table_store_qp_qid(mdev, qp,
					      (qp->port << 24) | MANA_GSI_QPN, false);
		if (err)
			goto err_remove_rq;
	}

	return 0;

err_remove_rq:
	mana_table_remove_qp_qid(mdev, rq->id, false);
err_remove_sq:
	mana_table_remove_qp_qid(mdev, sq->id, true);
	mana_table_drain_qp_ref(qp);
	return err;
}

static void mana_table_remove_qp(struct mana_ib_dev *mdev, struct mana_ib_qp *qp)
{
	struct mana_ib_queue *sq, *rq;

	sq = mana_qp_get_sq(qp);
	rq = mana_qp_get_rq(qp);

	if (!sq || !rq)
		return;

	mana_table_remove_qp_qid(mdev, sq->id, true);
	mana_table_remove_qp_qid(mdev, rq->id, false);
	if (qp->ibqp.qp_type == IB_QPT_GSI)
		mana_table_remove_qp_qid(mdev, (qp->port << 24) | MANA_GSI_QPN, false);
	mana_table_drain_qp_ref(qp);
}

static int mana_ib_create_rc_qp(struct ib_qp *ibqp, struct ib_pd *ibpd,
				struct ib_qp_init_attr *attr, struct ib_udata *udata)
{
	struct mana_ib_dev *mdev = container_of(ibpd->device, struct mana_ib_dev, ib_dev);
	struct mana_ib_qp *qp = container_of(ibqp, struct mana_ib_qp, ibqp);
	struct mana_ib_create_rc_qp_resp resp = {};
	struct mana_ib_ucontext *mana_ucontext;
	struct mana_ib_create_rc_qp ucmd = {};
	int i, err, j;
	u64 flags = 0;
	u32 doorbell;

	if (!udata)
		return -EINVAL;

	mana_ucontext = rdma_udata_to_drv_context(udata, struct mana_ib_ucontext, ibucontext);
	doorbell = mana_ucontext->doorbell;
	flags = MANA_RC_FLAG_NO_MMQ;
	err = ib_copy_validate_udata_in_cm(udata, ucmd, queue_size,
					   MANA_IB_RC_QP_FIXED_WQE | MANA_IB_RC_MMQ_CREATE);
	if (err)
		return err;

	for (i = 0, j = 0; i < MANA_RC_QUEUE_TYPE_MAX; ++i) {
		if (i == MANA_RC_SEND_QUEUE_MMQ) {
			if (ucmd.comp_mask & MANA_IB_RC_MMQ_CREATE) {
				flags &= ~MANA_RC_FLAG_NO_MMQ;
				err = mana_ib_create_queue(mdev, ucmd.mmq_buf, ucmd.mmq_size,
							   &qp->rc_qp.queues[i], false);
				if (err)
					goto destroy_queues;
			} else {
				qp->rc_qp.queues[i].id = INVALID_QUEUE_ID;
				qp->rc_qp.queues[i].gdma_region = GDMA_INVALID_DMA_REGION;
			}
			continue;
		}
		err = mana_ib_create_queue(mdev, ucmd.queue_buf[j], ucmd.queue_size[j],
					   &qp->rc_qp.queues[i], false);
		if (err)
			goto destroy_queues;
		j++;
	}

	if (ucmd.comp_mask & MANA_IB_RC_QP_FIXED_WQE) {
		u32 wqe_size = mana_ib_fixed_wqe_size(attr->cap.max_send_sge,
						      INLINE_OOB_EXTRA_LARGE_SIZE);
		flags |= MANA_RC_FLAG_FIXED_SIZE_WQE;
		if (mdev->adapter_caps.feature_flags & MANA_IB_FEATURE_MSN_IN_WQE_SUPPORT)
			flags |= MANA_RC_FLAG_MSN_IN_WQE;
		qp->rc_qp.wqe_size_in_bu = wqe_size / GDMA_WQE_BU_SIZE;
	}

	err = mana_ib_gd_create_rc_qp(mdev, qp, attr, doorbell, flags, &resp.ece_options);
	if (err) {
		ibdev_err(&mdev->ib_dev, "Failed to create rc qp  %d\n", err);
		goto destroy_queues;
	}
	qp->ibqp.qp_num = qp->rc_qp.queues[MANA_RC_RECV_QUEUE_RESPONDER].id;
	qp->port = attr->port_num;

	if (udata) {
		for (i = 0, j = 0; i < MANA_RC_QUEUE_TYPE_MAX; ++i) {
			if (i == MANA_RC_SEND_QUEUE_MMQ) {
				resp.mmq_id = qp->rc_qp.queues[i].id;
				continue;
			}
			resp.queue_id[j] = qp->rc_qp.queues[i].id;
			j++;
		}
		err = ib_respond_udata(udata, resp);
		if (err)
			goto destroy_qp;
	}

	err = mana_table_store_qp(mdev, qp);
	if (err)
		goto destroy_qp;

	return 0;

destroy_qp:
	mana_ib_gd_destroy_rnic_qp(mdev, qp);
destroy_queues:
	while (i-- > 0)
		mana_ib_destroy_queue(mdev, &qp->rc_qp.queues[i]);
	return err;
}

static int mana_ib_create_uc_qp(struct ib_qp *ibqp, struct ib_pd *ibpd,
				struct ib_qp_init_attr *attr, struct ib_udata *udata)
{
	struct mana_ib_dev *mdev = container_of(ibpd->device, struct mana_ib_dev, ib_dev);
	struct mana_ib_qp *qp = container_of(ibqp, struct mana_ib_qp, ibqp);
	struct mana_ib_create_uc_qp_resp resp = {};
	struct mana_ib_ucontext *mana_ucontext;
	struct mana_ib_create_uc_qp ucmd;
	u64 flags = 0;
	u32 doorbell;
	int err, i;

	if (!udata)
		return -EINVAL;

	mana_ucontext = rdma_udata_to_drv_context(udata, struct mana_ib_ucontext, ibucontext);
	doorbell = mana_ucontext->doorbell;
	err = ib_copy_validate_udata_in_cm(udata, ucmd, comp_mask, 0);
	if (err)
		return err;

	for (i = 0; i < MANA_UC_QUEUE_TYPE_MAX; ++i) {
		err = mana_ib_create_queue(mdev, ucmd.queue_buf[i], ucmd.queue_size[i],
					   &qp->uc_qp.queues[i], false);
		if (err)
			goto destroy_queues;
	}

	err = mana_ib_gd_create_uc_qp(mdev, qp, attr, doorbell, flags, &resp.ece_options);
	if (err)
		goto destroy_queues;

	qp->ibqp.qp_num = qp->uc_qp.queues[MANA_UC_RECV_QUEUE_RESPONDER].id;
	qp->port = attr->port_num;

	for (i = 0; i < MANA_UC_QUEUE_TYPE_MAX; ++i)
		resp.queue_id[i] = qp->uc_qp.queues[i].id;

	err = ib_respond_udata(udata, resp);
	if (err)
		goto destroy_qp;

	err = mana_table_store_qp(mdev, qp);
	if (err)
		goto destroy_qp;
	return 0;
destroy_qp:
	mana_ib_gd_destroy_rnic_qp(mdev, qp);
destroy_queues:
	while (i-- > 0)
		mana_ib_destroy_queue(mdev, &qp->uc_qp.queues[i]);
	return err;
}

static void mana_add_qp_to_error_cqs(struct mana_ib_qp *qp)
{
	struct mana_ib_cq *send_cq = container_of(qp->ibqp.send_cq, struct mana_ib_cq, ibcq);
	struct mana_ib_cq *recv_cq = container_of(qp->ibqp.recv_cq, struct mana_ib_cq, ibcq);
	unsigned long flags;

	if (WARN_ON_ONCE(qp->ibqp.uobject))
		return;

	/* Keep ERR QPs linked until reset/destroy, including later drain WRs. */
	spin_lock_irqsave(&send_cq->cq_lock, flags);
	if (list_empty(&qp->send_err_node))
		list_add_tail(&qp->send_err_node, &send_cq->send_err_qp_list);
	spin_unlock_irqrestore(&send_cq->cq_lock, flags);

	spin_lock_irqsave(&recv_cq->cq_lock, flags);
	if (list_empty(&qp->recv_err_node))
		list_add_tail(&qp->recv_err_node, &recv_cq->recv_err_qp_list);
	spin_unlock_irqrestore(&recv_cq->cq_lock, flags);
}

static void mana_remove_qp_from_cqs(struct mana_ib_qp *qp)
{
	struct mana_ib_cq *send_cq = container_of(qp->ibqp.send_cq, struct mana_ib_cq, ibcq);
	struct mana_ib_cq *recv_cq = container_of(qp->ibqp.recv_cq, struct mana_ib_cq, ibcq);
	unsigned long flags;

	spin_lock_irqsave(&send_cq->cq_lock, flags);
	list_del_init(&qp->send_err_node);
	mana_ib_cq_clean(send_cq, qp);
	/* Keep shadow reset serialized with hardware polling and SW flushing. */
	reset_shadow_queue(&qp->shadow_sq);
	reset_shadow_queue(&qp->shadow_mmq);

	if (recv_cq != send_cq) {
		spin_unlock_irqrestore(&send_cq->cq_lock, flags);
		spin_lock_irqsave(&recv_cq->cq_lock, flags);
		mana_ib_cq_clean(recv_cq, qp);
	}
	list_del_init(&qp->recv_err_node);
	reset_shadow_queue(&qp->shadow_rq);
	spin_unlock_irqrestore(&recv_cq->cq_lock, flags);
}

static int mana_ib_create_ud_qp(struct ib_qp *ibqp, struct ib_pd *ibpd,
				struct ib_qp_init_attr *attr, struct ib_udata *udata)
{
	struct mana_ib_dev *mdev = container_of(ibpd->device, struct mana_ib_dev, ib_dev);
	struct mana_ib_qp *qp = container_of(ibqp, struct mana_ib_qp, ibqp);
	u32 doorbell, queue_size;
	int i, err;

	if (udata)
		return -EOPNOTSUPP;

	for (i = 0; i < MANA_UD_QUEUE_TYPE_MAX; ++i) {
		queue_size = mana_ib_queue_size(mdev, attr, i);
		err = mana_ib_create_kernel_queue(mdev, queue_size, mana_ib_queue_type(attr, i),
						  &qp->ud_qp.queues[i]);
		if (err) {
			ibdev_err(&mdev->ib_dev, "Failed to create queue %d, err %d\n",
				  i, err);
			goto destroy_queues;
		}
	}
	doorbell = mdev->gdma_dev->doorbell;

	err = create_shadow_queue(&qp->shadow_rq, attr->cap.max_recv_wr,
				  sizeof(struct shadow_wqe_header));
	if (err) {
		ibdev_err(&mdev->ib_dev, "Failed to create shadow rq err %d\n", err);
		goto destroy_queues;
	}
	err = create_shadow_queue(&qp->shadow_sq, attr->cap.max_send_wr,
				  sizeof(struct shadow_wqe_header));
	if (err) {
		ibdev_err(&mdev->ib_dev, "Failed to create shadow sq err %d\n", err);
		goto destroy_shadow_queues;
	}

	err = mana_ib_gd_create_ud_qp(mdev, qp, attr, doorbell, attr->qp_type);
	if (err) {
		ibdev_err(&mdev->ib_dev, "Failed to create ud qp  %d\n", err);
		goto destroy_shadow_queues;
	}
	qp->ibqp.qp_num = (qp->ibqp.qp_type == IB_QPT_GSI) ?
			  MANA_GSI_QPN : qp->ud_qp.queues[MANA_UD_RECV_QUEUE].id;
	qp->port = attr->port_num;

	for (i = 0; i < MANA_UD_QUEUE_TYPE_MAX; ++i)
		qp->ud_qp.queues[i].kmem->id = qp->ud_qp.queues[i].id;

	err = mana_table_store_qp(mdev, qp);
	if (err)
		goto destroy_qp;

	return 0;

destroy_qp:
	mana_ib_gd_destroy_ud_qp(mdev, qp);
destroy_shadow_queues:
	destroy_shadow_queue(&qp->shadow_rq);
	destroy_shadow_queue(&qp->shadow_sq);
destroy_queues:
	while (i-- > 0)
		mana_ib_destroy_queue(mdev, &qp->ud_qp.queues[i]);
	return err;
}

static int mana_init_kernel_rc_qp(struct mana_ib_dev *mdev, struct mana_ib_qp *qp,
				  struct ib_qp_init_attr *attr, u64 *flags)
{
	u32 wqe_size;
	int err;

	err = create_shadow_queue(&qp->shadow_rq, attr->cap.max_recv_wr,
				  sizeof(struct shadow_wqe_header));
	if (err)
		return err;

	err = create_shadow_queue(&qp->shadow_sq, attr->cap.max_send_wr,
				  sizeof(struct shadow_wqe_header));
	if (err)
		goto destroy_rq;

	err = create_shadow_queue(&qp->shadow_mmq, attr->cap.max_send_wr,
				  sizeof(struct shadow_wqe_header));
	if (err)
		goto destroy_sq;

	wqe_size = mana_ib_fixed_wqe_size(attr->cap.max_send_sge,
					  INLINE_OOB_EXTRA_LARGE_SIZE);
	*flags |= MANA_RC_FLAG_FIXED_SIZE_WQE;
	if (mdev->adapter_caps.feature_flags & MANA_IB_FEATURE_MSN_IN_WQE_SUPPORT)
		*flags |= MANA_RC_FLAG_MSN_IN_WQE;
	qp->rc_qp.wqe_size_in_bu = wqe_size / GDMA_WQE_BU_SIZE;

	return 0;

destroy_sq:
	destroy_shadow_queue(&qp->shadow_sq);
destroy_rq:
	destroy_shadow_queue(&qp->shadow_rq);
	return err;
}

static int mana_ib_create_rc_qp_kernel(struct ib_qp *ibqp, struct ib_pd *ibpd,
				       struct ib_qp_init_attr *attr)
{
	struct mana_ib_dev *mdev = container_of(ibpd->device, struct mana_ib_dev, ib_dev);
	struct mana_ib_qp *qp = container_of(ibqp, struct mana_ib_qp, ibqp);
	u32 doorbell = mdev->gdma_dev->doorbell;
	u32 queue_size;
	u64 flags = 0;
	int i, err;

	if (!(mdev->adapter_caps.feature_flags & MANA_IB_FEATURE_EXTENDED_WQE_FORMAT))
		return -EOPNOTSUPP;
	if (!(mdev->adapter_caps.feature_flags & MANA_IB_FEATURE_RC_QP_SQ_POW2_SUPPORT))
		return -EOPNOTSUPP;

	for (i = 0; i < MANA_RC_QUEUE_TYPE_MAX; ++i) {
		queue_size = mana_ib_queue_size(mdev, attr, i);
		err = mana_ib_create_kernel_queue(mdev, queue_size,
						  mana_ib_queue_type(attr, i),
						  &qp->rc_qp.queues[i]);
		if (err)
			goto destroy_queues;
	}

	err = mana_init_kernel_rc_qp(mdev, qp, attr, &flags);
	if (err)
		goto destroy_queues;

	err = mana_ib_gd_create_rc_qp(mdev, qp, attr, doorbell, flags, NULL);
	if (err)
		goto deinit_queues;

	qp->ibqp.qp_num = qp->rc_qp.queues[MANA_RC_RECV_QUEUE_RESPONDER].id;
	qp->port = attr->port_num;

	for (i = 0; i < MANA_RC_QUEUE_TYPE_MAX; ++i)
		qp->rc_qp.queues[i].kmem->id = qp->rc_qp.queues[i].id;

	err = mana_table_store_qp(mdev, qp);
	if (err)
		goto destroy_qp;

	return 0;

destroy_qp:
	mana_ib_gd_destroy_rnic_qp(mdev, qp);
deinit_queues:
	destroy_shadow_queue(&qp->shadow_rq);
	destroy_shadow_queue(&qp->shadow_sq);
	destroy_shadow_queue(&qp->shadow_mmq);
destroy_queues:
	while (i-- > 0)
		mana_ib_destroy_queue(mdev, &qp->rc_qp.queues[i]);
	return err;
}

int mana_ib_create_qp(struct ib_qp *ibqp, struct ib_qp_init_attr *attr,
		      struct ib_udata *udata)
{
	struct mana_ib_qp *qp = container_of(ibqp, struct mana_ib_qp, ibqp);

	qp->sq_sig_all = attr->sq_sig_type == IB_SIGNAL_ALL_WR;
	qp->is_stopped = true;
	spin_lock_init(&qp->rq_lock);
	spin_lock_init(&qp->sq_lock);
	mutex_init(&qp->modify_lock);
	INIT_WORK(&qp->error_work, mana_ib_qp_error_work);
	atomic_set(&qp->error_pending, 0);
	INIT_LIST_HEAD(&qp->send_err_node);
	INIT_LIST_HEAD(&qp->recv_err_node);

	switch (attr->qp_type) {
	case IB_QPT_RAW_PACKET:
		/* When rwq_ind_tbl is used, it's for creating WQs for RSS */
		if (attr->rwq_ind_tbl)
			return mana_ib_create_qp_rss(ibqp, ibqp->pd, attr,
						     udata);

		return mana_ib_create_qp_raw(ibqp, ibqp->pd, attr, udata);
	case IB_QPT_RC:
		if (udata)
			return mana_ib_create_rc_qp(ibqp, ibqp->pd, attr, udata);
		else
			return mana_ib_create_rc_qp_kernel(ibqp, ibqp->pd, attr);
	case IB_QPT_UC:
		return mana_ib_create_uc_qp(ibqp, ibqp->pd, attr, udata);
	case IB_QPT_UD:
	case IB_QPT_GSI:
		return mana_ib_create_ud_qp(ibqp, ibqp->pd, attr, udata);
	default:
		ibdev_dbg(ibqp->device, "Creating QP type %u not supported\n",
			  attr->qp_type);
	}

	return -EINVAL;
}

static int mana_ib_gd_modify_qp(struct ib_qp *ibqp, struct ib_qp_attr *attr,
				int attr_mask, struct ib_udata *udata)
{
	struct mana_ib_dev *mdev = container_of(ibqp->device, struct mana_ib_dev, ib_dev);
	struct mana_ib_qp *qp = container_of(ibqp, struct mana_ib_qp, ibqp);
	struct mana_rnic_set_qp_state_resp resp = {};
	struct mana_rnic_set_qp_state_req req = {};
	struct mana_ib_modify_qp_resp uresp = {};
	struct mana_ib_modify_qp ucmd = {};
	struct gdma_context *gc = mdev_to_gc(mdev);
	struct mana_port_context *mpc;
	struct net_device *ndev;
	bool ece = mana_ib_ece_supported(mdev);
	bool has_ece_udata = udata &&
		udata->inlen >= offsetofend(typeof(ucmd), ece_options);
	int err;

	if (has_ece_udata) {
		err = ib_copy_validate_udata_in_cm(udata, ucmd, ece_options, 0);
		if (err)
			return err;
	} else {
		err = ib_no_udata_io(udata);
		if (err)
			return err;
	}

	/* ece_options 0 means no ECE update; only firmware with ECE gets V4. */
	req.ece_options = ucmd.ece_options;
	mana_gd_init_req_hdr(&req.hdr, MANA_IB_SET_QP_STATE,
			     ece ? sizeof(req) : offsetofend(typeof(req), mana_attr_mask),
			     ece ? sizeof(resp) : sizeof(resp.hdr));

	req.hdr.req.msg_version = ece ? GDMA_MESSAGE_V4 : GDMA_MESSAGE_V3;
	if (ece)
		req.hdr.resp.msg_version = GDMA_MESSAGE_V2;
	req.hdr.dev_id = mdev->gdma_dev->dev_id;
	req.adapter = mdev->adapter_handle;
	req.qp_handle = qp->qp_handle;
	req.qp_state = attr->qp_state;
	req.attr_mask = attr_mask;
	req.path_mtu = attr->path_mtu;
	req.rq_psn = attr->rq_psn;
	req.sq_psn = attr->sq_psn;
	req.dest_qpn = attr->dest_qp_num;
	req.max_dest_rd_atomic = attr->max_dest_rd_atomic;
	req.retry_cnt = attr->retry_cnt;
	req.rnr_retry = attr->rnr_retry;
	req.min_rnr_timer = attr->min_rnr_timer;
	req.rate_limit = attr->rate_limit;
	req.qkey = attr->qkey;
	req.local_ack_timeout = attr->timeout;
	req.qp_access_flags = attr->qp_access_flags;
	req.max_rd_atomic = attr->max_rd_atomic;

	if (attr_mask & IB_QP_AV) {
		ndev = mana_ib_get_netdev(&mdev->ib_dev, ibqp->port);
		if (!ndev) {
			ibdev_dbg(&mdev->ib_dev, "Invalid port %u in QP %u\n",
				  ibqp->port, ibqp->qp_num);
			return -EINVAL;
		}
		mpc = netdev_priv(ndev);
		copy_in_reverse(req.ah_attr.src_mac, mpc->mac_addr, ETH_ALEN);
		copy_in_reverse(req.ah_attr.dest_mac, attr->ah_attr.roce.dmac, ETH_ALEN);
		copy_in_reverse(req.ah_attr.src_addr, attr->ah_attr.grh.sgid_attr->gid.raw,
				sizeof(union ib_gid));
		copy_in_reverse(req.ah_attr.dest_addr, attr->ah_attr.grh.dgid.raw,
				sizeof(union ib_gid));
		if (rdma_gid_attr_network_type(attr->ah_attr.grh.sgid_attr) == RDMA_NETWORK_IPV4) {
			req.ah_attr.src_addr_type = SGID_TYPE_IPV4;
			req.ah_attr.dest_addr_type = SGID_TYPE_IPV4;
		} else {
			req.ah_attr.src_addr_type = SGID_TYPE_IPV6;
			req.ah_attr.dest_addr_type = SGID_TYPE_IPV6;
		}
		req.ah_attr.dest_port = ROCE_V2_UDP_DPORT;
		req.ah_attr.src_port = rdma_get_udp_sport(attr->ah_attr.grh.flow_label,
							  ibqp->qp_num, attr->dest_qp_num);
		req.ah_attr.traffic_class = attr->ah_attr.grh.traffic_class >> 2;
		req.ah_attr.hop_limit = attr->ah_attr.grh.hop_limit;
		req.ah_attr.flow_label = attr->ah_attr.grh.flow_label;
	}

	err = mana_gd_send_request(gc, req.hdr.req.msg_size, &req, req.hdr.resp.msg_size, &resp);
	if (err)
		return err;

	if (!has_ece_udata)
		return 0;
	uresp.ece_options = resp.ece_options;
	return ib_respond_udata(udata, uresp);
}

static bool mana_ib_modify_qp_state(struct ib_qp *ibqp, struct ib_qp_attr *attr,
				    int attr_mask, struct ib_udata *udata)
{
	struct mana_ib_dev *mdev = container_of(ibqp->device, struct mana_ib_dev, ib_dev);
	struct mana_ib_qp *qp = container_of(ibqp, struct mana_ib_qp, ibqp);
	struct gdma_queue *rq;
	bool notify = false;

	if (udata || ibqp->uobject)
		return false;

	if (attr_mask & IB_QP_PATH_MTU)
		qp->mtu = attr->path_mtu;

	if (attr_mask & IB_QP_STATE) {
		qp->is_stopped = attr->qp_state == IB_QPS_RESET ||
				 attr->qp_state == IB_QPS_INIT;

		switch (attr->qp_state) {
		case IB_QPS_RESET:
			mana_remove_qp_from_cqs(qp);
			/* Both CQs are clean; no old CQE can queue another error. */
			atomic_set(&qp->error_pending, 0);
			break;
		case IB_QPS_ERR:
			mana_add_qp_to_error_cqs(qp);
			notify = true;
			break;
		default:
			break;
		}
	}

	if (attr_mask & IB_QP_SQ_PSN) {
		qp->sq_ssn = 1;
		qp->sq_rsn = 1;
		qp->sq_fsn = 1;
		qp->sq_psn = attr->sq_psn;
		qp->pending_mmq_fence = false;

		if (qp->ibqp.qp_type == IB_QPT_RC) {
			rq = qp->rc_qp.queues[MANA_RC_RECV_QUEUE_REQUESTER].kmem;
			mana_gd_wq_ring_doorbell_ext(mdev_to_gc(mdev), rq, attr->sq_psn,
						     SET_ARM_BIT, MANA_PSN_CLIENT_OFFSET);
		}
	}

	return notify;
}

static void mana_ib_notify_error_cqs(struct mana_ib_qp *qp)
{
	struct ib_cq *send_cq = qp->ibqp.send_cq;
	struct ib_cq *recv_cq = qp->ibqp.recv_cq;

	if (send_cq->poll_ctx != IB_POLL_DIRECT && send_cq->comp_handler)
		send_cq->comp_handler(send_cq, send_cq->cq_context);
	if (recv_cq != send_cq && recv_cq->poll_ctx != IB_POLL_DIRECT &&
	    recv_cq->comp_handler)
		recv_cq->comp_handler(recv_cq, recv_cq->cq_context);
}

enum mana_ib_qp_modify_reason {
	MANA_IB_QP_MODIFY_VERBS,
	MANA_IB_QP_MODIFY_ERROR_CQE,
	MANA_IB_QP_MODIFY_SHUTDOWN,
};

static int mana_ib_modify_qp_common(struct ib_qp *ibqp, struct ib_qp_attr *attr,
				    int attr_mask, struct ib_udata *udata,
				    enum mana_ib_qp_modify_reason reason)
{
	struct mana_ib_qp *qp = container_of(ibqp, struct mana_ib_qp, ibqp);
	bool notify = false;
	int ret = 0;

	mutex_lock(&qp->modify_lock);

	if (reason == MANA_IB_QP_MODIFY_ERROR_CQE && !atomic_xchg(&qp->error_pending, 0))
		goto out_unlock;

	if (reason == MANA_IB_QP_MODIFY_SHUTDOWN && qp->is_stopped)
		goto modify_state;

	switch (ibqp->qp_type) {
	case IB_QPT_RC:
	case IB_QPT_UC:
	case IB_QPT_UD:
	case IB_QPT_GSI:
		ret = mana_ib_gd_modify_qp(ibqp, attr, attr_mask, udata);
		if (ret && reason == MANA_IB_QP_MODIFY_VERBS)
			goto out_unlock;
		break;
	default:
		ret = -EOPNOTSUPP;
		goto out_unlock;
	}

modify_state:
	notify = mana_ib_modify_qp_state(ibqp, attr, attr_mask, udata);

out_unlock:
	mutex_unlock(&qp->modify_lock);

	if (notify)
		mana_ib_notify_error_cqs(qp);

	return ret;
}

int mana_ib_modify_qp(struct ib_qp *ibqp, struct ib_qp_attr *attr,
		      int attr_mask, struct ib_udata *udata)
{
	return mana_ib_modify_qp_common(ibqp, attr, attr_mask, udata, MANA_IB_QP_MODIFY_VERBS);
}

static void mana_ib_qp_error_work(struct work_struct *work)
{
	struct mana_ib_qp *qp = container_of(work, struct mana_ib_qp, error_work);
	struct ib_qp_attr attr = { .qp_state = IB_QPS_ERR };
	int ret;

	ret = mana_ib_modify_qp_common(&qp->ibqp, &attr, IB_QP_STATE, NULL,
				       MANA_IB_QP_MODIFY_ERROR_CQE);
	if (ret)
		ibdev_err(qp->ibqp.device, "Failed to move QP %u to ERR: %d\n",
			  qp->ibqp.qp_num, ret);

	mana_put_qp_ref(qp);
}

static void mana_ib_shutdown_qp(struct mana_ib_qp *qp)
{
	struct ib_qp_attr attr = { .qp_state = IB_QPS_RESET };
	int err;

	if (qp->ibqp.uobject)
		return;

	/* mana_ib_modify_qp_common() calls mana_remove_qp_from_cqs() for kernel QPs
	 * even if hardware RESET is skipped or fails.
	 */
	err = mana_ib_modify_qp_common(&qp->ibqp, &attr, IB_QP_STATE, NULL,
				       MANA_IB_QP_MODIFY_SHUTDOWN);
	if (err)
		ibdev_warn(qp->ibqp.device, "Failed to reset QP %u during destroy: %d\n",
			   qp->ibqp.qp_num, err);
}

static int mana_ib_destroy_qp_rss(struct mana_ib_qp *qp,
				  struct ib_rwq_ind_table *ind_tbl,
				  struct ib_udata *udata)
{
	struct mana_ib_dev *mdev =
		container_of(qp->ibqp.device, struct mana_ib_dev, ib_dev);
	struct ib_pd *ibpd = qp->ibqp.pd;
	struct mana_port_context *mpc;
	struct net_device *ndev;
	struct mana_ib_pd *pd;
	struct mana_ib_wq *wq;
	struct ib_wq *ibwq;
	int i, err;

	err = ib_no_udata_io(udata);
	if (err)
		return err;

	ndev = mana_ib_get_netdev(qp->ibqp.device, qp->port);
	mpc = netdev_priv(ndev);
	pd = container_of(ibpd, struct mana_ib_pd, ibpd);

	/* Disable vPort RX steering before destroying RX WQ objects.
	 * Otherwise firmware still routes traffic to the destroyed queues,
	 * which can cause bogus completions on reused CQ IDs when the
	 * ethernet driver later creates new queues on mana_open().
	 *
	 * Unlike the ethernet teardown path, mana_fence_rqs() cannot be
	 * used here because the fence completion CQE is delivered on the
	 * CQ which is polled by userspace (e.g. DPDK), so there is no way
	 * for the kernel to wait for fence completion.
	 *
	 * This is best effort — if it fails there is not much we can do,
	 * and mana_cfg_vport_steering() already logs the error.
	 */
	mana_disable_vport_rx(mpc);

	for (i = 0; i < (1 << ind_tbl->log_ind_tbl_size); i++) {
		ibwq = ind_tbl->ind_tbl[i];
		wq = container_of(ibwq, struct mana_ib_wq, ibwq);
		ibdev_dbg(&mdev->ib_dev, "destroying wq->rx_object %llu\n",
			  wq->rx_object);
		mana_destroy_wq_obj(mpc, GDMA_RQ, wq->rx_object);
	}

	mutex_lock(&pd->vport_mutex);
	pd->has_rss_qp = false;
	mutex_unlock(&pd->vport_mutex);

	mana_ib_uncfg_vport(mdev, pd, qp->port);

	return 0;
}

static int mana_ib_destroy_qp_raw(struct mana_ib_qp *qp, struct ib_udata *udata)
{
	struct mana_ib_dev *mdev =
		container_of(qp->ibqp.device, struct mana_ib_dev, ib_dev);
	struct ib_pd *ibpd = qp->ibqp.pd;
	struct mana_port_context *mpc;
	struct net_device *ndev;
	struct mana_ib_pd *pd;
	int err;

	err = ib_no_udata_io(udata);
	if (err)
		return err;

	ndev = mana_ib_get_netdev(qp->ibqp.device, qp->port);
	mpc = netdev_priv(ndev);
	pd = container_of(ibpd, struct mana_ib_pd, ibpd);

	mana_destroy_wq_obj(mpc, GDMA_SQ, qp->qp_handle);

	mana_ib_destroy_queue(mdev, &qp->raw_sq);

	mana_ib_uncfg_vport(mdev, pd, qp->port);

	return 0;
}

static int mana_ib_destroy_rc_qp(struct mana_ib_qp *qp, struct ib_udata *udata)
{
	struct mana_ib_dev *mdev =
		container_of(qp->ibqp.device, struct mana_ib_dev, ib_dev);
	int i, err;

	err = ib_no_udata_io(udata);
	if (err)
		return err;

	mana_table_remove_qp(mdev, qp);
	mana_ib_shutdown_qp(qp);

	destroy_shadow_queue(&qp->shadow_rq);
	destroy_shadow_queue(&qp->shadow_sq);
	destroy_shadow_queue(&qp->shadow_mmq);
	/* Ignore return code as there is not much we can do about it.
	 * The error message is printed inside.
	 */
	mana_ib_gd_destroy_rnic_qp(mdev, qp);
	for (i = 0; i < MANA_RC_QUEUE_TYPE_MAX; ++i)
		mana_ib_destroy_queue(mdev, &qp->rc_qp.queues[i]);

	return 0;
}

static int mana_ib_destroy_uc_qp(struct mana_ib_qp *qp, struct ib_udata *udata)
{
	struct mana_ib_dev *mdev =
		container_of(qp->ibqp.device, struct mana_ib_dev, ib_dev);
	int i, err;

	err = ib_no_udata_io(udata);
	if (err)
		return err;

	mana_table_remove_qp(mdev, qp);
	mana_ib_shutdown_qp(qp);
	/* Ignore return code as there is not much we can do about it.
	 * The error message is printed inside.
	 */
	mana_ib_gd_destroy_rnic_qp(mdev, qp);
	for (i = 0; i < MANA_UC_QUEUE_TYPE_MAX; ++i)
		mana_ib_destroy_queue(mdev, &qp->uc_qp.queues[i]);

	return 0;
}

static int mana_ib_destroy_ud_qp(struct mana_ib_qp *qp, struct ib_udata *udata)
{
	struct mana_ib_dev *mdev =
		container_of(qp->ibqp.device, struct mana_ib_dev, ib_dev);
	int i, err;

	err = ib_no_udata_io(udata);
	if (err)
		return err;

	mana_table_remove_qp(mdev, qp);
	mana_ib_shutdown_qp(qp);

	destroy_shadow_queue(&qp->shadow_rq);
	destroy_shadow_queue(&qp->shadow_sq);

	/* Ignore return code as there is not much we can do about it.
	 * The error message is printed inside.
	 */
	mana_ib_gd_destroy_ud_qp(mdev, qp);
	for (i = 0; i < MANA_UD_QUEUE_TYPE_MAX; ++i)
		mana_ib_destroy_queue(mdev, &qp->ud_qp.queues[i]);

	return 0;
}

int mana_ib_destroy_qp(struct ib_qp *ibqp, struct ib_udata *udata)
{
	struct mana_ib_qp *qp = container_of(ibqp, struct mana_ib_qp, ibqp);

	switch (ibqp->qp_type) {
	case IB_QPT_RAW_PACKET:
		if (ibqp->rwq_ind_tbl)
			return mana_ib_destroy_qp_rss(qp, ibqp->rwq_ind_tbl,
						      udata);

		return mana_ib_destroy_qp_raw(qp, udata);
	case IB_QPT_RC:
		return mana_ib_destroy_rc_qp(qp, udata);
	case IB_QPT_UC:
		return mana_ib_destroy_uc_qp(qp, udata);
	case IB_QPT_UD:
	case IB_QPT_GSI:
		return mana_ib_destroy_ud_qp(qp, udata);
	default:
		ibdev_dbg(ibqp->device, "Unexpected QP type %u\n",
			  ibqp->qp_type);
	}

	return -ENOENT;
}
