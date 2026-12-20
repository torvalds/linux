// SPDX-License-Identifier: GPL-2.0 OR BSD-3-Clause
/* Copyright (c) 2021, Microsoft Corporation. */

#include <uapi/linux/bpf.h>

#include <linux/debugfs.h>
#include <linux/inetdevice.h>
#include <linux/etherdevice.h>
#include <linux/ethtool.h>
#include <linux/filter.h>
#include <linux/mm.h>
#include <linux/export.h>
#include <linux/skbuff.h>

#include <net/checksum.h>
#include <net/ip6_checksum.h>
#include <net/netdev_lock.h>
#include <net/page_pool/helpers.h>
#include <net/xdp.h>

#include <net/mana/mana.h>

#include <net/mana/mana_auxiliary.h>
#include <net/mana/hw_channel.h>

static DEFINE_IDA(mana_adev_ida);

static int mana_adev_idx_alloc(void)
{
	return ida_alloc(&mana_adev_ida, GFP_KERNEL);
}

static void mana_adev_idx_free(int idx)
{
	ida_free(&mana_adev_ida, idx);
}

static ssize_t mana_dbg_q_read(struct file *filp, char __user *buf, size_t count,
			       loff_t *pos)
{
	struct gdma_queue *gdma_q = filp->private_data;

	if (gdma_q->mem_info.nr_pages)
		return mana_gd_read_ring(gdma_q, buf, count, pos);

	return simple_read_from_buffer(buf, count, pos, gdma_q->queue_mem_ptr,
				       gdma_q->queue_size);
}

static const struct file_operations mana_dbg_q_fops = {
	.owner  = THIS_MODULE,
	.open   = simple_open,
	.read   = mana_dbg_q_read,
};

static bool mana_en_need_log(struct mana_port_context *apc, int err)
{
	if (apc && apc->ac && apc->ac->gdma_dev &&
	    apc->ac->gdma_dev->gdma_context)
		return mana_need_log(apc->ac->gdma_dev->gdma_context, err);
	else
		return true;
}

static void mana_put_rx_page(struct mana_rxq *rxq, struct page *page,
			     bool from_pool)
{
	if (from_pool)
		page_pool_put_full_page(rxq->page_pool, page, false);
	else
		put_page(page);
}

/* Microsoft Azure Network Adapter (MANA) functions */

static int mana_open(struct net_device *ndev)
{
	struct mana_port_context *apc = netdev_priv(ndev);
	int err;
	err = mana_alloc_queues(ndev);

	if (err) {
		netdev_err(ndev, "%s failed to allocate queues: %d\n", __func__, err);
		return err;
	}

	apc->port_is_up = true;

	/* Ensure port state updated before txq state */
	smp_wmb();

	netif_tx_wake_all_queues(ndev);
	netdev_dbg(ndev, "%s successful\n", __func__);
	return 0;
}

static int mana_close(struct net_device *ndev)
{
	struct mana_port_context *apc = netdev_priv(ndev);

	if (!apc->port_is_up)
		return 0;

	return mana_detach(ndev, true);
}

static void mana_link_state_handle(struct work_struct *w)
{
	struct mana_context *ac;
	struct net_device *ndev;
	u32 link_event;
	bool link_up;
	int i;

	ac = container_of(w, struct mana_context, link_change_work);

	rtnl_lock();

	link_event = READ_ONCE(ac->link_event);

	if (link_event == HWC_DATA_HW_LINK_CONNECT)
		link_up = true;
	else if (link_event == HWC_DATA_HW_LINK_DISCONNECT)
		link_up = false;
	else
		goto out;

	/* Process all ports */
	for (i = 0; i < ac->num_ports; i++) {
		ndev = ac->ports[i];
		if (!ndev)
			continue;

		if (link_up) {
			netif_carrier_on(ndev);

			__netdev_notify_peers(ndev);
		} else {
			netif_carrier_off(ndev);
		}
	}

out:
	rtnl_unlock();
}

static bool mana_can_tx(struct gdma_queue *wq)
{
	return mana_gd_wq_avail_space(wq) >= MAX_TX_WQE_SIZE;
}

static unsigned int mana_checksum_info(struct sk_buff *skb)
{
	if (skb->protocol == htons(ETH_P_IP)) {
		struct iphdr *ip = ip_hdr(skb);

		if (ip->protocol == IPPROTO_TCP)
			return IPPROTO_TCP;

		if (ip->protocol == IPPROTO_UDP)
			return IPPROTO_UDP;
	} else if (skb->protocol == htons(ETH_P_IPV6)) {
		struct ipv6hdr *ip6 = ipv6_hdr(skb);

		if (ip6->nexthdr == IPPROTO_TCP)
			return IPPROTO_TCP;

		if (ip6->nexthdr == IPPROTO_UDP)
			return IPPROTO_UDP;
	}

	/* No csum offloading */
	return 0;
}

static void mana_add_sge(struct mana_tx_package *tp, struct mana_skb_head *ash,
			 int sg_i, dma_addr_t da, int sge_len, u32 gpa_mkey)
{
	ash->dma_handle[sg_i] = da;
	ash->size[sg_i] = sge_len;

	tp->wqe_req.sgl[sg_i].address = da;
	tp->wqe_req.sgl[sg_i].mem_key = gpa_mkey;
	tp->wqe_req.sgl[sg_i].size = sge_len;
}

static int mana_map_skb(struct sk_buff *skb, struct mana_port_context *apc,
			struct mana_tx_package *tp, int gso_hs)
{
	struct mana_skb_head *ash = (struct mana_skb_head *)skb->head;
	int hsg = 1; /* num of SGEs of linear part */
	struct gdma_dev *gd = apc->ac->gdma_dev;
	int skb_hlen = skb_headlen(skb);
	int sge0_len, sge1_len = 0;
	struct gdma_context *gc;
	struct device *dev;
	skb_frag_t *frag;
	dma_addr_t da;
	int sg_i;
	int i;

	gc = gd->gdma_context;
	dev = gc->dev;

	if (gso_hs && gso_hs < skb_hlen) {
		sge0_len = gso_hs;
		sge1_len = skb_hlen - gso_hs;
	} else {
		sge0_len = skb_hlen;
	}

	da = dma_map_single(dev, skb->data, sge0_len, DMA_TO_DEVICE);
	if (dma_mapping_error(dev, da))
		return -ENOMEM;

	mana_add_sge(tp, ash, 0, da, sge0_len, gd->gpa_mkey);

	if (sge1_len) {
		sg_i = 1;
		da = dma_map_single(dev, skb->data + sge0_len, sge1_len,
				    DMA_TO_DEVICE);
		if (dma_mapping_error(dev, da))
			goto frag_err;

		mana_add_sge(tp, ash, sg_i, da, sge1_len, gd->gpa_mkey);
		hsg = 2;
	}

	for (i = 0; i < skb_shinfo(skb)->nr_frags; i++) {
		sg_i = hsg + i;

		frag = &skb_shinfo(skb)->frags[i];
		da = skb_frag_dma_map(dev, frag, 0, skb_frag_size(frag),
				      DMA_TO_DEVICE);
		if (dma_mapping_error(dev, da))
			goto frag_err;

		mana_add_sge(tp, ash, sg_i, da, skb_frag_size(frag),
			     gd->gpa_mkey);
	}

	return 0;

frag_err:
	if (net_ratelimit())
		netdev_err(apc->ndev, "Failed to map skb of size %u to DMA\n",
			   skb->len);
	for (i = sg_i - 1; i >= hsg; i--)
		dma_unmap_page(dev, ash->dma_handle[i], ash->size[i],
			       DMA_TO_DEVICE);

	for (i = hsg - 1; i >= 0; i--)
		dma_unmap_single(dev, ash->dma_handle[i], ash->size[i],
				 DMA_TO_DEVICE);

	return -ENOMEM;
}

/* Handle the case when GSO SKB linear length is too large.
 * MANA NIC requires GSO packets to put only the packet header to SGE0.
 * So, we need 2 SGEs for the skb linear part which contains more than the
 * header.
 * Return a positive value for the number of SGEs, or a negative value
 * for an error.
 */
static int mana_fix_skb_head(struct net_device *ndev, struct sk_buff *skb,
			     int gso_hs)
{
	int num_sge = 1 + skb_shinfo(skb)->nr_frags;
	int skb_hlen = skb_headlen(skb);

	if (gso_hs < skb_hlen) {
		num_sge++;
	} else if (gso_hs > skb_hlen) {
		if (net_ratelimit())
			netdev_err(ndev,
				   "TX nonlinear head: hs:%d, skb_hlen:%d\n",
				   gso_hs, skb_hlen);

		return -EINVAL;
	}

	return num_sge;
}

/* Get the GSO packet's header size */
static int mana_get_gso_hs(struct sk_buff *skb)
{
	int gso_hs;

	if (skb->encapsulation) {
		gso_hs = skb_inner_tcp_all_headers(skb);
	} else {
		if (skb_shinfo(skb)->gso_type & SKB_GSO_UDP_L4) {
			gso_hs = skb_transport_offset(skb) +
				 sizeof(struct udphdr);
		} else {
			gso_hs = skb_tcp_all_headers(skb);
		}
	}

	return gso_hs;
}

static void mana_per_port_queue_reset_work_handler(struct work_struct *work)
{
	struct mana_port_context *apc = container_of(work,
						     struct mana_port_context,
						     queue_reset_work);
	struct net_device *ndev = apc->ndev;
	int err;

	rtnl_lock();

	/* Block RDMA from grabbing the vport during the detach/attach
	 * window, same as mana_set_channels().
	 */
	mutex_lock(&apc->vport_mutex);
	apc->channel_changing = true;
	mutex_unlock(&apc->vport_mutex);

	/* Pre-allocate buffers to prevent failure in mana_attach later */
	err = mana_pre_alloc_rxbufs(apc, ndev->mtu, apc->num_queues);
	if (err) {
		netdev_err(ndev, "Insufficient memory for reset post tx stall detection\n");
		goto clear_flag;
	}

	err = mana_detach(ndev, false);
	if (err) {
		netdev_err(ndev, "mana_detach failed: %d\n", err);
		goto dealloc_pre_rxbufs;
	}

	err = mana_attach(ndev);
	if (err)
		netdev_err(ndev, "mana_attach failed: %d\n", err);

dealloc_pre_rxbufs:
	mana_pre_dealloc_rxbufs(apc);
clear_flag:
	mutex_lock(&apc->vport_mutex);
	apc->channel_changing = false;
	mutex_unlock(&apc->vport_mutex);

	rtnl_unlock();
}

/* skb->cb of the SKBs pending a TX completion */
struct mana_skb_cb {
	struct gdma_posted_wqe_info wqe_info;
	bool xdp;
};

netdev_tx_t __mana_start_xmit(struct sk_buff *skb, struct net_device *ndev,
			      bool xdp)
{
	enum mana_tx_pkt_format pkt_fmt = MANA_SHORT_PKT_FMT;
	struct mana_port_context *apc = netdev_priv(ndev);
	int gso_hs = 0; /* zero for non-GSO pkts */
	u16 txq_idx = skb_get_queue_mapping(skb);
	struct gdma_dev *gd = apc->ac->gdma_dev;
	bool ipv4 = false, ipv6 = false;
	struct mana_tx_package pkg = {};
	struct netdev_queue *net_txq;
	struct mana_stats_tx *tx_stats;
	struct gdma_queue *gdma_sq;
	int err, len, num_gso_seg;
	unsigned int csum_type;
	struct mana_skb_cb *cb;
	struct mana_txq *txq;
	struct mana_cq *cq;

	if (unlikely(!apc->port_is_up))
		goto tx_drop;

	if (skb_cow_head(skb, MANA_HEADROOM))
		goto tx_drop_count;

	txq = &apc->tx_qp[txq_idx]->txq;
	gdma_sq = txq->gdma_sq;
	cq = &apc->tx_qp[txq_idx]->tx_cq;
	tx_stats = &txq->stats;

	BUILD_BUG_ON(MAX_TX_WQE_SGL_ENTRIES != MANA_MAX_TX_WQE_SGL_ENTRIES);
	if (MAX_SKB_FRAGS + 2 > MAX_TX_WQE_SGL_ENTRIES &&
	    skb_shinfo(skb)->nr_frags + 2 > MAX_TX_WQE_SGL_ENTRIES) {
		/* GSO skb with Hardware SGE limit exceeded is not expected here
		 * as they are handled in mana_features_check() callback
		 */
		if (skb_linearize(skb)) {
			netdev_warn_once(ndev, "Failed to linearize skb with nr_frags=%d and is_gso=%d\n",
					 skb_shinfo(skb)->nr_frags,
					 skb_is_gso(skb));
			goto tx_drop_count;
		}
		apc->eth_stats.tx_linear_pkt_cnt++;
	}

	pkg.tx_oob.s_oob.vcq_num = cq->gdma_id;
	pkg.tx_oob.s_oob.vsq_frame = txq->vsq_frame;

	if (txq->vp_offset > MANA_SHORT_VPORT_OFFSET_MAX) {
		pkg.tx_oob.l_oob.long_vp_offset = txq->vp_offset;
		pkt_fmt = MANA_LONG_PKT_FMT;
	} else {
		pkg.tx_oob.s_oob.short_vp_offset = txq->vp_offset;
	}

	if (skb_vlan_tag_present(skb)) {
		pkt_fmt = MANA_LONG_PKT_FMT;
		pkg.tx_oob.l_oob.inject_vlan_pri_tag = 1;
		pkg.tx_oob.l_oob.pcp = skb_vlan_tag_get_prio(skb);
		pkg.tx_oob.l_oob.dei = skb_vlan_tag_get_cfi(skb);
		pkg.tx_oob.l_oob.vlan_id = skb_vlan_tag_get_id(skb);
	}

	pkg.tx_oob.s_oob.pkt_fmt = pkt_fmt;

	if (pkt_fmt == MANA_SHORT_PKT_FMT) {
		pkg.wqe_req.inline_oob_size = sizeof(struct mana_tx_short_oob);
		u64_stats_update_begin(&tx_stats->syncp);
		tx_stats->short_pkt_fmt++;
		u64_stats_update_end(&tx_stats->syncp);
	} else {
		pkg.wqe_req.inline_oob_size = sizeof(struct mana_tx_oob);
		u64_stats_update_begin(&tx_stats->syncp);
		tx_stats->long_pkt_fmt++;
		u64_stats_update_end(&tx_stats->syncp);
	}

	pkg.wqe_req.inline_oob_data = &pkg.tx_oob;
	pkg.wqe_req.flags = 0;
	pkg.wqe_req.client_data_unit = 0;

	pkg.wqe_req.num_sge = 1 + skb_shinfo(skb)->nr_frags;

	if (skb->protocol == htons(ETH_P_IP))
		ipv4 = true;
	else if (skb->protocol == htons(ETH_P_IPV6))
		ipv6 = true;

	if (skb_is_gso(skb)) {
		int num_sge;

		gso_hs = mana_get_gso_hs(skb);

		num_sge = mana_fix_skb_head(ndev, skb, gso_hs);
		if (num_sge > 0)
			pkg.wqe_req.num_sge = num_sge;
		else
			goto tx_drop_count;

		u64_stats_update_begin(&tx_stats->syncp);
		if (skb->encapsulation) {
			tx_stats->tso_inner_packets++;
			tx_stats->tso_inner_bytes += skb->len - gso_hs;
		} else {
			tx_stats->tso_packets++;
			tx_stats->tso_bytes += skb->len - gso_hs;
		}
		u64_stats_update_end(&tx_stats->syncp);

		pkg.tx_oob.s_oob.is_outer_ipv4 = ipv4;
		pkg.tx_oob.s_oob.is_outer_ipv6 = ipv6;

		pkg.tx_oob.s_oob.comp_iphdr_csum = 1;
		pkg.tx_oob.s_oob.comp_tcp_csum = 1;
		pkg.tx_oob.s_oob.trans_off = skb_transport_offset(skb);

		pkg.wqe_req.client_data_unit = skb_shinfo(skb)->gso_size;
		pkg.wqe_req.flags = GDMA_WR_OOB_IN_SGL | GDMA_WR_PAD_BY_SGE0;
		if (ipv4) {
			ip_hdr(skb)->tot_len = 0;
			ip_hdr(skb)->check = 0;
			tcp_hdr(skb)->check =
				~csum_tcpudp_magic(ip_hdr(skb)->saddr,
						   ip_hdr(skb)->daddr, 0,
						   IPPROTO_TCP, 0);
		} else {
			ipv6_hdr(skb)->payload_len = 0;
			tcp_hdr(skb)->check =
				~csum_ipv6_magic(&ipv6_hdr(skb)->saddr,
						 &ipv6_hdr(skb)->daddr, 0,
						 IPPROTO_TCP, 0);
		}
	} else if (skb->ip_summed == CHECKSUM_PARTIAL) {
		csum_type = mana_checksum_info(skb);

		u64_stats_update_begin(&tx_stats->syncp);
		tx_stats->csum_partial++;
		u64_stats_update_end(&tx_stats->syncp);

		if (csum_type == IPPROTO_TCP) {
			pkg.tx_oob.s_oob.is_outer_ipv4 = ipv4;
			pkg.tx_oob.s_oob.is_outer_ipv6 = ipv6;

			pkg.tx_oob.s_oob.comp_tcp_csum = 1;
			pkg.tx_oob.s_oob.trans_off = skb_transport_offset(skb);

		} else if (csum_type == IPPROTO_UDP) {
			pkg.tx_oob.s_oob.is_outer_ipv4 = ipv4;
			pkg.tx_oob.s_oob.is_outer_ipv6 = ipv6;

			pkg.tx_oob.s_oob.comp_udp_csum = 1;
		} else {
			/* Can't do offload of this type of checksum */
			if (skb_checksum_help(skb))
				goto tx_drop_count;
		}
	}

	if (pkg.wqe_req.num_sge <= ARRAY_SIZE(pkg.sgl_array)) {
		pkg.wqe_req.sgl = pkg.sgl_array;
	} else {
		pkg.sgl_ptr = kmalloc_objs(struct gdma_sge, pkg.wqe_req.num_sge,
					   GFP_ATOMIC);
		if (!pkg.sgl_ptr)
			goto tx_drop_count;

		pkg.wqe_req.sgl = pkg.sgl_ptr;
	}

	if (mana_map_skb(skb, apc, &pkg, gso_hs)) {
		u64_stats_update_begin(&tx_stats->syncp);
		tx_stats->mana_map_err++;
		u64_stats_update_end(&tx_stats->syncp);
		goto free_sgl_ptr;
	}

	cb = (struct mana_skb_cb *)skb->cb;
	cb->xdp = xdp;

	skb_queue_tail(&txq->pending_skbs, skb);

	len = skb->len;
	num_gso_seg = skb_is_gso(skb) ? skb_shinfo(skb)->gso_segs : 1;
	net_txq = netdev_get_tx_queue(ndev, txq_idx);

	err = mana_gd_post_work_request(gdma_sq, &pkg.wqe_req, &cb->wqe_info);
	if (!mana_can_tx(gdma_sq)) {
		netif_tx_stop_queue(net_txq);
		apc->eth_stats.stop_queue++;
	}

	if (err) {
		(void)skb_dequeue_tail(&txq->pending_skbs);
		mana_unmap_skb(skb, apc);
		netdev_warn(ndev, "Failed to post TX OOB: %d\n", err);
		goto free_sgl_ptr;
	}

	err = NETDEV_TX_OK;
	atomic_inc(&txq->pending_sends);

	/* Account the skb in BQL before the doorbell lets the hardware
	 * complete it. XDP frames bypass the qdisc and BQL can't hold them
	 * back, so leave them out: XDP traffic could otherwise keep the
	 * queue stopped, starving the stack and tripping the TX watchdog.
	 */
	if (!xdp)
		netdev_tx_sent_queue(net_txq, len);

	mana_gd_wq_ring_doorbell(gd->gdma_context, gdma_sq);

	/* skb may be freed after mana_gd_post_work_request. Do not use it. */
	skb = NULL;

	/* Populated the packet and bytes counters based on post GSO packet
	 * calculations
	 */
	tx_stats = &txq->stats;
	u64_stats_update_begin(&tx_stats->syncp);
	tx_stats->packets += num_gso_seg;
	tx_stats->bytes += len + ((num_gso_seg - 1) * gso_hs);
	u64_stats_update_end(&tx_stats->syncp);

	if (netif_tx_queue_stopped(net_txq) && mana_can_tx(gdma_sq)) {
		netif_tx_wake_queue(net_txq);
		apc->eth_stats.wake_queue++;
	}

	kfree(pkg.sgl_ptr);
	return err;

free_sgl_ptr:
	kfree(pkg.sgl_ptr);
tx_drop_count:
	ndev->stats.tx_dropped++;
tx_drop:
	dev_kfree_skb_any(skb);
	return NETDEV_TX_OK;
}

