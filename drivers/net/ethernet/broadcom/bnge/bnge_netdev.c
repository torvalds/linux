// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2025 Broadcom.

#include <asm/byteorder.h>
#include <linux/dma-mapping.h>
#include <linux/dmapool.h>
#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/irq.h>
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/pci.h>
#include <linux/netdevice.h>
#include <net/netdev_lock.h>
#include <net/netdev_queues.h>
#include <net/netdev_rx_queue.h>
#include <linux/etherdevice.h>
#include <linux/if.h>
#include <net/ip.h>
#include <linux/skbuff.h>
#include <net/page_pool/helpers.h>
#include <linux/cpu_rmap.h>

#include "bnge.h"
#include "bnge_hwrm.h"
#include "bnge_hwrm_lib.h"
#include "bnge_ethtool.h"
#include "bnge_rmem.h"
#include "bnge_txrx.h"
#include "bnge_vnic.h"
#include "bnge_filter.h"

#define BNGE_RING_TO_TC_OFF(bd, tx)	\
	((tx) % (bd)->tx_nr_rings_per_tc)

#define BNGE_RING_TO_TC(bd, tx)		\
	((tx) / (bd)->tx_nr_rings_per_tc)

#define BNGE_TC_TO_RING_BASE(bd, tc)	\
	((tc) * (bd)->tx_nr_rings_per_tc)

static void bnge_free_stats_mem(struct bnge_net *bn,
				struct bnge_stats_mem *stats)
{
	struct bnge_dev *bd = bn->bd;

	kfree(stats->hw_masks);
	stats->hw_masks = NULL;
	kfree(stats->sw_stats);
	stats->sw_stats = NULL;
	if (stats->hw_stats) {
		dma_free_coherent(bd->dev, stats->len, stats->hw_stats,
				  stats->hw_stats_map);
		stats->hw_stats = NULL;
	}
}

static int bnge_alloc_stats_mem(struct bnge_net *bn,
				struct bnge_stats_mem *stats, bool alloc_masks)
{
	struct bnge_dev *bd = bn->bd;

	stats->hw_stats = dma_alloc_coherent(bd->dev, stats->len,
					     &stats->hw_stats_map, GFP_KERNEL);
	if (!stats->hw_stats)
		return -ENOMEM;

	stats->sw_stats = kzalloc(stats->len, GFP_KERNEL);
	if (!stats->sw_stats)
		goto stats_mem_err;

	if (alloc_masks) {
		stats->hw_masks = kzalloc(stats->len, GFP_KERNEL);
		if (!stats->hw_masks)
			goto stats_mem_err;
	}

	u64_stats_init(&stats->syncp);

	return 0;

stats_mem_err:
	bnge_free_stats_mem(bn, stats);
	return -ENOMEM;
}

static void bnge_free_ring_stats(struct bnge_net *bn)
{
	struct bnge_dev *bd = bn->bd;
	int i;

	if (!bn->bnapi)
		return;

	for (i = 0; i < bd->nq_nr_rings; i++) {
		struct bnge_napi *bnapi = bn->bnapi[i];
		struct bnge_nq_ring_info *nqr = &bnapi->nq_ring;

		bnge_free_stats_mem(bn, &nqr->stats);
	}
}

static void bnge_fill_masks(u64 *mask_arr, u64 mask, int count)
{
	int i;

	for (i = 0; i < count; i++)
		mask_arr[i] = mask;
}

void bnge_copy_hw_masks(u64 *mask_arr, __le64 *hw_mask_arr, int count)
{
	int i;

	for (i = 0; i < count; i++)
		mask_arr[i] = le64_to_cpu(hw_mask_arr[i]);
}

static void bnge_init_stats(struct bnge_net *bn)
{
	struct bnge_napi *bnapi = bn->bnapi[0];
	struct bnge_nq_ring_info *nqr;
	struct bnge_stats_mem *stats;
	struct bnge_dev *bd = bn->bd;
	__le64 *rx_stats, *tx_stats;
	int rc, rx_count, tx_count;
	u64 *rx_masks, *tx_masks;
	u8 flags;

	nqr = &bnapi->nq_ring;
	stats = &nqr->stats;
	rc = bnge_hwrm_func_qstat_ext(bd, stats);
	if (rc) {
		u64 mask = (1ULL << 48) - 1;

		bnge_fill_masks(stats->hw_masks, mask, stats->len / 8);
	}

	if (bn->flags & BNGE_FLAG_PORT_STATS) {
		stats = &bn->port_stats;
		rx_stats = stats->hw_stats;
		rx_masks = stats->hw_masks;
		rx_count = sizeof(struct rx_port_stats) / 8;
		tx_stats = rx_stats + BNGE_TX_PORT_STATS_BYTE_OFFSET / 8;
		tx_masks = rx_masks + BNGE_TX_PORT_STATS_BYTE_OFFSET / 8;
		tx_count = sizeof(struct tx_port_stats) / 8;

		flags = PORT_QSTATS_REQ_FLAGS_COUNTER_MASK;
		rc = bnge_hwrm_port_qstats(bd, flags);
		if (rc) {
			u64 mask = (1ULL << 40) - 1;

			bnge_fill_masks(rx_masks, mask, rx_count);
			bnge_fill_masks(tx_masks, mask, tx_count);
		} else {
			bnge_copy_hw_masks(rx_masks, rx_stats, rx_count);
			bnge_copy_hw_masks(tx_masks, tx_stats, tx_count);
		}
		bnge_hwrm_port_qstats(bd, 0);
	}

	if (bn->flags & BNGE_FLAG_PORT_STATS_EXT) {
		stats = &bn->rx_port_stats_ext;
		rx_stats = stats->hw_stats;
		rx_masks = stats->hw_masks;
		rx_count = sizeof(struct rx_port_stats_ext) / 8;
		stats = &bn->tx_port_stats_ext;
		tx_stats = stats->hw_stats;
		tx_masks = stats->hw_masks;
		tx_count = sizeof(struct tx_port_stats_ext) / 8;

		flags = PORT_QSTATS_EXT_REQ_FLAGS_COUNTER_MASK;
		rc = bnge_hwrm_port_qstats_ext(bd, flags);
		if (rc) {
			u64 mask = (1ULL << 40) - 1;

			bnge_fill_masks(rx_masks, mask, rx_count);
			if (tx_stats)
				bnge_fill_masks(tx_masks, mask, tx_count);
		} else {
			bnge_copy_hw_masks(rx_masks, rx_stats, rx_count);
			if (tx_stats)
				bnge_copy_hw_masks(tx_masks, tx_stats,
						   tx_count);
		}
		bnge_hwrm_port_qstats_ext(bd, 0);
	}
}

static void bnge_free_port_ext_stats(struct bnge_net *bn)
{
	bn->flags &= ~BNGE_FLAG_PORT_STATS_EXT;
	bnge_free_stats_mem(bn, &bn->rx_port_stats_ext);
	bnge_free_stats_mem(bn, &bn->tx_port_stats_ext);
}

static void bnge_free_port_stats(struct bnge_net *bn)
{
	bn->flags &= ~BNGE_FLAG_PORT_STATS;
	bnge_free_stats_mem(bn, &bn->port_stats);
	bnge_free_port_ext_stats(bn);
}

static int bnge_alloc_ring_stats(struct bnge_net *bn)
{
	struct bnge_dev *bd = bn->bd;
	u32 size, i;
	int rc;

	size = bd->hw_ring_stats_size;

	for (i = 0; i < bd->nq_nr_rings; i++) {
		struct bnge_napi *bnapi = bn->bnapi[i];
		struct bnge_nq_ring_info *nqr = &bnapi->nq_ring;

		nqr->stats.len = size;
		rc = bnge_alloc_stats_mem(bn, &nqr->stats, !i);
		if (rc)
			goto err_free_ring_stats;

		nqr->hw_stats_ctx_id = INVALID_STATS_CTX_ID;
	}

	return 0;

err_free_ring_stats:
	bnge_free_ring_stats(bn);
	return rc;
}

static void bnge_alloc_port_ext_stats(struct bnge_net *bn)
{
	struct bnge_dev *bd = bn->bd;
	int rc;

	if (!(bd->fw_cap & BNGE_FW_CAP_EXT_STATS_SUPPORTED))
		return;

	if (!bn->rx_port_stats_ext.hw_stats) {
		bn->rx_port_stats_ext.len = sizeof(struct rx_port_stats_ext);
		rc = bnge_alloc_stats_mem(bn, &bn->rx_port_stats_ext, true);
		/* Extended stats are optional */
		if (rc)
			return;
	}

	if (!bn->tx_port_stats_ext.hw_stats) {
		bn->tx_port_stats_ext.len = sizeof(struct tx_port_stats_ext);
		rc = bnge_alloc_stats_mem(bn, &bn->tx_port_stats_ext, true);
		/* Extended stats are optional */
		if (rc) {
			bnge_free_port_ext_stats(bn);
			return;
		}
	}
	bn->flags |= BNGE_FLAG_PORT_STATS_EXT;
}

static int bnge_alloc_port_stats(struct bnge_net *bn)
{
	int rc;

	if (!bn->port_stats.hw_stats) {
		bn->port_stats.len = BNGE_PORT_STATS_SIZE;
		rc = bnge_alloc_stats_mem(bn, &bn->port_stats, true);
		if (rc)
			return rc;

		bn->flags |= BNGE_FLAG_PORT_STATS;
	}

	bnge_alloc_port_ext_stats(bn);
	return 0;
}

void __bnge_queue_sp_work(struct bnge_net *bn)
{
	queue_work(bn->bnge_pf_wq, &bn->sp_task);
}

static void bnge_queue_sp_work(struct bnge_net *bn, unsigned int event)
{
	set_bit(event, &bn->sp_event);
	__bnge_queue_sp_work(bn);
}

static void bnge_timer(struct timer_list *t)
{
	struct bnge_net *bn = timer_container_of(bn, t, timer);
	struct bnge_dev *bd = bn->bd;

	if (!netif_running(bn->netdev) ||
	    !test_bit(BNGE_STATE_OPEN, &bd->state))
		return;

	if (READ_ONCE(bd->link_info.phy_retry)) {
		if (time_after(jiffies, READ_ONCE(bd->link_info.phy_retry_expires))) {
			WRITE_ONCE(bd->link_info.phy_retry, false);
			netdev_warn(bn->netdev, "failed to update PHY settings after maximum retries.\n");
		} else {
			bnge_queue_sp_work(bn, BNGE_UPDATE_PHY_SP_EVENT);
		}
	}

	if (BNGE_LINK_IS_UP(bd) && bn->stats_coal_ticks)
		bnge_queue_sp_work(bn, BNGE_PERIODIC_STATS_SP_EVENT);

#ifdef CONFIG_RFS_ACCEL
	if ((bn->priv_flags & BNGE_NET_EN_NTUPLE) &&
	    READ_ONCE(bn->ntp_fltr_count))
		bnge_queue_sp_work(bn, BNGE_RX_NTP_FLTR_SP_EVENT);
#endif

	mod_timer(&bn->timer, jiffies + bn->current_interval);
}

static void bnge_add_one_ctr(u64 hw, u64 *sw, u64 mask)
{
	u64 sw_tmp, sw_val;

	hw &= mask;
	sw_val = READ_ONCE(*sw);
	sw_tmp = (sw_val & ~mask) | hw;
	if (hw < (sw_val & mask))
		sw_tmp += mask + 1;
	WRITE_ONCE(*sw, sw_tmp);
}

static void __bnge_accumulate_stats(__le64 *hw_stats, u64 *sw_stats, u64 *masks,
				    int count, struct u64_stats_sync *syncp)
{
	unsigned long flags;
	int i;

	flags = u64_stats_update_begin_irqsave(syncp);
	for (i = 0; i < count; i++) {
		u64 hw = le64_to_cpu(READ_ONCE(hw_stats[i]));

		if (masks[i] == -1ULL)
			WRITE_ONCE(sw_stats[i], hw);
		else
			bnge_add_one_ctr(hw, &sw_stats[i], masks[i]);
	}
	u64_stats_update_end_irqrestore(syncp, flags);
}

static void bnge_accumulate_stats(struct bnge_stats_mem *stats)
{
	if (!stats->hw_stats)
		return;

	__bnge_accumulate_stats(stats->hw_stats, stats->sw_stats,
				stats->hw_masks, stats->len / 8, &stats->syncp);
}

static void bnge_accumulate_all_stats(struct bnge_dev *bd)
{
	struct bnge_net *bn = netdev_priv(bd->netdev);
	struct bnge_stats_mem *ring0_stats = NULL;
	int i;

	for (i = 0; i < bd->nq_nr_rings; i++) {
		struct bnge_napi *bnapi = bn->bnapi[i];
		struct bnge_nq_ring_info *nqr;
		struct bnge_stats_mem *stats;

		nqr = &bnapi->nq_ring;
		stats = &nqr->stats;

		if (!ring0_stats)
			ring0_stats = &bn->bnapi[0]->nq_ring.stats;

		__bnge_accumulate_stats(stats->hw_stats, stats->sw_stats,
					ring0_stats->hw_masks,
					ring0_stats->len / 8, &stats->syncp);
	}

	if (bn->flags & BNGE_FLAG_PORT_STATS) {
		struct bnge_stats_mem *stats = &bn->port_stats;
		__le64 *hw_stats = stats->hw_stats;
		u64 *sw_stats = stats->sw_stats;
		u64 *masks = stats->hw_masks;
		u16 cnt;

		cnt = sizeof(struct rx_port_stats) / 8;
		__bnge_accumulate_stats(hw_stats, sw_stats, masks, cnt,
					&stats->syncp);

		hw_stats += BNGE_TX_PORT_STATS_BYTE_OFFSET / 8;
		sw_stats += BNGE_TX_PORT_STATS_BYTE_OFFSET / 8;
		masks += BNGE_TX_PORT_STATS_BYTE_OFFSET / 8;
		cnt = sizeof(struct tx_port_stats) / 8;
		__bnge_accumulate_stats(hw_stats, sw_stats, masks, cnt,
					&stats->syncp);
	}

	if (bn->flags & BNGE_FLAG_PORT_STATS_EXT) {
		bnge_accumulate_stats(&bn->rx_port_stats_ext);
		bnge_accumulate_stats(&bn->tx_port_stats_ext);
	}
}

static void bnge_sp_task(struct work_struct *work)
{
	struct bnge_net *bn = container_of(work, struct bnge_net, sp_task);
	bool speed_chng, cfg_chng, link_chng;
	struct bnge_dev *bd = bn->bd;

	netdev_lock(bn->netdev);
	if (!test_bit(BNGE_STATE_OPEN, &bd->state)) {
		netdev_unlock(bn->netdev);
		return;
	}

	if (test_and_clear_bit(BNGE_PERIODIC_STATS_SP_EVENT, &bn->sp_event)) {
		bnge_hwrm_port_qstats(bd, 0);
		bnge_hwrm_port_qstats_ext(bd, 0);
		bnge_accumulate_all_stats(bd);
	}

	if (test_and_clear_bit(BNGE_UPDATE_PHY_SP_EVENT, &bn->sp_event)) {
		int rc;

		rc = bnge_update_phy_setting(bn);
		if (rc) {
			netdev_warn(bn->netdev, "update PHY settings retry failed\n");
		} else {
			WRITE_ONCE(bd->link_info.phy_retry, false);
			netdev_info(bn->netdev, "update PHY settings retry succeeded\n");
		}
	}

	speed_chng = test_and_clear_bit(BNGE_LINK_SPEED_CHNG_SP_EVENT,
					&bn->sp_event);
	cfg_chng = test_and_clear_bit(BNGE_LINK_CFG_CHANGE_SP_EVENT,
				      &bn->sp_event);
	link_chng = test_and_clear_bit(BNGE_LINK_CHNG_SP_EVENT,
				       &bn->sp_event);

	if (speed_chng || cfg_chng || link_chng) {
		int rc;

		if (speed_chng)
			bnge_hwrm_phy_qcaps(bd);

		rc = bnge_update_link(bn, true);
		if (rc)
			netdev_err(bn->netdev, "SP task cannot update link (rc: %d)\n",
				   rc);

		if (speed_chng || cfg_chng)
			bnge_init_ethtool_link_settings(bn);
	}

	if (test_and_clear_bit(BNGE_RX_NTP_FLTR_SP_EVENT, &bn->sp_event))
		bnge_cfg_ntp_filters(bn);

	netdev_unlock(bn->netdev);
}

static void bnge_free_nq_desc_arr(struct bnge_nq_ring_info *nqr)
{
	struct bnge_ring_struct *ring = &nqr->ring_struct;

	kfree(nqr->desc_ring);
	nqr->desc_ring = NULL;
	ring->ring_mem.pg_arr = NULL;
	kfree(nqr->desc_mapping);
	nqr->desc_mapping = NULL;
	ring->ring_mem.dma_arr = NULL;
}

static void bnge_free_cp_desc_arr(struct bnge_cp_ring_info *cpr)
{
	struct bnge_ring_struct *ring = &cpr->ring_struct;

	kfree(cpr->desc_ring);
	cpr->desc_ring = NULL;
	ring->ring_mem.pg_arr = NULL;
	kfree(cpr->desc_mapping);
	cpr->desc_mapping = NULL;
	ring->ring_mem.dma_arr = NULL;
}

static int bnge_alloc_nq_desc_arr(struct bnge_nq_ring_info *nqr, int n)
{
	nqr->desc_ring = kzalloc_objs(*nqr->desc_ring, n);
	if (!nqr->desc_ring)
		return -ENOMEM;

	nqr->desc_mapping = kzalloc_objs(*nqr->desc_mapping, n);
	if (!nqr->desc_mapping)
		goto err_free_desc_ring;
	return 0;

err_free_desc_ring:
	kfree(nqr->desc_ring);
	nqr->desc_ring = NULL;
	return -ENOMEM;
}

static int bnge_alloc_cp_desc_arr(struct bnge_cp_ring_info *cpr, int n)
{
	cpr->desc_ring = kzalloc_objs(*cpr->desc_ring, n);
	if (!cpr->desc_ring)
		return -ENOMEM;

	cpr->desc_mapping = kzalloc_objs(*cpr->desc_mapping, n);
	if (!cpr->desc_mapping)
		goto err_free_desc_ring;
	return 0;

err_free_desc_ring:
	kfree(cpr->desc_ring);
	cpr->desc_ring = NULL;
	return -ENOMEM;
}

static void bnge_free_nq(struct bnge_net *bn, struct bnge_napi *bnapi)
{
	struct bnge_nq_ring_info *nqr = &bnapi->nq_ring;

	bnge_free_ring(bn->bd, &nqr->ring_struct.ring_mem);
	bnge_free_nq_desc_arr(nqr);
}

static int bnge_alloc_nq(struct bnge_net *bn, struct bnge_napi *bnapi,
			 u16 aux_msix)
{
	struct bnge_nq_ring_info *nqr = &bnapi->nq_ring;
	struct bnge_ring_mem_info *rmem;
	struct bnge_ring_struct *ring;
	int rc;

	ring = &nqr->ring_struct;
	rmem = &ring->ring_mem;

	rc = bnge_alloc_nq_desc_arr(nqr, bn->cp_nr_pages);
	if (rc)
		return rc;

	nqr->bnapi = bnapi;
	rmem->nr_pages = bn->cp_nr_pages;
	rmem->page_size = HW_CMPD_RING_SIZE;
	rmem->pg_arr = (void **)nqr->desc_ring;
	rmem->dma_arr = nqr->desc_mapping;
	rmem->vmem_size = 0;
	rmem->flags = BNGE_RMEM_RING_PTE_FLAG;
	rc = bnge_alloc_ring(bn->bd, rmem);
	if (rc) {
		bnge_free_nq_desc_arr(nqr);
		return rc;
	}

	ring->fw_ring_id = INVALID_HW_RING_ID_32BIT;
	ring->map_idx = bnge_nq_irq_idx(aux_msix, bnapi->index);
	return 0;
}

static void bnge_free_nqs(struct bnge_net *bn)
{
	struct bnge_dev *bd = bn->bd;
	int i;

	bnge_for_each_open_nq(i, bd)
		bnge_free_nq(bn, bn->bnapi[i]);
}

static int bnge_alloc_nqs(struct bnge_net *bn)
{
	struct bnge_dev *bd = bn->bd;
	u16 aux_msix;
	int i, rc;

	/* RoCE can be disabled concurrently; sample the aux vector count once
	 * so every NQ gets a distinct irq_tbl index.
	 */
	aux_msix = bnge_aux_get_msix(bd);
	bnge_for_each_open_nq(i, bd) {
		rc = bnge_alloc_nq(bn, bn->bnapi[i], aux_msix);
		if (rc)
			goto err_free_nqs;
	}
	return 0;

err_free_nqs:
	while (--i >= BNGE_FIRST_OPEN_NQ)
		bnge_free_nq(bn, bn->bnapi[i]);
	return rc;
}

static void bnge_free_cp_rings(struct bnge_net *bn)
{
	struct bnge_dev *bd = bn->bd;
	int i;

	for (i = 0; i < bd->nq_nr_rings; i++) {
		struct bnge_nq_ring_info *nqr = &bn->bnapi[i]->nq_ring;
		int j;

		if (!nqr->cp_ring_arr)
			continue;

		for (j = 0; j < nqr->cp_ring_count; j++) {
			struct bnge_cp_ring_info *cpr = &nqr->cp_ring_arr[j];

			bnge_free_ring(bd, &cpr->ring_struct.ring_mem);
			bnge_free_cp_desc_arr(cpr);
		}
		kfree(nqr->cp_ring_arr);
		nqr->cp_ring_arr = NULL;
		nqr->cp_ring_count = 0;
	}
}

static int alloc_one_cp_ring(struct bnge_net *bn,
			     struct bnge_cp_ring_info *cpr)
{
	struct bnge_ring_mem_info *rmem;
	struct bnge_ring_struct *ring;
	struct bnge_dev *bd = bn->bd;
	int rc;

	rc = bnge_alloc_cp_desc_arr(cpr, bn->cp_nr_pages);
	if (rc)
		return -ENOMEM;
	ring = &cpr->ring_struct;
	rmem = &ring->ring_mem;
	rmem->nr_pages = bn->cp_nr_pages;
	rmem->page_size = HW_CMPD_RING_SIZE;
	rmem->pg_arr = (void **)cpr->desc_ring;
	rmem->dma_arr = cpr->desc_mapping;
	rmem->flags = BNGE_RMEM_RING_PTE_FLAG;
	rc = bnge_alloc_ring(bd, rmem);
	if (rc)
		goto err_free_cp_desc_arr;
	return rc;

err_free_cp_desc_arr:
	bnge_free_cp_desc_arr(cpr);
	return rc;
}

static int bnge_alloc_cp_rings(struct bnge_net *bn)
{
	struct bnge_dev *bd = bn->bd;
	int i, j, rc;
	int tcs = 1;

	for (i = 0, j = 0; i < bd->nq_nr_rings; i++) {
		bool sh = !!(bd->flags & BNGE_EN_SHARED_CHNL);
		struct bnge_napi *bnapi = bn->bnapi[i];
		struct bnge_nq_ring_info *nqr;
		struct bnge_cp_ring_info *cpr;
		int cp_count = 0, k;
		int rx = 0, tx = 0;

		nqr = &bnapi->nq_ring;

		if (i < bd->rx_nr_rings) {
			cp_count++;
			rx = 1;
		}

		if ((sh && i < bd->tx_nr_rings) ||
		    (!sh && i >= bd->rx_nr_rings)) {
			cp_count += tcs;
			tx = 1;
		}

		nqr->cp_ring_arr = kzalloc_objs(*cpr, cp_count);
		if (!nqr->cp_ring_arr) {
			rc = -ENOMEM;
			goto err_free_cp_rings;
		}

		nqr->cp_ring_count = cp_count;

		for (k = 0; k < cp_count; k++) {
			cpr = &nqr->cp_ring_arr[k];
			rc = alloc_one_cp_ring(bn, cpr);
			if (rc)
				goto err_free_cp_rings;

			cpr->bnapi = bnapi;
			cpr->cp_idx = k;
			if (!k && rx) {
				bn->rx_ring[i].rx_cpr = cpr;
				cpr->cp_ring_type = BNGE_NQ_HDL_TYPE_RX;
			} else {
				int n, tc = k - rx;

				n = BNGE_TC_TO_RING_BASE(bd, tc) + j;
				bn->tx_ring[n].tx_cpr = cpr;
				cpr->cp_ring_type = BNGE_NQ_HDL_TYPE_TX;
			}
		}
		if (tx)
			j++;
	}
	return 0;

err_free_cp_rings:
	bnge_free_cp_rings(bn);
	return rc;
}

static bool bnge_separate_head_pool(struct bnge_rx_ring_info *rxr)
{
	return rxr->need_head_pool || PAGE_SIZE > BNGE_RX_PAGE_SIZE;
}

static void bnge_free_one_rx_ring_bufs(struct bnge_net *bn,
				       struct bnge_rx_ring_info *rxr)
{
	int i, max_idx;

	if (!rxr->rx_buf_ring)
		return;

	max_idx = bn->rx_nr_pages * RX_DESC_CNT;

	for (i = 0; i < max_idx; i++) {
		struct bnge_sw_rx_bd *rx_buf = &rxr->rx_buf_ring[i];
		void *data = rx_buf->data;

		if (!data)
			continue;

		rx_buf->data = NULL;
		page_pool_free_va(rxr->head_pool, data, true);
	}
}

static void bnge_free_one_agg_ring_bufs(struct bnge_net *bn,
					struct bnge_rx_ring_info *rxr)
{
	int i, max_idx;

	if (!rxr->rx_agg_buf_ring)
		return;

	max_idx = bn->rx_agg_nr_pages * RX_DESC_CNT;

	for (i = 0; i < max_idx; i++) {
		struct bnge_sw_rx_agg_bd *rx_agg_buf = &rxr->rx_agg_buf_ring[i];
		netmem_ref netmem = rx_agg_buf->netmem;

		if (!netmem)
			continue;

		rx_agg_buf->netmem = 0;
		__clear_bit(i, rxr->rx_agg_bmap);

		page_pool_recycle_direct_netmem(rxr->page_pool, netmem);
	}
}

static void bnge_free_one_tpa_info_data(struct bnge_net *bn,
					struct bnge_rx_ring_info *rxr)
{
	int i;

	for (i = 0; i < bn->max_tpa; i++) {
		struct bnge_tpa_info *tpa_info = &rxr->rx_tpa[i];
		u8 *data = tpa_info->data;

		if (!data)
			continue;

		tpa_info->data = NULL;
		page_pool_free_va(rxr->head_pool, data, false);
	}
}

static void bnge_free_one_rx_ring_pair_bufs(struct bnge_net *bn,
					    struct bnge_rx_ring_info *rxr)
{
	struct bnge_tpa_idx_map *map;

	if (rxr->rx_tpa)
		bnge_free_one_tpa_info_data(bn, rxr);

	bnge_free_one_rx_ring_bufs(bn, rxr);
	bnge_free_one_agg_ring_bufs(bn, rxr);

	map = rxr->rx_tpa_idx_map;
	if (map)
		memset(map->agg_idx_bmap, 0, sizeof(map->agg_idx_bmap));
}

static void bnge_free_rx_ring_pair_bufs(struct bnge_net *bn)
{
	struct bnge_dev *bd = bn->bd;
	int i;

	if (!bn->rx_ring)
		return;

	for (i = 0; i < bd->rx_nr_rings; i++)
		bnge_free_one_rx_ring_pair_bufs(bn, &bn->rx_ring[i]);
}

static void bnge_free_tx_skbs(struct bnge_net *bn)
{
	struct bnge_dev *bd = bn->bd;
	u16 max_idx;
	int i;

	max_idx = bn->tx_nr_pages * TX_DESC_CNT;
	for (i = 0; i < bd->tx_nr_rings; i++) {
		struct bnge_tx_ring_info *txr = &bn->tx_ring[i];
		int j;

		if (!txr->tx_buf_ring)
			continue;

		for (j = 0; j < max_idx;) {
			struct bnge_sw_tx_bd *tx_buf = &txr->tx_buf_ring[j];
			struct sk_buff *skb;
			int k, last;

			skb = tx_buf->skb;
			if (!skb) {
				j++;
				continue;
			}

			tx_buf->skb = NULL;

			dma_unmap_single(bd->dev,
					 dma_unmap_addr(tx_buf, mapping),
					 skb_headlen(skb),
					 DMA_TO_DEVICE);

			last = tx_buf->nr_frags;
			j += 2;
			for (k = 0; k < last; k++, j++) {
				int ring_idx = j & bn->tx_ring_mask;
				skb_frag_t *frag = &skb_shinfo(skb)->frags[k];

				tx_buf = &txr->tx_buf_ring[ring_idx];
				dma_unmap_page(bd->dev,
					       dma_unmap_addr(tx_buf, mapping),
					       skb_frag_size(frag),
					       DMA_TO_DEVICE);
			}
			dev_kfree_skb(skb);
		}
		netdev_tx_reset_queue(netdev_get_tx_queue(bd->netdev, i));
	}
}

static void bnge_free_all_rings_bufs(struct bnge_net *bn)
{
	bnge_free_rx_ring_pair_bufs(bn);
	bnge_free_tx_skbs(bn);
}

static void bnge_free_tpa_info(struct bnge_net *bn)
{
	struct bnge_dev *bd = bn->bd;
	int i, j;

	for (i = 0; i < bd->rx_nr_rings; i++) {
		struct bnge_rx_ring_info *rxr = &bn->rx_ring[i];

		kfree(rxr->rx_tpa_idx_map);
		rxr->rx_tpa_idx_map = NULL;
		if (rxr->rx_tpa) {
			for (j = 0; j < bn->max_tpa; j++) {
				kfree(rxr->rx_tpa[j].agg_arr);
				rxr->rx_tpa[j].agg_arr = NULL;
			}
		}
		kfree(rxr->rx_tpa);
		rxr->rx_tpa = NULL;
	}
}

static int bnge_alloc_tpa_info(struct bnge_net *bn)
{
	struct bnge_dev *bd = bn->bd;
	int i, j;

	if (!bd->max_tpa_v2)
		return 0;

	bn->max_tpa = max_t(u16, bd->max_tpa_v2, MAX_TPA);
	for (i = 0; i < bd->rx_nr_rings; i++) {
		struct bnge_rx_ring_info *rxr = &bn->rx_ring[i];

		rxr->rx_tpa = kzalloc_objs(struct bnge_tpa_info, bn->max_tpa);
		if (!rxr->rx_tpa)
			goto err_free_tpa_info;

		for (j = 0; j < bn->max_tpa; j++) {
			struct rx_agg_cmp *agg;

			agg = kzalloc_objs(*agg, MAX_SKB_FRAGS);
			if (!agg)
				goto err_free_tpa_info;
			rxr->rx_tpa[j].agg_arr = agg;
		}
		rxr->rx_tpa_idx_map = kzalloc_obj(*rxr->rx_tpa_idx_map);
		if (!rxr->rx_tpa_idx_map)
			goto err_free_tpa_info;
	}
	return 0;

err_free_tpa_info:
	bnge_free_tpa_info(bn);
	return -ENOMEM;
}

static void bnge_free_rx_rings(struct bnge_net *bn)
{
	struct bnge_dev *bd = bn->bd;
	int i;

	bnge_free_tpa_info(bn);
	for (i = 0; i < bd->rx_nr_rings; i++) {
		struct bnge_rx_ring_info *rxr = &bn->rx_ring[i];
		struct bnge_ring_struct *ring;

		page_pool_destroy(rxr->page_pool);
		page_pool_destroy(rxr->head_pool);
		rxr->page_pool = rxr->head_pool = NULL;

		kfree(rxr->rx_agg_bmap);
		rxr->rx_agg_bmap = NULL;

		ring = &rxr->rx_ring_struct;
		bnge_free_ring(bd, &ring->ring_mem);

		ring = &rxr->rx_agg_ring_struct;
		bnge_free_ring(bd, &ring->ring_mem);
	}
}

static int bnge_alloc_rx_page_pool(struct bnge_net *bn,
				   struct bnge_rx_ring_info *rxr,
				   int numa_node)
{
	const unsigned int agg_size_fac = PAGE_SIZE / BNGE_RX_PAGE_SIZE;
	const unsigned int rx_size_fac = PAGE_SIZE / SZ_4K;
	struct page_pool_params pp = { 0 };
	struct bnge_dev *bd = bn->bd;
	struct page_pool *pool;

	pp.pool_size = bn->rx_agg_ring_size / agg_size_fac;
	pp.nid = numa_node;
	pp.netdev = bn->netdev;
	pp.dev = bd->dev;
	pp.dma_dir = bn->rx_dir;
	pp.max_len = PAGE_SIZE;
	pp.flags = PP_FLAG_DMA_MAP | PP_FLAG_DMA_SYNC_DEV |
		   PP_FLAG_ALLOW_UNREADABLE_NETMEM;
	pp.queue_idx = rxr->bnapi->index;

	pool = page_pool_create(&pp);
	if (IS_ERR(pool))
		return PTR_ERR(pool);
	rxr->page_pool = pool;

	rxr->need_head_pool = page_pool_is_unreadable(pool);
	if (bnge_separate_head_pool(rxr)) {
		pp.pool_size = min(bn->rx_ring_size / rx_size_fac, 1024);
		pp.flags = PP_FLAG_DMA_MAP | PP_FLAG_DMA_SYNC_DEV;
		pool = page_pool_create(&pp);
		if (IS_ERR(pool))
			goto err_destroy_pp;
	} else {
		page_pool_get(pool);
	}
	rxr->head_pool = pool;
	return 0;

err_destroy_pp:
	page_pool_destroy(rxr->page_pool);
	rxr->page_pool = NULL;
	return PTR_ERR(pool);
}

static void bnge_enable_rx_page_pool(struct bnge_rx_ring_info *rxr)
{
	page_pool_enable_direct_recycling(rxr->head_pool, &rxr->bnapi->napi);
	page_pool_enable_direct_recycling(rxr->page_pool, &rxr->bnapi->napi);
}

static int bnge_alloc_rx_agg_bmap(struct bnge_net *bn,
				  struct bnge_rx_ring_info *rxr)
{
	u16 mem_size;

	rxr->rx_agg_bmap_size = bn->rx_agg_ring_mask + 1;
	mem_size = rxr->rx_agg_bmap_size / 8;
	rxr->rx_agg_bmap = kzalloc(mem_size, GFP_KERNEL);
	if (!rxr->rx_agg_bmap)
		return -ENOMEM;

	return 0;
}

static int bnge_alloc_rx_rings(struct bnge_net *bn)
{
	int i, rc = 0, agg_rings = 0, cpu;
	struct bnge_dev *bd = bn->bd;

	if (bnge_is_agg_reqd(bd))
		agg_rings = 1;

	for (i = 0; i < bd->rx_nr_rings; i++) {
		struct bnge_rx_ring_info *rxr = &bn->rx_ring[i];
		struct bnge_ring_struct *ring;
		int cpu_node;

		ring = &rxr->rx_ring_struct;

		cpu = cpumask_local_spread(i, dev_to_node(bd->dev));
		cpu_node = cpu_to_node(cpu);
		netdev_dbg(bn->netdev, "Allocating page pool for rx_ring[%d] on numa_node: %d\n",
			   i, cpu_node);
		rc = bnge_alloc_rx_page_pool(bn, rxr, cpu_node);
		if (rc)
			goto err_free_rx_rings;
		bnge_enable_rx_page_pool(rxr);

		rc = bnge_alloc_ring(bd, &ring->ring_mem);
		if (rc)
			goto err_free_rx_rings;

		ring->grp_idx = i;
		if (agg_rings) {
			ring = &rxr->rx_agg_ring_struct;
			rc = bnge_alloc_ring(bd, &ring->ring_mem);
			if (rc)
				goto err_free_rx_rings;

			ring->grp_idx = i;
			rc = bnge_alloc_rx_agg_bmap(bn, rxr);
			if (rc)
				goto err_free_rx_rings;
		}
	}

	if (bn->priv_flags & BNGE_NET_EN_TPA) {
		rc = bnge_alloc_tpa_info(bn);
		if (rc)
			goto err_free_rx_rings;
	}
	return rc;

err_free_rx_rings:
	bnge_free_rx_rings(bn);
	return rc;
}

static void bnge_free_tx_rings(struct bnge_net *bn)
{
	struct bnge_dev *bd = bn->bd;
	int i;

	for (i = 0; i < bd->tx_nr_rings; i++) {
		struct bnge_tx_ring_info *txr = &bn->tx_ring[i];
		struct bnge_ring_struct *ring;

		ring = &txr->tx_ring_struct;

		bnge_free_ring(bd, &ring->ring_mem);
	}
}

static int bnge_alloc_tx_rings(struct bnge_net *bn)
{
	struct bnge_dev *bd = bn->bd;
	int i, j, rc;

	for (i = 0, j = 0; i < bd->tx_nr_rings; i++) {
		struct bnge_tx_ring_info *txr = &bn->tx_ring[i];
		struct bnge_ring_struct *ring;
		u8 qidx;

		ring = &txr->tx_ring_struct;

		rc = bnge_alloc_ring(bd, &ring->ring_mem);
		if (rc)
			goto err_free_tx_rings;

		ring->grp_idx = txr->bnapi->index;
		qidx = bd->tc_to_qidx[j];
		ring->queue_id = bd->q_info[qidx].queue_id;
		if (BNGE_RING_TO_TC_OFF(bd, i) == (bd->tx_nr_rings_per_tc - 1))
			j++;
	}
	return 0;

err_free_tx_rings:
	bnge_free_tx_rings(bn);
	return rc;
}