netdev_tx_t mana_start_xmit(struct sk_buff *skb, struct net_device *ndev)
{
	return __mana_start_xmit(skb, ndev, false);
}

static netdev_features_t mana_features_check(struct sk_buff *skb,
					     struct net_device *ndev,
					     netdev_features_t features)
{
#if (MAX_SKB_FRAGS + 2 > MANA_MAX_TX_WQE_SGL_ENTRIES)
	if (skb_shinfo(skb)->nr_frags + 2 > MAX_TX_WQE_SGL_ENTRIES) {
		/* Exceeds HW SGE limit.
		 * GSO case:
		 *   Disable GSO so the stack will software-segment the skb
		 *   into smaller skbs that fit the SGE budget.
		 * Non-GSO case:
		 *   The xmit path will attempt skb_linearize() as a fallback.
		 */
		features &= ~NETIF_F_GSO_MASK;
	}
#endif

	/* The HW stops the SQ if the MSS is larger than its maximum payload
	 * size. The MTU never exceeds that.
	 */
	if (skb_is_gso(skb) &&
	    skb_shinfo(skb)->gso_size > READ_ONCE(ndev->mtu))
		features &= ~NETIF_F_GSO_MASK;

	/* __mana_start_xmit() can only offload checksums and segmentation
	 * for IPv4 and IPv6 skbs. That rules out an skb with a tag that the
	 * device can't insert, which validate_xmit_vlan() pushes into the
	 * packet after this.
	 */
	if ((skb_vlan_tag_present(skb) &&
	     !vlan_hw_offload_capable(features, skb->vlan_proto)) ||
	    (skb->protocol != htons(ETH_P_IP) &&
	     skb->protocol != htons(ETH_P_IPV6)))
		features &= ~(NETIF_F_CSUM_MASK | NETIF_F_GSO_MASK);

	return vlan_features_check(skb, features);
}

static void mana_get_stats64(struct net_device *ndev,
			     struct rtnl_link_stats64 *st)
{
	struct mana_port_context *apc = netdev_priv(ndev);
	unsigned int num_queues = apc->num_queues;
	struct mana_stats_rx *rx_stats;
	struct mana_stats_tx *tx_stats;
	unsigned int start;
	u64 packets, bytes;
	int q;

	if (!apc->port_is_up)
		return;

	netdev_stats_to_stats64(st, &ndev->stats);

	if (apc->ac->hwc_timeout_occurred)
		netdev_warn_once(ndev, "HWC timeout occurred\n");

	st->rx_missed_errors = apc->ac->hc_stats.hc_rx_discards_no_wqe;

	for (q = 0; q < num_queues; q++) {
		rx_stats = &apc->rxqs[q]->stats;

		do {
			start = u64_stats_fetch_begin(&rx_stats->syncp);
			packets = rx_stats->packets;
			bytes = rx_stats->bytes;
		} while (u64_stats_fetch_retry(&rx_stats->syncp, start));

		st->rx_packets += packets;
		st->rx_bytes += bytes;
	}

	for (q = 0; q < num_queues; q++) {
		tx_stats = &apc->tx_qp[q]->txq.stats;

		do {
			start = u64_stats_fetch_begin(&tx_stats->syncp);
			packets = tx_stats->packets;
			bytes = tx_stats->bytes;
		} while (u64_stats_fetch_retry(&tx_stats->syncp, start));

		st->tx_packets += packets;
		st->tx_bytes += bytes;
	}
}

static int mana_get_tx_queue(struct net_device *ndev, struct sk_buff *skb,
			     int old_q)
{
	struct mana_port_context *apc = netdev_priv(ndev);
	u32 hash = skb_get_hash(skb);
	struct sock *sk = skb->sk;
	int txq;

	txq = apc->indir_table[hash & (apc->indir_table_sz - 1)];

	if (txq != old_q && sk && sk_fullsock(sk) &&
	    rcu_access_pointer(sk->sk_dst_cache))
		sk_tx_queue_set(sk, txq);

	return txq;
}

static u16 mana_select_queue(struct net_device *ndev, struct sk_buff *skb,
			     struct net_device *sb_dev)
{
	int num_txq = READ_ONCE(ndev->real_num_tx_queues);
	int txq;

	/* Also catches a torn down port reporting no queues at all,
	 * which would make the modulo below divide by zero.
	 */
	if (num_txq < 2)
		return 0;

	txq = sk_tx_queue_get(skb->sk);

	if (txq < 0 || skb->ooo_okay || txq >= num_txq) {
		if (skb_rx_queue_recorded(skb))
			txq = skb_get_rx_queue(skb);
		else
			txq = mana_get_tx_queue(ndev, skb, txq);
	}

	/* The queue was recorded by another device, which may
	 * have many more queues than this port, so wrap it
	 * into range like skb_tx_hash() does. Also take ethtool
	 * txq changes into account.
	 */
	if (unlikely(txq >= num_txq))
		txq %= num_txq;

	return txq;
}

/* Release pre-allocated RX buffers */
void mana_pre_dealloc_rxbufs(struct mana_port_context *mpc)
{
	struct device *dev;
	int i;

	dev = mpc->ac->gdma_dev->gdma_context->dev;

	if (!mpc->rxbufs_pre)
		goto out1;

	if (!mpc->das_pre)
		goto out2;

	while (mpc->rxbpre_total) {
		i = --mpc->rxbpre_total;
		dma_unmap_single(dev, mpc->das_pre[i], mpc->rxbpre_datasize,
				 DMA_FROM_DEVICE);
		put_page(virt_to_head_page(mpc->rxbufs_pre[i]));
	}

	kvfree(mpc->das_pre);
	mpc->das_pre = NULL;

out2:
	kvfree(mpc->rxbufs_pre);
	mpc->rxbufs_pre = NULL;

out1:
	mpc->rxbpre_datasize = 0;
	mpc->rxbpre_alloc_size = 0;
	mpc->rxbpre_headroom = 0;
}

/* Get a buffer from the pre-allocated RX buffers */
static void *mana_get_rxbuf_pre(struct mana_rxq *rxq, dma_addr_t *da)
{
	struct net_device *ndev = rxq->ndev;
	struct mana_port_context *mpc;
	void *va;

	mpc = netdev_priv(ndev);

	if (!mpc->rxbufs_pre || !mpc->das_pre || !mpc->rxbpre_total) {
		netdev_err(ndev, "No RX pre-allocated bufs\n");
		return NULL;
	}

	/* Check sizes to catch unexpected coding error */
	if (mpc->rxbpre_datasize != rxq->datasize) {
		netdev_err(ndev, "rxbpre_datasize mismatch: %u: %u\n",
			   mpc->rxbpre_datasize, rxq->datasize);
		return NULL;
	}

	if (mpc->rxbpre_alloc_size != rxq->alloc_size) {
		netdev_err(ndev, "rxbpre_alloc_size mismatch: %u: %u\n",
			   mpc->rxbpre_alloc_size, rxq->alloc_size);
		return NULL;
	}

	if (mpc->rxbpre_headroom != rxq->headroom) {
		netdev_err(ndev, "rxbpre_headroom mismatch: %u: %u\n",
			   mpc->rxbpre_headroom, rxq->headroom);
		return NULL;
	}

	mpc->rxbpre_total--;

	*da = mpc->das_pre[mpc->rxbpre_total];
	va = mpc->rxbufs_pre[mpc->rxbpre_total];
	mpc->rxbufs_pre[mpc->rxbpre_total] = NULL;

	/* Deallocate the array after all buffers are gone */
	if (!mpc->rxbpre_total)
		mana_pre_dealloc_rxbufs(mpc);

	return va;
}

/* Reserve enough headroom to satisfy the skb_cow() in ip_forward() and avoid
 * reallocation: the TX path keeps the SGE DMA mappings in struct mana_skb_head
 * at skb->head, so the port advertises ndev->needed_headroom = MANA_HEADROOM.
 */
static u32 mana_get_rxbuf_headroom(struct mana_port_context *apc)
{
	if (mana_xdp_get(apc))
		return mana_xdp_headroom(apc->ndev);

	return LL_RESERVED_SPACE(apc->ndev);
}

static u32 mana_get_rxbuf_size(struct mana_port_context *apc, u32 mtu)
{
	u32 len = SKB_DATA_ALIGN(mtu + MANA_RXBUF_PAD +
				 mana_get_rxbuf_headroom(apc));

	return ALIGN(len, MANA_RX_FRAG_ALIGNMENT);
}

/* Returns true when one RX buffer per page is already required by XDP or by
 * the buffer size implied by the MTU, i.e. regardless of the
 * MANA_PRIV_FLAG_USE_FULL_PAGE_RXBUF private flag.
 */
bool mana_single_rxbuf_per_page_forced(struct mana_port_context *apc, u32 mtu)
{
	/* For xdp make sure only one packet fits per page. */
	if (mana_xdp_get(apc))
		return true;

	/* Only use the page_pool fragment path when at least two buffers,
	 * including the headroom each of them has to reserve, actually fit
	 * into one page. Otherwise the fragment path degenerates into one
	 * buffer per page while still paying the fragment accounting cost.
	 */
	return PAGE_SIZE / mana_get_rxbuf_size(apc, mtu) < 2;
}

static bool
mana_use_single_rxbuf_per_page(struct mana_port_context *apc, u32 mtu)
{
	/* On some platforms with 4K PAGE_SIZE, page_pool fragment allocation
	 * in the RX refill path (~2kB buffer) can cause significant throughput
	 * regression under high connection counts. Allow user to force one RX
	 * buffer per page via ethtool private flag to bypass the fragment
	 * path.
	 */
	if (apc->priv_flags & BIT(MANA_PRIV_FLAG_USE_FULL_PAGE_RXBUF))
		return true;

	return mana_single_rxbuf_per_page_forced(apc, mtu);
}

/* Get RX buffer's data size, alloc size, headroom and frag count based on MTU */
static void mana_get_rxbuf_cfg(struct mana_port_context *apc,
			       int mtu, u32 *datasize, u32 *alloc_size,
			       u32 *headroom, u32 *frag_count)
{
	u32 buf_size;

	/* Calculate datasize first (consistent across all cases) */
	*datasize = mtu + ETH_HLEN;

	*headroom = mana_get_rxbuf_headroom(apc);

	if (mana_use_single_rxbuf_per_page(apc, mtu)) {
		if (mana_xdp_get(apc))
			*alloc_size = PAGE_SIZE;
		else
			*alloc_size = SKB_DATA_ALIGN(mtu + MANA_RXBUF_PAD +
						     *headroom);

		*frag_count = 1;

		/* In the single-buffer path, napi_build_skb() must see the
		 * actual backing allocation size so skb->truesize reflects
		 * the full page (or higher-order page), not just the usable
		 * packet area.
		 */
		*alloc_size = PAGE_SIZE << get_order(*alloc_size);
		return;
	}

	/* Standard MTU case - optimize for multiple packets per page */
	buf_size = mana_get_rxbuf_size(apc, mtu);

	/* Calculate how many packets can fit in a page */
	*frag_count = PAGE_SIZE / buf_size;
	*alloc_size = buf_size;
}

int mana_pre_alloc_rxbufs(struct mana_port_context *mpc, int new_mtu, int num_queues)
{
	struct device *dev;
	struct page *page;
	dma_addr_t da;
	int num_rxb;
	void *va;
	int i;

	mana_get_rxbuf_cfg(mpc, new_mtu, &mpc->rxbpre_datasize,
			   &mpc->rxbpre_alloc_size, &mpc->rxbpre_headroom,
			   &mpc->rxbpre_frag_count);

	dev = mpc->ac->gdma_dev->gdma_context->dev;

	num_rxb = num_queues * mpc->rx_queue_size;

	WARN(mpc->rxbufs_pre, "mana rxbufs_pre exists\n");
	mpc->rxbufs_pre = kvmalloc_array(num_rxb, sizeof(void *), GFP_KERNEL);
	if (!mpc->rxbufs_pre)
		goto error;

	mpc->das_pre = kvmalloc_objs(dma_addr_t, num_rxb);
	if (!mpc->das_pre)
		goto error;

	mpc->rxbpre_total = 0;

	for (i = 0; i < num_rxb; i++) {
		page = dev_alloc_pages(get_order(mpc->rxbpre_alloc_size));
		if (!page)
			goto error;

		va = page_to_virt(page);

		da = dma_map_single(dev, va + mpc->rxbpre_headroom,
				    mpc->rxbpre_datasize, DMA_FROM_DEVICE);
		if (dma_mapping_error(dev, da)) {
			put_page(page);
			goto error;
		}

		mpc->rxbufs_pre[i] = va;
		mpc->das_pre[i] = da;
		mpc->rxbpre_total = i + 1;
	}

	return 0;

error:
	netdev_err(mpc->ndev, "Failed to pre-allocate RX buffers for %d queues\n", num_queues);
	mana_pre_dealloc_rxbufs(mpc);
	return -ENOMEM;
}

static int mana_change_mtu(struct net_device *ndev, int new_mtu)
{
	struct mana_port_context *mpc = netdev_priv(ndev);
	unsigned int old_mtu = ndev->mtu;
	int err;

	/* Pre-allocate buffers to prevent failure in mana_attach later */
	err = mana_pre_alloc_rxbufs(mpc, new_mtu, mpc->num_queues);
	if (err) {
		netdev_err(ndev, "Insufficient memory for new MTU\n");
		return err;
	}

	err = mana_detach(ndev, false);
	if (err) {
		netdev_err(ndev, "mana_detach failed: %d\n", err);
		goto out;
	}

	WRITE_ONCE(ndev->mtu, new_mtu);

	err = mana_attach(ndev);
	if (err) {
		netdev_err(ndev, "mana_attach failed: %d\n", err);
		WRITE_ONCE(ndev->mtu, old_mtu);
	}

out:
	mana_pre_dealloc_rxbufs(mpc);
	return err;
}

static bool mana_tx_multi_queue_stalled(struct net_device *netdev)
{
	struct mana_port_context *apc = netdev_priv(netdev);
	bool queue_stalled = false;
	struct netdev_queue *nq;
	unsigned int i;

	for (i = 0; i < apc->num_queues; i++) {
		nq = netdev_get_tx_queue(netdev, i);

		if (!netif_xmit_stopped(nq))
			continue;

		/* Paired with WRITE_ONCE() + smp_mb...() in
		 * netdev_tx_sent_queue() and netif_tx_stop_queue().
		 */
		smp_mb();

		if (!time_after(jiffies, READ_ONCE(nq->trans_start) +
				netdev->watchdog_timeo))
			continue;

		if (queue_stalled)
			return true;

		queue_stalled = true;
	}

	return false;
}

static void mana_tx_timeout(struct net_device *netdev, unsigned int txqueue)
{
	struct mana_port_context *apc = netdev_priv(netdev);
	struct mana_context *ac = apc->ac;
	struct gdma_context *gc = ac->gdma_dev->gdma_context;
	u16 last_dim_event_ctr, dim_event_ctr;
	struct mana_tx_qp *tx_qp;
	unsigned long last;

	/* Debug knob for bringup/qualification: when set, log the timeout and
	 * skip the reset so the failing state is preserved for telemetry.
	 * Disabled by default; production behaviour is unchanged.
	 */
	if (READ_ONCE(apc->tx_timeout_skip_reset)) {
		netdev_warn(netdev,
			    "TX timeout on queue %u: reset skipped (tx_timeout_skip_reset enabled)\n",
			    txqueue);
		return;
	}

	/* Already in service, hence tx queue reset is not required.*/
	if (test_bit(GC_IN_SERVICE, &gc->flags))
		return;

	if (!apc->port_is_up || txqueue >= apc->num_queues)
		return;

	tx_qp = apc->tx_qp[txqueue];
	last = READ_ONCE(tx_qp->txq.last_tx_timeout);
	last_dim_event_ctr = READ_ONCE(tx_qp->txq.last_timeout_dim_cnt);
	dim_event_ctr = READ_ONCE(tx_qp->tx_cq.dim_event_ctr);
	WRITE_ONCE(tx_qp->txq.last_tx_timeout, jiffies);
	WRITE_ONCE(tx_qp->txq.last_timeout_dim_cnt, dim_event_ctr);

	/* If more than one queue is stalled or if particular queue has been
	 * stalled again within 2 * timeout, progress to port level
	 * reset recovery.
	 */
	if (mana_tx_multi_queue_stalled(netdev) ||
	    (last && time_before_eq(jiffies, last +
	     2 * netdev->watchdog_timeo)))
		goto reset;

	/* dim_event_ctr is only incremented from the EQ interrupt path
	 *  and not by the napi_schedule() below. If it has not moved since
	 *  the previous timeout on this queue, no interrupt arrived for this
	 *  CQ even after the previous CQ poll re-armed it, e.g. because the
	 *  parent EQ lost its MSI-X. Polling the CQ again will not help.
	 */
	if (last && last_dim_event_ctr == dim_event_ctr)
		goto reset;

	/* Try to recover by polling the TX CQ for completions before
	 * escalating to a port level reset.
	 */
	apc->eth_stats.tx_timeout_cqe_poll++;
	netdev_info(netdev,
		    "TX timeout on queue %u: polling TX CQ\n", txqueue);
	napi_schedule(&tx_qp->tx_cq.napi);
	return;

reset:
	/* Note: If there are pending queue reset work for this
	 * port(apc), subsequent request queued up from here are
	 * ignored. This is because we are using the same work
	 * instance per port(apc).
	 */
	queue_work(ac->per_port_queue_reset_wq, &apc->queue_reset_work);
}

static int mana_shaper_set(struct net_shaper_binding *binding,
			   const struct net_shaper *shaper,
			   struct netlink_ext_ack *extack)
{
	struct mana_port_context *apc = netdev_priv(binding->netdev);
	u32 old_speed, rate;
	int err;

	if (shaper->handle.scope != NET_SHAPER_SCOPE_NETDEV) {
		NL_SET_ERR_MSG_MOD(extack, "net shaper scope should be netdev");
		return -EINVAL;
	}

	if (apc->handle.id && shaper->handle.id != apc->handle.id) {
		NL_SET_ERR_MSG_MOD(extack, "Cannot create multiple shapers");
		return -EOPNOTSUPP;
	}

	if (!shaper->bw_max || (shaper->bw_max % 100000000)) {
		NL_SET_ERR_MSG_MOD(extack, "Please use multiples of 100Mbps for bandwidth");
		return -EINVAL;
	}

	rate = div_u64(shaper->bw_max, 1000); /* Convert bps to Kbps */
	rate = div_u64(rate, 1000);	      /* Convert Kbps to Mbps */

	/* Get current speed */
	err = mana_query_link_cfg(apc);
	old_speed = (err) ? SPEED_UNKNOWN : apc->speed;

	if (!err) {
		err = mana_set_bw_clamp(apc, rate, TRI_STATE_TRUE);
		apc->speed = (err) ? old_speed : rate;
		apc->handle = (err) ? apc->handle : shaper->handle;
	}

	return err;
}

static int mana_shaper_del(struct net_shaper_binding *binding,
			   const struct net_shaper_handle *handle,
			   struct netlink_ext_ack *extack)
{
	struct mana_port_context *apc = netdev_priv(binding->netdev);
	int err;

	err = mana_set_bw_clamp(apc, 0, TRI_STATE_FALSE);

	if (!err) {
		/* Reset mana port context parameters */
		apc->handle.id = 0;
		apc->handle.scope = NET_SHAPER_SCOPE_UNSPEC;
		apc->speed = apc->max_speed;
	}

	return err;
}

static void mana_shaper_cap(struct net_shaper_binding *binding,
			    enum net_shaper_scope scope,
			    unsigned long *flags)
{
	*flags = BIT(NET_SHAPER_A_CAPS_SUPPORT_BW_MAX) |
		 BIT(NET_SHAPER_A_CAPS_SUPPORT_METRIC_BPS);
}

static const struct net_shaper_ops mana_shaper_ops = {
	.set = mana_shaper_set,
	.delete = mana_shaper_del,
	.capabilities = mana_shaper_cap,
};

static const struct net_device_ops mana_devops = {
	.ndo_open		= mana_open,
	.ndo_stop		= mana_close,
	.ndo_select_queue	= mana_select_queue,
	.ndo_features_check	= mana_features_check,
	.ndo_start_xmit		= mana_start_xmit,
	.ndo_validate_addr	= eth_validate_addr,
	.ndo_get_stats64	= mana_get_stats64,
	.ndo_bpf		= mana_bpf,
	.ndo_xdp_xmit		= mana_xdp_xmit,
	.ndo_change_mtu		= mana_change_mtu,
	.ndo_tx_timeout		= mana_tx_timeout,
	.net_shaper_ops         = &mana_shaper_ops,
};