static void bnge_free_vnic_attributes(struct bnge_net *bn)
{
	struct pci_dev *pdev = bn->bd->pdev;
	struct bnge_vnic_info *vnic;
	int i;

	if (!bn->vnic_info)
		return;

	for (i = 0; i < bn->nr_vnics; i++) {
		vnic = &bn->vnic_info[i];

		kfree(vnic->uc_list);
		vnic->uc_list = NULL;

		if (vnic->mc_list) {
			dma_free_coherent(&pdev->dev, vnic->mc_list_size,
					  vnic->mc_list, vnic->mc_list_mapping);
			vnic->mc_list = NULL;
		}

		if (vnic->rss_table) {
			dma_free_coherent(&pdev->dev, vnic->rss_table_size,
					  vnic->rss_table,
					  vnic->rss_table_dma_addr);
			vnic->rss_table = NULL;
		}

		vnic->rss_hash_key = NULL;
		vnic->flags = 0;
	}
}

static int bnge_alloc_vnic_attributes(struct bnge_net *bn)
{
	struct bnge_dev *bd = bn->bd;
	struct bnge_vnic_info *vnic;
	int i;

	for (i = 0; i < bn->nr_vnics; i++) {
		vnic = &bn->vnic_info[i];

		if (vnic->flags & BNGE_VNIC_UCAST_FLAG) {
			int mem_size = (BNGE_MAX_L2_FLTRS - 1) * ETH_ALEN;

			vnic->uc_list = kmalloc(mem_size, GFP_KERNEL);
			if (!vnic->uc_list)
				goto err_free_vnic_attributes;
		}

		if (vnic->flags & BNGE_VNIC_MCAST_FLAG) {
			vnic->mc_list_size = BNGE_MAX_MC_ADDRS * ETH_ALEN;
			vnic->mc_list =
				dma_alloc_coherent(bd->dev,
						   vnic->mc_list_size,
						   &vnic->mc_list_mapping,
						   GFP_KERNEL);
			if (!vnic->mc_list)
				goto err_free_vnic_attributes;
		}

		/* Allocate rss table and hash key */
		if (bnge_alloc_vnic_rss_table(bn, vnic))
			goto err_free_vnic_attributes;
	}
	return 0;

err_free_vnic_attributes:
	bnge_free_vnic_attributes(bn);
	return -ENOMEM;
}

static int bnge_alloc_vnics(struct bnge_net *bn)
{
	int num_vnics = BNGE_BASE_VNICS;

	bn->vnic_info = kzalloc_objs(struct bnge_vnic_info, num_vnics);
	if (!bn->vnic_info)
		return -ENOMEM;

	bn->nr_vnics = num_vnics;

	return 0;
}

static void bnge_free_vnics(struct bnge_net *bn)
{
	kfree(bn->vnic_info);
	bn->vnic_info = NULL;
	bn->nr_vnics = 0;
}

static void bnge_free_ring_grps(struct bnge_net *bn)
{
	kfree(bn->grp_info);
	bn->grp_info = NULL;
}

static int bnge_init_ring_grps(struct bnge_net *bn)
{
	struct bnge_dev *bd = bn->bd;
	int i;

	bn->grp_info = kzalloc_objs(struct bnge_ring_grp_info, bd->nq_nr_rings);
	if (!bn->grp_info)
		return -ENOMEM;
	for (i = 0; i < bd->nq_nr_rings; i++) {
		bn->grp_info[i].fw_stats_ctx = INVALID_HW_RING_ID;
		bn->grp_info[i].fw_grp_id = INVALID_HW_RING_ID;
		bn->grp_info[i].rx_fw_ring_id = INVALID_HW_RING_ID;
		bn->grp_info[i].agg_fw_ring_id = INVALID_HW_RING_ID;
		bn->grp_info[i].nq_fw_ring_id = INVALID_HW_RING_ID;
	}
	/* NQ0 stays allocated in FW across open/close */
	bn->grp_info[0].nq_fw_ring_id =
		(u16)bn->nq0->nq_ring.ring_struct.fw_ring_id;

	return 0;
}

static void bnge_nq0_clear_rings(struct bnge_net *bn)
{
	bn->nq0->rx_ring = NULL;
	memset(bn->nq0->tx_ring, 0, sizeof(bn->nq0->tx_ring));
	bn->nq0->events = 0;
}

static void bnge_free_core(struct bnge_net *bn)
{
	bnge_free_vnic_attributes(bn);
	bnge_free_tx_rings(bn);
	bnge_free_rx_rings(bn);
	bnge_free_cp_rings(bn);
	bnge_free_nqs(bn);
	bnge_free_ring_stats(bn);
	bnge_free_ring_grps(bn);
	bnge_free_vnics(bn);

	/* Free non-user filters only */
	bnge_free_ntp_fltrs(bn, true);

	kfree(bn->tx_ring_map);
	bn->tx_ring_map = NULL;
	kfree(bn->tx_ring);
	bn->tx_ring = NULL;
	kfree(bn->rx_ring);
	bn->rx_ring = NULL;
	bnge_nq0_clear_rings(bn);
	kfree(bn->bnapi);
	bn->bnapi = NULL;
}

static int bnge_alloc_core(struct bnge_net *bn)
{
	struct bnge_dev *bd = bn->bd;
	int i, j, size, arr_size;
	int rc = -ENOMEM;
	void *bnapi;

	arr_size = L1_CACHE_ALIGN(sizeof(struct bnge_napi *) *
			bd->nq_nr_rings);
	size = L1_CACHE_ALIGN(sizeof(struct bnge_napi));
	bnapi = kzalloc(arr_size +
			size * (bd->nq_nr_rings - BNGE_FIRST_OPEN_NQ),
			GFP_KERNEL);
	if (!bnapi)
		return rc;

	bn->bnapi = bnapi;
	bnapi += arr_size;
	bn->bnapi[0] = bn->nq0;
	bnge_for_each_open_nq(i, bd) {
		bn->bnapi[i] = bnapi;
		bn->bnapi[i]->index = i;
		bn->bnapi[i]->bn = bn;
		bnapi += size;
	}

	bn->rx_ring = kzalloc_objs(struct bnge_rx_ring_info, bd->rx_nr_rings);
	if (!bn->rx_ring)
		goto err_free_bnapi;

	for (i = 0; i < bd->rx_nr_rings; i++) {
		struct bnge_rx_ring_info *rxr = &bn->rx_ring[i];

		rxr->rx_ring_struct.ring_mem.flags =
			BNGE_RMEM_RING_PTE_FLAG;
		rxr->rx_agg_ring_struct.ring_mem.flags =
			BNGE_RMEM_RING_PTE_FLAG;
		rxr->bnapi = bn->bnapi[i];
		bn->bnapi[i]->rx_ring = &bn->rx_ring[i];
	}

	bn->tx_ring = kzalloc_objs(struct bnge_tx_ring_info, bd->tx_nr_rings);
	if (!bn->tx_ring)
		goto err_free_rx_ring;

	bn->tx_ring_map = kcalloc(bd->tx_nr_rings, sizeof(u16),
				  GFP_KERNEL);
	if (!bn->tx_ring_map)
		goto err_free_tx_ring;

	if (bd->flags & BNGE_EN_SHARED_CHNL)
		j = 0;
	else
		j = bd->rx_nr_rings;

	for (i = 0; i < bd->tx_nr_rings; i++) {
		struct bnge_tx_ring_info *txr = &bn->tx_ring[i];
		struct bnge_napi *bnapi2;
		int k;

		txr->tx_ring_struct.ring_mem.flags = BNGE_RMEM_RING_PTE_FLAG;
		bn->tx_ring_map[i] = i;
		k = j + BNGE_RING_TO_TC_OFF(bd, i);

		bnapi2 = bn->bnapi[k];
		txr->txq_index = i;
		txr->tx_napi_idx =
			BNGE_RING_TO_TC(bd, txr->txq_index);
		bnapi2->tx_ring[txr->tx_napi_idx] = txr;
		txr->bnapi = bnapi2;
	}

	rc = bnge_alloc_ring_stats(bn);
	if (rc)
		goto err_free_tx_ring_map;

	bnge_init_stats(bn);

	rc = bnge_fltrs_mem(bn);
	if (rc)
		goto err_free_ring_stats;

	rc = bnge_alloc_vnics(bn);
	if (rc)
		goto err_free_ring_stats;

	rc = bnge_alloc_nqs(bn);
	if (rc)
		goto err_free_vnics;

	bnge_init_ring_struct(bn);

	rc = bnge_alloc_rx_rings(bn);
	if (rc)
		goto err_free_nqs;

	rc = bnge_alloc_tx_rings(bn);
	if (rc)
		goto err_free_rx_rings;

	rc = bnge_alloc_cp_rings(bn);
	if (rc)
		goto err_free_tx_rings;

	bn->vnic_info[BNGE_VNIC_DEFAULT].flags |= BNGE_VNIC_RSS_FLAG |
						  BNGE_VNIC_MCAST_FLAG |
						  BNGE_VNIC_UCAST_FLAG;
	bn->vnic_info[BNGE_VNIC_NTUPLE].flags |= BNGE_VNIC_RSS_FLAG |
						 BNGE_VNIC_NTUPLE_FLAG;

	rc = bnge_alloc_vnic_attributes(bn);
	if (rc)
		goto err_free_cp_rings;
	return 0;

err_free_cp_rings:
	bnge_free_cp_rings(bn);
err_free_tx_rings:
	bnge_free_tx_rings(bn);
err_free_rx_rings:
	bnge_free_rx_rings(bn);
err_free_nqs:
	bnge_free_nqs(bn);
err_free_vnics:
	bnge_free_vnics(bn);
err_free_ring_stats:
	bnge_free_ring_stats(bn);
err_free_tx_ring_map:
	kfree(bn->tx_ring_map);
	bn->tx_ring_map = NULL;
err_free_tx_ring:
	kfree(bn->tx_ring);
	bn->tx_ring = NULL;
err_free_rx_ring:
	kfree(bn->rx_ring);
	bn->rx_ring = NULL;
err_free_bnapi:
	bnge_nq0_clear_rings(bn);
	kfree(bn->bnapi);
	bn->bnapi = NULL;
	return rc;
}

u32 bnge_cp_ring_for_rx(struct bnge_rx_ring_info *rxr)
{
	return rxr->rx_cpr->ring_struct.fw_ring_id;
}

u32 bnge_cp_ring_for_tx(struct bnge_tx_ring_info *txr)
{
	return txr->tx_cpr->ring_struct.fw_ring_id;
}

static void bnge_db_nq_arm(struct bnge_net *bn,
			   struct bnge_db_info *db, u32 idx)
{
	bnge_writeq(bn->bd, db->db_key64 | DBR_TYPE_NQ_ARM |
		    DB_RING_IDX(db, idx), db->doorbell);
}

static void bnge_db_nq(struct bnge_net *bn, struct bnge_db_info *db, u32 idx)
{
	bnge_writeq(bn->bd, db->db_key64 | DBR_TYPE_NQ_MASK |
		    DB_RING_IDX(db, idx), db->doorbell);
}

static void bnge_db_cq(struct bnge_net *bn, struct bnge_db_info *db, u32 idx)
{
	bnge_writeq(bn->bd, db->db_key64 | DBR_TYPE_CQ_ARMALL |
		    DB_RING_IDX(db, idx), db->doorbell);
}

static int bnge_cp_num_to_irq_num(struct bnge_net *bn, int n)
{
	struct bnge_napi *bnapi = bn->bnapi[n];
	struct bnge_nq_ring_info *nqr;

	nqr = &bnapi->nq_ring;

	return nqr->ring_struct.map_idx;
}

static void bnge_init_cp_rings(struct bnge_net *bn)
{
	struct bnge_dev *bd = bn->bd;
	int i, j;

	for (i = 0; i < bd->nq_nr_rings; i++) {
		struct bnge_nq_ring_info *nqr = &bn->bnapi[i]->nq_ring;

		for (j = 0; j < nqr->cp_ring_count; j++) {
			struct bnge_cp_ring_info *cpr = &nqr->cp_ring_arr[j];

			cpr->ring_struct.fw_ring_id = INVALID_HW_RING_ID_32BIT;
		}
	}
}

static netmem_ref __bnge_alloc_rx_netmem(struct bnge_net *bn,
					 dma_addr_t *mapping,
					 struct bnge_rx_ring_info *rxr,
					 unsigned int *offset,
					 gfp_t gfp)
{
	netmem_ref netmem;

	if (PAGE_SIZE > BNGE_RX_PAGE_SIZE) {
		netmem = page_pool_alloc_frag_netmem(rxr->page_pool, offset,
						     BNGE_RX_PAGE_SIZE, gfp);
	} else {
		netmem = page_pool_alloc_netmems(rxr->page_pool, gfp);
		*offset = 0;
	}
	if (!netmem)
		return 0;

	*mapping = page_pool_get_dma_addr_netmem(netmem) + *offset;
	return netmem;
}

u8 *__bnge_alloc_rx_frag(struct bnge_net *bn, dma_addr_t *mapping,
			 struct bnge_rx_ring_info *rxr,
			 gfp_t gfp)
{
	unsigned int offset;
	struct page *page;

	page = page_pool_alloc_frag(rxr->head_pool, &offset,
				    bn->rx_buf_size, gfp);
	if (!page)
		return NULL;

	*mapping = page_pool_get_dma_addr(page) + bn->rx_dma_offset + offset;
	return page_address(page) + offset;
}

int bnge_alloc_rx_data(struct bnge_net *bn, struct bnge_rx_ring_info *rxr,
		       u16 prod, gfp_t gfp)
{
	struct bnge_sw_rx_bd *rx_buf = &rxr->rx_buf_ring[RING_RX(bn, prod)];
	struct rx_bd *rxbd;
	dma_addr_t mapping;
	u8 *data;

	rxbd = &rxr->rx_desc_ring[RX_RING(bn, prod)][RX_IDX(prod)];
	data = __bnge_alloc_rx_frag(bn, &mapping, rxr, gfp);
	if (!data)
		return -ENOMEM;

	rx_buf->data = data;
	rx_buf->data_ptr = data + bn->rx_offset;
	rx_buf->mapping = mapping;

	rxbd->rx_bd_haddr = cpu_to_le64(mapping);

	return 0;
}

static int bnge_alloc_one_rx_ring_bufs(struct bnge_net *bn,
				       struct bnge_rx_ring_info *rxr,
				       int ring_nr)
{
	u32 prod = rxr->rx_prod;
	int i, rc = 0;

	for (i = 0; i < bn->rx_ring_size; i++) {
		rc = bnge_alloc_rx_data(bn, rxr, prod, GFP_KERNEL);
		if (rc)
			break;
		prod = NEXT_RX(prod);
	}

	/* Abort if not a single buffer can be allocated */
	if (rc && !i) {
		netdev_err(bn->netdev,
			   "RX ring %d: allocated %d/%d buffers, abort\n",
			   ring_nr, i, bn->rx_ring_size);
		return rc;
	}

	rxr->rx_prod = prod;

	if (i < bn->rx_ring_size)
		netdev_warn(bn->netdev,
			    "RX ring %d: allocated %d/%d buffers, continuing\n",
			    ring_nr, i, bn->rx_ring_size);
	return 0;
}

u16 bnge_find_next_agg_idx(struct bnge_rx_ring_info *rxr, u16 idx)
{
	u16 next, max = rxr->rx_agg_bmap_size;

	next = find_next_zero_bit(rxr->rx_agg_bmap, max, idx);
	if (next >= max)
		next = find_first_zero_bit(rxr->rx_agg_bmap, max);
	return next;
}

int bnge_alloc_rx_netmem(struct bnge_net *bn,
			 struct bnge_rx_ring_info *rxr,
			 u16 prod, gfp_t gfp)
{
	struct bnge_sw_rx_agg_bd *rx_agg_buf;
	u16 sw_prod = rxr->rx_sw_agg_prod;
	unsigned int offset = 0;
	struct rx_bd *rxbd;
	dma_addr_t mapping;
	netmem_ref netmem;

	rxbd = &rxr->rx_agg_desc_ring[RX_AGG_RING(bn, prod)][RX_IDX(prod)];
	netmem = __bnge_alloc_rx_netmem(bn, &mapping, rxr, &offset, gfp);
	if (!netmem)
		return -ENOMEM;

	if (unlikely(test_bit(sw_prod, rxr->rx_agg_bmap)))
		sw_prod = bnge_find_next_agg_idx(rxr, sw_prod);

	__set_bit(sw_prod, rxr->rx_agg_bmap);
	rx_agg_buf = &rxr->rx_agg_buf_ring[sw_prod];
	rxr->rx_sw_agg_prod = RING_RX_AGG(bn, NEXT_RX_AGG(sw_prod));

	rx_agg_buf->netmem = netmem;
	rx_agg_buf->offset = offset;
	rx_agg_buf->mapping = mapping;
	rxbd->rx_bd_haddr = cpu_to_le64(mapping);
	rxbd->rx_bd_opaque = sw_prod;
	return 0;
}

static int bnge_alloc_one_agg_ring_bufs(struct bnge_net *bn,
					struct bnge_rx_ring_info *rxr,
					int ring_nr)
{
	u32 prod = rxr->rx_agg_prod;
	int i, rc = 0;

	for (i = 0; i < bn->rx_agg_ring_size; i++) {
		rc = bnge_alloc_rx_netmem(bn, rxr, prod, GFP_KERNEL);
		if (rc)
			break;
		prod = NEXT_RX_AGG(prod);
	}

	if (rc && i < MAX_SKB_FRAGS) {
		netdev_err(bn->netdev,
			   "Agg ring %d: allocated %d/%d buffers (min %d), abort\n",
			   ring_nr, i, bn->rx_agg_ring_size, MAX_SKB_FRAGS);
		goto err_free_one_agg_ring_bufs;
	}

	rxr->rx_agg_prod = prod;

	if (i < bn->rx_agg_ring_size)
		netdev_warn(bn->netdev,
			    "Agg ring %d: allocated %d/%d buffers, continuing\n",
			    ring_nr, i, bn->rx_agg_ring_size);
	return 0;

err_free_one_agg_ring_bufs:
	bnge_free_one_agg_ring_bufs(bn, rxr);
	return -ENOMEM;
}

static int bnge_alloc_one_tpa_info_data(struct bnge_net *bn,
					struct bnge_rx_ring_info *rxr)
{
	dma_addr_t mapping;
	u8 *data;
	int i;

	for (i = 0; i < bn->max_tpa; i++) {
		data = __bnge_alloc_rx_frag(bn, &mapping, rxr,
					    GFP_KERNEL);
		if (!data)
			goto err_free_tpa_info_data;

		rxr->rx_tpa[i].data = data;
		rxr->rx_tpa[i].data_ptr = data + bn->rx_offset;
		rxr->rx_tpa[i].mapping = mapping;
	}
	return 0;

err_free_tpa_info_data:
	bnge_free_one_tpa_info_data(bn, rxr);
	return -ENOMEM;
}

static int bnge_alloc_one_rx_ring_pair_bufs(struct bnge_net *bn, int ring_nr)
{
	struct bnge_rx_ring_info *rxr = &bn->rx_ring[ring_nr];
	int rc;

	rc = bnge_alloc_one_rx_ring_bufs(bn, rxr, ring_nr);
	if (rc)
		return rc;

	if (bnge_is_agg_reqd(bn->bd)) {
		rc = bnge_alloc_one_agg_ring_bufs(bn, rxr, ring_nr);
		if (rc)
			goto err_free_one_rx_ring_bufs;
	}

	if (rxr->rx_tpa) {
		rc = bnge_alloc_one_tpa_info_data(bn, rxr);
		if (rc)
			goto err_free_one_agg_ring_bufs;
	}

	return 0;

err_free_one_agg_ring_bufs:
	bnge_free_one_agg_ring_bufs(bn, rxr);
err_free_one_rx_ring_bufs:
	bnge_free_one_rx_ring_bufs(bn, rxr);
	return rc;
}

static void bnge_init_rxbd_pages(struct bnge_ring_struct *ring, u32 type)
{
	struct rx_bd **rx_desc_ring;
	u32 prod;
	int i;

	rx_desc_ring = (struct rx_bd **)ring->ring_mem.pg_arr;
	for (i = 0, prod = 0; i < ring->ring_mem.nr_pages; i++) {
		struct rx_bd *rxbd = rx_desc_ring[i];
		int j;

		for (j = 0; j < RX_DESC_CNT; j++, rxbd++, prod++) {
			rxbd->rx_bd_len_flags_type = cpu_to_le32(type);
			rxbd->rx_bd_opaque = prod;
		}
	}
}

static void bnge_init_one_rx_ring_rxbd(struct bnge_net *bn,
				       struct bnge_rx_ring_info *rxr)
{
	struct bnge_ring_struct *ring;
	u32 type;

	type = (bn->rx_buf_use_size << RX_BD_LEN_SHIFT) |
		RX_BD_TYPE_RX_PACKET_BD | RX_BD_FLAGS_EOP;

	if (NET_IP_ALIGN == 2)
		type |= RX_BD_FLAGS_SOP;

	ring = &rxr->rx_ring_struct;
	bnge_init_rxbd_pages(ring, type);
	ring->fw_ring_id = INVALID_HW_RING_ID_32BIT;
}

static void bnge_init_one_agg_ring_rxbd(struct bnge_net *bn,
					struct bnge_rx_ring_info *rxr)
{
	struct bnge_ring_struct *ring;
	u32 type;

	ring = &rxr->rx_agg_ring_struct;
	ring->fw_ring_id = INVALID_HW_RING_ID_32BIT;
	if (bnge_is_agg_reqd(bn->bd)) {
		type = ((u32)BNGE_RX_PAGE_SIZE << RX_BD_LEN_SHIFT) |
			RX_BD_TYPE_RX_AGG_BD | RX_BD_FLAGS_SOP;

		bnge_init_rxbd_pages(ring, type);
	}
}

static void bnge_init_one_rx_ring_pair(struct bnge_net *bn, int ring_nr)
{
	struct bnge_rx_ring_info *rxr;

	rxr = &bn->rx_ring[ring_nr];
	bnge_init_one_rx_ring_rxbd(bn, rxr);

	netif_queue_set_napi(bn->netdev, ring_nr, NETDEV_QUEUE_TYPE_RX,
			     &rxr->bnapi->napi);

	bnge_init_one_agg_ring_rxbd(bn, rxr);
}

static int bnge_alloc_rx_ring_pair_bufs(struct bnge_net *bn)
{
	int i, rc;

	for (i = 0; i < bn->bd->rx_nr_rings; i++) {
		rc = bnge_alloc_one_rx_ring_pair_bufs(bn, i);
		if (rc)
			goto err_free_rx_ring_pair_bufs;
	}
	return 0;

err_free_rx_ring_pair_bufs:
	bnge_free_rx_ring_pair_bufs(bn);
	return rc;
}

static void bnge_init_rx_rings(struct bnge_net *bn)
{
	int i;

#define BNGE_RX_OFFSET (NET_SKB_PAD + NET_IP_ALIGN)
#define BNGE_RX_DMA_OFFSET NET_SKB_PAD
	bn->rx_offset = BNGE_RX_OFFSET;
	bn->rx_dma_offset = BNGE_RX_DMA_OFFSET;

	for (i = 0; i < bn->bd->rx_nr_rings; i++)
		bnge_init_one_rx_ring_pair(bn, i);
}

static void bnge_init_tx_rings(struct bnge_net *bn)
{
	int i;

	bn->tx_wake_thresh = max(bn->tx_ring_size / 2, BNGE_MIN_TX_DESC_CNT);

	for (i = 0; i < bn->bd->tx_nr_rings; i++) {
		struct bnge_tx_ring_info *txr = &bn->tx_ring[i];
		struct bnge_ring_struct *ring = &txr->tx_ring_struct;

		ring->fw_ring_id = INVALID_HW_RING_ID_32BIT;

		netif_queue_set_napi(bn->netdev, i, NETDEV_QUEUE_TYPE_TX,
				     &txr->bnapi->napi);
	}
}

static void bnge_init_vnics(struct bnge_net *bn)
{
	struct bnge_vnic_info *vnic0 = &bn->vnic_info[BNGE_VNIC_DEFAULT];
	int i;

	for (i = 0; i < bn->nr_vnics; i++) {
		struct bnge_vnic_info *vnic = &bn->vnic_info[i];
		int j;

		vnic->fw_vnic_id = INVALID_HW_RING_ID;
		vnic->vnic_id = i;
		for (j = 0; j < BNGE_MAX_CTX_PER_VNIC; j++)
			vnic->fw_rss_cos_lb_ctx[j] = INVALID_HW_RING_ID;

		if (bn->vnic_info[i].rss_hash_key) {
			if (i == BNGE_VNIC_DEFAULT) {
				u8 *key = (void *)vnic->rss_hash_key;
				int k;

				memcpy(vnic->rss_hash_key, bn->rss_hash_key,
				       HW_HASH_KEY_SIZE);

				if (!bn->rss_hash_key_updated)
					continue;

				bn->rss_hash_key_updated = false;

				bn->toeplitz_prefix = 0;
				for (k = 0; k < 8; k++) {
					bn->toeplitz_prefix <<= 8;
					bn->toeplitz_prefix |= key[k];
				}
			} else {
				memcpy(vnic->rss_hash_key, vnic0->rss_hash_key,
				       HW_HASH_KEY_SIZE);
			}
		}
	}
}

static void bnge_set_db_mask(struct bnge_net *bn, struct bnge_db_info *db,
			     u32 ring_type)
{
	switch (ring_type) {
	case HWRM_RING_ALLOC_TX:
		db->db_ring_mask = bn->tx_ring_mask;
		break;
	case HWRM_RING_ALLOC_RX:
		db->db_ring_mask = bn->rx_ring_mask;
		break;
	case HWRM_RING_ALLOC_AGG:
		db->db_ring_mask = bn->rx_agg_ring_mask;
		break;
	case HWRM_RING_ALLOC_CMPL:
	case HWRM_RING_ALLOC_NQ:
		db->db_ring_mask = bn->cp_ring_mask;
		break;
	}
	db->db_epoch_mask = db->db_ring_mask + 1;
	db->db_epoch_shift = DBR_EPOCH_SFT - ilog2(db->db_epoch_mask);
}

static void bnge_set_db(struct bnge_net *bn, struct bnge_db_info *db,
			u32 ring_type, u32 map_idx, u32 xid)
{
	struct bnge_dev *bd = bn->bd;

	switch (ring_type) {
	case HWRM_RING_ALLOC_TX:
		db->db_key64 = DBR_PATH_L2 | DBR_TYPE_SQ;
		break;
	case HWRM_RING_ALLOC_RX:
	case HWRM_RING_ALLOC_AGG:
		db->db_key64 = DBR_PATH_L2 | DBR_TYPE_SRQ;
		break;
	case HWRM_RING_ALLOC_CMPL:
		db->db_key64 = DBR_PATH_L2;
		break;
	case HWRM_RING_ALLOC_NQ:
		db->db_key64 = DBR_PATH_L2;
		break;
	}
	db->db_key64 |= ((u64)xid << DBR_XID_SFT) | DBR_VALID;

	db->doorbell = bd->bar1 + bd->db_offset;
	bnge_set_db_mask(bn, db, ring_type);
}

static int bnge_hwrm_cp_ring_alloc(struct bnge_net *bn,
				   struct bnge_cp_ring_info *cpr)
{
	const u32 type = HWRM_RING_ALLOC_CMPL;
	struct bnge_napi *bnapi = cpr->bnapi;
	struct bnge_ring_struct *ring;
	u32 map_idx = bnapi->index;
	int rc;

	ring = &cpr->ring_struct;
	ring->handle = BNGE_SET_NQ_HDL(cpr);
	rc = hwrm_ring_alloc_send_msg(bn, ring, type, map_idx);
	if (rc)
		return rc;

	bnge_set_db(bn, &cpr->cp_db, type, map_idx, ring->fw_ring_id);
	bnge_db_cq(bn, &cpr->cp_db, cpr->cp_raw_cons);

	return 0;
}

static int bnge_hwrm_tx_ring_alloc(struct bnge_net *bn,
				   struct bnge_tx_ring_info *txr, u32 tx_idx)
{
	struct bnge_ring_struct *ring = &txr->tx_ring_struct;
	const u32 type = HWRM_RING_ALLOC_TX;
	int rc;

	rc = hwrm_ring_alloc_send_msg(bn, ring, type, tx_idx);
	if (rc)
		return rc;

	bnge_set_db(bn, &txr->tx_db, type, tx_idx, ring->fw_ring_id);

	return 0;
}

static int bnge_hwrm_rx_agg_ring_alloc(struct bnge_net *bn,
				       struct bnge_rx_ring_info *rxr)
{
	struct bnge_ring_struct *ring = &rxr->rx_agg_ring_struct;
	u32 type = HWRM_RING_ALLOC_AGG;
	struct bnge_dev *bd = bn->bd;
	u32 grp_idx = ring->grp_idx;
	u32 map_idx;
	int rc;

	map_idx = grp_idx + bd->rx_nr_rings;
	rc = hwrm_ring_alloc_send_msg(bn, ring, type, map_idx);
	if (rc)
		return rc;

	bnge_set_db(bn, &rxr->rx_agg_db, type, map_idx,
		    ring->fw_ring_id);
	bnge_db_write(bn->bd, &rxr->rx_agg_db, rxr->rx_agg_prod);
	bnge_db_write(bn->bd, &rxr->rx_db, rxr->rx_prod);
	bn->grp_info[grp_idx].agg_fw_ring_id = (u16)ring->fw_ring_id;

	return 0;
}

static int bnge_hwrm_rx_ring_alloc(struct bnge_net *bn,
				   struct bnge_rx_ring_info *rxr)
{
	struct bnge_ring_struct *ring = &rxr->rx_ring_struct;
	struct bnge_napi *bnapi = rxr->bnapi;
	u32 type = HWRM_RING_ALLOC_RX;
	u32 map_idx = bnapi->index;
	int rc;

	rc = hwrm_ring_alloc_send_msg(bn, ring, type, map_idx);
	if (rc)
		return rc;

	bnge_set_db(bn, &rxr->rx_db, type, map_idx, ring->fw_ring_id);
	bn->grp_info[map_idx].rx_fw_ring_id = (u16)ring->fw_ring_id;

	return 0;
}

static int bnge_hwrm_nq_alloc(struct bnge_net *bn, struct bnge_napi *bnapi)
{
	struct bnge_nq_ring_info *nqr = &bnapi->nq_ring;
	u32 type = HWRM_RING_ALLOC_NQ;
	struct bnge_ring_struct *ring;
	unsigned int vector;
	u32 map_idx;
	int rc;

	ring = &nqr->ring_struct;
	map_idx = ring->map_idx;

	vector = bn->bd->irq_tbl[map_idx].vector;
	disable_irq_nosync(vector);
	rc = hwrm_ring_alloc_send_msg(bn, ring, type, map_idx);
	if (rc) {
		enable_irq(vector);
		return rc;
	}
	bnge_set_db(bn, &nqr->nq_db, type, map_idx, ring->fw_ring_id);
	bnge_db_nq(bn, &nqr->nq_db, nqr->nq_raw_cons);
	enable_irq(vector);

	return 0;
}

static void bnge_hwrm_nq_free(struct bnge_net *bn, struct bnge_napi *bnapi)
{
	struct bnge_ring_struct *ring = &bnapi->nq_ring.ring_struct;

	if (ring->fw_ring_id == INVALID_HW_RING_ID_32BIT)
		return;

	hwrm_ring_free_send_msg(bn, ring, RING_FREE_REQ_RING_TYPE_NQ,
				INVALID_HW_RING_ID);
	ring->fw_ring_id = INVALID_HW_RING_ID_32BIT;
}

static int bnge_hwrm_ring_alloc(struct bnge_net *bn)
{
	struct bnge_dev *bd = bn->bd;
	bool agg_rings;
	int i, rc = 0;

	agg_rings = !!(bnge_is_agg_reqd(bd));
	bnge_for_each_open_nq(i, bd) {
		struct bnge_napi *bnapi = bn->bnapi[i];

		rc = bnge_hwrm_nq_alloc(bn, bnapi);
		if (rc)
			goto err_out;
		bn->grp_info[i].nq_fw_ring_id =
			(u16)bnapi->nq_ring.ring_struct.fw_ring_id;
	}

	for (i = 0; i < bd->tx_nr_rings; i++) {
		struct bnge_tx_ring_info *txr = &bn->tx_ring[i];

		rc = bnge_hwrm_cp_ring_alloc(bn, txr->tx_cpr);
		if (rc)
			goto err_out;
		rc = bnge_hwrm_tx_ring_alloc(bn, txr, i);
		if (rc)
			goto err_out;
	}

	for (i = 0; i < bd->rx_nr_rings; i++) {
		struct bnge_rx_ring_info *rxr = &bn->rx_ring[i];
		struct bnge_cp_ring_info *cpr;
		struct bnge_ring_struct *ring;
		struct bnge_napi *bnapi;
		u32 map_idx, type;

		rc = bnge_hwrm_rx_ring_alloc(bn, rxr);
		if (rc)
			goto err_out;
		/* If we have agg rings, post agg buffers first. */
		if (!agg_rings)
			bnge_db_write(bn->bd, &rxr->rx_db, rxr->rx_prod);

		cpr = rxr->rx_cpr;
		bnapi = rxr->bnapi;
		type = HWRM_RING_ALLOC_CMPL;
		map_idx = bnapi->index;

		ring = &cpr->ring_struct;
		ring->handle = BNGE_SET_NQ_HDL(cpr);
		rc = hwrm_ring_alloc_send_msg(bn, ring, type, map_idx);
		if (rc)
			goto err_out;
		bnge_set_db(bn, &cpr->cp_db, type, map_idx,
			    ring->fw_ring_id);
		bnge_db_cq(bn, &cpr->cp_db, cpr->cp_raw_cons);
	}

	if (agg_rings) {
		for (i = 0; i < bd->rx_nr_rings; i++) {
			rc = bnge_hwrm_rx_agg_ring_alloc(bn, &bn->rx_ring[i]);
			if (rc)
				goto err_out;
		}
	}
err_out:
	return rc;
}

static bool bnge_mc_list_updated(struct bnge_net *bn, u32 *rx_mask,
				 const struct netdev_hw_addr_list *mc)
{
	struct bnge_vnic_info *vnic = &bn->vnic_info[BNGE_VNIC_DEFAULT];
	struct netdev_hw_addr *ha;
	int mc_count = 0, off = 0;
	bool update = false;
	u8 *haddr;

	netdev_hw_addr_list_for_each(ha, mc) {
		if (mc_count >= BNGE_MAX_MC_ADDRS) {
			*rx_mask |= CFA_L2_SET_RX_MASK_REQ_MASK_ALL_MCAST;
			vnic->mc_list_count = 0;
			return false;
		}
		haddr = ha->addr;
		if (!ether_addr_equal(haddr, vnic->mc_list + off)) {
			memcpy(vnic->mc_list + off, haddr, ETH_ALEN);
			update = true;
		}
		off += ETH_ALEN;
		mc_count++;
	}
	if (mc_count)
		*rx_mask |= CFA_L2_SET_RX_MASK_REQ_MASK_MCAST;

	if (mc_count != vnic->mc_list_count) {
		vnic->mc_list_count = mc_count;
		update = true;
	}
	return update;
}

static bool bnge_uc_list_updated(struct bnge_net *bn,
				 const struct netdev_hw_addr_list *uc)
{
	struct bnge_vnic_info *vnic = &bn->vnic_info[BNGE_VNIC_DEFAULT];
	struct net_device *dev = bn->netdev;
	struct netdev_hw_addr *ha;
	int off = 0, count = 0;

	netdev_hw_addr_list_for_each(ha, uc) {
		if (ether_addr_equal(ha->addr, dev->dev_addr))
			continue;
		if (count >= vnic->uc_filter_count - 1)
			return true;
		if (!ether_addr_equal(ha->addr, vnic->uc_list + off))
			return true;
		off += ETH_ALEN;
		count++;
	}
	return count != vnic->uc_filter_count - 1;
}

static bool bnge_promisc_ok(struct bnge_net *bn)
{
	return true;
}