static void mana_cleanup_port_context(struct mana_port_context *apc)
{
	/*
	 * make sure subsequent cleanup attempts don't end up removing already
	 * cleaned dentry pointer
	 */
	debugfs_remove(apc->mana_port_debugfs);
	apc->mana_port_debugfs = NULL;
	kfree(apc->rxqs);
	apc->rxqs = NULL;
}

static void mana_cleanup_indir_table(struct mana_port_context *apc)
{
	apc->indir_table_sz = 0;
	kfree(apc->indir_table);
	kfree(apc->rxobj_table);
}

static int mana_init_port_context(struct mana_port_context *apc)
{
	apc->rxqs = kzalloc_objs(struct mana_rxq *, apc->num_queues);

	return !apc->rxqs ? -ENOMEM : 0;
}

static int gdma_mana_send_request(struct gdma_context *gc, void *in_buf,
				  u32 in_len, void *out_buf, u32 out_len)
{
	struct gdma_resp_hdr *resp = out_buf;
	struct gdma_req_hdr *req = in_buf;
	struct device *dev = gc->dev;
	static atomic_t activity_id;
	int err;

	req->dev_id = gc->mana.dev_id;
	req->activity_id = atomic_inc_return(&activity_id);

	err = mana_gd_send_request(gc, in_len, in_buf, out_len,
				   out_buf);
	if (err || resp->status) {
		if (err == -EOPNOTSUPP)
			return err;

		if (req->req.msg_type != MANA_QUERY_PHY_STAT &&
		    mana_need_log(gc, err))
			dev_err(dev, "Command 0x%x failed with status: 0x%x, err: %d\n",
				req->req.msg_type, resp->status, err);
		return err ? err : -EPROTO;
	}

	if (req->dev_id.as_uint32 != resp->dev_id.as_uint32 ||
	    req->activity_id != resp->activity_id) {
		dev_err(dev, "Unexpected mana message response: %x,%x,%x,%x\n",
			req->dev_id.as_uint32, resp->dev_id.as_uint32,
			req->activity_id, resp->activity_id);
		return -EPROTO;
	}

	return 0;
}

static int mana_send_request(struct mana_context *ac, void *in_buf,
			     u32 in_len, void *out_buf, u32 out_len)
{
	struct gdma_context *gc = ac->gdma_dev->gdma_context;

	return gdma_mana_send_request(gc, in_buf, in_len, out_buf, out_len);
}

static int mana_verify_resp_hdr(const struct gdma_resp_hdr *resp_hdr,
				const enum mana_command_code expected_code,
				const u32 min_size)
{
	if (resp_hdr->response.msg_type != expected_code)
		return -EPROTO;

	if (resp_hdr->response.msg_version < GDMA_MESSAGE_V1)
		return -EPROTO;

	if (resp_hdr->response.msg_size < min_size)
		return -EPROTO;

	return 0;
}

static int mana_pf_register_hw_vport(struct mana_port_context *apc)
{
	struct mana_register_hw_vport_resp resp = {};
	struct mana_register_hw_vport_req req = {};
	int err;

	mana_gd_init_req_hdr(&req.hdr, MANA_REGISTER_HW_PORT,
			     sizeof(req), sizeof(resp));
	req.attached_gfid = 1;
	req.is_pf_default_vport = 1;
	req.allow_all_ether_types = 1;

	err = mana_send_request(apc->ac, &req, sizeof(req), &resp,
				sizeof(resp));
	if (err) {
		netdev_err(apc->ndev, "Failed to register hw vPort: %d\n", err);
		return err;
	}

	err = mana_verify_resp_hdr(&resp.hdr, MANA_REGISTER_HW_PORT,
				   sizeof(resp));
	if (err || resp.hdr.status) {
		netdev_err(apc->ndev, "Failed to register hw vPort: %d, 0x%x\n",
			   err, resp.hdr.status);
		return err ? err : -EPROTO;
	}

	apc->port_handle = resp.hw_vport_handle;
	return 0;
}

static void mana_pf_deregister_hw_vport(struct mana_port_context *apc)
{
	struct mana_deregister_hw_vport_resp resp = {};
	struct mana_deregister_hw_vport_req req = {};
	int err;

	mana_gd_init_req_hdr(&req.hdr, MANA_DEREGISTER_HW_PORT,
			     sizeof(req), sizeof(resp));
	req.hw_vport_handle = apc->port_handle;

	err = mana_send_request(apc->ac, &req, sizeof(req), &resp,
				sizeof(resp));
	if (err) {
		if (mana_en_need_log(apc, err))
			netdev_err(apc->ndev, "Failed to unregister hw vPort: %d\n",
				   err);

		return;
	}

	err = mana_verify_resp_hdr(&resp.hdr, MANA_DEREGISTER_HW_PORT,
				   sizeof(resp));
	if (err || resp.hdr.status)
		netdev_err(apc->ndev,
			   "Failed to deregister hw vPort: %d, 0x%x\n",
			   err, resp.hdr.status);
}

static int mana_pf_register_filter(struct mana_port_context *apc)
{
	struct mana_register_filter_resp resp = {};
	struct mana_register_filter_req req = {};
	int err;

	mana_gd_init_req_hdr(&req.hdr, MANA_REGISTER_FILTER,
			     sizeof(req), sizeof(resp));
	req.vport = apc->port_handle;
	memcpy(req.mac_addr, apc->mac_addr, ETH_ALEN);

	err = mana_send_request(apc->ac, &req, sizeof(req), &resp,
				sizeof(resp));
	if (err) {
		netdev_err(apc->ndev, "Failed to register filter: %d\n", err);
		return err;
	}

	err = mana_verify_resp_hdr(&resp.hdr, MANA_REGISTER_FILTER,
				   sizeof(resp));
	if (err || resp.hdr.status) {
		netdev_err(apc->ndev, "Failed to register filter: %d, 0x%x\n",
			   err, resp.hdr.status);
		return err ? err : -EPROTO;
	}

	apc->pf_filter_handle = resp.filter_handle;
	return 0;
}

static void mana_pf_deregister_filter(struct mana_port_context *apc)
{
	struct mana_deregister_filter_resp resp = {};
	struct mana_deregister_filter_req req = {};
	int err;

	mana_gd_init_req_hdr(&req.hdr, MANA_DEREGISTER_FILTER,
			     sizeof(req), sizeof(resp));
	req.filter_handle = apc->pf_filter_handle;

	err = mana_send_request(apc->ac, &req, sizeof(req), &resp,
				sizeof(resp));
	if (err) {
		if (mana_en_need_log(apc, err))
			netdev_err(apc->ndev, "Failed to unregister filter: %d\n",
				   err);

		return;
	}

	err = mana_verify_resp_hdr(&resp.hdr, MANA_DEREGISTER_FILTER,
				   sizeof(resp));
	if (err || resp.hdr.status)
		netdev_err(apc->ndev,
			   "Failed to deregister filter: %d, 0x%x\n",
			   err, resp.hdr.status);
}

int mana_gd_query_device_cfg(struct gdma_context *gc, u32 proto_major_ver,
			     u32 proto_minor_ver, u32 proto_micro_ver,
			     u16 *max_num_vports, u8 *bm_hostmode)
{
	struct mana_query_device_cfg_resp resp = {};
	struct mana_query_device_cfg_req req = {};
	struct device *dev = gc->dev;
	int err = 0;

	mana_gd_init_req_hdr(&req.hdr, MANA_QUERY_DEV_CONFIG,
			     sizeof(req), sizeof(resp));

	req.hdr.resp.msg_version = GDMA_MESSAGE_V3;

	req.proto_major_ver = proto_major_ver;
	req.proto_minor_ver = proto_minor_ver;
	req.proto_micro_ver = proto_micro_ver;

	err = gdma_mana_send_request(gc, &req, sizeof(req),
				     &resp, sizeof(resp));
	if (err) {
		dev_err(dev, "Failed to query config: %d", err);
		return err;
	}

	err = mana_verify_resp_hdr(&resp.hdr, MANA_QUERY_DEV_CONFIG,
				   sizeof(resp));
	if (err || resp.hdr.status) {
		dev_err(dev, "Invalid query result: %d, 0x%x\n", err,
			resp.hdr.status);
		if (!err)
			err = -EPROTO;
		return err;
	}

	gc->cqe8_coalescing_sup = !!(resp.pf_cap_flags1 &
				     MANA_PF_FLAG_1_CQE_8_COALESCING_SUPPORTED);

	*max_num_vports = resp.max_num_vports;

	if (resp.hdr.response.msg_version >= GDMA_MESSAGE_V2) {
		if (resp.adapter_mtu == 0) {
			/*
			 * Some older PF firmware versions report an
			 * adapter_mtu of 0. MANA hardware always supports the
			 * standard Ethernet MTU, so fall back to ETH_FRAME_LEN.
			 * Jumbo frames will not be available in this case.
			 */
			dev_info(dev,
				 "PF reported adapter_mtu of 0, falling back to %u (jumbo frames disabled)\n",
				 ETH_FRAME_LEN);
			gc->adapter_mtu = ETH_FRAME_LEN;
		} else if (resp.adapter_mtu < ETH_MIN_MTU + ETH_HLEN) {
			dev_err(dev, "Adapter MTU too small: %u\n",
				resp.adapter_mtu);
			return -EPROTO;
		} else {
			gc->adapter_mtu = resp.adapter_mtu;
		}
	} else {
		gc->adapter_mtu = ETH_FRAME_LEN;
	}

	if (resp.hdr.response.msg_version >= GDMA_MESSAGE_V3)
		*bm_hostmode = resp.bm_hostmode;
	else
		*bm_hostmode = 0;

	return 0;
}

static int mana_query_vport_cfg(struct mana_port_context *apc, u32 vport_index,
				u32 *max_sq, u32 *max_rq, u32 *num_indir_entry)
{
	struct mana_query_vport_cfg_resp resp = {};
	struct mana_query_vport_cfg_req req = {};
	int err;

	mana_gd_init_req_hdr(&req.hdr, MANA_QUERY_VPORT_CONFIG,
			     sizeof(req), sizeof(resp));

	req.vport_index = vport_index;

	err = mana_send_request(apc->ac, &req, sizeof(req), &resp,
				sizeof(resp));
	if (err)
		return err;

	err = mana_verify_resp_hdr(&resp.hdr, MANA_QUERY_VPORT_CONFIG,
				   sizeof(resp));
	if (err)
		return err;

	if (resp.hdr.status)
		return -EPROTO;

	*max_sq = resp.max_num_sq;
	*max_rq = resp.max_num_rq;

	if (*max_sq == 0 || *max_rq == 0) {
		netdev_err(apc->ndev, "Invalid max queues from vPort config\n");
		return -EPROTO;
	}

	if (resp.num_indirection_ent > 0 &&
	    resp.num_indirection_ent <= MANA_INDIRECT_TABLE_MAX_SIZE &&
	    is_power_of_2(resp.num_indirection_ent)) {
		*num_indir_entry = resp.num_indirection_ent;
	} else {
		netdev_warn(apc->ndev,
			    "Setting indirection table size to default %d for vPort %d\n",
			    MANA_INDIRECT_TABLE_DEF_SIZE, apc->port_idx);
		*num_indir_entry = MANA_INDIRECT_TABLE_DEF_SIZE;
	}

	apc->port_handle = resp.vport;
	ether_addr_copy(apc->mac_addr, resp.mac_addr);

	apc->vport_max_sq = *max_sq;
	apc->vport_max_rq = *max_rq;

	return 0;
}

void mana_uncfg_vport(struct mana_port_context *apc)
{
	mutex_lock(&apc->vport_mutex);
	apc->vport_use_count--;
	WARN_ON(apc->vport_use_count < 0);
	mutex_unlock(&apc->vport_mutex);
}
EXPORT_SYMBOL_NS(mana_uncfg_vport, "NET_MANA");

int mana_cfg_vport(struct mana_port_context *apc, u32 protection_dom_id,
		   u32 doorbell_pg_id, bool check_channel_changing)
{
	struct mana_config_vport_resp resp = {};
	struct mana_config_vport_req req = {};
	int err;

	/* This function is used to program the Ethernet port in the hardware
	 * table. It can be called from the Ethernet driver or the RDMA driver.
	 *
	 * For Ethernet usage, the hardware supports only one active user on a
	 * physical port. The driver checks on the port usage before programming
	 * the hardware when creating the RAW QP (RDMA driver) or exposing the
	 * device to kernel NET layer (Ethernet driver).
	 *
	 * Because the RDMA driver doesn't know in advance which QP type the
	 * user will create, it exposes the device with all its ports. The user
	 * may not be able to create RAW QP on a port if this port is already
	 * in used by the Ethernet driver from the kernel.
	 *
	 * This physical port limitation only applies to the RAW QP. For RC QP,
	 * the hardware doesn't have this limitation. The user can create RC
	 * QPs on a physical port up to the hardware limits independent of the
	 * Ethernet usage on the same port.
	 */
	mutex_lock(&apc->vport_mutex);
	if (apc->vport_use_count > 0 ||
	    (check_channel_changing && apc->channel_changing)) {
		mutex_unlock(&apc->vport_mutex);
		return -EBUSY;
	}
	apc->vport_use_count++;
	mutex_unlock(&apc->vport_mutex);

	mana_gd_init_req_hdr(&req.hdr, MANA_CONFIG_VPORT_TX,
			     sizeof(req), sizeof(resp));
	req.vport = apc->port_handle;
	req.pdid = protection_dom_id;
	req.doorbell_pageid = doorbell_pg_id;

	err = mana_send_request(apc->ac, &req, sizeof(req), &resp,
				sizeof(resp));
	if (err) {
		netdev_err(apc->ndev, "Failed to configure vPort: %d\n", err);
		goto out;
	}

	err = mana_verify_resp_hdr(&resp.hdr, MANA_CONFIG_VPORT_TX,
				   sizeof(resp));
	if (err || resp.hdr.status) {
		netdev_err(apc->ndev, "Failed to configure vPort: %d, 0x%x\n",
			   err, resp.hdr.status);
		if (!err)
			err = -EPROTO;

		goto out;
	}

	apc->tx_shortform_allowed = resp.short_form_allowed;
	apc->tx_vp_offset = resp.tx_vport_offset;

	netdev_info(apc->ndev, "Enabled vPort %llu PD %u DB %u MAC %pM\n",
		    apc->port_handle, protection_dom_id, doorbell_pg_id, apc->mac_addr);
out:
	if (err)
		mana_uncfg_vport(apc);

	return err;
}
EXPORT_SYMBOL_NS(mana_cfg_vport, "NET_MANA");

static int mana_cfg_vport_steering(struct mana_port_context *apc,
				   enum TRI_STATE rx,
				   bool update_default_rxobj, bool update_key,
				   bool update_tab)
{
	struct mana_cfg_rx_steer_req_v2 *req;
	struct mana_cfg_rx_steer_resp resp = {};
	struct net_device *ndev = apc->ndev;
	u32 req_buf_size;
	int err;

	req_buf_size = struct_size(req, indir_tab, apc->indir_table_sz);
	req = kzalloc(req_buf_size, GFP_KERNEL);
	if (!req)
		return -ENOMEM;

	mana_gd_init_req_hdr(&req->hdr, MANA_CONFIG_VPORT_RX, req_buf_size,
			     sizeof(resp));

	/* Request & response versions can be different.
	 * HW can handle newer msg versions, by skipping
	 * new fields.
	 */
	req->hdr.req.msg_version = GDMA_MESSAGE_V5;
	req->hdr.resp.msg_version = GDMA_MESSAGE_V2;

	req->vport = apc->port_handle;
	req->num_indir_entries = apc->indir_table_sz;
	req->indir_tab_offset = offsetof(struct mana_cfg_rx_steer_req_v2,
					 indir_tab);
	req->rx_enable = rx;
	req->rss_enable = apc->rss_state;
	req->update_default_rxobj = update_default_rxobj;
	req->update_hashkey = update_key;
	req->update_indir_tab = update_tab;
	req->default_rxobj = apc->default_rxobj;

	/* Request-msg v5 requires this field */
	req->rss_hash_types = MANA_HASH_ENABLE_SUPPORTED;

	if (rx != TRI_STATE_FALSE) {
		req->cqe_coalescing_enable = apc->cqe_coalescing_enable;
		req->cqe8_coalescing_enable = apc->cqe8_coalescing_enable;
	}

	if (update_key)
		memcpy(&req->hashkey, apc->hashkey, MANA_HASH_KEY_SIZE);

	if (update_tab)
		memcpy(req->indir_tab, apc->rxobj_table,
		       flex_array_size(req, indir_tab, req->num_indir_entries));

	err = mana_send_request(apc->ac, req, req_buf_size, &resp,
				sizeof(resp));
	if (err) {
		if (mana_en_need_log(apc, err))
			netdev_err(ndev, "Failed to configure vPort RX: %d\n", err);

		goto out;
	}

	err = mana_verify_resp_hdr(&resp.hdr, MANA_CONFIG_VPORT_RX,
				   sizeof(resp));
	if (err) {
		netdev_err(ndev, "vPort RX configuration failed: %d\n", err);
		goto out;
	}

	if (resp.hdr.status) {
		netdev_err(ndev, "vPort RX configuration failed: 0x%x\n",
			   resp.hdr.status);
		err = -EPROTO;
		goto out;
	}

	if (resp.hdr.response.msg_version >= GDMA_MESSAGE_V2)
		apc->cqe_coalescing_timeout_ns =
			resp.cqe_coalescing_timeout_ns;

	netdev_info(ndev, "Configured steering vPort %llu entries %u\n",
		    apc->port_handle, apc->indir_table_sz);

	apc->steer_rx = rx;
	apc->steer_rss = apc->rss_state;
	apc->steer_update_tab = update_tab;
	apc->steer_cqe_coalescing = req->cqe_coalescing_enable;
out:
	kfree(req);
	return err;
}

int mana_query_link_cfg(struct mana_port_context *apc)
{
	struct net_device *ndev = apc->ndev;
	struct mana_query_link_config_resp resp = {};
	struct mana_query_link_config_req req = {};
	int err;

	netdev_assert_locked(ndev);

	err = apc->link_cfg_error;
	if (err <= 0)
		return err;

	mana_gd_init_req_hdr(&req.hdr, MANA_QUERY_LINK_CONFIG,
			     sizeof(req), sizeof(resp));

	req.vport = apc->port_handle;
	req.hdr.resp.msg_version = GDMA_MESSAGE_V2;

	err = mana_send_request(apc->ac, &req, sizeof(req), &resp,
				sizeof(resp));

	if (err) {
		if (err == -EOPNOTSUPP) {
			netdev_info_once(ndev, "MANA_QUERY_LINK_CONFIG not supported\n");
			apc->link_cfg_error = err;
			return err;
		}
		netdev_err(ndev, "Failed to query link config: %d\n", err);
		return err;
	}

	err = mana_verify_resp_hdr(&resp.hdr, MANA_QUERY_LINK_CONFIG,
				   sizeof(resp));

	if (err || resp.hdr.status) {
		netdev_err(ndev, "Failed to query link config: %d, 0x%x\n", err,
			   resp.hdr.status);
		if (!err)
			err = -EOPNOTSUPP;
		return err;
	}

	if (resp.qos_unconfigured)
		return -EINVAL;

	apc->speed = resp.link_speed_mbps;
	apc->max_speed = resp.qos_speed_mbps;
	apc->link_cfg_error = 0;
	return 0;
}

int mana_set_bw_clamp(struct mana_port_context *apc, u32 speed,
		      int enable_clamping)
{
	struct mana_set_bw_clamp_resp resp = {};
	struct mana_set_bw_clamp_req req = {};
	struct net_device *ndev = apc->ndev;
	int err;

	netdev_assert_locked(ndev);

	mana_gd_init_req_hdr(&req.hdr, MANA_SET_BW_CLAMP,
			     sizeof(req), sizeof(resp));
	req.vport = apc->port_handle;
	req.link_speed_mbps = speed;
	req.enable_clamping = enable_clamping;

	err = mana_send_request(apc->ac, &req, sizeof(req), &resp,
				sizeof(resp));

	if (err) {
		if (err == -EOPNOTSUPP) {
			netdev_info_once(ndev, "MANA_SET_BW_CLAMP not supported\n");
			return err;
		}
		netdev_err(ndev, "Failed to set bandwidth clamp for speed %u, err = %d",
			   speed, err);
		return err;
	}

	err = mana_verify_resp_hdr(&resp.hdr, MANA_SET_BW_CLAMP,
				   sizeof(resp));

	if (err || resp.hdr.status) {
		netdev_err(ndev, "Failed to set bandwidth clamp: %d, 0x%x\n", err,
			   resp.hdr.status);
		if (!err)
			err = -EOPNOTSUPP;
		return err;
	}

	if (resp.qos_unconfigured)
		netdev_info(ndev, "QoS is unconfigured\n");

	/* Invalidate the cache; next query will re-fetch from firmware. */
	apc->link_cfg_error = 1;
	return 0;
}

int mana_create_wq_obj(struct mana_port_context *apc,
		       mana_handle_t vport,
		       u32 wq_type, struct mana_obj_spec *wq_spec,
		       struct mana_obj_spec *cq_spec,
		       mana_handle_t *wq_obj)
{
	struct mana_create_wqobj_resp resp = {};
	struct mana_create_wqobj_req req = {};
	struct net_device *ndev = apc->ndev;
	int err;

	mana_gd_init_req_hdr(&req.hdr, MANA_CREATE_WQ_OBJ,
			     sizeof(req), sizeof(resp));

	/* Our driver uses different message versions for request and
	 * response in this case.
	 * Our firmware is forward compatible with newer message versions, so
	 * the old firmware still properly handles this message, just the new
	 * feature fields are ignored, and queue creation will be successful.
	 */
	req.hdr.req.msg_version = GDMA_MESSAGE_V3;
	req.hdr.resp.msg_version = GDMA_MESSAGE_V2;
	req.vport = vport;
	req.wq_type = wq_type;
	req.wq_gdma_region = wq_spec->gdma_region;
	req.cq_gdma_region = cq_spec->gdma_region;
	req.wq_size = wq_spec->queue_size;
	req.cq_size = cq_spec->queue_size;
	req.cq_moderation_ctx_id = cq_spec->modr_ctx_id;
	req.cq_parent_qid = cq_spec->attached_eq;
	req.req_cq_moderation = cq_spec->req_cq_moderation;
	req.cq_moderation_comp = cq_spec->cq_moderation_comp;
	req.cq_moderation_usec = cq_spec->cq_moderation_usec;

	err = mana_send_request(apc->ac, &req, sizeof(req), &resp,
				sizeof(resp));
	if (err) {
		netdev_err(ndev, "Failed to create WQ object: %d\n", err);
		goto out;
	}

	err = mana_verify_resp_hdr(&resp.hdr, MANA_CREATE_WQ_OBJ,
				   sizeof(resp));
	if (err || resp.hdr.status) {
		netdev_err(ndev, "Failed to create WQ object: %d, 0x%x\n", err,
			   resp.hdr.status);
		if (!err)
			err = -EPROTO;
		goto out;
	}

	if (resp.wq_obj == INVALID_MANA_HANDLE) {
		netdev_err(ndev, "Got an invalid WQ object handle\n");
		err = -EPROTO;
		goto out;
	}

	*wq_obj = resp.wq_obj;
	wq_spec->queue_index = resp.wq_id;
	cq_spec->queue_index = resp.cq_id;

	return 0;
out:
	return err;
}
EXPORT_SYMBOL_NS(mana_create_wq_obj, "NET_MANA");

void mana_destroy_wq_obj(struct mana_port_context *apc, u32 wq_type,
			 mana_handle_t wq_obj)
{
	struct mana_destroy_wqobj_resp resp = {};
	struct mana_destroy_wqobj_req req = {};
	struct net_device *ndev = apc->ndev;
	int err;

	mana_gd_init_req_hdr(&req.hdr, MANA_DESTROY_WQ_OBJ,
			     sizeof(req), sizeof(resp));
	req.wq_type = wq_type;
	req.wq_obj_handle = wq_obj;

	err = mana_send_request(apc->ac, &req, sizeof(req), &resp,
				sizeof(resp));
	if (err) {
		if (mana_en_need_log(apc, err))
			netdev_err(ndev, "Failed to destroy WQ object: %d\n", err);

		return;
	}

	err = mana_verify_resp_hdr(&resp.hdr, MANA_DESTROY_WQ_OBJ,
				   sizeof(resp));
	if (err || resp.hdr.status)
		netdev_err(ndev, "Failed to destroy WQ object: %d, 0x%x\n", err,
			   resp.hdr.status);
}
EXPORT_SYMBOL_NS(mana_destroy_wq_obj, "NET_MANA");

void mana_destroy_eq(struct mana_port_context *apc)
{
	struct mana_context *ac = apc->ac;
	struct gdma_context *gc = ac->gdma_dev->gdma_context;
	struct gdma_queue *eq;
	unsigned int msi;
	int i;

	if (!apc->eqs)
		return;

	debugfs_remove_recursive(apc->mana_eqs_debugfs);
	apc->mana_eqs_debugfs = NULL;

	for (i = 0; i < apc->num_queues; i++) {
		eq = apc->eqs[i].eq;
		if (!eq)
			continue;

		msi = eq->eq.msix_index;
		mana_gd_destroy_queue(gc, eq);
		mana_gd_put_gic(gc, !gc->msi_sharing, msi);
	}

	kfree(apc->eqs);
	apc->eqs = NULL;
}
EXPORT_SYMBOL_NS(mana_destroy_eq, "NET_MANA");

static void mana_create_eq_debugfs(struct mana_port_context *apc, int i)
{
	struct mana_eq eq = apc->eqs[i];
	char eqnum[32];

	sprintf(eqnum, "eq%d", i);
	eq.mana_eq_debugfs = debugfs_create_dir(eqnum, apc->mana_eqs_debugfs);
	debugfs_create_u32("head", 0400, eq.mana_eq_debugfs, &eq.eq->head);
	debugfs_create_u32("tail", 0400, eq.mana_eq_debugfs, &eq.eq->tail);
	debugfs_create_u32("irq", 0400, eq.mana_eq_debugfs, &eq.eq->eq.irq);
	debugfs_create_file("eq_dump", 0400, eq.mana_eq_debugfs, eq.eq, &mana_dbg_q_fops);
}

int mana_create_eq(struct mana_port_context *apc)
{
	struct gdma_dev *gd = apc->ac->gdma_dev;
	struct gdma_context *gc = gd->gdma_context;
	struct gdma_queue_spec spec = {};
	struct gdma_irq_context *gic;
	int err;
	int msi;
	int i;

	if (WARN_ON(apc->eqs))
		return -EEXIST;
	apc->eqs = kzalloc_objs(struct mana_eq, apc->num_queues);
	if (!apc->eqs)
		return -ENOMEM;

	spec.type = GDMA_EQ;
	spec.monitor_avl_buf = false;
	spec.queue_size = EQ_SIZE;
	spec.eq.callback = NULL;
	spec.eq.context = apc->eqs;
	spec.eq.log2_throttle_limit = LOG2_EQ_THROTTLE;

	apc->mana_eqs_debugfs =
		debugfs_create_dir("EQs", apc->mana_port_debugfs);

	for (i = 0; i < apc->num_queues; i++) {
		msi = (i + 1) % gc->num_msix_usable;

		gic = mana_gd_get_gic(gc, !gc->msi_sharing, &msi);
		if (IS_ERR(gic)) {
			err = PTR_ERR(gic);
			goto out;
		}
		spec.eq.msix_index = msi;

		err = mana_gd_create_mana_eq(gd, &spec, &apc->eqs[i].eq);
		if (err) {
			dev_err(gc->dev, "Failed to create EQ %d : %d\n", i, err);
			mana_gd_put_gic(gc, !gc->msi_sharing, msi);
			goto out;
		}
		apc->eqs[i].eq->eq.irq = gic->irq;
		mana_create_eq_debugfs(apc, i);
	}

	return 0;
out:
	mana_destroy_eq(apc);
	return err;
}
EXPORT_SYMBOL_NS(mana_create_eq, "NET_MANA");

static int mana_fence_rq(struct mana_port_context *apc, struct mana_rxq *rxq)
{
	struct mana_fence_rq_resp resp = {};
	struct mana_fence_rq_req req = {};
	int err;

	init_completion(&rxq->fence_event);

	mana_gd_init_req_hdr(&req.hdr, MANA_FENCE_RQ,
			     sizeof(req), sizeof(resp));
	req.wq_obj_handle =  rxq->rxobj;

	err = mana_send_request(apc->ac, &req, sizeof(req), &resp,
				sizeof(resp));
	if (err) {
		netdev_err(apc->ndev, "Failed to fence RQ %u: %d\n",
			   rxq->rxq_idx, err);
		return err;
	}

	err = mana_verify_resp_hdr(&resp.hdr, MANA_FENCE_RQ, sizeof(resp));
	if (err || resp.hdr.status) {
		netdev_err(apc->ndev, "Failed to fence RQ %u: %d, 0x%x\n",
			   rxq->rxq_idx, err, resp.hdr.status);
		if (!err)
			err = -EPROTO;

		return err;
	}

	if (wait_for_completion_timeout(&rxq->fence_event, 10 * HZ) == 0) {
		netdev_err(apc->ndev, "Failed to fence RQ %u: timed out\n",
			   rxq->rxq_idx);
		return -ETIMEDOUT;
	}

	return 0;
}

static void mana_fence_rqs(struct mana_port_context *apc)
{
	unsigned int rxq_idx;
	struct mana_rxq *rxq;
	int err;

	if (!apc->rxqs)
		return;

	for (rxq_idx = 0; rxq_idx < apc->num_queues; rxq_idx++) {
		rxq = apc->rxqs[rxq_idx];
		err = mana_fence_rq(apc, rxq);

		/* In case of any error, use sleep instead. */
		if (err)
			msleep(100);
	}
}

static int mana_move_wq_tail(struct gdma_queue *wq, u32 num_units)
{
	u32 used_space_old;
	u32 used_space_new;

	used_space_old = wq->head - wq->tail;
	used_space_new = wq->head - (wq->tail + num_units);

	if (WARN_ON_ONCE(used_space_new > used_space_old))
		return -ERANGE;

	wq->tail += num_units;
	return 0;
}

void mana_unmap_skb(struct sk_buff *skb, struct mana_port_context *apc)
{
	struct mana_skb_head *ash = (struct mana_skb_head *)skb->head;
	struct gdma_context *gc = apc->ac->gdma_dev->gdma_context;
	struct device *dev = gc->dev;
	int hsg, i;

	/* Number of SGEs of linear part */
	hsg = (skb_is_gso(skb) && skb_headlen(skb) > ash->size[0]) ? 2 : 1;

	for (i = 0; i < hsg; i++)
		dma_unmap_single(dev, ash->dma_handle[i], ash->size[i],
				 DMA_TO_DEVICE);

	for (i = hsg; i < skb_shinfo(skb)->nr_frags + hsg; i++)
		dma_unmap_page(dev, ash->dma_handle[i], ash->size[i],
			       DMA_TO_DEVICE);
}

static void mana_poll_tx_cq(struct mana_cq *cq)
{
	struct gdma_comp *completions = cq->gdma_comp_buf;
	unsigned int pkt_transmitted = 0;
	unsigned int wqe_unit_cnt = 0;
	unsigned int bql_bytes = 0;
	unsigned int bql_pkts = 0;
	unsigned int tx_bytes = 0;
	struct mana_txq *txq = cq->txq;
	struct mana_port_context *apc;
	struct netdev_queue *net_txq;
	struct gdma_queue *gdma_wq;
	unsigned int avail_space;
	struct net_device *ndev;
	struct mana_skb_cb *cb;
	struct sk_buff *skb;
	bool txq_stopped;
	int comp_read;
	int i;

	ndev = txq->ndev;
	apc = netdev_priv(ndev);

	/* Limit CQEs polled to 4 wraparounds of the CQ to ensure the
	 * doorbell can be rung in time for the hardware's requirement
	 * of at least one doorbell ring every 8 wraparounds.
	 */
	comp_read = mana_gd_poll_cq(cq->gdma_cq, completions,
				    min((cq->gdma_cq->queue_size /
					  COMP_ENTRY_SIZE) * 4,
					 CQE_POLLING_BUFFER));

	if (comp_read < 1)
		return;

	for (i = 0; i < comp_read; i++) {
		struct mana_tx_comp_oob *cqe_oob;

		if (WARN_ON_ONCE(!completions[i].is_sq))
			return;

		cqe_oob = (struct mana_tx_comp_oob *)completions[i].cqe_data;
		if (WARN_ON_ONCE(cqe_oob->cqe_hdr.client_type !=
				 MANA_CQE_COMPLETION))
			return;

		switch (cqe_oob->cqe_hdr.cqe_type) {
		case CQE_TX_OKAY:
			break;

		case CQE_TX_SA_DROP:
		case CQE_TX_MTU_DROP:
		case CQE_TX_INVALID_OOB:
		case CQE_TX_INVALID_ETH_TYPE:
		case CQE_TX_HDR_PROCESSING_ERROR:
		case CQE_TX_VF_DISABLED:
		case CQE_TX_VPORT_IDX_OUT_OF_RANGE:
		case CQE_TX_VPORT_DISABLED:
		case CQE_TX_VLAN_TAGGING_VIOLATION:
			if (net_ratelimit())
				netdev_err(ndev, "TX: CQE error %d\n",
					   cqe_oob->cqe_hdr.cqe_type);

			apc->eth_stats.tx_cqe_err++;
			break;

		default:
			/* If the CQE type is unknown, log an error,
			 * and still free the SKB, update tail, etc.
			 */
			if (net_ratelimit())
				netdev_err(ndev, "TX: unknown CQE type %d\n",
					   cqe_oob->cqe_hdr.cqe_type);

			apc->eth_stats.tx_cqe_unknown_type++;
			break;
		}

		if (WARN_ON_ONCE(txq->gdma_txq_id != completions[i].wq_num))
			return;

		skb = skb_dequeue(&txq->pending_skbs);
		if (WARN_ON_ONCE(!skb))
			return;

		cb = (struct mana_skb_cb *)skb->cb;
		wqe_unit_cnt += cb->wqe_info.wqe_size_in_bu;

		mana_unmap_skb(skb, apc);

		tx_bytes += skb->len;
		if (!cb->xdp) {
			bql_pkts++;
			bql_bytes += skb->len;
		}

		napi_consume_skb(skb, cq->budget);

		pkt_transmitted++;
	}

	if (WARN_ON_ONCE(wqe_unit_cnt == 0))
		return;

	mana_move_wq_tail(txq->gdma_sq, wqe_unit_cnt);

	gdma_wq = txq->gdma_sq;
	avail_space = mana_gd_wq_avail_space(gdma_wq);

	net_txq = txq->net_txq;
	netdev_tx_completed_queue(net_txq, bql_pkts, bql_bytes);

	/* Ensure tail updated before checking q stop */
	smp_mb();

	txq_stopped = netif_tx_queue_stopped(net_txq);

	/* Ensure checking txq_stopped before apc->port_is_up. */
	smp_rmb();

	if (txq_stopped && apc->port_is_up && avail_space >= MAX_TX_WQE_SIZE) {
		netif_tx_wake_queue(net_txq);
		apc->eth_stats.wake_queue++;
	}

	if (atomic_sub_return(pkt_transmitted, &txq->pending_sends) < 0)
		WARN_ON_ONCE(1);

	/* Feed DIM with the completion rate observed here, in NAPI context. */
	cq->tx_dim_pkts += pkt_transmitted;
	cq->tx_dim_bytes += tx_bytes;

	cq->work_done = pkt_transmitted;
}

static void mana_post_pkt_rxq(struct mana_rxq *rxq)
{
	struct mana_recv_buf_oob *recv_buf_oob;
	u32 curr_index;
	int err;

	curr_index = rxq->buf_index++;
	if (rxq->buf_index == rxq->num_rx_buf)
		rxq->buf_index = 0;

	recv_buf_oob = &rxq->rx_oobs[curr_index];

	err = mana_gd_post_work_request(rxq->gdma_rq, &recv_buf_oob->wqe_req,
					&recv_buf_oob->wqe_inf);
	if (WARN_ON_ONCE(err))
		return;

	WARN_ON_ONCE(recv_buf_oob->wqe_inf.wqe_size_in_bu != 1);
}

static struct sk_buff *mana_build_skb(struct mana_rxq *rxq, void *buf_va,
				      uint pkt_len, struct xdp_buff *xdp)
{
	struct sk_buff *skb = napi_build_skb(buf_va, rxq->alloc_size);

	if (!skb)
		return NULL;

	if (xdp->data_hard_start) {
		u32 metasize = xdp->data - xdp->data_meta;

		skb_reserve(skb, xdp->data - xdp->data_hard_start);
		skb_put(skb, xdp->data_end - xdp->data);
		if (metasize)
			skb_metadata_set(skb, metasize);
		return skb;
	}

	skb_reserve(skb, rxq->headroom);
	skb_put(skb, pkt_len);

	return skb;
}

static void mana_rx_skb(void *buf_va, bool from_pool,
			struct mana_rxcomp_oob *cqe, struct mana_rxq *rxq,
			u32 pkt_len, u32 pkt_hash)
{
	struct mana_stats_rx *rx_stats = &rxq->stats;
	struct net_device *ndev = rxq->ndev;
	u16 rxq_idx = rxq->rxq_idx;
	struct napi_struct *napi;
	struct xdp_buff xdp = {};
	struct sk_buff *skb;
	u32 act;

	rxq->rx_cq.work_done++;
	napi = &rxq->rx_cq.napi;

	if (!buf_va) {
		++ndev->stats.rx_dropped;
		return;
	}

	act = mana_run_xdp(ndev, rxq, &xdp, buf_va, from_pool, pkt_len);

	if (act == XDP_REDIRECT && !rxq->xdp_rc)
		return;

	if (act != XDP_PASS && act != XDP_TX)
		goto drop_xdp;

	skb = mana_build_skb(rxq, buf_va, pkt_len, &xdp);

	if (!skb)
		goto drop;

	if (from_pool)
		skb_mark_for_recycle(skb);

	skb->dev = napi->dev;

	skb->protocol = eth_type_trans(skb, ndev);
	skb_checksum_none_assert(skb);
	skb_record_rx_queue(skb, rxq_idx);

	if ((ndev->features & NETIF_F_RXCSUM) &&
	    (cqe->rx_tcp_csum_succeed || cqe->rx_udp_csum_succeed))
		skb->ip_summed = CHECKSUM_UNNECESSARY;

	if (cqe->rx_hashtype != 0 && (ndev->features & NETIF_F_RXHASH)) {
		if (cqe->rx_hashtype & MANA_HASH_L4)
			skb_set_hash(skb, pkt_hash, PKT_HASH_TYPE_L4);
		else
			skb_set_hash(skb, pkt_hash, PKT_HASH_TYPE_L3);
	}

	if (cqe->rx_vlantag_present) {
		u16 vlan_tci = cqe->rx_vlan_id;

		__vlan_hwaccel_put_tag(skb, htons(ETH_P_8021Q), vlan_tci);
	}

	u64_stats_update_begin(&rx_stats->syncp);
	rx_stats->packets++;
	rx_stats->bytes += pkt_len;

	if (act == XDP_TX)
		rx_stats->xdp_tx++;
	u64_stats_update_end(&rx_stats->syncp);

	if (act == XDP_TX) {
		skb_set_queue_mapping(skb, rxq_idx);
		mana_xdp_tx(skb, ndev);
		return;
	}

	napi_gro_receive(napi, skb);

	return;

drop_xdp:
	u64_stats_update_begin(&rx_stats->syncp);
	rx_stats->xdp_drop++;
	u64_stats_update_end(&rx_stats->syncp);

drop:
	if (from_pool) {
		if (rxq->frag_count == 1)
			page_pool_recycle_direct(rxq->page_pool,
						 virt_to_head_page(buf_va));
		else
			page_pool_free_va(rxq->page_pool, buf_va, true);
	} else {
		WARN_ON_ONCE(rxq->xdp_save_va);
		/* Save for reuse */
		rxq->xdp_save_va = buf_va;
	}

	++ndev->stats.rx_dropped;

	return;
}

static void *mana_get_rxfrag(struct mana_rxq *rxq, struct device *dev,
			     dma_addr_t *da, bool *from_pool,
			     struct page **pp_page, u32 *dma_sync_offset)
{
	struct page *page;
	u32 offset;
	void *va;

	*from_pool = false;
	*pp_page = NULL;
	*dma_sync_offset = 0;