static int bnge_cfg_rx_mode(struct bnge_net *bn, struct netdev_hw_addr_list *uc,
			    bool uc_update, bool snapshot)
{
	struct bnge_vnic_info *vnic = &bn->vnic_info[BNGE_VNIC_DEFAULT];
	struct net_device *dev = bn->netdev;
	int i, off = 0, rc, uc_count = 0;
	struct bnge_dev *bd = bn->bd;
	struct netdev_hw_addr *ha;
	int l2_free;

	if (!uc_update)
		goto skip_uc;

	for (i = 1; i < vnic->uc_filter_count; i++) {
		struct bnge_l2_filter *fltr = vnic->l2_filters[i];

		if (!fltr)
			continue;
		bnge_hwrm_l2_filter_free(bd, fltr);
		bnge_del_l2_filter_rcu(bn, fltr);
	}

	vnic->uc_filter_count = 1;

	if (!snapshot)
		netif_addr_lock_bh(dev);
	/* dev_addr is already programmed as L2 filter 0, so it takes neither a
	 * uc_list slot nor an l2_filters[] slot. Count the entries that go to
	 * the fill loop below (and bnge_uc_list_updated()). An address that a
	 * user ETHER_FLOW rule already serves gets -EEXIST there and needs no
	 * filter of its own, but it is counted here and its rule's filter is
	 * already taken from l2_free. Such addresses are counted twice, so the
	 * VNIC can go promiscuous earlier than needed.
	 */
	netdev_hw_addr_list_for_each(ha, uc)
		if (!ether_addr_equal(ha->addr, dev->dev_addr))
			uc_count++;
	/* The unicast addresses and the user ETHER_FLOW rules share the L2
	 * filters. Receive the addresses that do not fit in promiscuous mode.
	 * The firmware supports many more L2 filters than BNGE_MAX_L2_FLTRS,
	 * so it is not expected to refuse a filter in the loop below.
	 */
	l2_free = BNGE_MAX_L2_FLTRS -
		  bitmap_weight(bn->l2_fltr_bmap, BNGE_MAX_L2_FLTRS);
	if (uc_count > BNGE_MAX_L2_FLTRS - 1 || uc_count > l2_free) {
		vnic->rx_mask |= CFA_L2_SET_RX_MASK_REQ_MASK_PROMISCUOUS;
	} else {
		netdev_hw_addr_list_for_each(ha, uc) {
			if (ether_addr_equal(ha->addr, dev->dev_addr))
				continue;
			memcpy(vnic->uc_list + off, ha->addr, ETH_ALEN);
			off += ETH_ALEN;
			vnic->uc_filter_count++;
		}
	}
	if (!snapshot)
		netif_addr_unlock_bh(dev);

	for (i = 1, off = 0; i < vnic->uc_filter_count; i++, off += ETH_ALEN) {
		rc = bnge_hwrm_set_vnic_filter(bn, 0, i, vnic->uc_list + off);
		if (rc == -EEXIST) {
			/* Already delivered by a user L2 rule */
			vnic->l2_filters[i] = NULL;
			continue;
		}
		if (rc) {
			if (rc == -EAGAIN)
				netdev_warn(dev, "FW busy while setting vnic filter, will retry\n");
			else
				netdev_err(dev, "HWRM vnic filter failure rc: %d\n",
					   rc);
			vnic->uc_filter_count = i;
			return rc;
		}
	}

skip_uc:
	if ((vnic->rx_mask & CFA_L2_SET_RX_MASK_REQ_MASK_PROMISCUOUS) &&
	    !bnge_promisc_ok(bn))
		vnic->rx_mask &= ~CFA_L2_SET_RX_MASK_REQ_MASK_PROMISCUOUS;
	rc = bnge_hwrm_cfa_l2_set_rx_mask(bd, vnic);
	if (rc && (vnic->rx_mask & CFA_L2_SET_RX_MASK_REQ_MASK_MCAST)) {
		netdev_info(dev, "Failed setting MC filters rc: %d, turning on ALL_MCAST mode\n",
			    rc);
		vnic->rx_mask &= ~CFA_L2_SET_RX_MASK_REQ_MASK_MCAST;
		vnic->rx_mask |= CFA_L2_SET_RX_MASK_REQ_MASK_ALL_MCAST;
		vnic->mc_list_count = 0;
		rc = bnge_hwrm_cfa_l2_set_rx_mask(bd, vnic);
	}
	if (rc) {
		if (rc == -EAGAIN) {
			netdev_warn(dev, "FW busy while setting l2 rx mask in CFA, will retry\n");
			vnic->rx_mask &= ~BNGE_RX_MASK_CFG_FLAGS;
		} else {
			netdev_err(dev, "HWRM CFA L2 rx mask failure rc: %d\n",
				   rc);
		}
	}

	return rc;
}

static int bnge_set_rx_mode(struct net_device *dev,
			    struct netdev_hw_addr_list *uc,
			    struct netdev_hw_addr_list *mc)
{
	struct bnge_net *bn = netdev_priv(dev);
	struct bnge_vnic_info *vnic;
	bool mc_update = false;
	bool uc_update;
	u32 mask;

	if (!test_bit(BNGE_STATE_OPEN, &bn->bd->state))
		return 0;

	vnic = &bn->vnic_info[BNGE_VNIC_DEFAULT];
	mask = vnic->rx_mask;
	mask &= ~BNGE_RX_MASK_CFG_FLAGS;

	if (dev->flags & IFF_PROMISC)
		mask |= CFA_L2_SET_RX_MASK_REQ_MASK_PROMISCUOUS;

	uc_update = bnge_uc_list_updated(bn, uc);

	if (dev->flags & IFF_BROADCAST)
		mask |= CFA_L2_SET_RX_MASK_REQ_MASK_BCAST;
	if (dev->flags & IFF_ALLMULTI) {
		mask |= CFA_L2_SET_RX_MASK_REQ_MASK_ALL_MCAST;
		vnic->mc_list_count = 0;
	} else if (dev->flags & IFF_MULTICAST) {
		mc_update = bnge_mc_list_updated(bn, &mask, mc);
	}

	if (mask != vnic->rx_mask || uc_update || mc_update) {
		vnic->rx_mask = mask;
		return bnge_cfg_rx_mode(bn, uc, uc_update, true);
	}

	return 0;
}

static void bnge_disable_int(struct bnge_net *bn)
{
	struct bnge_dev *bd = bn->bd;
	int i;

	if (!bn->bnapi)
		return;

	for (i = 0; i < bd->nq_nr_rings; i++) {
		struct bnge_napi *bnapi = bn->bnapi[i];
		struct bnge_nq_ring_info *nqr;
		struct bnge_ring_struct *ring;

		nqr = &bnapi->nq_ring;
		ring = &nqr->ring_struct;

		if (ring->fw_ring_id != INVALID_HW_RING_ID_32BIT)
			bnge_db_nq(bn, &nqr->nq_db, nqr->nq_raw_cons);
	}
}

static void bnge_disable_int_sync(struct bnge_net *bn)
{
	struct bnge_dev *bd = bn->bd;
	int i;

	bnge_disable_int(bn);
	for (i = 0; i < bd->nq_nr_rings; i++) {
		int map_idx = bnge_cp_num_to_irq_num(bn, i);

		synchronize_irq(bd->irq_tbl[map_idx].vector);
	}
}

static void bnge_enable_int(struct bnge_net *bn)
{
	struct bnge_dev *bd = bn->bd;
	int i;

	for (i = 0; i < bd->nq_nr_rings; i++) {
		struct bnge_napi *bnapi = bn->bnapi[i];
		struct bnge_nq_ring_info *nqr;

		nqr = &bnapi->nq_ring;
		bnge_db_nq_arm(bn, &nqr->nq_db, nqr->nq_raw_cons);
	}
}

static void bnge_disable_napi(struct bnge_net *bn)
{
	struct bnge_dev *bd = bn->bd;
	int i;

	if (test_and_set_bit(BNGE_STATE_NAPI_DISABLED, &bn->state))
		return;

	for (i = 0; i < bd->nq_nr_rings; i++) {
		struct bnge_napi *bnapi = bn->bnapi[i];

		napi_disable_locked(&bnapi->napi);
	}

	synchronize_net();
}

static void bnge_enable_napi(struct bnge_net *bn)
{
	struct bnge_dev *bd = bn->bd;
	int i;

	clear_bit(BNGE_STATE_NAPI_DISABLED, &bn->state);
	for (i = 0; i < bd->nq_nr_rings; i++) {
		struct bnge_napi *bnapi = bn->bnapi[i];

		bnapi->in_reset = false;
		bnapi->tx_fault = 0;

		napi_enable_locked(&bnapi->napi);
	}
}

static void bnge_hwrm_vnic_free(struct bnge_net *bn)
{
	int i;

	for (i = 0; i < bn->nr_vnics; i++)
		bnge_hwrm_vnic_free_one(bn->bd, &bn->vnic_info[i]);
}

static void bnge_hwrm_vnic_ctx_free(struct bnge_net *bn)
{
	int i, j;

	for (i = 0; i < bn->nr_vnics; i++) {
		struct bnge_vnic_info *vnic = &bn->vnic_info[i];

		for (j = 0; j < BNGE_MAX_CTX_PER_VNIC; j++) {
			if (vnic->fw_rss_cos_lb_ctx[j] != INVALID_HW_RING_ID)
				bnge_hwrm_vnic_ctx_free_one(bn->bd, vnic, j);
		}
	}
	bn->rsscos_nr_ctxs = 0;
}

static void bnge_hwrm_clear_vnic_filter(struct bnge_net *bn)
{
	struct bnge_vnic_info *vnic = &bn->vnic_info[BNGE_VNIC_DEFAULT];
	int i;

	for (i = 0; i < vnic->uc_filter_count; i++) {
		struct bnge_l2_filter *fltr = vnic->l2_filters[i];

		if (!fltr)
			continue;
		bnge_hwrm_l2_filter_free(bn->bd, fltr);
		bnge_del_l2_filter_rcu(bn, fltr);
	}

	vnic->uc_filter_count = 0;
}

/* User ETHER_FLOW rules are L2 filters whose destination is the NTUPLE VNIC.
 * Free them in firmware before that VNIC goes away, as is done for the
 * default VNIC filters. The rules stay in usr_fltr_list and are programmed
 * again by bnge_cfg_usr_fltrs() on the next open.
 */
static void bnge_hwrm_clear_usr_l2_fltrs(struct bnge_net *bn)
{
	struct bnge_filter_base *fltr;

	list_for_each_entry(fltr, &bn->usr_fltr_list, list_node) {
		if (fltr->type != BNGE_FLTR_TYPE_L2 ||
		    !test_and_clear_bit(BNGE_FLTR_VALID, &fltr->state))
			continue;
		bnge_hwrm_l2_filter_free(bn->bd,
					 container_of(fltr,
						      struct bnge_l2_filter,
						      base));
	}
}

static void bnge_clear_vnic(struct bnge_net *bn)
{
	bnge_hwrm_clear_usr_l2_fltrs(bn);
	bnge_hwrm_clear_vnic_filter(bn);
	bnge_hwrm_vnic_free(bn);
	bnge_hwrm_vnic_ctx_free(bn);
}

static void bnge_hwrm_rx_ring_free(struct bnge_net *bn,
				   struct bnge_rx_ring_info *rxr,
				   bool close_path)
{
	struct bnge_ring_struct *ring = &rxr->rx_ring_struct;
	u32 grp_idx = rxr->bnapi->index;
	u32 cmpl_ring_id;

	if (ring->fw_ring_id == INVALID_HW_RING_ID_32BIT)
		return;

	cmpl_ring_id = bnge_cp_ring_for_rx(rxr);
	hwrm_ring_free_send_msg(bn, ring,
				RING_FREE_REQ_RING_TYPE_RX,
				close_path ? cmpl_ring_id :
				INVALID_HW_RING_ID);
	ring->fw_ring_id = INVALID_HW_RING_ID_32BIT;
	bn->grp_info[grp_idx].rx_fw_ring_id = INVALID_HW_RING_ID;
}

static void bnge_hwrm_rx_agg_ring_free(struct bnge_net *bn,
				       struct bnge_rx_ring_info *rxr,
				       bool close_path)
{
	struct bnge_ring_struct *ring = &rxr->rx_agg_ring_struct;
	u32 grp_idx = rxr->bnapi->index;
	u32 cmpl_ring_id;

	if (ring->fw_ring_id == INVALID_HW_RING_ID_32BIT)
		return;

	cmpl_ring_id = bnge_cp_ring_for_rx(rxr);
	hwrm_ring_free_send_msg(bn, ring, RING_FREE_REQ_RING_TYPE_RX_AGG,
				close_path ? cmpl_ring_id :
				INVALID_HW_RING_ID);
	ring->fw_ring_id = INVALID_HW_RING_ID_32BIT;
	bn->grp_info[grp_idx].agg_fw_ring_id = INVALID_HW_RING_ID;
}

static void bnge_hwrm_tx_ring_free(struct bnge_net *bn,
				   struct bnge_tx_ring_info *txr,
				   bool close_path)
{
	struct bnge_ring_struct *ring = &txr->tx_ring_struct;
	u32 cmpl_ring_id;

	if (ring->fw_ring_id == INVALID_HW_RING_ID_32BIT)
		return;

	cmpl_ring_id = close_path ? bnge_cp_ring_for_tx(txr) :
		       INVALID_HW_RING_ID;
	hwrm_ring_free_send_msg(bn, ring, RING_FREE_REQ_RING_TYPE_TX,
				cmpl_ring_id);
	ring->fw_ring_id = INVALID_HW_RING_ID_32BIT;
}

static void bnge_hwrm_cp_ring_free(struct bnge_net *bn,
				   struct bnge_cp_ring_info *cpr)
{
	struct bnge_ring_struct *ring;

	ring = &cpr->ring_struct;
	if (ring->fw_ring_id == INVALID_HW_RING_ID_32BIT)
		return;

	hwrm_ring_free_send_msg(bn, ring, RING_FREE_REQ_RING_TYPE_L2_CMPL,
				INVALID_HW_RING_ID);
	ring->fw_ring_id = INVALID_HW_RING_ID_32BIT;
}

static void bnge_hwrm_ring_free(struct bnge_net *bn, bool close_path)
{
	struct bnge_dev *bd = bn->bd;
	int i;

	if (!bn->bnapi)
		return;

	for (i = 0; i < bd->tx_nr_rings; i++)
		bnge_hwrm_tx_ring_free(bn, &bn->tx_ring[i], close_path);

	for (i = 0; i < bd->rx_nr_rings; i++) {
		bnge_hwrm_rx_ring_free(bn, &bn->rx_ring[i], close_path);
		bnge_hwrm_rx_agg_ring_free(bn, &bn->rx_ring[i], close_path);
	}

	/* Keep after ring frees: their HWRM completions need NAPI. */
	if (close_path)
		bnge_disable_napi(bn);

	/* The completion rings are about to be freed.  After that the
	 * IRQ doorbell will not work anymore.  So we need to disable
	 * IRQ here.
	 */
	bnge_disable_int_sync(bn);

	for (i = 0; i < bd->nq_nr_rings; i++) {
		struct bnge_nq_ring_info *nqr = &bn->bnapi[i]->nq_ring;
		int j;

		for (j = 0; j < nqr->cp_ring_count && nqr->cp_ring_arr; j++)
			bnge_hwrm_cp_ring_free(bn, &nqr->cp_ring_arr[j]);
	}

	bnge_for_each_open_nq(i, bd) {
		bnge_hwrm_nq_free(bn, bn->bnapi[i]);
		bn->grp_info[i].nq_fw_ring_id = INVALID_HW_RING_ID;
	}
}

static void bnge_setup_msix(struct bnge_net *bn)
{
	struct net_device *dev = bn->netdev;
	struct bnge_dev *bd = bn->bd;
	int len, i;

	len = sizeof(bd->irq_tbl[0].name);
	bnge_for_each_open_nq(i, bd) {
		int map_idx = bnge_cp_num_to_irq_num(bn, i);
		char *attr;

		if (bd->flags & BNGE_EN_SHARED_CHNL)
			attr = "TxRx";
		else if (i < bd->rx_nr_rings)
			attr = "rx";
		else
			attr = "tx";

		snprintf(bd->irq_tbl[map_idx].name, len, "%s-%s-%d", dev->name,
			 attr, i);
		bd->irq_tbl[map_idx].handler = bnge_msix;
	}
}

static int bnge_setup_interrupts(struct bnge_net *bn)
{
	struct net_device *dev = bn->netdev;
	struct bnge_dev *bd = bn->bd;
	int rc;

	bnge_setup_msix(bn);

	rc = netif_set_real_num_queues(dev, bd->tx_nr_rings, bd->rx_nr_rings);
	if (rc)
		return rc;

#ifdef CONFIG_RFS_ACCEL
	if (bn->priv_flags & BNGE_NET_EN_NTUPLE) {
		struct cpu_rmap *rmap = alloc_irq_cpu_rmap(bd->rx_nr_rings);

		if (!rmap)
			netdev_warn(dev, "Unable to allocate the CPU rmap, aRFS disabled\n");
		/* Publish under rmap_lock: the NQ0 notifier reads it. */
		mutex_lock(&bn->rmap_lock);
		dev->rx_cpu_rmap = rmap;
		mutex_unlock(&bn->rmap_lock);
	}
#endif

	return rc;
}

static void bnge_hwrm_resource_free(struct bnge_net *bn, bool close_path)
{
	bnge_clear_vnic(bn);
	bnge_hwrm_ring_free(bn, close_path);
	bnge_hwrm_stat_ctx_free(bn);
}

#ifdef CONFIG_RFS_ACCEL
/* The aRFS cpu_rmap is indexed by RX ring number. The affinity notifier updates
 * the rmap entry of a ring whenever the affinity of its IRQ changes, and
 * bnge_nq0_seed_cpu_rmap() writes the first entry of ring 0 at open, from the
 * affinity of NQ0 that the notifier kept in bn->nq0_aff. The notifier does not
 * touch @cpu_mask, which only holds the affinity hint of the IRQ.
 * bn->rmap_lock orders both writers against each other and against
 * bnge_free_cpu_rmap() tearing the rmap down, which matters because NQ0's
 * notifier is persistent (probe to remove) and can fire while the interface is
 * down.
 */
static void bnge_irq_affinity_notify(struct irq_affinity_notify *notify,
				     const cpumask_t *mask)
{
	struct bnge_irq *irq = container_of(notify, struct bnge_irq,
					    affinity_notify);
	struct bnge_net *bn = irq->bn;
	struct cpu_rmap *rmap;
	int rc;

	mutex_lock(&bn->rmap_lock);
	/* Keep the mask of NQ0 even if there is no rmap, so that the seed at
	 * the next open does not depend on a move being already applied.
	 */
	if (!irq->ring_nr) {
		cpumask_copy(&bn->nq0_aff, mask);
		bn->nq0_aff_valid = true;
	}
	rmap = bn->netdev->rx_cpu_rmap;
	if (rmap && irq->ring_nr < bn->bd->rx_nr_rings) {
		rc = cpu_rmap_update(rmap, irq->ring_nr, mask);
		if (rc)
			netdev_warn(bn->netdev,
				    "aRFS rmap update failed: %d\n", rc);
	}
	mutex_unlock(&bn->rmap_lock);
}

static void bnge_irq_affinity_release(struct kref *ref)
{
	/* The bnge_irq and its notifier are owned by irq_tbl, nothing to do. */
}

static void bnge_register_irq_notifier(struct bnge_net *bn,
				       struct bnge_irq *irq)
{
	struct irq_affinity_notify *notify = &irq->affinity_notify;
	int rc;

	irq->bn = bn;
	notify->irq = irq->vector;
	notify->notify = bnge_irq_affinity_notify;
	notify->release = bnge_irq_affinity_release;
	rc = irq_set_affinity_notifier(irq->vector, notify);
	if (rc)
		netdev_warn(bn->netdev,
			    "Set affinity notifier failed, IRQ = %d: %d\n",
			    irq->vector, rc);
}

static void bnge_release_irq_notifier(struct bnge_irq *irq)
{
	/* Cancels any pending notify work, so it cannot touch the rmap after
	 * this returns.
	 */
	irq_set_affinity_notifier(irq->vector, NULL);
}