	/* Don't use fragments for jumbo frames or XDP where it's 1 fragment
	 * per page.
	 */
	if (rxq->frag_count == 1) {
		/* Reuse XDP dropped page if available */
		if (rxq->xdp_save_va) {
			va = rxq->xdp_save_va;
			page = virt_to_head_page(va);
			rxq->xdp_save_va = NULL;
		} else {
			page = page_pool_dev_alloc_pages(rxq->page_pool);
			if (!page)
				return NULL;

			*from_pool = true;
			va = page_to_virt(page);
		}

		*da = dma_map_single(dev, va + rxq->headroom, rxq->datasize,
				     DMA_FROM_DEVICE);
		if (dma_mapping_error(dev, *da)) {
			mana_put_rx_page(rxq, page, *from_pool);
			return NULL;
		}

		return va;
	}

	page =  page_pool_dev_alloc_frag(rxq->page_pool, &offset,
					 rxq->alloc_size);
	if (!page)
		return NULL;

	va  = page_to_virt(page) + offset;
	*da = page_pool_get_dma_addr(page) + offset + rxq->headroom;
	*from_pool = true;
	*pp_page = page;
	*dma_sync_offset = offset + rxq->headroom;

	return va;
}

/* Allocate frag for rx buffer, and save the old buf */
static void mana_refill_rx_oob(struct device *dev, struct mana_rxq *rxq,
			       struct mana_recv_buf_oob *rxoob, u32 pktlen,
			       void **old_buf, bool *old_fp)
{
	struct page *pp_page;
	u32 dma_sync_offset;
	bool from_pool;
	dma_addr_t da;
	void *va;

	va = mana_get_rxfrag(rxq, dev, &da, &from_pool, &pp_page,
			     &dma_sync_offset);
	if (!va)
		return;
	if (!rxoob->from_pool || rxq->frag_count == 1) {
		dma_unmap_single(dev, rxoob->sgl[0].address, rxq->datasize,
				 DMA_FROM_DEVICE);
	} else {
		/* The page pool maps the whole page and only syncs for device
		 * automatically (PP_FLAG_DMA_SYNC_DEV). Sync the received bytes
		 * for the CPU before they are read: this is required if DMA
		 * is incoherent or bounce buffers are used.
		 */
		page_pool_dma_sync_for_cpu(rxq->page_pool, rxoob->pp_page,
					   rxoob->dma_sync_offset, pktlen);
	}
	*old_buf = rxoob->buf_va;
	*old_fp = rxoob->from_pool;

	rxoob->buf_va = va;
	rxoob->sgl[0].address = da;
	rxoob->from_pool = from_pool;
	rxoob->pp_page = pp_page;
	rxoob->dma_sync_offset = dma_sync_offset;
}

static void mana_process_one_rx_pkt(struct device *dev, struct mana_rxq *rxq,
				    struct mana_rxcomp_oob *oob,
				    u32 pktlen, u32 pkt_hash)
{
	struct mana_recv_buf_oob *rxbuf_oob;
	struct net_device *ndev = rxq->ndev;
	void *old_buf = NULL;
	bool old_fp;

	rxbuf_oob = &rxq->rx_oobs[rxq->buf_index];
	WARN_ON_ONCE(rxbuf_oob->wqe_inf.wqe_size_in_bu != 1);

	if (unlikely(pktlen > rxq->datasize)) {
		/* Increase it even if mana_rx_skb() isn't called. */
		rxq->rx_cq.work_done++;

		++ndev->stats.rx_dropped;
		netdev_warn_once(ndev,
				 "Dropped oversized RX packet: len=%u, datasize=%u\n",
				 pktlen, rxq->datasize);

		/* Reuse the RX buffer since rxbuf_oob is unchanged. */
	} else {
		mana_refill_rx_oob(dev, rxq, rxbuf_oob, pktlen,
				   &old_buf, &old_fp);

		/* Unsuccessful refill will have old_buf == NULL.
		 * In this case, mana_rx_skb() will drop the packet.
		 */
		mana_rx_skb(old_buf, old_fp, oob, rxq, pktlen, pkt_hash);
	}

	mana_move_wq_tail(rxq->gdma_rq, rxbuf_oob->wqe_inf.wqe_size_in_bu);

	mana_post_pkt_rxq(rxq);
}

static void mana_process_rx_cqe(struct mana_rxq *rxq, struct mana_cq *cq,
				struct gdma_comp *cqe)
{
	struct mana_rxcomp_oob *oob = (struct mana_rxcomp_oob *)cqe->cqe_data;
	struct gdma_context *gc = rxq->gdma_rq->gdma_dev->gdma_context;
	struct net_device *ndev = rxq->ndev;
	struct mana_recv_buf_oob *rxbuf_oob;
	struct mana_port_context *apc;
	struct device *dev = gc->dev;
	bool coalesced_8 = false;
	bool coalesced = false;
	u32 pktlen;
	int pkt_i;
	int i;

	apc = netdev_priv(ndev);

	switch (oob->cqe_hdr.cqe_type) {
	case CQE_RX_OKAY:
		break;

	case CQE_RX_TRUNCATED:
		++ndev->stats.rx_dropped;
		rxbuf_oob = &rxq->rx_oobs[rxq->buf_index];
		netdev_warn_once(ndev, "Dropped a truncated packet\n");

		mana_move_wq_tail(rxq->gdma_rq,
				  rxbuf_oob->wqe_inf.wqe_size_in_bu);
		mana_post_pkt_rxq(rxq);
		return;

	case CQE_RX_COALESCED_4:
		coalesced = true;
		break;

	case CQE_RX_COALESCED_8:
		coalesced = true;
		coalesced_8 = true;
		break;

	case CQE_RX_OBJECT_FENCE:
		complete(&rxq->fence_event);
		return;

	default:
		netdev_err(ndev, "Unknown RX CQE type = %d\n",
			   oob->cqe_hdr.cqe_type);
		apc->eth_stats.rx_cqe_unknown_type++;
		return;
	}

	pkt_i = 0;
	for (i = 0; i < MANA_RXCOMP_OOB_NUM_PPI; i++) {
		u32 pkt_hash;

		if (coalesced_8) {
			/* 8-pkt mode: 2 packets per PPI entry */
			pktlen = oob->ppi[i].pkt_len0;
			pkt_hash = oob->ppi[i].pkt_hash0;
		} else {
			pktlen = oob->ppi[i].pkt_len;
			pkt_hash = oob->ppi[i].pkt_hash;
		}
		if (pktlen == 0)
			break;

		mana_process_one_rx_pkt(dev, rxq, oob, pktlen, pkt_hash);
		pkt_i++;

		if (!coalesced)
			break;

		/* Process 2nd packet from the same PPI in 8-pkt mode */
		if (coalesced_8) {
			pktlen = oob->ppi[i].pkt_len1;
			pkt_hash = oob->ppi[i].pkt_hash1;
			if (pktlen == 0)
				break;

			mana_process_one_rx_pkt(dev, rxq, oob, pktlen,
						pkt_hash);
			pkt_i++;
		}
	}

	/* Collect coalesced CQE count based on packets processed.
	 * Coalesced CQEs have at least 2 packets, so index is pkt_i - 2.
	 */
	if (pkt_i > 1) {
		u64_stats_update_begin(&rxq->stats.syncp);
		rxq->stats.coalesced_cqe[pkt_i - 2]++;
		u64_stats_update_end(&rxq->stats.syncp);
	} else if (!pkt_i && !pktlen) {
		u64_stats_update_begin(&rxq->stats.syncp);
		rxq->stats.pkt_len0_err++;
		u64_stats_update_end(&rxq->stats.syncp);
		netdev_err_once(ndev,
				"RX pkt len=0, rq=%u, cq=%u, rxobj=0x%llx\n",
				rxq->gdma_id, cq->gdma_id, rxq->rxobj);
	}
}

static void mana_poll_rx_cq(struct mana_cq *cq)
{
	struct gdma_comp *comp = cq->gdma_comp_buf;
	struct mana_rxq *rxq = cq->rxq;
	int comp_read, i;

	/* Limit CQEs polled to 4 wraparounds of the CQ to ensure the
	 * doorbell can be rung in time for the hardware's requirement
	 * of at least one doorbell ring every 8 wraparounds.
	 */
	comp_read = mana_gd_poll_cq(cq->gdma_cq, comp,
				    min((cq->gdma_cq->queue_size /
					  COMP_ENTRY_SIZE) * 4,
					 CQE_POLLING_BUFFER));
	WARN_ON_ONCE(comp_read > CQE_POLLING_BUFFER);

	rxq->xdp_flush = false;

	for (i = 0; i < comp_read; i++) {
		if (WARN_ON_ONCE(comp[i].is_sq))
			return;

		/* verify recv cqe references the right rxq */
		if (WARN_ON_ONCE(comp[i].wq_num != cq->rxq->gdma_id))
			return;

		mana_process_rx_cqe(rxq, cq, &comp[i]);
	}

	if (comp_read > 0) {
		struct gdma_context *gc = rxq->gdma_rq->gdma_dev->gdma_context;

		mana_gd_wq_ring_doorbell(gc, rxq->gdma_rq);
	}

	if (rxq->xdp_flush)
		xdp_do_flush();
}

static void mana_rx_dim_work(struct work_struct *work)
{
	struct dim *dim = container_of(work, struct dim, work);
	struct dim_cq_moder cur_moder;
	struct mana_cq *cq;

	cur_moder = net_dim_get_rx_moderation(dim->mode, dim->profile_ix);
	cq = container_of(dim, struct mana_cq, dim);

	mana_gd_ring_dim(cq->gdma_cq, cur_moder.usec, true,
			 cur_moder.pkts, true);

	dim->state = DIM_START_MEASURE;
}

static void mana_tx_dim_work(struct work_struct *work)
{
	struct dim *dim = container_of(work, struct dim, work);
	struct dim_cq_moder cur_moder;
	struct mana_cq *cq;

	cur_moder = net_dim_get_tx_moderation(dim->mode, dim->profile_ix);
	cq = container_of(dim, struct mana_cq, dim);

	mana_gd_ring_dim(cq->gdma_cq, cur_moder.usec, true,
			 cur_moder.pkts, true);

	dim->state = DIM_START_MEASURE;
}

/* The caller must update apc->rx/tx_dim_enabled before disabling and
 * after enabling. And synchronize_net() before draining the DIM work,
 * so that NAPI cannot observe a stale flag.
 */
void mana_dim_change(struct mana_cq *cq, bool enable)
{
	bool is_rx = cq->type == MANA_CQ_TYPE_RX;
	struct mana_port_context *apc;
	work_func_t work_func;
	u32 usec, comp;

	if (is_rx) {
		apc = netdev_priv(cq->rxq->ndev);
		usec = apc->intr_modr_rx_usec;
		comp = apc->intr_modr_rx_comp;
		work_func = mana_rx_dim_work;
	} else {
		apc = netdev_priv(cq->txq->ndev);
		usec = apc->intr_modr_tx_usec;
		comp = apc->intr_modr_tx_comp;
		work_func = mana_tx_dim_work;
	}

	/* On enable, zero the DIM state so net_dim() starts measuring from
	 * scratch.
	 * On disable, drain any pending DIM work and restore the static
	 * moderation values.
	 */
	if (enable) {
		memset(&cq->dim, 0, sizeof(cq->dim));
		cq->dim.mode = DIM_CQ_PERIOD_MODE_START_FROM_EQE;
		INIT_WORK(&cq->dim.work, work_func);
	} else {
		cancel_work_sync(&cq->dim.work);
		mana_gd_ring_dim(cq->gdma_cq, usec, true, comp, true);
	}
}

static void mana_update_rx_dim(struct mana_cq *cq)
{
	struct mana_port_context *apc = netdev_priv(cq->rxq->ndev);
	struct dim_sample dim_sample = {};
	struct mana_rxq *rxq = cq->rxq;

	/* Pairs with smp_store_release() in mana_set_coalesce(): observing the
	 * enable flag set guarantees the DIM (re)initialization is visible.
	 */
	if (!smp_load_acquire(&apc->rx_dim_enabled))
		return;

	dim_update_sample(READ_ONCE(cq->dim_event_ctr), rxq->stats.packets,
			  rxq->stats.bytes, &dim_sample);
	net_dim(&cq->dim, &dim_sample);
}

static void mana_update_tx_dim(struct mana_cq *cq)
{
	struct mana_port_context *apc = netdev_priv(cq->txq->ndev);
	struct dim_sample dim_sample = {};

	/* Pairs with smp_store_release() in mana_set_coalesce(): observing the
	 * enable flag set guarantees the DIM (re)initialization is visible.
	 */
	if (!smp_load_acquire(&apc->tx_dim_enabled))
		return;

	/* cq->tx_dim_pkts/bytes are accumulated in mana_poll_tx_cq(), in the
	 * same NAPI context as this read, so they track the hardware
	 * completion rate and need no u64_stats_sync protection.
	 */
	dim_update_sample(READ_ONCE(cq->dim_event_ctr), cq->tx_dim_pkts,
			  cq->tx_dim_bytes, &dim_sample);
	net_dim(&cq->dim, &dim_sample);
}

static int mana_cq_handler(void *context, struct gdma_queue *gdma_queue)
{
	struct mana_cq *cq = context;
	int w;

	WARN_ON_ONCE(cq->gdma_cq != gdma_queue);

	if (cq->type == MANA_CQ_TYPE_RX)
		mana_poll_rx_cq(cq);
	else
		mana_poll_tx_cq(cq);

	w = cq->work_done;
	cq->work_done_since_doorbell += w;

	if (w < cq->budget) {
		mana_gd_ring_cq(gdma_queue, SET_ARM_BIT);
		cq->work_done_since_doorbell = 0;

		/* Update DIM before napi_complete_done() to prevent running
		 * net_dim() concurrently.
		 */
		if (cq->type == MANA_CQ_TYPE_RX)
			mana_update_rx_dim(cq);
		else
			mana_update_tx_dim(cq);

		napi_complete_done(&cq->napi, w);
	} else if (cq->work_done_since_doorbell >=
		   (cq->gdma_cq->queue_size / COMP_ENTRY_SIZE) * 4) {
		/* MANA hardware requires at least one doorbell ring every 8
		 * wraparounds of CQ even if there is no need to arm the CQ.
		 * This driver rings the doorbell as soon as it has processed
		 * 4 wraparounds.
		 */
		mana_gd_ring_cq(gdma_queue, 0);
		cq->work_done_since_doorbell = 0;
	}

	return w;
}

static int mana_poll(struct napi_struct *napi, int budget)
{
	struct mana_cq *cq = container_of(napi, struct mana_cq, napi);
	int w;

	cq->work_done = 0;
	cq->budget = budget;

	w = mana_cq_handler(cq, cq->gdma_cq);

	return min(w, budget);
}

static void mana_schedule_napi(void *context, struct gdma_queue *gdma_queue)
{
	struct mana_cq *cq = context;

	WRITE_ONCE(cq->dim_event_ctr, cq->dim_event_ctr + 1);
	napi_schedule_irqoff(&cq->napi);
}

static void mana_deinit_cq(struct mana_port_context *apc, struct mana_cq *cq)
{
	struct gdma_dev *gd = apc->ac->gdma_dev;

	if (!cq->gdma_cq)
		return;

	mana_gd_destroy_queue(gd->gdma_context, cq->gdma_cq);
}

static void mana_deinit_txq(struct mana_port_context *apc, struct mana_txq *txq)
{
	struct gdma_dev *gd = apc->ac->gdma_dev;

	if (!txq->gdma_sq)
		return;

	mana_gd_destroy_queue(gd->gdma_context, txq->gdma_sq);
}

static void mana_destroy_txq(struct mana_port_context *apc)
{
	struct gdma_context *gc = apc->ac->gdma_dev->gdma_context;
	struct napi_struct *napi;
	int i;

	if (!apc->tx_qp)
		return;

	for (i = 0; i < apc->num_queues; i++) {
		if (!apc->tx_qp[i])
			continue;

		debugfs_remove_recursive(apc->tx_qp[i]->mana_tx_debugfs);
		apc->tx_qp[i]->mana_tx_debugfs = NULL;

		napi = &apc->tx_qp[i]->tx_cq.napi;
		if (apc->tx_qp[i]->txq.napi_initialized) {
			napi_synchronize(napi);
			napi_disable_locked(napi);
			cancel_work_sync(&apc->tx_qp[i]->tx_cq.dim.work);
		}

		/* Forget the SKBs freed without being completed after a drain
		 * timeout, now that NAPI can't complete any. Doing it here also
		 * covers the queues that a lower channel count won't recreate,
		 * which could otherwise stay stopped.
		 */
		netdev_tx_reset_queue(apc->tx_qp[i]->txq.net_txq);

		if (apc->tx_qp[i]->tx_object != INVALID_MANA_HANDLE)
			mana_destroy_wq_obj(apc, GDMA_SQ, apc->tx_qp[i]->tx_object);

		if (apc->tx_qp[i]->txq.napi_initialized) {
			/* Detach the CQ only after the WQ object is destroyed,
			 * so a completion EQE that arrives before then still
			 * finds the CQ in cq_table[] rather than hitting the
			 * WARN in mana_gd_process_eqe(). One grace period then
			 * covers both mana_gd_intr() and NAPI users.
			 */
			mana_gd_detach_cq(gc, apc->tx_qp[i]->tx_cq.gdma_cq);
			netif_napi_del_locked(napi);
			apc->tx_qp[i]->txq.napi_initialized = false;
		}

		mana_deinit_cq(apc, &apc->tx_qp[i]->tx_cq);

		mana_deinit_txq(apc, &apc->tx_qp[i]->txq);

		kvfree(apc->tx_qp[i]);
	}

	kfree(apc->tx_qp);
	apc->tx_qp = NULL;
}

static void mana_create_txq_debugfs(struct mana_port_context *apc, int idx)
{
	struct mana_tx_qp *tx_qp = apc->tx_qp[idx];
	char qnum[32];

	sprintf(qnum, "TX-%d", idx);
	tx_qp->mana_tx_debugfs = debugfs_create_dir(qnum, apc->mana_port_debugfs);
	debugfs_create_u32("sq_head", 0400, tx_qp->mana_tx_debugfs,
			   &tx_qp->txq.gdma_sq->head);
	debugfs_create_u32("sq_tail", 0400, tx_qp->mana_tx_debugfs,
			   &tx_qp->txq.gdma_sq->tail);
	debugfs_create_u32("sq_pend_skb_qlen", 0400, tx_qp->mana_tx_debugfs,
			   &tx_qp->txq.pending_skbs.qlen);
	debugfs_create_u32("cq_head", 0400, tx_qp->mana_tx_debugfs,
			   &tx_qp->tx_cq.gdma_cq->head);
	debugfs_create_u32("cq_tail", 0400, tx_qp->mana_tx_debugfs,
			   &tx_qp->tx_cq.gdma_cq->tail);
	debugfs_create_u32("cq_budget", 0400, tx_qp->mana_tx_debugfs,
			   &tx_qp->tx_cq.budget);
	debugfs_create_file("txq_dump", 0400, tx_qp->mana_tx_debugfs,
			    tx_qp->txq.gdma_sq, &mana_dbg_q_fops);
	debugfs_create_file("cq_dump", 0400, tx_qp->mana_tx_debugfs,
			    tx_qp->tx_cq.gdma_cq, &mana_dbg_q_fops);
}

static int mana_create_txq(struct mana_port_context *apc,
			   struct net_device *net)
{
	struct mana_context *ac = apc->ac;
	struct gdma_dev *gd = ac->gdma_dev;
	struct mana_obj_spec wq_spec;
	struct mana_obj_spec cq_spec;
	struct gdma_queue_spec spec;
	struct gdma_context *gc;
	struct mana_txq *txq;
	struct mana_cq *cq;
	u32 txq_size;
	u32 cq_size;
	int err;
	int i;

	apc->tx_qp = kzalloc_objs(struct mana_tx_qp *, apc->num_queues);
	if (!apc->tx_qp)
		return -ENOMEM;

	/*  The minimum size of the WQE is 32 bytes, hence
	 *  apc->tx_queue_size represents the maximum number of WQEs
	 *  the SQ can store. This value is then used to size other queues
	 *  to prevent overflow.
	 *  Also note that the txq_size is always going to be MANA_PAGE_ALIGNED,
	 *  as min val of apc->tx_queue_size is 128 and that would make
	 *  txq_size 128*32 = 4096 and the other higher values of apc->tx_queue_size
	 *  are always power of two
	 */
	txq_size = apc->tx_queue_size * 32;

	cq_size = apc->tx_queue_size * COMP_ENTRY_SIZE;

	gc = gd->gdma_context;

	for (i = 0; i < apc->num_queues; i++) {
		apc->tx_qp[i] = kvzalloc_obj(*apc->tx_qp[i]);
		if (!apc->tx_qp[i]) {
			err = -ENOMEM;
			goto out;
		}

		apc->tx_qp[i]->tx_object = INVALID_MANA_HANDLE;

		/* Create SQ */
		txq = &apc->tx_qp[i]->txq;

		u64_stats_init(&txq->stats.syncp);
		txq->ndev = net;
		txq->net_txq = netdev_get_tx_queue(net, i);
		txq->vp_offset = apc->tx_vp_offset;
		txq->napi_initialized = false;
		skb_queue_head_init(&txq->pending_skbs);

		memset(&spec, 0, sizeof(spec));
		spec.type = GDMA_SQ;
		spec.monitor_avl_buf = true;
		spec.queue_size = txq_size;
		err = mana_gd_create_mana_wq_cq(gd, &spec, &txq->gdma_sq);
		if (err)
			goto out;

		/* Create SQ's CQ */
		cq = &apc->tx_qp[i]->tx_cq;
		cq->type = MANA_CQ_TYPE_TX;

		cq->txq = txq;

		memset(&spec, 0, sizeof(spec));
		spec.type = GDMA_CQ;
		spec.monitor_avl_buf = false;
		spec.queue_size = cq_size;
		spec.cq.callback = mana_schedule_napi;
		spec.cq.parent_eq = apc->eqs[i].eq;
		spec.cq.context = cq;
		err = mana_gd_create_mana_wq_cq(gd, &spec, &cq->gdma_cq);
		if (err)
			goto out;

		memset(&wq_spec, 0, sizeof(wq_spec));
		memset(&cq_spec, 0, sizeof(cq_spec));

		wq_spec.gdma_region = txq->gdma_sq->mem_info.dma_region_handle;
		wq_spec.queue_size = txq->gdma_sq->queue_size;

		cq_spec.gdma_region = cq->gdma_cq->mem_info.dma_region_handle;
		cq_spec.queue_size = cq->gdma_cq->queue_size;
		cq_spec.modr_ctx_id = 0;
		cq_spec.attached_eq = cq->gdma_cq->cq.parent->id;

		/* Request CQ moderation only if HW supports it.
		 * DIM setting can be changed at runtime.
		 */
		if (gc->pf_cap_flags1 &
		    GDMA_PF_CAP_FLAG_1_DYN_INTERRUPT_MODERATION) {
			cq_spec.req_cq_moderation = true;
			cq_spec.cq_moderation_usec = apc->intr_modr_tx_usec;
			cq_spec.cq_moderation_comp = apc->intr_modr_tx_comp;
		}

		err = mana_create_wq_obj(apc, apc->port_handle, GDMA_SQ,
					 &wq_spec, &cq_spec,
					 &apc->tx_qp[i]->tx_object);

		if (err)
			goto out;

		txq->gdma_sq->id = wq_spec.queue_index;
		cq->gdma_cq->id = cq_spec.queue_index;

		txq->gdma_sq->mem_info.dma_region_handle =
			GDMA_INVALID_DMA_REGION;
		cq->gdma_cq->mem_info.dma_region_handle =
			GDMA_INVALID_DMA_REGION;

		txq->gdma_txq_id = txq->gdma_sq->id;

		cq->gdma_id = cq->gdma_cq->id;

		if (WARN_ON(cq->gdma_id >= gc->max_num_cqs)) {
			err = -EINVAL;
			goto out;
		}

		gc->cq_table[cq->gdma_id] = cq->gdma_cq;

		mana_create_txq_debugfs(apc, i);

		set_bit(NAPI_STATE_NO_BUSY_POLL, &cq->napi.state);
		netif_napi_add_locked(net, &cq->napi, mana_poll);

		/* Initialize the DIM work before enabling NAPI, so that a poll
		 * cannot reach net_dim() with an uninitialized cq->dim.work.
		 */
		INIT_WORK(&cq->dim.work, mana_tx_dim_work);
		cq->dim.mode = DIM_CQ_PERIOD_MODE_START_FROM_EQE;

		napi_enable_locked(&cq->napi);
		txq->napi_initialized = true;

		mana_gd_ring_cq(cq->gdma_cq, SET_ARM_BIT);
	}

	return 0;
out:
	netdev_err(net, "Failed to create %d TX queues, %d\n",
		   apc->num_queues, err);
	mana_destroy_txq(apc);
	return err;
}

static void mana_destroy_rxq(struct mana_port_context *apc,
			     struct mana_rxq *rxq, bool napi_initialized)

{
	struct gdma_context *gc = apc->ac->gdma_dev->gdma_context;
	struct mana_recv_buf_oob *rx_oob;
	struct device *dev = gc->dev;
	struct napi_struct *napi;
	struct page *page;
	int i;

	if (!rxq)
		return;

	debugfs_remove_recursive(rxq->mana_rx_debugfs);
	rxq->mana_rx_debugfs = NULL;

	napi = &rxq->rx_cq.napi;

	if (napi_initialized) {
		napi_synchronize(napi);

		napi_disable_locked(napi);
		cancel_work_sync(&rxq->rx_cq.dim.work);
	}

	if (xdp_rxq_info_is_reg(&rxq->xdp_rxq))
		xdp_rxq_info_unreg(&rxq->xdp_rxq);

	if (xdp_rxq_info_is_reg(&rxq->xdp_rxq_shared))
		xdp_rxq_info_unreg(&rxq->xdp_rxq_shared);

	if (rxq->rxobj != INVALID_MANA_HANDLE)
		mana_destroy_wq_obj(apc, GDMA_RQ, rxq->rxobj);

	if (napi_initialized) {
		/* See the comment in mana_destroy_txq() */
		mana_gd_detach_cq(gc, rxq->rx_cq.gdma_cq);
		netif_napi_del_locked(napi);
	}

	mana_deinit_cq(apc, &rxq->rx_cq);

	if (rxq->xdp_save_va)
		put_page(virt_to_head_page(rxq->xdp_save_va));

	for (i = 0; i < rxq->num_rx_buf; i++) {
		rx_oob = &rxq->rx_oobs[i];

		if (!rx_oob->buf_va)
			continue;

		page = virt_to_head_page(rx_oob->buf_va);

		if (rxq->frag_count == 1 || !rx_oob->from_pool) {
			dma_unmap_single(dev, rx_oob->sgl[0].address,
					 rx_oob->sgl[0].size, DMA_FROM_DEVICE);
			mana_put_rx_page(rxq, page, rx_oob->from_pool);
		} else {
			page_pool_free_va(rxq->page_pool, rx_oob->buf_va, true);
		}

		rx_oob->buf_va = NULL;
	}

	page_pool_destroy(rxq->page_pool);

	if (rxq->gdma_rq)
		mana_gd_destroy_queue(gc, rxq->gdma_rq);

	kvfree(rxq);
}

static int mana_fill_rx_oob(struct mana_recv_buf_oob *rx_oob, u32 mem_key,
			    struct mana_rxq *rxq, struct device *dev)
{
	struct mana_port_context *mpc = netdev_priv(rxq->ndev);
	struct page *pp_page = NULL;
	u32 dma_sync_offset = 0;
	bool from_pool = false;
	dma_addr_t da;
	void *va;

	if (mpc->rxbufs_pre)
		va = mana_get_rxbuf_pre(rxq, &da);
	else
		va = mana_get_rxfrag(rxq, dev, &da, &from_pool, &pp_page,
				     &dma_sync_offset);

	if (!va)
		return -ENOMEM;

	rx_oob->buf_va = va;
	rx_oob->from_pool = from_pool;
	rx_oob->pp_page = pp_page;
	rx_oob->dma_sync_offset = dma_sync_offset;

	rx_oob->sgl[0].address = da;
	rx_oob->sgl[0].size = rxq->datasize;
	rx_oob->sgl[0].mem_key = mem_key;

	return 0;
}

#define MANA_WQE_HEADER_SIZE 16
#define MANA_WQE_SGE_SIZE 16

static int mana_alloc_rx_wqe(struct mana_port_context *apc,
			     struct mana_rxq *rxq, u32 *rxq_size, u32 *cq_size)
{
	struct gdma_context *gc = apc->ac->gdma_dev->gdma_context;
	struct mana_recv_buf_oob *rx_oob;
	struct device *dev = gc->dev;
	u32 buf_idx;
	int ret;

	WARN_ON(rxq->datasize == 0);

	*rxq_size = 0;
	*cq_size = 0;

	for (buf_idx = 0; buf_idx < rxq->num_rx_buf; buf_idx++) {
		rx_oob = &rxq->rx_oobs[buf_idx];
		memset(rx_oob, 0, sizeof(*rx_oob));

		rx_oob->num_sge = 1;

		ret = mana_fill_rx_oob(rx_oob, apc->ac->gdma_dev->gpa_mkey, rxq,
				       dev);
		if (ret)
			return ret;

		rx_oob->wqe_req.sgl = rx_oob->sgl;
		rx_oob->wqe_req.num_sge = rx_oob->num_sge;
		rx_oob->wqe_req.inline_oob_size = 0;
		rx_oob->wqe_req.inline_oob_data = NULL;
		rx_oob->wqe_req.flags = 0;
		rx_oob->wqe_req.client_data_unit = 0;

		*rxq_size += ALIGN(MANA_WQE_HEADER_SIZE +
				   MANA_WQE_SGE_SIZE * rx_oob->num_sge, 32);
		*cq_size += COMP_ENTRY_SIZE;
	}

	/* Reserve an extra slot for Fence completion
	 * event (CQE_RX_OBJECT_FENCE) in case RX CQ is full.
	 */
	*cq_size += COMP_ENTRY_SIZE;
	return 0;
}

static int mana_push_wqe(struct mana_rxq *rxq)
{
	struct mana_recv_buf_oob *rx_oob;
	u32 buf_idx;
	int err;

	for (buf_idx = 0; buf_idx < rxq->num_rx_buf; buf_idx++) {
		rx_oob = &rxq->rx_oobs[buf_idx];

		err = mana_gd_post_and_ring(rxq->gdma_rq, &rx_oob->wqe_req,
					    &rx_oob->wqe_inf);
		if (err)
			return -ENOSPC;
	}

	return 0;
}

static int mana_create_page_pool(struct mana_rxq *rxq, struct gdma_context *gc)
{
	struct mana_port_context *mpc = netdev_priv(rxq->ndev);
	struct page_pool_params pprm = {};
	int ret;

	pprm.pool_size = mpc->rx_queue_size / rxq->frag_count + 1;
	pprm.nid = gc->numa_node;
	pprm.napi = &rxq->rx_cq.napi;
	pprm.netdev = rxq->ndev;
	pprm.order = get_order(rxq->alloc_size);
	pprm.queue_idx = rxq->rxq_idx;
	pprm.dev = gc->dev;

	/* Let the page pool do the dma map when page sharing with multiple
	 * fragments enabled for rx buffers.
	 */
	if (rxq->frag_count > 1) {
		pprm.flags =  PP_FLAG_DMA_MAP | PP_FLAG_DMA_SYNC_DEV;
		pprm.max_len = PAGE_SIZE;
		pprm.dma_dir = DMA_FROM_DEVICE;
	}

	rxq->page_pool = page_pool_create(&pprm);

	if (IS_ERR(rxq->page_pool)) {
		ret = PTR_ERR(rxq->page_pool);
		rxq->page_pool = NULL;
		return ret;
	}

	return 0;
}

static struct mana_rxq *mana_create_rxq(struct mana_port_context *apc,
					u32 rxq_idx, struct mana_eq *eq,
					struct net_device *ndev)
{
	struct gdma_dev *gd = apc->ac->gdma_dev;
	struct mana_obj_spec wq_spec;
	struct mana_obj_spec cq_spec;
	struct gdma_queue_spec spec;
	struct mana_cq *cq = NULL;
	struct gdma_context *gc;
	u32 cq_size, rq_size;
	struct mana_rxq *rxq;
	int err;

	gc = gd->gdma_context;

	rxq = kvzalloc_flex(*rxq, rx_oobs, apc->rx_queue_size);
	if (!rxq)
		return ERR_PTR(-ENOMEM);

	rxq->ndev = ndev;
	rxq->num_rx_buf = apc->rx_queue_size;
	rxq->rxq_idx = rxq_idx;
	rxq->rxobj = INVALID_MANA_HANDLE;

	mana_get_rxbuf_cfg(apc, ndev->mtu, &rxq->datasize, &rxq->alloc_size,
			   &rxq->headroom, &rxq->frag_count);
	/* Create page pool for RX queue */
	err = mana_create_page_pool(rxq, gc);
	if (err) {
		netdev_err(ndev, "Create page pool err:%d\n", err);
		goto out;
	}

	err = mana_alloc_rx_wqe(apc, rxq, &rq_size, &cq_size);
	if (err)
		goto out;

	rq_size = MANA_PAGE_ALIGN(rq_size);
	cq_size = MANA_PAGE_ALIGN(roundup_pow_of_two(cq_size));

	/* Create RQ */
	memset(&spec, 0, sizeof(spec));
	spec.type = GDMA_RQ;
	spec.monitor_avl_buf = true;
	spec.queue_size = rq_size;
	err = mana_gd_create_mana_wq_cq(gd, &spec, &rxq->gdma_rq);
	if (err)
		goto out;

	/* Create RQ's CQ */
	cq = &rxq->rx_cq;
	cq->type = MANA_CQ_TYPE_RX;
	cq->rxq = rxq;

	memset(&spec, 0, sizeof(spec));
	spec.type = GDMA_CQ;
	spec.monitor_avl_buf = false;
	spec.queue_size = cq_size;
	spec.cq.callback = mana_schedule_napi;
	spec.cq.parent_eq = eq->eq;
	spec.cq.context = cq;
	err = mana_gd_create_mana_wq_cq(gd, &spec, &cq->gdma_cq);
	if (err)
		goto out;

	memset(&wq_spec, 0, sizeof(wq_spec));
	memset(&cq_spec, 0, sizeof(cq_spec));
	wq_spec.gdma_region = rxq->gdma_rq->mem_info.dma_region_handle;
	wq_spec.queue_size = rxq->gdma_rq->queue_size;

	cq_spec.gdma_region = cq->gdma_cq->mem_info.dma_region_handle;
	cq_spec.queue_size = cq->gdma_cq->queue_size;
	cq_spec.modr_ctx_id = 0;
	cq_spec.attached_eq = cq->gdma_cq->cq.parent->id;

	/* Request CQ moderation only if HW supports it.
	 * DIM setting can be changed at runtime.
	 */
	if (gc->pf_cap_flags1 & GDMA_PF_CAP_FLAG_1_DYN_INTERRUPT_MODERATION) {
		cq_spec.req_cq_moderation = true;
		cq_spec.cq_moderation_usec = apc->intr_modr_rx_usec;
		cq_spec.cq_moderation_comp = apc->intr_modr_rx_comp;
	}

	err = mana_create_wq_obj(apc, apc->port_handle, GDMA_RQ,
				 &wq_spec, &cq_spec, &rxq->rxobj);
	if (err)
		goto out;

	rxq->gdma_rq->id = wq_spec.queue_index;
	cq->gdma_cq->id = cq_spec.queue_index;

	rxq->gdma_rq->mem_info.dma_region_handle = GDMA_INVALID_DMA_REGION;
	cq->gdma_cq->mem_info.dma_region_handle = GDMA_INVALID_DMA_REGION;

	rxq->gdma_id = rxq->gdma_rq->id;
	cq->gdma_id = cq->gdma_cq->id;

	err = mana_push_wqe(rxq);
	if (err)
		goto out;

	if (WARN_ON(cq->gdma_id >= gc->max_num_cqs)) {
		err = -EINVAL;
		goto out;
	}

	gc->cq_table[cq->gdma_id] = cq->gdma_cq;

	netif_napi_add_weight_locked(ndev, &cq->napi, mana_poll, 1);

	WARN_ON(xdp_rxq_info_reg(&rxq->xdp_rxq, ndev, rxq_idx,
				 cq->napi.napi_id));
	WARN_ON(xdp_rxq_info_reg_mem_model(&rxq->xdp_rxq, MEM_TYPE_PAGE_POOL,
					   rxq->page_pool));

	/* The pre-allocated buffers (mana_pre_alloc_rxbufs) are plain pages */
	WARN_ON(xdp_rxq_info_reg(&rxq->xdp_rxq_shared, ndev, rxq_idx,
				 cq->napi.napi_id));
	WARN_ON(xdp_rxq_info_reg_mem_model(&rxq->xdp_rxq_shared,
					   MEM_TYPE_PAGE_SHARED, NULL));

	/* Initialize the DIM work before enabling NAPI, so that a poll
	 * cannot reach net_dim() with an uninitialized cq->dim.work.
	 */
	INIT_WORK(&cq->dim.work, mana_rx_dim_work);
	cq->dim.mode = DIM_CQ_PERIOD_MODE_START_FROM_EQE;

	napi_enable_locked(&cq->napi);

	mana_gd_ring_cq(cq->gdma_cq, SET_ARM_BIT);
out:
	if (!err)
		return rxq;

	netdev_err(ndev, "Failed to create RXQ: err = %d\n", err);

	mana_destroy_rxq(apc, rxq, false);

	return ERR_PTR(err);
}

static void mana_create_rxq_debugfs(struct mana_port_context *apc, int idx)
{
	struct mana_rxq *rxq;
	char qnum[32];

	rxq = apc->rxqs[idx];

	sprintf(qnum, "RX-%d", idx);
	rxq->mana_rx_debugfs = debugfs_create_dir(qnum, apc->mana_port_debugfs);
	debugfs_create_u32("rq_head", 0400, rxq->mana_rx_debugfs, &rxq->gdma_rq->head);
	debugfs_create_u32("rq_tail", 0400, rxq->mana_rx_debugfs, &rxq->gdma_rq->tail);
	debugfs_create_u32("rq_nbuf", 0400, rxq->mana_rx_debugfs, &rxq->num_rx_buf);
	debugfs_create_u32("cq_head", 0400, rxq->mana_rx_debugfs,
			   &rxq->rx_cq.gdma_cq->head);
	debugfs_create_u32("cq_tail", 0400, rxq->mana_rx_debugfs,
			   &rxq->rx_cq.gdma_cq->tail);
	debugfs_create_u32("cq_budget", 0400, rxq->mana_rx_debugfs, &rxq->rx_cq.budget);
	debugfs_create_file("rxq_dump", 0400, rxq->mana_rx_debugfs, rxq->gdma_rq, &mana_dbg_q_fops);
	debugfs_create_file("cq_dump", 0400, rxq->mana_rx_debugfs, rxq->rx_cq.gdma_cq,
			    &mana_dbg_q_fops);
}

static int mana_add_rx_queues(struct mana_port_context *apc,
			      struct net_device *ndev)
{
	struct mana_rxq *rxq;
	int err = 0;
	int i;

	for (i = 0; i < apc->num_queues; i++) {
		rxq = mana_create_rxq(apc, i, &apc->eqs[i], ndev);
		if (IS_ERR(rxq)) {
			err = PTR_ERR(rxq);
			netdev_err(ndev, "Failed to create rxq %d : %d\n", i, err);
			goto out;
		}

		u64_stats_init(&rxq->stats.syncp);

		apc->rxqs[i] = rxq;

		mana_create_rxq_debugfs(apc, i);
	}

	apc->default_rxobj = apc->rxqs[0]->rxobj;
out:
	return err;
}

static void mana_destroy_rxqs(struct mana_port_context *apc)
{
	struct mana_rxq *rxq;
	u32 rxq_idx;

	if (apc->rxqs) {

		for (rxq_idx = 0; rxq_idx < apc->num_queues; rxq_idx++) {
			rxq = apc->rxqs[rxq_idx];
			if (!rxq)
				continue;

			mana_destroy_rxq(apc, rxq, true);
			apc->rxqs[rxq_idx] = NULL;
		}
	}
}

static void mana_destroy_vport(struct mana_port_context *apc)
{
	struct gdma_dev *gd = apc->ac->gdma_dev;

	mana_uncfg_vport(apc);

	if (gd->gdma_context->is_pf && !apc->ac->bm_hostmode)
		mana_pf_deregister_hw_vport(apc);
}

static int mana_create_vport(struct mana_port_context *apc,
			     struct net_device *net)
{
	struct gdma_dev *gd = apc->ac->gdma_dev;
	int err;

	apc->default_rxobj = INVALID_MANA_HANDLE;

	if (gd->gdma_context->is_pf && !apc->ac->bm_hostmode) {
		err = mana_pf_register_hw_vport(apc);
		if (err)
			return err;
	}

	err = mana_cfg_vport(apc, gd->pdid, gd->doorbell, false);
	if (err) {
		if (gd->gdma_context->is_pf && !apc->ac->bm_hostmode)
			mana_pf_deregister_hw_vport(apc);
		return err;
	}

	return 0;
}