/* set_rps_cpu() reads rx_cpu_rmap under rcu_read_lock(). Hide the pointer so
 * that new readers do not see it, wait for the readers that already loaded it,
 * and serialise against the affinity notifier via rmap_lock before the rmap is
 * freed. set_rps_cpu() loads the pointer twice with plain loads, so a reader
 * that is between the two loads is not covered; that has to be fixed in the
 * core.
 */
static void bnge_free_cpu_rmap(struct bnge_net *bn)
{
	struct cpu_rmap *rmap;

	mutex_lock(&bn->rmap_lock);
	rmap = bn->netdev->rx_cpu_rmap;
	WRITE_ONCE(bn->netdev->rx_cpu_rmap, NULL);
	mutex_unlock(&bn->rmap_lock);

	if (!rmap)
		return;

	synchronize_net();
	free_irq_cpu_rmap(rmap);
}

static void bnge_nq0_seed_cpu_rmap(struct bnge_net *bn)
{
	const struct cpumask *mask;
	unsigned int vector;
	u16 map_idx;
	int rc;

	map_idx = bn->nq0->nq_ring.ring_struct.map_idx;
	vector = bn->bd->irq_tbl[map_idx].vector;

	mutex_lock(&bn->rmap_lock);
	/* Prefer the mask reported by the notifier. The IRQ core may still
	 * hold a newer affinity of NQ0 as a pending move that the applied
	 * mask does not show yet.
	 */
	if (bn->nq0_aff_valid)
		mask = &bn->nq0_aff;
	else
		mask = irq_get_affinity_mask(vector);
	if (bn->netdev->rx_cpu_rmap && mask) {
		rc = cpu_rmap_update(bn->netdev->rx_cpu_rmap, 0, mask);
		if (rc)
			netdev_warn(bn->netdev,
				    "aRFS rmap seed failed: %d\n", rc);
	}
	mutex_unlock(&bn->rmap_lock);
}
#else
static void bnge_register_irq_notifier(struct bnge_net *bn,
				       struct bnge_irq *irq)
{
}

static void bnge_release_irq_notifier(struct bnge_irq *irq)
{
}

static void bnge_free_cpu_rmap(struct bnge_net *bn)
{
}

static void bnge_nq0_seed_cpu_rmap(struct bnge_net *bn)
{
}
#endif

static void bnge_nq_free_irq(struct bnge_net *bn, struct bnge_napi *bnapi)
{
	int map_idx = bnapi->nq_ring.ring_struct.map_idx;
	struct bnge_irq *irq = &bn->bd->irq_tbl[map_idx];

	if (irq->requested) {
		/* Drop the affinity notifier before freeing the IRQ and the
		 * rmap.
		 */
		bnge_release_irq_notifier(irq);
		if (irq->have_cpumask) {
			irq_update_affinity_hint(irq->vector, NULL);
			free_cpumask_var(irq->cpu_mask);
			irq->have_cpumask = 0;
		}
		free_irq(irq->vector, bnapi);
	}

	irq->requested = 0;
}

static int bnge_nq_request_irq(struct bnge_net *bn, struct bnge_napi *bnapi)
{
	int map_idx = bnapi->nq_ring.ring_struct.map_idx;
	struct bnge_dev *bd = bn->bd;
	struct bnge_irq *irq;
	int rc;

	irq = &bd->irq_tbl[map_idx];

	rc = request_irq(irq->vector, irq->handler, 0, irq->name, bnapi);
	if (rc)
		return rc;

	irq->requested = 1;
	irq->ring_nr = bnapi->index;

	/* The affinity notifier keeps the aRFS rmap entry of this ring
	 * current. It does not use cpu_mask, so install it independent of
	 * the allocation of the hint mask below. NQ0 is requested at probe,
	 * when it has no rx_ring yet, and its notifier must exist from then
	 * on.
	 */
	if (bnapi->rx_ring || bnapi == bn->nq0)
		bnge_register_irq_notifier(bn, irq);

	if (zalloc_cpumask_var(&irq->cpu_mask, GFP_KERNEL)) {
		int numa_node = dev_to_node(&bd->pdev->dev);

		irq->have_cpumask = 1;
		cpumask_set_cpu(cpumask_local_spread(bnapi->index, numa_node),
				irq->cpu_mask);
		if (irq_set_affinity_and_hint(irq->vector, irq->cpu_mask))
			bnge_warn(bd, "Set affinity failed, IRQ = %d\n",
				  irq->vector);
	} else {
		bnge_warn(bd, "No affinity hint mask, IRQ = %d\n",
			  irq->vector);
	}
	return 0;
}

static void bnge_free_irq(struct bnge_net *bn)
{
	struct bnge_dev *bd = bn->bd;
	int i;

	/* Release the open NQ notifiers (and their IRQs) before the rmap, so no
	 * notify work can reference it while it is freed. NQ0's notifier is
	 * persistent and is serialised against the free via rmap_lock instead.
	 */
	bnge_for_each_open_nq(i, bd)
		bnge_nq_free_irq(bn, bn->bnapi[i]);

	bnge_free_cpu_rmap(bn);
}

static int bnge_request_irq(struct bnge_net *bn)
{
	struct bnge_dev *bd = bn->bd;
	int i, rc;

	rc = bnge_setup_interrupts(bn);
	if (rc) {
		netdev_err(bn->netdev, "bnge_setup_interrupts err: %d\n", rc);
		return rc;
	}

	/* NQ0 is persistent (requested at probe) and is not one of the open NQs
	 * below, so it is not re-requested here and its affinity is left
	 * untouched. Seed the freshly allocated rmap entry of RX ring 0 from
	 * the current affinity of NQ0.
	 */
	bnge_nq0_seed_cpu_rmap(bn);

	bnge_for_each_open_nq(i, bd) {
		rc = bnge_nq_request_irq(bn, bn->bnapi[i]);
		if (rc)
			goto err_free_irq;
	}
	return 0;

err_free_irq:
	bnge_free_irq(bn);
	return rc;
}

static int bnge_set_tpa(struct bnge_net *bn, bool set_tpa)
{
	u32 tpa_flags = 0;
	int rc, i;

	if (set_tpa)
		tpa_flags = bn->priv_flags & BNGE_NET_EN_TPA;
	else if (BNGE_NO_FW_ACCESS(bn->bd))
		return 0;
	for (i = 0; i < bn->nr_vnics; i++) {
		rc = bnge_hwrm_vnic_set_tpa(bn->bd, &bn->vnic_info[i],
					    tpa_flags);
		if (rc) {
			netdev_err(bn->netdev, "hwrm vnic set tpa failure rc for vnic %d: %x\n",
				   i, rc);
			return rc;
		}
	}
	return 0;
}

static int bnge_init_chip(struct bnge_net *bn)
{
	struct bnge_vnic_info *vnic = &bn->vnic_info[BNGE_VNIC_DEFAULT];
	struct bnge_dev *bd = bn->bd;
	int rc;

#define BNGE_DEF_STATS_COAL_TICKS	 1000000
	bn->stats_coal_ticks = BNGE_DEF_STATS_COAL_TICKS;

	rc = bnge_hwrm_stat_ctx_alloc(bn);
	if (rc) {
		netdev_err(bn->netdev, "hwrm stat ctx alloc failure rc: %d\n", rc);
		goto err_out;
	}

	rc = bnge_hwrm_ring_alloc(bn);
	if (rc) {
		netdev_err(bn->netdev, "hwrm ring alloc failure rc: %d\n", rc);
		goto err_out;
	}

	rc = bnge_hwrm_vnic_alloc(bd, vnic, bd->rx_nr_rings);
	if (rc) {
		netdev_err(bn->netdev, "hwrm vnic alloc failure rc: %d\n", rc);
		goto err_out;
	}

	rc = bnge_setup_vnic(bn, vnic);
	if (rc)
		goto err_out;

	rc = bnge_alloc_rfs_vnic(bn);
	if (rc) {
		netdev_err(bn->netdev,
			   "hwrm aRFS vnic alloc failure rc: %d\n", rc);
		goto err_out;
	}

	if (bn->priv_flags & BNGE_NET_EN_TPA) {
		rc = bnge_set_tpa(bn, true);
		if (rc)
			goto err_out;
	}

	/* Filter for default vnic 0 */
	rc = bnge_hwrm_set_vnic_filter(bn, 0, 0, bn->netdev->dev_addr);
	if (rc) {
		netdev_err(bn->netdev, "HWRM vnic filter failure rc: %d\n", rc);
		goto err_out;
	}
	vnic->uc_filter_count = 1;

	vnic->rx_mask = 0;

	if (bn->netdev->flags & IFF_BROADCAST)
		vnic->rx_mask |= CFA_L2_SET_RX_MASK_REQ_MASK_BCAST;

	if (bn->netdev->flags & IFF_PROMISC)
		vnic->rx_mask |= CFA_L2_SET_RX_MASK_REQ_MASK_PROMISCUOUS;

	if (bn->netdev->flags & IFF_ALLMULTI) {
		vnic->rx_mask |= CFA_L2_SET_RX_MASK_REQ_MASK_ALL_MCAST;
		vnic->mc_list_count = 0;
	} else if (bn->netdev->flags & IFF_MULTICAST) {
		u32 mask = 0;

		bnge_mc_list_updated(bn, &mask, &bn->netdev->mc);
		vnic->rx_mask |= mask;
	}

	rc = bnge_cfg_rx_mode(bn, &bn->netdev->uc, true, false);
	if (rc == -EAGAIN) {
		netif_rx_mode_schedule_retry(bn->netdev);
		rc = 0;
	} else if (rc) {
		goto err_out;
	}
	return 0;

err_out:
	bnge_hwrm_resource_free(bn, 0);
	return rc;
}

static void bnge_init_napi(struct bnge_net *bn)
{
	struct bnge_dev *bd = bn->bd;
	struct bnge_napi *bnapi;
	int i;

	for (i = 0; i < bd->nq_nr_rings; i++) {
		int map_idx;

		bnapi = bn->bnapi[i];
		map_idx = bnapi->nq_ring.ring_struct.map_idx;
		netif_napi_add_config_locked(bn->netdev, &bnapi->napi,
					     bnge_napi_poll, bnapi->index);
		netif_napi_set_irq_locked(&bnapi->napi,
					  bd->irq_tbl[map_idx].vector);
	}
}

static void bnge_del_napi(struct bnge_net *bn)
{
	struct bnge_dev *bd = bn->bd;
	int i;

	for (i = 0; i < bd->rx_nr_rings; i++)
		netif_queue_set_napi(bn->netdev, i, NETDEV_QUEUE_TYPE_RX, NULL);
	for (i = 0; i < bd->tx_nr_rings; i++)
		netif_queue_set_napi(bn->netdev, i, NETDEV_QUEUE_TYPE_TX, NULL);

	for (i = 0; i < bd->nq_nr_rings; i++) {
		struct bnge_napi *bnapi = bn->bnapi[i];

		__netif_napi_del_locked(&bnapi->napi);
	}

	/* Wait for RCU grace period after removing NAPI instances */
	synchronize_net();
}

static int bnge_nq0_init(struct bnge_net *bn)
{
	struct bnge_nq_ring_info *nqr;
	struct bnge_dev *bd = bn->bd;
	struct bnge_napi *bnapi;
	struct bnge_irq *irq;
	int rc;

	/* NQ0 helpers hard-code NQ index 0 */
	BUILD_BUG_ON(BNGE_FIRST_OPEN_NQ != 1);

	bnapi = kzalloc_obj(*bnapi);
	if (!bnapi)
		return -ENOMEM;

	bnapi->bn = bn;
	bnapi->index = 0;
	bn->nq0 = bnapi;
	nqr = &bnapi->nq_ring;

	/* NQ0 always sits at irq_tbl[0], independent of the aux vector count.
	 * Its ring size is fixed here; a later change to bn->cp_* must
	 * re-create NQ0.
	 */
	rc = bnge_alloc_nq(bn, bnapi, 0);
	if (rc)
		goto err_free_bnapi;

	irq = &bd->irq_tbl[nqr->ring_struct.map_idx];
	irq->handler = bnge_nq0_msix;
	snprintf(irq->name, sizeof(irq->name), "%s-nq0", pci_name(bd->pdev));

	rc = bnge_nq_request_irq(bn, bnapi);
	if (rc)
		goto err_free_nq;

	rc = bnge_hwrm_nq_alloc(bn, bnapi);
	if (rc)
		goto err_free_irq;

	rc = bnge_hwrm_set_async_event_cr(bd, nqr->ring_struct.fw_ring_id);
	if (rc) {
		bnge_err(bd, "Failed to set async event completion ring: %d\n",
			 rc);
		goto err_free_hwrm;
	}

	/* BNGE_STATE_NQ0_NAPI is clear, so from here on the ISR queues
	 * nq0_work. nq0_wq must already exist.
	 * This is the first arm, so keep it last: the unwind above does not
	 * cancel nq0_work.
	 */
	BNGE_DB_NQ_ARM(bd, &nqr->nq_db, nqr->nq_raw_cons);
	return 0;

err_free_hwrm:
	bnge_hwrm_nq_free(bn, bnapi);
err_free_irq:
	bnge_nq_free_irq(bn, bnapi);
err_free_nq:
	bnge_free_nq(bn, bnapi);
err_free_bnapi:
	kfree(bnapi);
	bn->nq0 = NULL;
	return rc;
}

static void bnge_nq0_quiesce(struct bnge_net *bn)
{
	bnge_nq_free_irq(bn, bn->nq0);
	cancel_work_sync(&bn->nq0_work);
}

static void bnge_nq0_uninit(struct bnge_net *bn)
{
	struct bnge_napi *bnapi = bn->nq0;

	bnge_nq0_quiesce(bn);

	bnge_hwrm_nq_free(bn, bnapi);
	bnge_free_nq(bn, bnapi);
	kfree(bnapi);
	bn->nq0 = NULL;
}

static int bnge_init_nic(struct bnge_net *bn)
{
	int rc;

	bnge_init_cp_rings(bn);

	bnge_init_rx_rings(bn);
	rc = bnge_alloc_rx_ring_pair_bufs(bn);
	if (rc)
		return rc;

	bnge_init_tx_rings(bn);

	rc = bnge_init_ring_grps(bn);
	if (rc)
		goto err_free_rx_ring_pair_bufs;

	bnge_init_vnics(bn);

	rc = bnge_init_chip(bn);
	if (rc)
		goto err_free_ring_grps;
	return rc;

err_free_ring_grps:
	bnge_free_ring_grps(bn);
err_free_rx_ring_pair_bufs:
	bnge_free_rx_ring_pair_bufs(bn);
	return rc;
}

static void bnge_tx_disable(struct bnge_net *bn)
{
	struct bnge_tx_ring_info *txr;
	int i;

	if (bn->tx_ring) {
		for (i = 0; i < bn->bd->tx_nr_rings; i++) {
			txr = &bn->tx_ring[i];
			WRITE_ONCE(txr->dev_state, BNGE_DEV_STATE_CLOSING);
		}
	}
	/* Make sure napi polls see @dev_state change */
	synchronize_net();

	if (!bn->netdev)
		return;
	/* Drop carrier first to prevent TX timeout */
	netif_carrier_off(bn->netdev);
	/* Stop all TX queues */
	netif_tx_disable(bn->netdev);
}

static void bnge_tx_enable(struct bnge_net *bn)
{
	struct bnge_tx_ring_info *txr;
	int i;

	for (i = 0; i < bn->bd->tx_nr_rings; i++) {
		txr = &bn->tx_ring[i];
		WRITE_ONCE(txr->dev_state, 0);
	}
	/* Make sure napi polls see @dev_state change */
	synchronize_net();
	netif_tx_wake_all_queues(bn->netdev);
	if (BNGE_LINK_IS_UP(bn->bd))
		netif_carrier_on(bn->netdev);
}

static int bnge_hwrm_if_change(struct bnge_dev *bd, bool up)
{
	struct hwrm_func_drv_if_change_input *req;
	int rc;

	if (!(bd->fw_cap & BNGE_FW_CAP_IF_CHANGE))
		return 0;

	rc = bnge_hwrm_req_init(bd, req, HWRM_FUNC_DRV_IF_CHANGE);
	if (rc)
		return rc;

	if (up)
		req->flags = cpu_to_le32(FUNC_DRV_IF_CHANGE_REQ_FLAGS_UP);

	return bnge_hwrm_req_send(bd, req);
}

/* Hand NQ0 from nq0_work to NAPI. NQ0's NAPI was already enabled by
 * bnge_enable_napi(). The caller keeps NQ0's IRQ disabled; it is re-enabled
 * here.
 */
static void bnge_nq0_wq_to_napi(struct bnge_net *bn)
{
	struct bnge_nq_ring_info *nqr = &bn->nq0->nq_ring;
	struct bnge_dev *bd = bn->bd;

	set_bit(BNGE_STATE_NQ0_NAPI, &bn->state);
	enable_irq(bd->irq_tbl[nqr->ring_struct.map_idx].vector);
}

static int bnge_open_core(struct bnge_net *bn)
{
	struct bnge_nq_ring_info *nqr0 = &bn->nq0->nq_ring;
	struct bnge_dev *bd = bn->bd;
	unsigned int vector0;
	int rc;

	vector0 = bd->irq_tbl[nqr0->ring_struct.map_idx].vector;

	netif_carrier_off(bn->netdev);

	rc = bnge_hwrm_if_change(bd, true);
	if (rc) {
		netdev_err(bn->netdev, "bnge_hwrm_if_change err: %d\n", rc);
		return rc;
	}

	rc = bnge_reserve_rings(bd);
	if (rc) {
		netdev_err(bn->netdev, "bnge_reserve_rings err: %d\n", rc);
		goto err_if_change;
	}

	disable_irq(vector0);
	cancel_work_sync(&bn->nq0_work);

	/* Clear sp_event bits left by events seen while down. Nothing can set
	 * them here: NQ0's IRQ is off, nq0_work is cancelled and the timer is
	 * stopped. Link state is read again at the end of open.
	 */
	WRITE_ONCE(bn->sp_event, 0);

	rc = bnge_alloc_core(bn);
	if (rc) {
		netdev_err(bn->netdev, "bnge_alloc_core err: %d\n", rc);
		goto err_nq0_resume;
	}

	bnge_init_napi(bn);
	rc = bnge_request_irq(bn);
	if (rc) {
		netdev_err(bn->netdev, "bnge_request_irq err: %d\n", rc);
		goto err_del_napi;
	}

	rc = bnge_init_nic(bn);
	if (rc) {
		netdev_err(bn->netdev, "bnge_init_nic err: %d\n", rc);
		goto err_free_irq;
	}

	bnge_enable_napi(bn);

	rc = bnge_update_phy_setting(bn);
	if (rc) {
		netdev_warn(bn->netdev, "failed to update PHY settings (rc: %d)\n",
			    rc);
		WRITE_ONCE(bd->link_info.phy_retry_expires, jiffies + 5 * HZ);
		WRITE_ONCE(bd->link_info.phy_retry, true);
	} else {
		WRITE_ONCE(bd->link_info.phy_retry, false);
	}

	set_bit(BNGE_STATE_OPEN, &bd->state);
	set_bit(BNGE_STATE_STATS_ENABLE, &bn->state);

	bnge_enable_int(bn);
	bnge_nq0_wq_to_napi(bn);

	bnge_tx_enable(bn);

	mod_timer(&bn->timer, jiffies + bn->current_interval);

	/* Poll link status and check for SFP+ module status */
	bnge_get_port_module_status(bn);

	bnge_hwrm_realloc_rss_ctx_vnic(bn);
	bnge_cfg_usr_fltrs(bn);

	return 0;

err_free_irq:
	bnge_free_irq(bn);
err_del_napi:
	bnge_del_napi(bn);
	bnge_free_core(bn);
err_nq0_resume:
	/* Drop CQ notifications left by the failed bring-up; re-arms NQ0 */
	bnge_nq0_poll(bn);
	enable_irq(vector0);
err_if_change:
	bnge_hwrm_if_change(bd, false);
	return rc;
}