static int mana_rss_table_alloc(struct mana_port_context *apc)
{
	if (!apc->indir_table_sz) {
		netdev_err(apc->ndev,
			   "Indirection table size not set for vPort %d\n",
			   apc->port_idx);
		return -EINVAL;
	}

	apc->indir_table = kzalloc_objs(u32, apc->indir_table_sz);
	if (!apc->indir_table)
		return -ENOMEM;

	apc->rxobj_table = kzalloc_objs(mana_handle_t, apc->indir_table_sz);
	if (!apc->rxobj_table) {
		kfree(apc->indir_table);
		return -ENOMEM;
	}

	return 0;
}

static void mana_rss_table_init(struct mana_port_context *apc)
{
	int i;

	for (i = 0; i < apc->indir_table_sz; i++)
		apc->indir_table[i] =
			ethtool_rxfh_indir_default(i, apc->num_queues);
}

int mana_disable_vport_rx(struct mana_port_context *apc)
{
	return mana_cfg_vport_steering(apc, TRI_STATE_FALSE, false, false,
				       false);
}
EXPORT_SYMBOL_NS(mana_disable_vport_rx, "NET_MANA");

int mana_config_rss(struct mana_port_context *apc, enum TRI_STATE rx,
		    bool update_hash, bool update_tab)
{
	u32 queue_idx;
	int err;
	int i;

	if (update_tab) {
		for (i = 0; i < apc->indir_table_sz; i++) {
			queue_idx = apc->indir_table[i];
			apc->rxobj_table[i] = apc->rxqs[queue_idx]->rxobj;
		}
	}

	err = mana_cfg_vport_steering(apc, rx, true, update_hash, update_tab);
	if (err)
		return err;

	mana_fence_rqs(apc);

	return 0;
}

int mana_query_gf_stats(struct mana_context *ac)
{
	struct gdma_context *gc = ac->gdma_dev->gdma_context;
	struct mana_query_gf_stat_resp resp = {};
	struct mana_query_gf_stat_req req = {};
	struct device *dev = gc->dev;
	int err;

	mana_gd_init_req_hdr(&req.hdr, MANA_QUERY_GF_STAT,
			     sizeof(req), sizeof(resp));
	req.hdr.resp.msg_version = GDMA_MESSAGE_V2;
	req.req_stats = STATISTICS_FLAGS_RX_DISCARDS_NO_WQE |
			STATISTICS_FLAGS_RX_ERRORS_VPORT_DISABLED |
			STATISTICS_FLAGS_HC_RX_BYTES |
			STATISTICS_FLAGS_HC_RX_UCAST_PACKETS |
			STATISTICS_FLAGS_HC_RX_UCAST_BYTES |
			STATISTICS_FLAGS_HC_RX_MCAST_PACKETS |
			STATISTICS_FLAGS_HC_RX_MCAST_BYTES |
			STATISTICS_FLAGS_HC_RX_BCAST_PACKETS |
			STATISTICS_FLAGS_HC_RX_BCAST_BYTES |
			STATISTICS_FLAGS_TX_ERRORS_GF_DISABLED |
			STATISTICS_FLAGS_TX_ERRORS_VPORT_DISABLED |
			STATISTICS_FLAGS_TX_ERRORS_INVAL_VPORT_OFFSET_PACKETS |
			STATISTICS_FLAGS_TX_ERRORS_VLAN_ENFORCEMENT |
			STATISTICS_FLAGS_TX_ERRORS_ETH_TYPE_ENFORCEMENT |
			STATISTICS_FLAGS_TX_ERRORS_SA_ENFORCEMENT |
			STATISTICS_FLAGS_TX_ERRORS_SQPDID_ENFORCEMENT |
			STATISTICS_FLAGS_TX_ERRORS_CQPDID_ENFORCEMENT |
			STATISTICS_FLAGS_TX_ERRORS_MTU_VIOLATION |
			STATISTICS_FLAGS_TX_ERRORS_INVALID_OOB |
			STATISTICS_FLAGS_HC_TX_BYTES |
			STATISTICS_FLAGS_HC_TX_UCAST_PACKETS |
			STATISTICS_FLAGS_HC_TX_UCAST_BYTES |
			STATISTICS_FLAGS_HC_TX_MCAST_PACKETS |
			STATISTICS_FLAGS_HC_TX_MCAST_BYTES |
			STATISTICS_FLAGS_HC_TX_BCAST_PACKETS |
			STATISTICS_FLAGS_HC_TX_BCAST_BYTES |
			STATISTICS_FLAGS_TX_ERRORS_GDMA_ERROR;

	err = mana_send_request(ac, &req, sizeof(req), &resp,
				sizeof(resp));
	if (err) {
		dev_err(dev, "Failed to query GF stats: %d\n", err);
		return err;
	}
	err = mana_verify_resp_hdr(&resp.hdr, MANA_QUERY_GF_STAT,
				   sizeof(resp));
	if (err || resp.hdr.status) {
		dev_err(dev, "Failed to query GF stats: %d, 0x%x\n", err,
			resp.hdr.status);
		return err;
	}

	ac->hc_stats.hc_rx_discards_no_wqe = resp.rx_discards_nowqe;
	ac->hc_stats.hc_rx_err_vport_disabled = resp.rx_err_vport_disabled;
	ac->hc_stats.hc_rx_bytes = resp.hc_rx_bytes;
	ac->hc_stats.hc_rx_ucast_pkts = resp.hc_rx_ucast_pkts;
	ac->hc_stats.hc_rx_ucast_bytes = resp.hc_rx_ucast_bytes;
	ac->hc_stats.hc_rx_bcast_pkts = resp.hc_rx_bcast_pkts;
	ac->hc_stats.hc_rx_bcast_bytes = resp.hc_rx_bcast_bytes;
	ac->hc_stats.hc_rx_mcast_pkts = resp.hc_rx_mcast_pkts;
	ac->hc_stats.hc_rx_mcast_bytes = resp.hc_rx_mcast_bytes;
	ac->hc_stats.hc_tx_err_gf_disabled = resp.tx_err_gf_disabled;
	ac->hc_stats.hc_tx_err_vport_disabled = resp.tx_err_vport_disabled;
	ac->hc_stats.hc_tx_err_inval_vportoffset_pkt =
					     resp.tx_err_inval_vport_offset_pkt;
	ac->hc_stats.hc_tx_err_vlan_enforcement =
					     resp.tx_err_vlan_enforcement;
	ac->hc_stats.hc_tx_err_eth_type_enforcement =
					     resp.tx_err_ethtype_enforcement;
	ac->hc_stats.hc_tx_err_sa_enforcement = resp.tx_err_SA_enforcement;
	ac->hc_stats.hc_tx_err_sqpdid_enforcement =
					     resp.tx_err_SQPDID_enforcement;
	ac->hc_stats.hc_tx_err_cqpdid_enforcement =
					     resp.tx_err_CQPDID_enforcement;
	ac->hc_stats.hc_tx_err_mtu_violation = resp.tx_err_mtu_violation;
	ac->hc_stats.hc_tx_err_inval_oob = resp.tx_err_inval_oob;
	ac->hc_stats.hc_tx_bytes = resp.hc_tx_bytes;
	ac->hc_stats.hc_tx_ucast_pkts = resp.hc_tx_ucast_pkts;
	ac->hc_stats.hc_tx_ucast_bytes = resp.hc_tx_ucast_bytes;
	ac->hc_stats.hc_tx_bcast_pkts = resp.hc_tx_bcast_pkts;
	ac->hc_stats.hc_tx_bcast_bytes = resp.hc_tx_bcast_bytes;
	ac->hc_stats.hc_tx_mcast_pkts = resp.hc_tx_mcast_pkts;
	ac->hc_stats.hc_tx_mcast_bytes = resp.hc_tx_mcast_bytes;
	ac->hc_stats.hc_tx_err_gdma = resp.tx_err_gdma;

	return 0;
}

void mana_query_phy_stats(struct mana_port_context *apc)
{
	struct mana_query_phy_stat_resp resp = {};
	struct mana_query_phy_stat_req req = {};
	struct net_device *ndev = apc->ndev;
	int err;

	mana_gd_init_req_hdr(&req.hdr, MANA_QUERY_PHY_STAT,
			     sizeof(req), sizeof(resp));
	err = mana_send_request(apc->ac, &req, sizeof(req), &resp,
				sizeof(resp));
	if (err)
		return;

	err = mana_verify_resp_hdr(&resp.hdr, MANA_QUERY_PHY_STAT,
				   sizeof(resp));
	if (err || resp.hdr.status) {
		netdev_err(ndev,
			   "Failed to query PHY stats: %d, resp:0x%x\n",
				err, resp.hdr.status);
		return;
	}

	/* Aggregate drop counters */
	apc->phy_stats.rx_pkt_drop_phy = resp.rx_pkt_drop_phy;
	apc->phy_stats.tx_pkt_drop_phy = resp.tx_pkt_drop_phy;

	/* Per TC traffic Counters */
	apc->phy_stats.rx_pkt_tc0_phy = resp.rx_pkt_tc0_phy;
	apc->phy_stats.tx_pkt_tc0_phy = resp.tx_pkt_tc0_phy;
	apc->phy_stats.rx_pkt_tc1_phy = resp.rx_pkt_tc1_phy;
	apc->phy_stats.tx_pkt_tc1_phy = resp.tx_pkt_tc1_phy;
	apc->phy_stats.rx_pkt_tc2_phy = resp.rx_pkt_tc2_phy;
	apc->phy_stats.tx_pkt_tc2_phy = resp.tx_pkt_tc2_phy;
	apc->phy_stats.rx_pkt_tc3_phy = resp.rx_pkt_tc3_phy;
	apc->phy_stats.tx_pkt_tc3_phy = resp.tx_pkt_tc3_phy;
	apc->phy_stats.rx_pkt_tc4_phy = resp.rx_pkt_tc4_phy;
	apc->phy_stats.tx_pkt_tc4_phy = resp.tx_pkt_tc4_phy;
	apc->phy_stats.rx_pkt_tc5_phy = resp.rx_pkt_tc5_phy;
	apc->phy_stats.tx_pkt_tc5_phy = resp.tx_pkt_tc5_phy;
	apc->phy_stats.rx_pkt_tc6_phy = resp.rx_pkt_tc6_phy;
	apc->phy_stats.tx_pkt_tc6_phy = resp.tx_pkt_tc6_phy;
	apc->phy_stats.rx_pkt_tc7_phy = resp.rx_pkt_tc7_phy;
	apc->phy_stats.tx_pkt_tc7_phy = resp.tx_pkt_tc7_phy;

	/* Per TC byte Counters */
	apc->phy_stats.rx_byte_tc0_phy = resp.rx_byte_tc0_phy;
	apc->phy_stats.tx_byte_tc0_phy = resp.tx_byte_tc0_phy;
	apc->phy_stats.rx_byte_tc1_phy = resp.rx_byte_tc1_phy;
	apc->phy_stats.tx_byte_tc1_phy = resp.tx_byte_tc1_phy;
	apc->phy_stats.rx_byte_tc2_phy = resp.rx_byte_tc2_phy;
	apc->phy_stats.tx_byte_tc2_phy = resp.tx_byte_tc2_phy;
	apc->phy_stats.rx_byte_tc3_phy = resp.rx_byte_tc3_phy;
	apc->phy_stats.tx_byte_tc3_phy = resp.tx_byte_tc3_phy;
	apc->phy_stats.rx_byte_tc4_phy = resp.rx_byte_tc4_phy;
	apc->phy_stats.tx_byte_tc4_phy = resp.tx_byte_tc4_phy;
	apc->phy_stats.rx_byte_tc5_phy = resp.rx_byte_tc5_phy;
	apc->phy_stats.tx_byte_tc5_phy = resp.tx_byte_tc5_phy;
	apc->phy_stats.rx_byte_tc6_phy = resp.rx_byte_tc6_phy;
	apc->phy_stats.tx_byte_tc6_phy = resp.tx_byte_tc6_phy;
	apc->phy_stats.rx_byte_tc7_phy = resp.rx_byte_tc7_phy;
	apc->phy_stats.tx_byte_tc7_phy = resp.tx_byte_tc7_phy;

	/* Per TC pause Counters */
	apc->phy_stats.rx_pause_tc0_phy = resp.rx_pause_tc0_phy;
	apc->phy_stats.tx_pause_tc0_phy = resp.tx_pause_tc0_phy;
	apc->phy_stats.rx_pause_tc1_phy = resp.rx_pause_tc1_phy;
	apc->phy_stats.tx_pause_tc1_phy = resp.tx_pause_tc1_phy;
	apc->phy_stats.rx_pause_tc2_phy = resp.rx_pause_tc2_phy;
	apc->phy_stats.tx_pause_tc2_phy = resp.tx_pause_tc2_phy;
	apc->phy_stats.rx_pause_tc3_phy = resp.rx_pause_tc3_phy;
	apc->phy_stats.tx_pause_tc3_phy = resp.tx_pause_tc3_phy;
	apc->phy_stats.rx_pause_tc4_phy = resp.rx_pause_tc4_phy;
	apc->phy_stats.tx_pause_tc4_phy = resp.tx_pause_tc4_phy;
	apc->phy_stats.rx_pause_tc5_phy = resp.rx_pause_tc5_phy;
	apc->phy_stats.tx_pause_tc5_phy = resp.tx_pause_tc5_phy;
	apc->phy_stats.rx_pause_tc6_phy = resp.rx_pause_tc6_phy;
	apc->phy_stats.tx_pause_tc6_phy = resp.tx_pause_tc6_phy;
	apc->phy_stats.rx_pause_tc7_phy = resp.rx_pause_tc7_phy;
	apc->phy_stats.tx_pause_tc7_phy = resp.tx_pause_tc7_phy;
}

static int mana_init_port(struct net_device *ndev)
{
	struct mana_port_context *apc = netdev_priv(ndev);
	struct gdma_dev *gd = apc->ac->gdma_dev;
	u32 max_txq, max_rxq, max_queues;
	int port_idx = apc->port_idx;
	struct gdma_context *gc;
	char vport[32];
	int err;

	err = mana_init_port_context(apc);
	if (err)
		return err;

	gc = gd->gdma_context;

	err = mana_query_vport_cfg(apc, port_idx, &max_txq, &max_rxq,
				   &apc->indir_table_sz);
	if (err) {
		netdev_err(ndev, "Failed to query info for vPort %d\n",
			   port_idx);
		goto reset_apc;
	}

	max_queues = min_t(u32, max_txq, max_rxq);
	if (apc->max_queues > max_queues)
		apc->max_queues = max_queues;
	if (apc->max_queues > gc->max_num_queues_vport)
		apc->max_queues = gc->max_num_queues_vport;

	if (apc->num_queues > apc->max_queues)
		apc->num_queues = apc->max_queues;

	eth_hw_addr_set(ndev, apc->mac_addr);
	sprintf(vport, "vport%d", port_idx);
	apc->mana_port_debugfs = debugfs_create_dir(vport, gc->mana_pci_debugfs);

	debugfs_create_u64("port_handle", 0400, apc->mana_port_debugfs,
			   &apc->port_handle);
	debugfs_create_u32("max_sq", 0400, apc->mana_port_debugfs,
			   &apc->vport_max_sq);
	debugfs_create_u32("max_rq", 0400, apc->mana_port_debugfs,
			   &apc->vport_max_rq);
	debugfs_create_u32("indir_table_sz", 0400, apc->mana_port_debugfs,
			   &apc->indir_table_sz);
	debugfs_create_u32("steer_rx", 0400, apc->mana_port_debugfs,
			   &apc->steer_rx);
	debugfs_create_u32("steer_rss", 0400, apc->mana_port_debugfs,
			   &apc->steer_rss);
	debugfs_create_bool("steer_update_tab", 0400, apc->mana_port_debugfs,
			    &apc->steer_update_tab);
	debugfs_create_u32("steer_cqe_coalescing", 0400, apc->mana_port_debugfs,
			   &apc->steer_cqe_coalescing);
	debugfs_create_u32("current_speed", 0400, apc->mana_port_debugfs,
			   &apc->speed);
	debugfs_create_bool("tx_timeout_skip_reset", 0600,
			    apc->mana_port_debugfs,
			    &apc->tx_timeout_skip_reset);
	return 0;

reset_apc:
	mana_cleanup_port_context(apc);
	return err;
}

int mana_alloc_queues(struct net_device *ndev)
{
	struct mana_port_context *apc = netdev_priv(ndev);
	struct gdma_dev *gd = apc->ac->gdma_dev;
	int err;

	err = mana_create_vport(apc, ndev);
	if (err) {
		netdev_err(ndev, "Failed to create vPort %u : %d\n",
			   apc->port_idx, err);
		return err;
	}

	err = mana_create_eq(apc);
	if (err) {
		netdev_err(ndev, "Failed to create EQ on vPort %u: %d\n",
			   apc->port_idx, err);
		goto destroy_vport;
	}

	err = mana_create_txq(apc, ndev);
	if (err) {
		netdev_err(ndev, "Failed to create TXQ on vPort %u: %d\n",
			   apc->port_idx, err);
		goto destroy_eq;
	}

	err = netif_set_real_num_tx_queues(ndev, apc->num_queues);
	if (err) {
		netdev_err(ndev,
			   "netif_set_real_num_tx_queues () failed for ndev with num_queues %u : %d\n",
			   apc->num_queues, err);
		goto destroy_txq;
	}

	err = mana_add_rx_queues(apc, ndev);
	if (err)
		goto destroy_rxq;

	apc->rss_state = apc->num_queues > 1 ? TRI_STATE_TRUE : TRI_STATE_FALSE;

	err = netif_set_real_num_rx_queues(ndev, apc->num_queues);
	if (err) {
		netdev_err(ndev,
			   "netif_set_real_num_rx_queues () failed for ndev with num_queues %u : %d\n",
			   apc->num_queues, err);
		goto destroy_rxq;
	}

	mana_rss_table_init(apc);

	err = mana_config_rss(apc, TRI_STATE_TRUE, true, true);
	if (err) {
		netdev_err(ndev, "Failed to configure RSS table: %d\n", err);
		goto destroy_rxq;
	}

	if (gd->gdma_context->is_pf && !apc->ac->bm_hostmode) {
		err = mana_pf_register_filter(apc);
		if (err)
			goto destroy_rxq;
	}

	mana_chn_setxdp(apc, mana_xdp_get(apc));

	return 0;

destroy_rxq:
	mana_destroy_rxqs(apc);
destroy_txq:
	mana_destroy_txq(apc);
destroy_eq:
	mana_destroy_eq(apc);
destroy_vport:
	mana_destroy_vport(apc);
	return err;
}

int mana_attach(struct net_device *ndev)
{
	struct mana_port_context *apc = netdev_priv(ndev);
	int err;

	ASSERT_RTNL();

	err = mana_init_port(ndev);
	if (err)
		return err;

	if (apc->port_st_save) {
		err = mana_alloc_queues(ndev);
		if (err) {
			mana_cleanup_port_context(apc);
			return err;
		}
	}

	apc->port_is_up = apc->port_st_save;

	/* Ensure port state updated before txq state */
	smp_wmb();

	netif_device_attach(ndev);

	return 0;
}

static int mana_dealloc_queues(struct net_device *ndev)
{
	struct mana_port_context *apc = netdev_priv(ndev);
	unsigned long timeout = jiffies + 120 * HZ;
	struct gdma_dev *gd = apc->ac->gdma_dev;
	struct mana_txq *txq;
	struct sk_buff *skb;
	int i, err;
	u32 tsleep;

	if (apc->port_is_up)
		return -EINVAL;

	if (apc->rxqs)
		mana_chn_setxdp(apc, NULL);

	if (gd->gdma_context->is_pf && !apc->ac->bm_hostmode)
		mana_pf_deregister_filter(apc);

	/* No packet can be transmitted now since apc->port_is_up is false.
	 * There is still a tiny chance that mana_poll_tx_cq() can re-enable
	 * a txq because it may not timely see apc->port_is_up being cleared
	 * to false, but it doesn't matter since mana_start_xmit() drops any
	 * new packets due to apc->port_is_up being false.
	 *
	 * Drain all the in-flight TX packets.
	 * A timeout of 120 seconds for all the queues is used.
	 * This will break the while loop when h/w is not responding.
	 * This value of 120 has been decided here considering max
	 * number of queues.
	 */

	if (apc->tx_qp) {
		for (i = 0; i < apc->num_queues; i++) {
			txq = &apc->tx_qp[i]->txq;
			tsleep = 1000;
			while (atomic_read(&txq->pending_sends) > 0 &&
			       time_before(jiffies, timeout)) {
				usleep_range(tsleep, tsleep + 1000);
				tsleep <<= 1;
			}
			if (atomic_read(&txq->pending_sends)) {
				err = mana_gd_dev_reset(gd->gdma_context);
				if (err) {
					netdev_err(ndev, "device reset failed %d with %d pkts pending in txq %u\n",
						   err,
					    atomic_read(&txq->pending_sends),
					    txq->gdma_txq_id);
				}
				break;
			}
		}

		for (i = 0; i < apc->num_queues; i++) {
			txq = &apc->tx_qp[i]->txq;
			while ((skb = skb_dequeue(&txq->pending_skbs))) {
				mana_unmap_skb(skb, apc);
				dev_kfree_skb_any(skb);
			}
			atomic_set(&txq->pending_sends, 0);
		}
	}

	/* We're 100% sure the queues can no longer be woken up, because
	 * we're sure now mana_poll_tx_cq() can't be running.
	 */

	apc->rss_state = TRI_STATE_FALSE;
	err = mana_disable_vport_rx(apc);
	if (err && mana_en_need_log(apc, err))
		netdev_err(ndev, "Failed to disable vPort: %d\n", err);

	mana_fence_rqs(apc);

	/* Even in err case, still need to cleanup the vPort */
	mana_destroy_rxqs(apc);
	mana_destroy_txq(apc);
	mana_destroy_eq(apc);
	mana_destroy_vport(apc);

	return 0;
}

int mana_detach(struct net_device *ndev, bool from_close)
{
	struct mana_port_context *apc = netdev_priv(ndev);
	int err;

	ASSERT_RTNL();

	/* If already detached (indicates detach succeeded but attach failed
	 * previously). Now skip mana detach and just retry mana_attach.
	 */
	if (!from_close && !netif_device_present(ndev))
		return 0;

	apc->port_st_save = apc->port_is_up;
	apc->port_is_up = false;

	/* Ensure port state updated before txq state */
	smp_wmb();

	netif_tx_disable(ndev);

	if (apc->port_st_save) {
		err = mana_dealloc_queues(ndev);
		if (err) {
			netdev_err(ndev, "%s failed to deallocate queues: %d\n", __func__, err);
			return err;
		}
	}

	if (!from_close) {
		netif_device_detach(ndev);
		mana_cleanup_port_context(apc);
	}

	return 0;
}

/* Match the interrupt moderation settings to the PF capability, which is
 * queried again when the device resumes from a reset or suspend. Must be
 * called before the queues are created.
 */
static void mana_init_intr_modr(struct mana_port_context *apc)
{
	struct gdma_context *gc = apc->ac->gdma_dev->gdma_context;

	if (!(gc->pf_cap_flags1 &
	      GDMA_PF_CAP_FLAG_1_DYN_INTERRUPT_MODERATION)) {
		apc->intr_modr_rx_usec = 0;
		apc->intr_modr_rx_comp = 0;
		apc->intr_modr_tx_usec = 0;
		apc->intr_modr_tx_comp = 0;
		apc->rx_dim_enabled = false;
		apc->tx_dim_enabled = false;
		return;
	}

	/* Keep the current settings, unless they were never initialized
	 * because the port was probed without the capability.
	 */
	if (apc->intr_modr_rx_usec && apc->intr_modr_rx_comp &&
	    apc->intr_modr_tx_usec && apc->intr_modr_tx_comp)
		return;

	apc->intr_modr_rx_usec = MANA_INTR_MODR_USEC_DEF;
	apc->intr_modr_rx_comp = MANA_INTR_MODR_COMP_DEF;
	apc->intr_modr_tx_usec = MANA_INTR_MODR_USEC_DEF;
	apc->intr_modr_tx_comp = MANA_INTR_MODR_COMP_DEF;
	apc->rx_dim_enabled = MANA_ADAPTIVE_RX_DEF;
	apc->tx_dim_enabled = MANA_ADAPTIVE_TX_DEF;
}

static int mana_probe_port(struct mana_context *ac, int port_idx,
			   struct net_device **ndev_storage)
{
	struct gdma_context *gc = ac->gdma_dev->gdma_context;
	struct mana_port_context *apc;
	struct net_device *ndev;
	int err;

	ndev = alloc_etherdev_mq(sizeof(struct mana_port_context),
				 gc->max_num_queues_vport);
	if (!ndev)
		return -ENOMEM;

	*ndev_storage = ndev;

	apc = netdev_priv(ndev);
	apc->ac = ac;
	apc->ndev = ndev;
	apc->max_queues = gc->max_num_queues_vport;
	/* Use MANA_DEF_NUM_QUEUES as default, still honoring the HW limit */
	apc->num_queues = min(gc->max_num_queues_vport, MANA_DEF_NUM_QUEUES);
	apc->tx_queue_size = DEF_TX_BUFFERS_PER_QUEUE;
	apc->rx_queue_size = DEF_RX_BUFFERS_PER_QUEUE;
	apc->port_handle = INVALID_MANA_HANDLE;
	apc->pf_filter_handle = INVALID_MANA_HANDLE;
	apc->port_idx = port_idx;
	apc->link_cfg_error = 1;
	apc->cqe_coalescing_enable = 0;
	apc->cqe8_coalescing_enable = 0;

	mana_init_intr_modr(apc);

	mutex_init(&apc->vport_mutex);
	apc->vport_use_count = 0;

	ndev->netdev_ops = &mana_devops;
	ndev->ethtool_ops = &mana_ethtool_ops;
	ndev->mtu = ETH_DATA_LEN;
	ndev->max_mtu = gc->adapter_mtu - ETH_HLEN;
	ndev->min_mtu = ETH_MIN_MTU;
	ndev->needed_headroom = MANA_HEADROOM;
	ndev->dev_port = port_idx;
	/* Recommended timeout based on HW FPGA re-config scenario. */
	ndev->watchdog_timeo = 15 * HZ;
	SET_NETDEV_DEV(ndev, gc->dev);

	netif_set_tso_max_size(ndev, GSO_MAX_SIZE);

	netif_carrier_off(ndev);

	netdev_rss_key_fill(apc->hashkey, MANA_HASH_KEY_SIZE);

	err = mana_init_port(ndev);
	if (err)
		goto free_net;

	err = mana_rss_table_alloc(apc);
	if (err)
		goto reset_apc;

	/* Initialize the per port queue reset work.*/
	INIT_WORK(&apc->queue_reset_work,
		  mana_per_port_queue_reset_work_handler);

	netdev_lockdep_set_classes(ndev);

	ndev->hw_features = NETIF_F_SG | NETIF_F_IP_CSUM | NETIF_F_IPV6_CSUM;
	ndev->hw_features |= NETIF_F_RXCSUM;
	ndev->hw_features |= NETIF_F_TSO | NETIF_F_TSO6;
	ndev->hw_features |= NETIF_F_RXHASH;
	ndev->features = ndev->hw_features | NETIF_F_HW_VLAN_CTAG_TX |
			 NETIF_F_HW_VLAN_CTAG_RX;
	ndev->vlan_features = ndev->features;
	xdp_set_features_flag(ndev, NETDEV_XDP_ACT_BASIC |
			      NETDEV_XDP_ACT_REDIRECT |
			      NETDEV_XDP_ACT_NDO_XMIT);

	err = register_netdev(ndev);
	if (err) {
		netdev_err(ndev, "Unable to register netdev.\n");
		goto free_indir;
	}

	netif_carrier_on(ndev);

	return 0;

free_indir:
	mana_cleanup_indir_table(apc);
reset_apc:
	mana_cleanup_port_context(apc);
free_net:
	*ndev_storage = NULL;
	netdev_err(ndev, "Failed to probe vPort %d: %d\n", port_idx, err);
	free_netdev(ndev);
	return err;
}

static void adev_release(struct device *dev)
{
	struct mana_adev *madev = container_of(dev, struct mana_adev, adev.dev);

	kfree(madev);
}

static void remove_adev(struct gdma_dev *gd)
{
	struct auxiliary_device *adev = gd->adev;
	int id = adev->id;

	auxiliary_device_delete(adev);
	auxiliary_device_uninit(adev);

	mana_adev_idx_free(id);
	gd->adev = NULL;
}

static int add_adev(struct gdma_dev *gd, const char *name)
{
	struct auxiliary_device *adev;
	struct mana_adev *madev;
	int ret;
	int id;

	madev = kzalloc_obj(*madev);
	if (!madev)
		return -ENOMEM;

	adev = &madev->adev;
	ret = mana_adev_idx_alloc();
	if (ret < 0)
		goto idx_fail;
	id = ret;
	adev->id = id;

	adev->name = name;
	adev->dev.parent = gd->gdma_context->dev;
	adev->dev.release = adev_release;
	madev->mdev = gd;

	ret = auxiliary_device_init(adev);
	if (ret)
		goto init_fail;

	/* madev is owned by the auxiliary device */
	madev = NULL;
	/* Keep match names independent of the common module's name. */
	ret = __auxiliary_device_add(adev,
				     gd->gdma_context->bus_ops->adev_prefix);
	if (ret)
		goto add_fail;

	gd->adev = adev;
	dev_dbg(gd->gdma_context->dev,
		"Auxiliary device added successfully\n");
	return 0;

add_fail:
	auxiliary_device_uninit(adev);

init_fail:
	mana_adev_idx_free(id);

idx_fail:
	kfree(madev);

	return ret;
}

static void mana_rdma_service_handle(struct work_struct *work)
{
	struct mana_service_work *serv_work =
		container_of(work, struct mana_service_work, work);
	struct gdma_dev *gd = serv_work->gdma_dev;
	struct device *dev = gd->gdma_context->dev;
	int ret;

	/* Pairs with the smp_store_release() in mana_rdma_probe(). */
	if (smp_load_acquire(&gd->rdma_teardown))
		goto out;

	switch (serv_work->event) {
	case GDMA_SERVICE_TYPE_RDMA_SUSPEND:
		if (!gd->adev || gd->is_suspended)
			break;

		remove_adev(gd);
		gd->is_suspended = true;
		break;

	case GDMA_SERVICE_TYPE_RDMA_RESUME:
		if (!gd->is_suspended)
			break;

		ret = add_adev(gd, "rdma");
		if (ret)
			dev_err(dev, "Failed to add adev on resume: %d\n", ret);
		else
			gd->is_suspended = false;
		break;

	default:
		dev_warn(dev, "unknown adev service event %u\n",
			 serv_work->event);
		break;
	}

out:
	kfree(serv_work);
}

int mana_rdma_service_event(struct gdma_context *gc, enum gdma_service_type event)
{
	struct gdma_dev *gd = &gc->mana_ib;
	struct mana_service_work *serv_work;

	if (gd->dev_id.type != GDMA_DEVICE_MANA_IB) {
		/* RDMA device is not detected on pci */
		return 0;
	}

	if (!gc->service_wq)
		return -EOPNOTSUPP;

	serv_work = kzalloc_obj(*serv_work, GFP_ATOMIC);
	if (!serv_work)
		return -ENOMEM;

	serv_work->event = event;
	serv_work->gdma_dev = gd;

	INIT_WORK(&serv_work->work, mana_rdma_service_handle);
	queue_work(gc->service_wq, &serv_work->work);

	return 0;
}

#define MANA_GF_STATS_PERIOD (2 * HZ)

static void mana_gf_stats_work_handler(struct work_struct *work)
{
	struct mana_context *ac =
		container_of(to_delayed_work(work), struct mana_context, gf_stats_work);
	struct gdma_context *gc = ac->gdma_dev->gdma_context;
	int err;

	err = mana_query_gf_stats(ac);
	if (err == -ETIMEDOUT) {
		/* HWC timeout detected - reset stats and stop rescheduling */
		ac->hwc_timeout_occurred = true;
		memset(&ac->hc_stats, 0, sizeof(ac->hc_stats));
		dev_warn(gc->dev,
			 "Gf stats wk handler: gf stats query timed out.\n");
		/* As HWC timed out, indicating a faulty HW state and needs a
		 * reset.
		 */
		mana_schedule_serv_work(gc, GDMA_EQE_HWC_RESET_REQUEST);
		return;
	}
	schedule_delayed_work(&ac->gf_stats_work, MANA_GF_STATS_PERIOD);
}

int mana_probe(struct gdma_dev *gd, bool resuming)
{
	struct gdma_context *gc = gd->gdma_context;
	struct mana_context *ac = gd->driver_data;
	struct mana_port_context *apc = NULL;
	struct device *dev = gc->dev;
	u8 bm_hostmode = 0;
	u16 num_ports = 0;
	int err;
	int i;

	dev_info(dev,
		 "Microsoft Azure Network Adapter protocol version: %d.%d.%d\n",
		 MANA_MAJOR_VERSION, MANA_MINOR_VERSION, MANA_MICRO_VERSION);

	err = mana_gd_register_device(gd);
	if (err)
		return err;

	if (!resuming) {
		ac = kzalloc_obj(*ac);
		if (!ac)
			return -ENOMEM;

		ac->gdma_dev = gd;
		gd->driver_data = ac;

		INIT_WORK(&ac->link_change_work, mana_link_state_handle);
	}

	INIT_DELAYED_WORK(&ac->gf_stats_work, mana_gf_stats_work_handler);

	err = mana_gd_query_device_cfg(gc, MANA_MAJOR_VERSION,
				       MANA_MINOR_VERSION,
				       MANA_MICRO_VERSION,
				       &num_ports, &bm_hostmode);
	if (err)
		goto out;

	ac->bm_hostmode = bm_hostmode;

	debugfs_create_u16("adapter-MTU", 0400,
			   gc->mana_pci_debugfs, &gc->adapter_mtu);

	if (!resuming) {
		ac->num_ports = num_ports;
	} else {
		if (ac->num_ports != num_ports) {
			dev_err(dev, "The number of vPorts changed: %d->%d\n",
				ac->num_ports, num_ports);
			err = -EPROTO;
			goto out;
		}

		enable_work(&ac->link_change_work);
	}

	if (ac->num_ports > MAX_PORTS_IN_MANA_DEV)
		ac->num_ports = MAX_PORTS_IN_MANA_DEV;

	debugfs_create_u16("num_vports", 0400, gc->mana_pci_debugfs,
			   &ac->num_ports);
	debugfs_create_u8("bm_hostmode", 0400, gc->mana_pci_debugfs,
			  &ac->bm_hostmode);

	ac->per_port_queue_reset_wq =
		create_singlethread_workqueue("mana_per_port_queue_reset_wq");
	if (!ac->per_port_queue_reset_wq) {
		dev_err(dev, "Failed to allocate per port queue reset workqueue\n");
		err = -ENOMEM;
		goto out;
	}

	if (!resuming) {
		for (i = 0; i < ac->num_ports; i++) {
			err = mana_probe_port(ac, i, &ac->ports[i]);
			/* Log the port for which the probe failed, stop probing
			 * subsequent ports, and skip add_adev.
			 * mana_remove() will clean up already-probed ports.
			 */
			if (err) {
				dev_err(dev, "Probe Failed for port %d\n", i);
				break;
			}
		}
	} else {
		for (i = 0; i < ac->num_ports; i++) {
			rtnl_lock();
			apc = netdev_priv(ac->ports[i]);
			enable_work(&apc->queue_reset_work);
			netdev_lock(ac->ports[i]);
			apc->link_cfg_error = 1;
			mana_init_intr_modr(apc);
			netdev_unlock(ac->ports[i]);
			err = mana_attach(ac->ports[i]);
			rtnl_unlock();
			/* Log the port for which the attach failed, stop
			 * attaching subsequent ports, and skip add_adev.
			 * mana_remove() will clean up already-attached ports.
			 */
			if (err) {
				dev_err(dev, "Attach Failed for port %d\n", i);
				break;
			}
		}
	}

	if (!err)
		err = add_adev(gd, "eth");

	schedule_delayed_work(&ac->gf_stats_work, MANA_GF_STATS_PERIOD);

out:
	if (err) {
		mana_remove(gd, false);
	} else {
		dev_dbg(dev, "gd=%p, id=%u, num_ports=%d, type=%u, instance=%u\n",
			gd, gd->dev_id.as_uint32, ac->num_ports,
			gd->dev_id.type, gd->dev_id.instance);
		dev_dbg(dev, "%s succeeded\n", __func__);
	}

	return err;
}
EXPORT_SYMBOL_NS(mana_probe, "NET_MANA");

void mana_remove(struct gdma_dev *gd, bool suspending)
{
	struct gdma_context *gc = gd->gdma_context;
	struct mana_context *ac = gd->driver_data;
	struct mana_port_context *apc;
	struct device *dev;
	struct net_device *ndev;
	int err;
	int i;

	if (!gc || !ac)
		return;

	dev = gc->dev;

	disable_work_sync(&ac->link_change_work);
	cancel_delayed_work_sync(&ac->gf_stats_work);

	/* adev currently doesn't support suspending, always remove it */
	if (gd->adev)
		remove_adev(gd);

	for (i = 0; i < ac->num_ports; i++) {
		ndev = ac->ports[i];
		if (!ndev) {
			if (i == 0)
				dev_err(dev, "No net device to remove\n");
			break;
		}

		apc = netdev_priv(ndev);
		disable_work_sync(&apc->queue_reset_work);

		/* All cleanup actions should stay after rtnl_lock(), otherwise
		 * other functions may access partially cleaned up data.
		 */
		rtnl_lock();

		err = mana_detach(ndev, false);
		if (err)
			netdev_err(ndev, "Failed to detach vPort %d: %d\n",
				   i, err);

		if (suspending) {
			/* No need to unregister the ndev. */
			rtnl_unlock();
			continue;
		}

		unregister_netdevice(ndev);
		mana_cleanup_indir_table(apc);

		rtnl_unlock();

		free_netdev(ndev);
	}

	if (ac->per_port_queue_reset_wq) {
		destroy_workqueue(ac->per_port_queue_reset_wq);
		ac->per_port_queue_reset_wq = NULL;
	}

	mana_gd_deregister_device(gd);

	if (gc->mana_pci_debugfs) {
		debugfs_lookup_and_remove("bm_hostmode", gc->mana_pci_debugfs);
		debugfs_lookup_and_remove("num_vports", gc->mana_pci_debugfs);
	}

	if (suspending)
		return;

	gd->driver_data = NULL;
	gd->gdma_context = NULL;
	kfree(ac);
	dev_dbg(dev, "%s succeeded\n", __func__);
}
EXPORT_SYMBOL_NS(mana_remove, "NET_MANA");

int mana_rdma_probe(struct gdma_dev *gd)
{
	int err = 0;

	if (gd->dev_id.type != GDMA_DEVICE_MANA_IB) {
		/* RDMA device is not detected on pci */
		return err;
	}

	err = mana_gd_register_device(gd);
	if (err)
		return err;

	/* Clear the state left by a previous mana_rdma_remove() so servicing
	 * events are handled again after a reset cycle.
	 */
	gd->is_suspended = false;

	/* Publish is_suspended before re-opening the gate, so the handler
	 * cannot observe an open gate with a stale is_suspended.  Pairs
	 * with the smp_load_acquire() in mana_rdma_service_handle().  This
	 * matters on the reset path, where mana_rdma_remove() closed the
	 * gate and drained the workqueue; on the initial probe path the
	 * gate was never closed and both flags are already clear.  It does
	 * not order gd->adev, which add_adev() publishes below.
	 */
	smp_store_release(&gd->rdma_teardown, false);

	err = add_adev(gd, "rdma");
	if (err)
		mana_gd_deregister_device(gd);

	return err;
}
EXPORT_SYMBOL_NS(mana_rdma_probe, "NET_MANA");

void mana_rdma_remove(struct gdma_dev *gd)
{
	struct gdma_context *gc = gd->gdma_context;

	if (gd->dev_id.type != GDMA_DEVICE_MANA_IB) {
		/* RDMA device is not detected on pci */
		return;
	}

	WRITE_ONCE(gd->rdma_teardown, true);

	if (gc->service_wq)
		flush_workqueue(gc->service_wq);

	if (gd->adev)
		remove_adev(gd);

	mana_gd_deregister_device(gd);
}
EXPORT_SYMBOL_NS(mana_rdma_remove, "NET_MANA");

struct net_device *mana_get_primary_netdev(struct mana_context *ac,
					   u32 port_index,
					   netdevice_tracker *tracker)
{
	struct net_device *ndev;

	if (port_index >= ac->num_ports)
		return NULL;

	rcu_read_lock();

	/* If mana is used in netvsc, the upper netdevice should be returned. */
	ndev = netdev_master_upper_dev_get_rcu(ac->ports[port_index]);

	/* If there is no upper device, use the parent Ethernet device */
	if (!ndev)
		ndev = ac->ports[port_index];

	netdev_hold(ndev, tracker, GFP_ATOMIC);
	rcu_read_unlock();

	return ndev;
}
EXPORT_SYMBOL_NS(mana_get_primary_netdev, "NET_MANA");