static int bnge_open(struct net_device *dev)
{
	struct bnge_net *bn = netdev_priv(dev);
	int rc;

	rc = bnge_open_core(bn);
	if (rc)
		netdev_err(dev, "bnge_open_core err: %d\n", rc);

	return rc;
}

static int bnge_shutdown_nic(struct bnge_net *bn)
{
	bnge_hwrm_resource_free(bn, 1);
	return 0;
}

static void bnge_add_prev_ring_stats64(struct bnge_net *bn,
				       struct rtnl_link_stats64 *stats)
{
	struct netdev_queue_stats_rx *rx_save = &bn->rxq_prv_stats;
	struct netdev_queue_stats_tx *tx_save = &bn->txq_prv_stats;
	struct rtnl_link_stats64 *stats64_save = &bn->prv_stats64;

	stats->rx_packets += rx_save->packets;
	stats->tx_packets += tx_save->packets;
	stats->rx_bytes += rx_save->bytes;
	stats->tx_bytes += tx_save->bytes;
	stats->rx_missed_errors += rx_save->hw_drop_overruns;
	stats->tx_dropped += tx_save->hw_drop_errors;

	stats->multicast += stats64_save->multicast;
}

static void bnge_get_ring_stats64(struct bnge_dev *bd,
				  struct rtnl_link_stats64 *stats)
{
	struct bnge_net *bn = netdev_priv(bd->netdev);
	int i;

	for (i = 0; i < bd->nq_nr_rings; i++) {
		struct bnge_napi *bnapi = bn->bnapi[i];
		u64 tx_bytes, tx_packets, tx_dropped;
		u64 multicast, rx_missed_errors;
		struct bnge_nq_ring_info *nqr;
		u64 rx_bytes, rx_packets;
		unsigned int start;
		u64 *sw;

		nqr = &bnapi->nq_ring;
		sw = nqr->stats.sw_stats;

		do {
			start = u64_stats_fetch_begin(&nqr->stats.syncp);

			rx_packets = BNGE_GET_RING_STATS64(sw, rx_ucast_pkts);
			rx_packets += BNGE_GET_RING_STATS64(sw, rx_mcast_pkts);
			rx_packets += BNGE_GET_RING_STATS64(sw, rx_bcast_pkts);

			tx_packets = BNGE_GET_RING_STATS64(sw, tx_ucast_pkts);
			tx_packets += BNGE_GET_RING_STATS64(sw, tx_mcast_pkts);
			tx_packets += BNGE_GET_RING_STATS64(sw, tx_bcast_pkts);

			rx_bytes = BNGE_GET_RING_STATS64(sw, rx_ucast_bytes);
			rx_bytes += BNGE_GET_RING_STATS64(sw, rx_mcast_bytes);
			rx_bytes += BNGE_GET_RING_STATS64(sw, rx_bcast_bytes);

			tx_bytes = BNGE_GET_RING_STATS64(sw, tx_ucast_bytes);
			tx_bytes += BNGE_GET_RING_STATS64(sw, tx_mcast_bytes);
			tx_bytes += BNGE_GET_RING_STATS64(sw, tx_bcast_bytes);

			multicast = BNGE_GET_RING_STATS64(sw, rx_mcast_pkts);
			rx_missed_errors =
				BNGE_GET_RING_STATS64(sw, rx_discard_pkts);
			tx_dropped =
				BNGE_GET_RING_STATS64(sw, tx_error_pkts);
		} while (u64_stats_fetch_retry(&nqr->stats.syncp, start));

		stats->rx_packets += rx_packets;
		stats->tx_packets += tx_packets;
		stats->rx_bytes += rx_bytes;
		stats->tx_bytes += tx_bytes;
		stats->multicast += multicast;
		stats->rx_missed_errors += rx_missed_errors;
		stats->tx_dropped += tx_dropped;
	}
}

static void bnge_get_port_stats64(struct bnge_net *bn,
				  struct rtnl_link_stats64 *stats)
{
	unsigned int start;
	u64 *tx, *rx;

	rx = bn->port_stats.sw_stats;
	tx = bn->port_stats.sw_stats + BNGE_TX_PORT_STATS_BYTE_OFFSET / 8;

	do {
		start = u64_stats_fetch_begin(&bn->port_stats.syncp);

		stats->rx_crc_errors =
			BNGE_GET_RX_PORT_STATS64(rx, rx_fcs_err_frames);
		stats->rx_frame_errors =
			BNGE_GET_RX_PORT_STATS64(rx, rx_align_err_frames);
		stats->rx_length_errors =
			BNGE_GET_RX_PORT_STATS64(rx, rx_undrsz_frames) +
			BNGE_GET_RX_PORT_STATS64(rx, rx_ovrsz_frames) +
			BNGE_GET_RX_PORT_STATS64(rx, rx_runt_frames);
		stats->rx_errors =
			BNGE_GET_RX_PORT_STATS64(rx, rx_false_carrier_frames) +
			BNGE_GET_RX_PORT_STATS64(rx, rx_jbr_frames);
		stats->collisions =
			BNGE_GET_TX_PORT_STATS64(tx, tx_total_collisions);
		stats->tx_fifo_errors =
			BNGE_GET_TX_PORT_STATS64(tx, tx_fifo_underruns);
		stats->tx_errors = BNGE_GET_TX_PORT_STATS64(tx, tx_err);
	} while (u64_stats_fetch_retry(&bn->port_stats.syncp, start));
}

static void bnge_fill_prev_stats64(struct bnge_net *bn,
				   struct rtnl_link_stats64 *stats)
{
	struct netdev_queue_stats_rx *rx_save = &bn->rxq_prv_stats;
	struct netdev_queue_stats_tx *tx_save = &bn->txq_prv_stats;
	struct rtnl_link_stats64 *stats64_save = &bn->prv_stats64;

	stats->rx_packets = rx_save->packets;
	stats->tx_packets = tx_save->packets;
	stats->rx_bytes = rx_save->bytes;
	stats->tx_bytes = tx_save->bytes;
	stats->rx_missed_errors = rx_save->hw_drop_overruns;
	stats->tx_dropped = tx_save->hw_drop_errors;
	stats->multicast = stats64_save->multicast;
}

static void bnge_get_stats64(struct net_device *dev,
			     struct rtnl_link_stats64 *stats)
{
	struct bnge_net *bn = netdev_priv(dev);

	if (bn->flags & BNGE_FLAG_PORT_STATS)
		bnge_get_port_stats64(bn, stats);

	spin_lock_bh(&bn->stats_lock);
	if (!test_bit(BNGE_STATE_STATS_ENABLE, &bn->state)) {
		bnge_fill_prev_stats64(bn, stats);
		spin_unlock_bh(&bn->stats_lock);
		return;
	}

	bnge_get_ring_stats64(bn->bd, stats);
	bnge_add_prev_ring_stats64(bn, stats);
	spin_unlock_bh(&bn->stats_lock);
}

static void bnge_save_ring_stats(struct bnge_net *bn)
{
	struct netdev_queue_stats_rx *rx_save = &bn->rxq_prv_stats;
	struct netdev_queue_stats_tx *tx_save = &bn->txq_prv_stats;
	struct rtnl_link_stats64 *stats64_save = &bn->prv_stats64;
	int i;

	for (i = 0; i < bn->bd->nq_nr_rings; i++) {
		struct bnge_napi *bnapi = bn->bnapi[i];
		struct bnge_nq_ring_info *nqr;
		u64 *sw;

		nqr = &bnapi->nq_ring;
		sw = nqr->stats.sw_stats;

		rx_save->packets += BNGE_GET_RING_STATS64(sw, rx_ucast_pkts);
		rx_save->packets += BNGE_GET_RING_STATS64(sw, rx_mcast_pkts);
		rx_save->packets += BNGE_GET_RING_STATS64(sw, rx_bcast_pkts);
		rx_save->bytes += BNGE_GET_RING_STATS64(sw, rx_ucast_bytes);
		rx_save->bytes += BNGE_GET_RING_STATS64(sw, rx_mcast_bytes);
		rx_save->bytes += BNGE_GET_RING_STATS64(sw, rx_bcast_bytes);
		rx_save->hw_drop_overruns += BNGE_GET_RING_STATS64(sw, rx_discard_pkts);
		rx_save->hw_drops += BNGE_GET_RING_STATS64(sw, rx_error_pkts) +
				BNGE_GET_RING_STATS64(sw, rx_discard_pkts);

		tx_save->packets += BNGE_GET_RING_STATS64(sw, tx_ucast_pkts);
		tx_save->packets += BNGE_GET_RING_STATS64(sw, tx_mcast_pkts);
		tx_save->packets += BNGE_GET_RING_STATS64(sw, tx_bcast_pkts);
		tx_save->bytes += BNGE_GET_RING_STATS64(sw, tx_ucast_bytes);
		tx_save->bytes += BNGE_GET_RING_STATS64(sw, tx_mcast_bytes);
		tx_save->bytes += BNGE_GET_RING_STATS64(sw, tx_bcast_bytes);
		tx_save->hw_drop_errors += BNGE_GET_RING_STATS64(sw, tx_error_pkts);
		tx_save->hw_drops += BNGE_GET_RING_STATS64(sw, tx_discard_pkts) +
				BNGE_GET_RING_STATS64(sw, tx_error_pkts);

		stats64_save->multicast +=
			BNGE_GET_RING_STATS64(sw, rx_mcast_pkts);
	}
}

/* Hand NQ0 from NAPI to nq0_work. Call with the netdev lock held, after the
 * rings were destroyed in FW (bnge_shutdown_nic()), which also stopped NQ0's
 * NAPI through bnge_disable_napi(). The IRQ is off while NQ0 changes hands
 * and is re-enabled last, so the ISR queues nq0_work from then on.
 */
static void bnge_nq0_napi_to_wq(struct bnge_net *bn)
{
	struct bnge_nq_ring_info *nqr = &bn->nq0->nq_ring;
	struct bnge_dev *bd = bn->bd;
	unsigned int vector;

	vector = bd->irq_tbl[nqr->ring_struct.map_idx].vector;

	disable_irq(vector);
	/* Nothing should be pending; cancel so bnge_nq0_poll() below cannot
	 * overlap the worker
	 */
	cancel_work_sync(&bn->nq0_work);
	clear_bit(BNGE_STATE_NQ0_NAPI, &bn->state);
	/* Drop CQ notifications left by the destroyed rings; re-arms NQ0 */
	bnge_nq0_poll(bn);
	enable_irq(vector);
}

static void bnge_close_core(struct bnge_net *bn)
{
	struct bnge_filter_base *fltr;
	struct bnge_dev *bd = bn->bd;

	bnge_tx_disable(bn);

	clear_bit(BNGE_STATE_OPEN, &bd->state);

	timer_delete_sync(&bn->timer);

	bnge_clear_rss_ctxs(bn);
	bnge_shutdown_nic(bn);

	bnge_nq0_napi_to_wq(bn);

	/* Invalidate user L2 filters now that NAPI is disabled so that
	 * subsequent re-enabling during open cannot read a stale or torn
	 * filter_id before bnge_cfg_usr_fltrs() completes reallocation.
	 */
	/* Only the driver's tracking is reset here. The user filters are
	 * programmed again by bnge_cfg_usr_fltrs() on the next open.
	 */
	list_for_each_entry(fltr, &bn->usr_fltr_list, list_node) {
		if (fltr->type == BNGE_FLTR_TYPE_L2)
			clear_bit(BNGE_FLTR_VALID, &fltr->state);
		else
			fltr->filter_id = BNGE_FLTR_ID_INVALID;
	}

	/* Save ring stats before shutdown */
	spin_lock_bh(&bn->stats_lock);
	bnge_save_ring_stats(bn);
	clear_bit(BNGE_STATE_STATS_ENABLE, &bn->state);
	spin_unlock_bh(&bn->stats_lock);

	bnge_free_all_rings_bufs(bn);
	bnge_free_irq(bn);
	bnge_del_napi(bn);

	bnge_free_core(bn);
}

static int bnge_close(struct net_device *dev)
{
	struct bnge_net *bn = netdev_priv(dev);

	bnge_close_core(bn);
	bnge_hwrm_shutdown_link(bn->bd);
	bnge_hwrm_if_change(bn->bd, false);

	/* netif_running() is false now. Apply an NTUPLE change that
	 * bnge_fix_features() held back while the interface was up.
	 */
	netdev_update_features(dev);

	return 0;
}

static void bnge_get_queue_stats_rx(struct net_device *dev, int i,
				    struct netdev_queue_stats_rx *stats)
{
	struct bnge_net *bn = netdev_priv(dev);
	struct bnge_nq_ring_info *nqr;
	u64 *sw;

	if (!bn->bnapi)
		return;

	nqr = &bn->bnapi[i]->nq_ring;
	sw = nqr->stats.sw_stats;

	stats->packets = 0;
	stats->packets += BNGE_GET_RING_STATS64(sw, rx_ucast_pkts);
	stats->packets += BNGE_GET_RING_STATS64(sw, rx_mcast_pkts);
	stats->packets += BNGE_GET_RING_STATS64(sw, rx_bcast_pkts);

	stats->bytes = 0;
	stats->bytes += BNGE_GET_RING_STATS64(sw, rx_ucast_bytes);
	stats->bytes += BNGE_GET_RING_STATS64(sw, rx_mcast_bytes);
	stats->bytes += BNGE_GET_RING_STATS64(sw, rx_bcast_bytes);

	stats->hw_drop_overruns = BNGE_GET_RING_STATS64(sw, rx_discard_pkts);
	stats->hw_drops = BNGE_GET_RING_STATS64(sw, rx_error_pkts) +
				stats->hw_drop_overruns;
}

static void bnge_get_queue_stats_tx(struct net_device *dev, int i,
				    struct netdev_queue_stats_tx *stats)
{
	struct bnge_net *bn = netdev_priv(dev);
	struct bnge_napi *bnapi;
	u64 *sw;

	if (!bn->tx_ring)
		return;

	bnapi = bn->tx_ring[bn->tx_ring_map[i]].bnapi;
	sw = bnapi->nq_ring.stats.sw_stats;

	stats->packets = 0;
	stats->packets += BNGE_GET_RING_STATS64(sw, tx_ucast_pkts);
	stats->packets += BNGE_GET_RING_STATS64(sw, tx_mcast_pkts);
	stats->packets += BNGE_GET_RING_STATS64(sw, tx_bcast_pkts);

	stats->bytes = 0;
	stats->bytes += BNGE_GET_RING_STATS64(sw, tx_ucast_bytes);
	stats->bytes += BNGE_GET_RING_STATS64(sw, tx_mcast_bytes);
	stats->bytes += BNGE_GET_RING_STATS64(sw, tx_bcast_bytes);

	stats->hw_drop_errors = BNGE_GET_RING_STATS64(sw, tx_error_pkts);
	stats->hw_drops = BNGE_GET_RING_STATS64(sw, tx_discard_pkts) +
				stats->hw_drop_errors;
}

static void bnge_get_base_stats(struct net_device *dev,
				struct netdev_queue_stats_rx *rx,
				struct netdev_queue_stats_tx *tx)
{
	struct bnge_net *bn = netdev_priv(dev);

	rx->packets = bn->rxq_prv_stats.packets;
	rx->bytes = bn->rxq_prv_stats.bytes;
	rx->hw_drops = bn->rxq_prv_stats.hw_drops;
	rx->hw_drop_overruns = bn->rxq_prv_stats.hw_drop_overruns;

	tx->packets = bn->txq_prv_stats.packets;
	tx->bytes = bn->txq_prv_stats.bytes;
	tx->hw_drops = bn->txq_prv_stats.hw_drops;
	tx->hw_drop_errors = bn->txq_prv_stats.hw_drop_errors;
}

static const struct netdev_stat_ops bnge_stat_ops = {
	.get_queue_stats_rx	= bnge_get_queue_stats_rx,
	.get_queue_stats_tx	= bnge_get_queue_stats_tx,
	.get_base_stats		= bnge_get_base_stats,
};

static netdev_features_t bnge_fix_features(struct net_device *dev,
					   netdev_features_t features)
{
	/* NTUPLE can only be changed while the interface is down. */
	if (netif_running(dev)) {
		if (dev->features & NETIF_F_NTUPLE)
			features |= NETIF_F_NTUPLE;
		else
			features &= ~NETIF_F_NTUPLE;
	}
	return features;
}

static int bnge_set_features(struct net_device *dev, netdev_features_t features)
{
	struct bnge_net *bn = netdev_priv(dev);
	u32 flags = bn->priv_flags;

	flags &= ~BNGE_NET_EN_NTUPLE;
	if (features & NETIF_F_NTUPLE)
		flags |= BNGE_NET_EN_NTUPLE;

	if (flags == bn->priv_flags)
		return 0;

	if (!(flags & BNGE_NET_EN_NTUPLE))
		bnge_clear_usr_fltrs(bn);

	bn->priv_flags = flags;

	return 0;
}

#ifdef CONFIG_RFS_ACCEL
/* Called with ntp_fltr_lock held. Returns true if sp_task must be queued. */
static bool bnge_ntp_fltr_retarget(struct bnge_net *bn,
				   struct bnge_ntuple_filter *fltr,
				   u16 rxq_index, u32 flow_id)
{
	if ((fltr->base.flags & BNGE_ACT_NO_AGING) ||
	    READ_ONCE(fltr->base.rxq) == rxq_index)
		return false;

	WRITE_ONCE(fltr->base.rxq, rxq_index);
	WRITE_ONCE(fltr->flow_id, flow_id);
	/* Pairs with test_and_clear_bit() in sp_task */
	smp_mb__before_atomic();
	set_bit(BNGE_FLTR_RXQ_UPDATE, &fltr->base.state);
	return true;
}

static int bnge_rx_flow_steer(struct net_device *dev, const struct sk_buff *skb,
			      u16 rxq_index, u32 flow_id)
{
	struct ethhdr *eth = (struct ethhdr *)skb_mac_header(skb);
	struct bnge_ntuple_filter *fltr, *new_fltr;
	struct bnge_net *bn = netdev_priv(dev);
	struct flow_keys *fkeys;
	__le64 filter_id;
	u32 flags, idx;
	int rc = 0;

	/* Hold rcu_read_lock() across the L2 filter lookup and check
	 * BNGE_STATE_OPEN inside it. bnge_close_core() clears the
	 * flag before bnge_shutdown_nic() frees the L2 filters via
	 * kfree_rcu(), so if we observe the device open here the
	 * filter cannot be freed under us for the duration of
	 * this critical section.
	 */
	rcu_read_lock();
	if (!test_bit(BNGE_STATE_OPEN, &bn->bd->state)) {
		rcu_read_unlock();
		return -EINVAL;
	}

	if (ether_addr_equal(dev->dev_addr, eth->h_dest)) {
		struct bnge_vnic_info *vnic = &bn->vnic_info[BNGE_VNIC_DEFAULT];
		struct bnge_l2_filter *l2_filter;

		if (!vnic->uc_filter_count) {
			rcu_read_unlock();
			return -EINVAL;
		}
		l2_filter = vnic->l2_filters[0];
		filter_id = l2_filter->base.filter_id;
	} else {
		struct bnge_l2_key key;

		ether_addr_copy(key.dst_mac_addr, eth->h_dest);
		key.vlan = 0;

		filter_id = bnge_lookup_l2_filter_from_key(bn, &key);
		if (filter_id == BNGE_FLTR_ID_INVALID) {
			rcu_read_unlock();
			return -EINVAL;
		}
	}
	rcu_read_unlock();

	new_fltr = kzalloc_obj(*new_fltr, GFP_ATOMIC);
	if (!new_fltr)
		return -ENOMEM;

	fkeys = &new_fltr->fkeys;
	if (!skb_flow_dissect_flow_keys(skb, fkeys, 0)) {
		rc = -EPROTONOSUPPORT;
		goto err_free;
	}

	if ((fkeys->basic.n_proto != htons(ETH_P_IP) &&
	     fkeys->basic.n_proto != htons(ETH_P_IPV6)) ||
	    (fkeys->basic.ip_proto != IPPROTO_TCP &&
	     fkeys->basic.ip_proto != IPPROTO_UDP)) {
		rc = -EPROTONOSUPPORT;
		goto err_free;
	}
	new_fltr->fmasks = BNGE_FLOW_IPV4_MASK_ALL;
	if (fkeys->basic.n_proto == htons(ETH_P_IPV6))
		new_fltr->fmasks = BNGE_FLOW_IPV6_MASK_ALL;

	flags = fkeys->control.flags;
	if (flags & FLOW_DIS_IS_FRAGMENT) {
		rc = -EPROTONOSUPPORT;
		goto err_free;
	}

	new_fltr->l2_filter_id = filter_id;
	/* Both branches above look the L2 filter up by eth->h_dest, vlan 0 */
	ether_addr_copy(new_fltr->l2_key.dst_mac_addr, eth->h_dest);
	new_fltr->l2_key.vlan = 0;

	idx = bnge_get_ntp_filter_idx(bn, fkeys, skb);
	rcu_read_lock();
	fltr = bnge_lookup_ntp_filter_from_idx(bn, new_fltr, idx);
	/* Filter already exists. If the flow moved to another queue,
	 * retarget it, sp_task reprograms it in hardware.
	 */
	if (fltr) {
		bool kick = false;

		spin_lock_bh(&bn->ntp_fltr_lock);
		/* sp_task unlinked it to expire it, treat it as not found */
		if (hlist_unhashed(&fltr->base.hlist)) {
			fltr = NULL;
		} else {
			kick = bnge_ntp_fltr_retarget(bn, fltr, rxq_index,
						      flow_id);
			rc = fltr->base.sw_id;
		}
		spin_unlock_bh(&bn->ntp_fltr_lock);
		if (kick)
			bnge_queue_sp_work(bn, BNGE_RX_NTP_FLTR_SP_EVENT);
		if (fltr) {
			rcu_read_unlock();
			goto err_free;
		}
	}
	rcu_read_unlock();

	new_fltr->flow_id = flow_id;
	new_fltr->base.rxq = rxq_index;
	rc = bnge_insert_ntp_filter(bn, new_fltr, idx);
	if (!rc) {
		bnge_queue_sp_work(bn, BNGE_RX_NTP_FLTR_SP_EVENT);
		return new_fltr->base.sw_id;
	}

err_free:
	kfree(new_fltr);
	return rc;
}
#endif

static const struct net_device_ops bnge_netdev_ops = {
	.ndo_open		= bnge_open,
	.ndo_stop		= bnge_close,
	.ndo_start_xmit		= bnge_start_xmit,
	.ndo_get_stats64	= bnge_get_stats64,
	.ndo_set_rx_mode_async	= bnge_set_rx_mode,
	.ndo_features_check	= bnge_features_check,
	.ndo_fix_features	= bnge_fix_features,
	.ndo_set_features	= bnge_set_features,
#ifdef CONFIG_RFS_ACCEL
	.ndo_rx_flow_steer	= bnge_rx_flow_steer,
#endif
};

static void bnge_init_mac_addr(struct bnge_dev *bd)
{
	eth_hw_addr_set(bd->netdev, bd->pf.mac_addr);
}

static void bnge_set_tpa_flags(struct bnge_dev *bd)
{
	struct bnge_net *bn = netdev_priv(bd->netdev);

	bn->priv_flags &= ~BNGE_NET_EN_TPA;

	if (bd->netdev->features & NETIF_F_LRO)
		bn->priv_flags |= BNGE_NET_EN_LRO;
	else if (bd->netdev->features & NETIF_F_GRO_HW)
		bn->priv_flags |= BNGE_NET_EN_GRO;
}

static void bnge_init_l2_fltr_tbl(struct bnge_net *bn)
{
	int i;

	for (i = 0; i < BNGE_L2_FLTR_HASH_SIZE; i++)
		INIT_HLIST_HEAD(&bn->l2_fltr_hash_tbl[i]);
	get_random_bytes(&bn->hash_seed, sizeof(bn->hash_seed));
}

void bnge_set_ring_params(struct bnge_dev *bd)
{
	struct bnge_net *bn = netdev_priv(bd->netdev);
	u32 ring_size, rx_size, rx_space, max_rx_cmpl;
	u32 agg_factor = 0, agg_ring_size = 0;

	/* 8 for CRC and VLAN */
	rx_size = SKB_DATA_ALIGN(bn->netdev->mtu + ETH_HLEN + NET_IP_ALIGN + 8);

	rx_space = rx_size + ALIGN(NET_SKB_PAD, 8) +
		SKB_DATA_ALIGN(sizeof(struct skb_shared_info));

	ring_size = bn->rx_ring_size;
	bn->rx_agg_ring_size = 0;
	bn->rx_agg_nr_pages = 0;

	if (bn->priv_flags & BNGE_NET_EN_TPA)
		agg_factor = min_t(u32, 4, 65536 / BNGE_RX_PAGE_SIZE);

	bn->priv_flags &= ~BNGE_NET_EN_JUMBO;
	if (rx_space > PAGE_SIZE) {
		u32 jumbo_factor;

		bn->priv_flags |= BNGE_NET_EN_JUMBO;
		jumbo_factor = PAGE_ALIGN(bn->netdev->mtu - 40) >> PAGE_SHIFT;
		if (jumbo_factor > agg_factor)
			agg_factor = jumbo_factor;
	}
	if (agg_factor) {
		if (ring_size > BNGE_MAX_RX_DESC_CNT_JUM_ENA) {
			ring_size = BNGE_MAX_RX_DESC_CNT_JUM_ENA;
			netdev_warn(bn->netdev, "RX ring size reduced from %d to %d due to jumbo ring\n",
				    bn->rx_ring_size, ring_size);
			bn->rx_ring_size = ring_size;
		}
		agg_ring_size = ring_size * agg_factor;

		bn->rx_agg_nr_pages = bnge_adjust_pow_two(agg_ring_size,
							  RX_DESC_CNT);
		if (bn->rx_agg_nr_pages > MAX_RX_AGG_PAGES) {
			u32 tmp = agg_ring_size;

			bn->rx_agg_nr_pages = MAX_RX_AGG_PAGES;
			agg_ring_size = MAX_RX_AGG_PAGES * RX_DESC_CNT - 1;
			netdev_warn(bn->netdev, "RX agg ring size %d reduced to %d.\n",
				    tmp, agg_ring_size);
		}
		bn->rx_agg_ring_size = agg_ring_size;
		bn->rx_agg_ring_mask = (bn->rx_agg_nr_pages * RX_DESC_CNT) - 1;

		rx_size = max3(BNGE_DEFAULT_RX_COPYBREAK,
			       bn->rx_copybreak,
			       bn->netdev->cfg_pending->hds_thresh);
		rx_size = SKB_DATA_ALIGN(rx_size + NET_IP_ALIGN);
		rx_space = rx_size + NET_SKB_PAD +
			SKB_DATA_ALIGN(sizeof(struct skb_shared_info));
	}

	bn->rx_buf_use_size = rx_size;
	bn->rx_buf_size = rx_space;

	bn->rx_nr_pages = bnge_adjust_pow_two(ring_size, RX_DESC_CNT);
	bn->rx_ring_mask = (bn->rx_nr_pages * RX_DESC_CNT) - 1;

	ring_size = bn->tx_ring_size;
	bn->tx_nr_pages = bnge_adjust_pow_two(ring_size, TX_DESC_CNT);
	bn->tx_ring_mask = (bn->tx_nr_pages * TX_DESC_CNT) - 1;

	max_rx_cmpl = bn->rx_ring_size;

	if (bn->priv_flags & BNGE_NET_EN_TPA)
		max_rx_cmpl += bd->max_tpa_v2;
	ring_size = max_rx_cmpl * 2 + agg_ring_size + bn->tx_ring_size;
	bn->cp_ring_size = ring_size;

	bn->cp_nr_pages = bnge_adjust_pow_two(ring_size, CP_DESC_CNT);
	if (bn->cp_nr_pages > MAX_CP_PAGES) {
		bn->cp_nr_pages = MAX_CP_PAGES;
		bn->cp_ring_size = MAX_CP_PAGES * CP_DESC_CNT - 1;
		netdev_warn(bn->netdev, "completion ring size %d reduced to %d.\n",
			    ring_size, bn->cp_ring_size);
	}
	bn->cp_bit = bn->cp_nr_pages * CP_DESC_CNT;
	bn->cp_ring_mask = bn->cp_bit - 1;
}

static void bnge_init_ring_params(struct bnge_net *bn)
{
	u32 rx_size;

	bn->rx_copybreak = BNGE_DEFAULT_RX_COPYBREAK;
	/* Try to fit 4 chunks into a 4k page */
	rx_size = SZ_1K -
		NET_SKB_PAD - SKB_DATA_ALIGN(sizeof(struct skb_shared_info));
	bn->netdev->cfg->hds_thresh = max(BNGE_DEFAULT_RX_COPYBREAK, rx_size);
}

static void bnge_set_dflt_rfs(struct bnge_net *bn)
{
	bn->netdev->hw_features |= NETIF_F_NTUPLE;
	bn->netdev->features |= NETIF_F_NTUPLE;
	bn->priv_flags |= BNGE_NET_EN_NTUPLE;
}

int bnge_netdev_alloc(struct bnge_dev *bd, int max_irqs)
{
	struct net_device *netdev;
	struct bnge_net *bn;
	int rc;

	netdev = alloc_etherdev_mqs(sizeof(*bn), max_irqs * BNGE_MAX_QUEUE,
				    max_irqs);
	if (!netdev)
		return -ENOMEM;

	SET_NETDEV_DEV(netdev, bd->dev);
	bd->netdev = netdev;

	netdev->netdev_ops = &bnge_netdev_ops;
	netdev->stat_ops = &bnge_stat_ops;

	bnge_set_ethtool_ops(netdev);

	bn = netdev_priv(netdev);
	bn->netdev = netdev;
	bn->bd = bd;

	/* Must be ready before bnge_nq0_init() requests NQ0's IRQ, whose
	 * affinity notifier takes this lock.
	 */
	mutex_init(&bn->rmap_lock);

	netdev->min_mtu = ETH_ZLEN;
	netdev->max_mtu = bd->max_mtu;

	netdev->hw_features = NETIF_F_IP_CSUM |
			      NETIF_F_IPV6_CSUM |
			      NETIF_F_SG |
			      NETIF_F_TSO |
			      NETIF_F_TSO6 |
			      NETIF_F_GSO_UDP_TUNNEL |
			      NETIF_F_GSO_GRE |
			      NETIF_F_GSO_IPXIP4 |
			      NETIF_F_GSO_UDP_TUNNEL_CSUM |
			      NETIF_F_GSO_GRE_CSUM |
			      NETIF_F_GSO_PARTIAL |
			      NETIF_F_RXHASH |
			      NETIF_F_RXCSUM |
			      NETIF_F_GRO;

	if (bd->flags & BNGE_EN_UDP_GSO_SUPP)
		netdev->hw_features |= NETIF_F_GSO_UDP_L4;

	if (BNGE_SUPPORTS_TPA(bd))
		netdev->hw_features |= NETIF_F_LRO;

	netdev->hw_enc_features = NETIF_F_IP_CSUM |
				  NETIF_F_IPV6_CSUM |
				  NETIF_F_SG |
				  NETIF_F_TSO |
				  NETIF_F_TSO6 |
				  NETIF_F_GSO_UDP_TUNNEL |
				  NETIF_F_GSO_GRE |
				  NETIF_F_GSO_UDP_TUNNEL_CSUM |
				  NETIF_F_GSO_GRE_CSUM |
				  NETIF_F_GSO_IPXIP4 |
				  NETIF_F_GSO_PARTIAL;

	if (bd->flags & BNGE_EN_UDP_GSO_SUPP)
		netdev->hw_enc_features |= NETIF_F_GSO_UDP_L4;

	netdev->gso_partial_features = NETIF_F_GSO_UDP_TUNNEL_CSUM |
				       NETIF_F_GSO_GRE_CSUM;

	netdev->vlan_features = netdev->hw_features | NETIF_F_HIGHDMA;
	if (bd->fw_cap & BNGE_FW_CAP_VLAN_RX_STRIP)
		netdev->hw_features |= BNGE_HW_FEATURE_VLAN_ALL_RX;
	if (bd->fw_cap & BNGE_FW_CAP_VLAN_TX_INSERT)
		netdev->hw_features |= BNGE_HW_FEATURE_VLAN_ALL_TX;

	if (BNGE_SUPPORTS_TPA(bd))
		netdev->hw_features |= NETIF_F_GRO_HW;

	netdev->features |= netdev->hw_features | NETIF_F_HIGHDMA;

	if (netdev->features & NETIF_F_GRO_HW)
		netdev->features &= ~NETIF_F_LRO;

	netdev->priv_flags |= IFF_UNICAST_FLT;

	netif_set_tso_max_size(netdev, GSO_MAX_SIZE);
	if (bd->tso_max_segs)
		netif_set_tso_max_segs(netdev, bd->tso_max_segs);

	INIT_WORK(&bn->sp_task, bnge_sp_task);
	INIT_WORK(&bn->nq0_work, bnge_nq0_work);
	timer_setup(&bn->timer, bnge_timer, 0);
	bn->current_interval = BNGE_TIMER_INTERVAL;

	bn->bnge_pf_wq = alloc_ordered_workqueue("bnge_pf_wq-%s", 0,
						 dev_name(bd->dev));
	if (!bn->bnge_pf_wq) {
		netdev_err(netdev, "Unable to create workqueue.\n");
		rc = -ENOMEM;
		goto err_netdev;
	}

	bn->nq0_wq = alloc_ordered_workqueue("bnge_nq0_wq-%s", WQ_MEM_RECLAIM,
					     dev_name(bd->dev));
	if (!bn->nq0_wq) {
		bnge_err(bd, "Unable to create NQ0 workqueue.\n");
		rc = -ENOMEM;
		goto err_free_workq;
	}

	bn->rx_ring_size = BNGE_DEFAULT_RX_RING_SIZE;
	bn->tx_ring_size = BNGE_DEFAULT_TX_RING_SIZE;
	bn->rx_dir = DMA_FROM_DEVICE;

	netdev_rss_key_fill(bn->rss_hash_key, sizeof(bn->rss_hash_key));
	bn->rss_hash_key_updated = true;

	bnge_set_tpa_flags(bd);
	bnge_init_ring_params(bn);
	bnge_set_ring_params(bd);

	bnge_init_l2_fltr_tbl(bn);
	bnge_set_dflt_rfs(bn);

	bnge_init_mac_addr(bd);

	rc = bnge_probe_phy(bn, true);
	if (rc)
		goto err_free_nq0_wq;

	rc = bnge_alloc_port_stats(bn);
	if (rc)
		goto err_free_nq0_wq;
	spin_lock_init(&bn->stats_lock);

	spin_lock_init(&bn->ntp_fltr_lock);
	INIT_LIST_HEAD(&bn->usr_fltr_list);

	netdev->request_ops_lock = true;

	rc = bnge_nq0_init(bn);
	if (rc) {
		bnge_err(bd, "NQ0 init failed rc: %d\n", rc);
		goto err_free_port_stats;
	}

	rc = register_netdev(netdev);
	if (rc) {
		dev_err(bd->dev, "Register netdev failed rc: %d\n", rc);
		goto err_uninit_nq0;
	}

	return 0;

err_uninit_nq0:
	bnge_nq0_uninit(bn);
err_free_port_stats:
	bnge_free_port_stats(bn);
err_free_nq0_wq:
	destroy_workqueue(bn->nq0_wq);
err_free_workq:
	destroy_workqueue(bn->bnge_pf_wq);
err_netdev:
	mutex_destroy(&bn->rmap_lock);
	free_netdev(netdev);
	bd->netdev = NULL;
	return rc;
}

void bnge_netdev_free(struct bnge_dev *bd)
{
	struct net_device *netdev = bd->netdev;
	struct bnge_net *bn;

	bn = netdev_priv(netdev);

	unregister_netdev(netdev);

	/* NQ0 can queue sp_task; destroy it before the timer and workqueue */
	bnge_nq0_uninit(bn);
	destroy_workqueue(bn->nq0_wq);

	bnge_free_ntp_fltrs(bn, false);
	bnge_free_l2_filters(bn);

	timer_shutdown_sync(&bn->timer);
	cancel_work_sync(&bn->sp_task);
	bn->sp_event = 0;
	destroy_workqueue(bn->bnge_pf_wq);

	bnge_free_port_stats(bn);

	mutex_destroy(&bn->rmap_lock);
	free_netdev(netdev);
	bd->netdev = NULL;
}
