// SPDX-License-Identifier: BSD-3-Clause-Clear
/*
 * Copyright (c) 2018-2021 The Linux Foundation. All rights reserved.
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include <linux/jhash.h>
#include "core.h"
#include "dp_peer.h"
#include "debug.h"
#include "debugfs.h"
#include "mac.h"

void ath12k_dp_link_peer_free(struct ath12k_dp_link_peer *peer)
{
	list_del(&peer->list);

	kfree(peer->peer_stats.rx_stats);
	kfree(peer);
}

struct ath12k_dp_link_peer *
ath12k_dp_link_peer_find_by_vdev_and_addr(struct ath12k_dp *dp,
					  int vdev_id, const u8 *addr)
{
	struct ath12k_dp_link_peer *peer;

	lockdep_assert_held(&dp->dp_lock);

	list_for_each_entry(peer, &dp->peers, list) {
		if (peer->vdev_id != vdev_id)
			continue;
		if (!ether_addr_equal(peer->addr, addr))
			continue;

		return peer;
	}

	return NULL;
}

struct ath12k_dp_link_peer *
ath12k_dp_link_peer_find_by_pdev_and_addr(struct ath12k_dp *dp, u8 pdev_idx,
					  const u8 *addr)
{
	struct ath12k_dp_link_peer *peer;

	lockdep_assert_held(&dp->dp_lock);

	list_for_each_entry(peer, &dp->peers, list) {
		if (peer->pdev_idx != pdev_idx)
			continue;
		if (!ether_addr_equal(peer->addr, addr))
			continue;

		return peer;
	}

	return NULL;
}

struct ath12k_dp_link_peer *
ath12k_dp_link_peer_find_by_addr(struct ath12k_dp *dp, const u8 *addr)
{
	lockdep_assert_held(&dp->dp_lock);

	return rhashtable_lookup_fast(dp->rhead_peer_addr, addr,
				      dp->rhash_peer_addr_param);
}
EXPORT_SYMBOL(ath12k_dp_link_peer_find_by_addr);

static struct ath12k_dp_link_peer *
ath12k_dp_link_peer_find_by_ml_id(struct ath12k_dp *dp, int ml_peer_id)
{
	struct ath12k_dp_link_peer *peer;

	lockdep_assert_held(&dp->dp_lock);

	list_for_each_entry(peer, &dp->peers, list)
		if (ml_peer_id == peer->ml_id)
			return peer;

	return NULL;
}

static struct ath12k_dp_link_peer *
ath12k_dp_link_peer_search_by_id(struct ath12k_dp *dp, int peer_id)
{
	struct ath12k_dp_link_peer *peer;

	lockdep_assert_held(&dp->dp_lock);

	if (peer_id == HAL_INVALID_PEERID)
		return NULL;

	if (peer_id & ATH12K_PEER_ML_ID_VALID)
		return ath12k_dp_link_peer_find_by_ml_id(dp, peer_id);

	list_for_each_entry(peer, &dp->peers, list)
		if (peer_id == peer->peer_id)
			return peer;

	return NULL;
}

bool ath12k_dp_link_peer_exist_by_vdev_id(struct ath12k_dp *dp, int vdev_id)
{
	struct ath12k_dp_link_peer *peer;

	spin_lock_bh(&dp->dp_lock);

	list_for_each_entry(peer, &dp->peers, list) {
		if (vdev_id == peer->vdev_id) {
			spin_unlock_bh(&dp->dp_lock);
			return true;
		}
	}
	spin_unlock_bh(&dp->dp_lock);
	return false;
}

struct ath12k_dp_link_peer *
ath12k_dp_link_peer_find_by_ast(struct ath12k_dp *dp, int ast_hash)
{
	struct ath12k_dp_link_peer *peer;

	lockdep_assert_held(&dp->dp_lock);

	list_for_each_entry(peer, &dp->peers, list)
		if (ast_hash == peer->ast_hash)
			return peer;

	return NULL;
}

void ath12k_dp_link_peer_unmap_event(struct ath12k_base *ab, u16 peer_id)
{
	struct ath12k_dp_link_peer *peer;
	struct ath12k_dp *dp = ath12k_ab_to_dp(ab);

	spin_lock_bh(&dp->dp_lock);

	peer = ath12k_dp_link_peer_search_by_id(dp, peer_id);
	if (!peer) {
		ath12k_warn(ab, "peer-unmap-event: unknown peer id %d\n",
			    peer_id);
		goto exit;
	}

	ath12k_dbg(ab, ATH12K_DBG_DP_HTT, "htt peer unmap vdev %d peer %pM id %d\n",
		   peer->vdev_id, peer->addr, peer_id);

	ath12k_dp_link_peer_free(peer);
	wake_up(&ab->peer_mapping_wq);

exit:
	spin_unlock_bh(&dp->dp_lock);
}

void ath12k_dp_link_peer_map_event(struct ath12k_base *ab, u8 vdev_id, u16 peer_id,
				   u8 *mac_addr, u16 ast_hash, u16 hw_peer_id)
{
	struct ath12k_dp_link_peer *peer;
	struct ath12k_dp *dp = ath12k_ab_to_dp(ab);
	struct ath12k *ar;

	spin_lock_bh(&dp->dp_lock);
	peer = ath12k_dp_link_peer_find_by_vdev_and_addr(dp, vdev_id, mac_addr);
	if (!peer) {
		peer = kzalloc_obj(*peer, GFP_ATOMIC);
		if (!peer)
			goto exit;

		peer->vdev_id = vdev_id;
		peer->peer_id = peer_id;
		peer->ast_hash = ast_hash;
		peer->hw_peer_id = hw_peer_id;
		ether_addr_copy(peer->addr, mac_addr);

		rcu_read_lock();
		ar = ath12k_mac_get_ar_by_vdev_id(ab, vdev_id);
		if (ar && ath12k_debugfs_is_extd_rx_stats_enabled(ar) &&
		    !peer->peer_stats.rx_stats) {
			peer->peer_stats.rx_stats = kzalloc_obj(*peer->peer_stats.rx_stats,
								GFP_ATOMIC);
		}
		rcu_read_unlock();

		list_add(&peer->list, &dp->peers);
		wake_up(&ab->peer_mapping_wq);
		ewma_avg_rssi_init(&peer->avg_rssi);
	}
	ath12k_dbg(ab, ATH12K_DBG_DP_HTT, "htt peer map vdev %d peer %pM id %d\n",
		   vdev_id, mac_addr, peer_id);

exit:
	spin_unlock_bh(&dp->dp_lock);
}

void ath12k_dp_link_peer_extended_event(struct ath12k_base *ab, u8 vdev_id,
					u16 peer_id, u8 *mac_addr,
					u8 logical_link_id, u8 valid)
{
	struct ath12k_dp *dp = ath12k_ab_to_dp(ab);
	struct ath12k_dp_link_peer *peer;
	struct ath12k_dp_peer *dp_peer;
	struct ath12k *ar;

	if (!valid || logical_link_id >= ATH12K_GROUP_MAX_RADIO) {
		ath12k_warn(ab, "invalid logical link id %u valid %u\n",
			    logical_link_id, valid);
		goto exit;
	}

	spin_lock_bh(&dp->dp_lock);

	peer = ath12k_dp_link_peer_find_by_vdev_and_addr(dp, vdev_id, mac_addr);
	if (!peer) {
		ath12k_warn(ab, "failed to find link peer with vdev id %u addr %pM\n",
			    vdev_id, mac_addr);
		goto unlock;
	}

	if (peer->peer_id != peer_id) {
		ath12k_warn(ab, "link peer id mismatch, expected %u got %u\n",
			    peer->peer_id, peer_id);
		goto unlock;
	}

	dp_peer = peer->dp_peer;

	peer->drv_link_id = logical_link_id;
	dp_peer->link_id_map[peer->drv_link_id] = peer->link_id;

	ath12k_dbg(ab, ATH12K_DBG_DP_HTT,
		   "htt peer extended vdev %d peer %pM id %d logical_link_id %u link_id %u\n",
		   vdev_id, mac_addr, peer_id, logical_link_id, peer->link_id);

unlock:
	spin_unlock_bh(&dp->dp_lock);

exit:
	rcu_read_lock();

	ar = ath12k_mac_get_ar_by_vdev_id(ab, vdev_id);
	if (ar)
		complete(&ar->peer_ext_event_done);
	else
		ath12k_warn(ab, "failed to get ar with vdev id %u\n", vdev_id);

	rcu_read_unlock();
}

static int ath12k_dp_link_peer_rhash_addr_tbl_init(struct ath12k_dp *dp)
{
	struct ath12k_base *ab = dp->ab;
	struct rhashtable_params *param;
	struct rhashtable *rhash_addr_tbl;
	int ret;

	lockdep_assert_held(&dp->link_peer_rhash_tbl_lock);

	rhash_addr_tbl = kzalloc_obj(*dp->rhead_peer_addr);
	if (!rhash_addr_tbl)
		return -ENOMEM;

	param = &dp->rhash_peer_addr_param;

	param->key_offset = offsetof(struct ath12k_dp_link_peer, addr);
	param->head_offset = offsetof(struct ath12k_dp_link_peer, rhash_addr);
	param->key_len = sizeof_field(struct ath12k_dp_link_peer, addr);
	param->automatic_shrinking = true;
	param->nelem_hint = ab->num_radios * ath12k_core_get_max_peers_per_radio(ab);

	ret = rhashtable_init(rhash_addr_tbl, param);
	if (ret) {
		ath12k_warn(ab, "failed to init peer addr rhash table %d\n", ret);
		goto err_free;
	}

	dp->rhead_peer_addr = rhash_addr_tbl;

	return 0;

err_free:
	kfree(rhash_addr_tbl);

	return ret;
}

int ath12k_dp_link_peer_rhash_tbl_init(struct ath12k_dp *dp)
{
	int ret;

	mutex_lock(&dp->link_peer_rhash_tbl_lock);
	ret = ath12k_dp_link_peer_rhash_addr_tbl_init(dp);
	mutex_unlock(&dp->link_peer_rhash_tbl_lock);

	return ret;
}

void ath12k_dp_link_peer_rhash_tbl_destroy(struct ath12k_dp *dp)
{
	guard(mutex)(&dp->link_peer_rhash_tbl_lock);

	if (!dp->rhead_peer_addr)
		return;

	rhashtable_destroy(dp->rhead_peer_addr);
	kfree(dp->rhead_peer_addr);
	dp->rhead_peer_addr = NULL;
}

static int ath12k_dp_link_peer_rhash_insert(struct ath12k_dp *dp,
					    struct ath12k_dp_link_peer *peer)
{
	struct ath12k_dp_link_peer *tmp;

	lockdep_assert_held(&dp->dp_lock);

	tmp = rhashtable_lookup_get_insert_fast(dp->rhead_peer_addr, &peer->rhash_addr,
						dp->rhash_peer_addr_param);
	if (!tmp)
		return 0;
	else if (IS_ERR(tmp))
		return PTR_ERR(tmp);
	else
		return -EEXIST;
}

static int ath12k_dp_link_peer_rhash_remove(struct ath12k_dp *dp,
					    struct ath12k_dp_link_peer *peer)
{
	int ret;

	lockdep_assert_held(&dp->dp_lock);

	ret = rhashtable_remove_fast(dp->rhead_peer_addr, &peer->rhash_addr,
				     dp->rhash_peer_addr_param);
	if (ret && ret != -ENOENT)
		return ret;

	return 0;
}

int ath12k_dp_link_peer_rhash_add(struct ath12k_dp *dp,
				  struct ath12k_dp_link_peer *peer)
{
	int ret;

	lockdep_assert_held(&dp->dp_lock);

	ret = ath12k_dp_link_peer_rhash_insert(dp, peer);
	if (ret)
		ath12k_warn(dp, "failed to add peer %pM with id %d in rhash_addr ret %d\n",
			    peer->addr, peer->peer_id, ret);

	return ret;
}

void ath12k_dp_link_peer_rhash_delete(struct ath12k_dp *dp,
				      struct ath12k_dp_link_peer *peer)
{
	/* No failure handling and hence return type is void */
	int ret;

	lockdep_assert_held(&dp->dp_lock);

	ret = ath12k_dp_link_peer_rhash_remove(dp, peer);
	if (ret)
		ath12k_warn(dp, "failed to remove peer %pM with id %d in rhash_addr ret %d\n",
			    peer->addr, peer->peer_id, ret);
}

static u32 ath12k_dp_peer_addr_hash(const u8 *addr)
{
	return jhash(addr, ETH_ALEN, 0);
}

struct ath12k_dp_peer *ath12k_dp_peer_find_by_addr(struct ath12k_dp_hw *dp_hw, u8 *addr)
{
	struct ath12k_dp_peer *dp_peer;
	u32 hash;

	lockdep_assert_held(&dp_hw->peer_lock);

	hash = ath12k_dp_peer_addr_hash(addr);
	hash_for_each_possible(dp_hw->peer_hash, dp_peer, hash_node, hash) {
		if (ether_addr_equal(dp_peer->addr, addr))
			return dp_peer;
	}

	return NULL;
}
EXPORT_SYMBOL(ath12k_dp_peer_find_by_addr);

void ath12k_dp_peer_hash_table_add(struct ath12k_dp_hw *dp_hw,
				   struct ath12k_dp_peer *dp_peer)
{
	u32 hash;

	lockdep_assert_held(&dp_hw->peer_lock);

	hash = ath12k_dp_peer_addr_hash(dp_peer->addr);
	hash_add(dp_hw->peer_hash, &dp_peer->hash_node, hash);
}
EXPORT_SYMBOL(ath12k_dp_peer_hash_table_add);

void ath12k_dp_peer_hash_table_delete(struct ath12k_dp_hw *dp_hw,
				      struct ath12k_dp_peer *dp_peer)
{
	lockdep_assert_held(&dp_hw->peer_lock);

	hash_del(&dp_peer->hash_node);
}
EXPORT_SYMBOL(ath12k_dp_peer_hash_table_delete);

struct ath12k_dp_peer *ath12k_dp_peer_find_by_addr_and_sta(struct ath12k_dp_hw *dp_hw,
							   u8 *addr,
							   struct ieee80211_sta *sta)
{
	struct ath12k_dp_peer *dp_peer;
	u32 hash;

	lockdep_assert_held(&dp_hw->peer_lock);

	hash = ath12k_dp_peer_addr_hash(addr);
	hash_for_each_possible(dp_hw->peer_hash, dp_peer, hash_node, hash) {
		if (ether_addr_equal(dp_peer->addr, addr) && (dp_peer->sta == sta))
			return dp_peer;
	}

	return NULL;
}
EXPORT_SYMBOL(ath12k_dp_peer_find_by_addr_and_sta);

struct ath12k_dp_peer *
ath12k_dp_peer_create_find(struct ath12k_dp_hw *dp_hw,
			   u8 *addr,
			   struct ieee80211_sta *sta,
			   bool mlo_peer)
{
	struct ath12k_dp_peer *dp_peer;
	u32 hash;

	lockdep_assert_held(&dp_hw->peer_lock);

	hash = ath12k_dp_peer_addr_hash(addr);
	hash_for_each_possible(dp_hw->peer_hash, dp_peer, hash_node, hash) {
		if (ether_addr_equal(dp_peer->addr, addr)) {
			if (!sta || mlo_peer || dp_peer->is_mlo ||
			    dp_peer->sta == sta)
				return dp_peer;
		}
	}

	return NULL;
}
EXPORT_SYMBOL(ath12k_dp_peer_create_find);

struct ath12k_dp_peer *ath12k_dp_peer_find_by_peerid(struct ath12k_pdev_dp *dp_pdev,
						     u16 peer_id)
{
	u16 index;
	struct ath12k_dp *dp = dp_pdev->dp;

	RCU_LOCKDEP_WARN(!rcu_read_lock_held(),
			 "ath12k dp peer find by peerid index called without rcu lock");

	if (peer_id >= ATH12K_DP_PEER_ID_INVALID)
		return NULL;

	index = ath12k_dp_peer_get_peerid_index(dp, peer_id);

	return rcu_dereference(dp_pdev->dp_hw->dp_peers[index]);
}
EXPORT_SYMBOL(ath12k_dp_peer_find_by_peerid);

struct ath12k_dp_link_peer *
ath12k_dp_link_peer_find_by_peerid(struct ath12k_pdev_dp *dp_pdev, u16 peer_id)
{
	struct ath12k_dp_peer *dp_peer = NULL;
	u8 link_id;

	RCU_LOCKDEP_WARN(!rcu_read_lock_held(),
			 "ath12k dp link peer find by peerid index called without rcu lock");

	if (dp_pdev->hw_link_id >= ATH12K_GROUP_MAX_RADIO)
		return NULL;

	dp_peer = ath12k_dp_peer_find_by_peerid(dp_pdev, peer_id);
	if (!dp_peer)
		return NULL;

	link_id = dp_peer->link_id_map[dp_pdev->hw_link_id];

	return rcu_dereference(dp_peer->link_peers[link_id]);
}
EXPORT_SYMBOL(ath12k_dp_link_peer_find_by_peerid);

int ath12k_dp_peer_alloc_logical_link_id(struct ath12k_dp *dp,
					 struct ath12k_dp_link_peer *peer)
{
	struct ath12k_dp_peer *dp_peer = peer->dp_peer;
	u8 slot;

	lockdep_assert_held(&dp->dp_lock);

	if (dp->hw_params->support_hw_link_id)
		return 0;

	if (test_bit(WMI_TLV_SERVICE_PER_LINK_STATS_SUPPORT,
		     dp->ab->wmi_ab.svc_map))
		return 0;

	slot = __ffs(dp_peer->free_slot_map);
	if (slot >= ARRAY_SIZE(dp_peer->link_id_map))
		return -ENOSPC;

	dp_peer->free_slot_map &= ~BIT(slot);
	peer->drv_link_id = slot;
	dp_peer->link_id_map[slot] = peer->link_id;

	return 0;
}

static void ath12k_dp_peer_free_logical_link_id(struct ath12k_dp *dp,
						struct ath12k_dp_link_peer *peer)
{
	struct ath12k_dp_peer *dp_peer = peer->dp_peer;

	lockdep_assert_held(&dp->dp_lock);

	if (dp->hw_params->support_hw_link_id)
		return;

	if (test_bit(WMI_TLV_SERVICE_PER_LINK_STATS_SUPPORT,
		     dp->ab->wmi_ab.svc_map))
		return;

	dp_peer->free_slot_map |= BIT(peer->drv_link_id);
}

u16 ath12k_dp_peer_get_peer_id(struct ath12k_dp_hw *dp_hw,
			       struct ieee80211_sta *sta)
{
	u16 peer_id = ATH12K_MLO_PEER_ID_INVALID;
	struct ath12k_dp_peer *dp_peer;

	spin_lock_bh(&dp_hw->peer_lock);
	dp_peer = ath12k_dp_peer_find_by_addr_and_sta(dp_hw, sta->addr, sta);
	if (dp_peer)
		peer_id = dp_peer->peer_id;
	spin_unlock_bh(&dp_hw->peer_lock);

	return peer_id;
}

u16 ath12k_dp_peer_get_sta_id(struct ath12k_dp_hw *dp_hw,
			      struct ieee80211_sta *sta)
{
	u16 sta_id = ATH12K_STA_ID_INVALID;
	struct ath12k_dp_peer *dp_peer;

	spin_lock_bh(&dp_hw->peer_lock);
	dp_peer = ath12k_dp_peer_find_by_addr_and_sta(dp_hw, sta->addr, sta);
	if (dp_peer)
		sta_id = dp_peer->sta_id;
	spin_unlock_bh(&dp_hw->peer_lock);

	return sta_id;
}

int ath12k_dp_link_peer_assign(struct ath12k_dp *dp, struct ath12k_dp_hw *dp_hw,
			       u8 vdev_id, struct ieee80211_sta *sta, u8 *addr,
			       u8 link_id, u32 hw_link_id)
{
	struct ath12k_dp_peer *dp_peer;
	struct ath12k_dp_link_peer *peer, *temp_peer;
	u16 peerid_index;
	int ret = -EINVAL;
	u8 *dp_peer_mac = !sta ? addr : sta->addr;

	spin_lock_bh(&dp->dp_lock);

	peer = ath12k_dp_link_peer_find_by_vdev_and_addr(dp, vdev_id, addr);
	if (!peer) {
		ath12k_warn(dp, "failed to find dp_link_peer with mac %pM on vdev %u\n",
			    addr, vdev_id);
		ret = -ENOENT;
		goto err_peer;
	}

	spin_lock_bh(&dp_hw->peer_lock);

	dp_peer = ath12k_dp_peer_find_by_addr_and_sta(dp_hw, dp_peer_mac, sta);
	if (!dp_peer) {
		ath12k_warn(dp, "failed to find dp_peer with mac %pM\n", dp_peer_mac);
		ret = -ENOENT;
		goto err_dp_peer;
	}

	peer->dp_peer = dp_peer;

	/*
	 * Only devices that use hw_link_id can map it to the IEEE80211
	 * link id here. Devices that do not support hw_link_id fill
	 * link_id_map later, either from the PEER_EXTENDED HTT event or
	 * from the logical link id allocated at peer assoc.
	 */
	if (dp->hw_params->support_hw_link_id) {
		peer->drv_link_id = hw_link_id;
		dp_peer->link_id_map[peer->drv_link_id] = link_id;
	}

	if (peer->peer_id != ATH12K_MLO_PEER_ID_INVALID) {
		if (!dp_peer->is_mlo)
			dp_peer->peer_id = peer->peer_id;
		peerid_index = ath12k_dp_peer_get_peerid_index(dp, peer->peer_id);
		rcu_assign_pointer(dp_hw->dp_peers[peerid_index], dp_peer);
	}

	rcu_assign_pointer(dp_peer->link_peers[peer->link_id], peer);

	spin_unlock_bh(&dp_hw->peer_lock);

	if (dp->hw_params->support_hw_link_id) {
		/*
		 * In case of Split PHY and roaming scenario, pdev idx
		 * might differ but both the pdev will share same rhash
		 * table. In that case update the rhash table if link_peer is
		 * already present
		 */
		temp_peer = ath12k_dp_link_peer_find_by_addr(dp, addr);
		if (temp_peer && temp_peer->drv_link_id != hw_link_id)
			ath12k_dp_link_peer_rhash_delete(dp, temp_peer);

		ret = ath12k_dp_link_peer_rhash_add(dp, peer);
		if (ret) {
			/*
			 * If new entry addition failed, add back old entry
			 * If old entry addition also fails, then nothing
			 * can be done, simply proceed
			 */
			if (temp_peer)
				ath12k_dp_link_peer_rhash_add(dp, temp_peer);
		}
	} else {
		ret = ath12k_dp_link_peer_rhash_add(dp, peer);
	}

	spin_unlock_bh(&dp->dp_lock);

	return ret;

err_dp_peer:
	spin_unlock_bh(&dp_hw->peer_lock);

err_peer:
	spin_unlock_bh(&dp->dp_lock);

	return ret;
}

void ath12k_dp_link_peer_unassign(struct ath12k_dp *dp, struct ath12k_dp_hw *dp_hw,
				  u8 vdev_id, u8 *addr, u32 hw_link_id)
{
	struct ath12k_dp_peer *dp_peer;
	struct ath12k_dp_link_peer *peer, *temp_peer;
	u16 peerid_index;

	spin_lock_bh(&dp->dp_lock);

	peer = ath12k_dp_link_peer_find_by_vdev_and_addr(dp, vdev_id, addr);
	if (!peer || !peer->dp_peer) {
		spin_unlock_bh(&dp->dp_lock);
		return;
	}

	spin_lock_bh(&dp_hw->peer_lock);

	dp_peer = peer->dp_peer;
	dp_peer->link_id_map[peer->drv_link_id] = 0;

	ath12k_dp_peer_free_logical_link_id(dp, peer);

	rcu_assign_pointer(dp_peer->link_peers[peer->link_id], NULL);

	if (peer->peer_id != ATH12K_MLO_PEER_ID_INVALID) {
		peerid_index = ath12k_dp_peer_get_peerid_index(dp, peer->peer_id);
		rcu_assign_pointer(dp_hw->dp_peers[peerid_index], NULL);
	}

	spin_unlock_bh(&dp_hw->peer_lock);

	if (dp->hw_params->support_hw_link_id) {
		/* To handle roaming and split phy scenario */
		temp_peer = ath12k_dp_link_peer_find_by_addr(dp, addr);
		if (temp_peer && temp_peer->drv_link_id == hw_link_id)
			ath12k_dp_link_peer_rhash_delete(dp, peer);
	} else {
		ath12k_dp_link_peer_rhash_delete(dp, peer);
	}

	spin_unlock_bh(&dp->dp_lock);

	synchronize_rcu();
}

void
ath12k_dp_link_peer_get_sta_rate_info_stats(struct ath12k_dp *dp, const u8 *addr,
					    struct ath12k_dp_link_peer_rate_info *info)
{
	struct ath12k_dp_link_peer *link_peer;

	guard(spinlock_bh)(&dp->dp_lock);

	link_peer = ath12k_dp_link_peer_find_by_addr(dp, addr);
	if (!link_peer)
		return;

	info->rx_duration = link_peer->rx_duration;
	info->tx_duration = link_peer->tx_duration;
	info->txrate.legacy = link_peer->txrate.legacy;
	info->txrate.mcs = link_peer->txrate.mcs;
	info->txrate.nss = link_peer->txrate.nss;
	info->txrate.bw = link_peer->txrate.bw;
	info->txrate.he_gi = link_peer->txrate.he_gi;
	info->txrate.he_dcm = link_peer->txrate.he_dcm;
	info->txrate.he_ru_alloc = link_peer->txrate.he_ru_alloc;
	info->txrate.flags = link_peer->txrate.flags;
	info->rssi_comb = link_peer->rssi_comb;
	info->signal_avg = ewma_avg_rssi_read(&link_peer->avg_rssi);
}

void ath12k_dp_link_peer_reset_rx_stats(struct ath12k_dp *dp, const u8 *addr)
{
	struct ath12k_rx_peer_stats *rx_stats;
	struct ath12k_dp_link_peer *link_peer;

	guard(spinlock_bh)(&dp->dp_lock);

	link_peer = ath12k_dp_link_peer_find_by_addr(dp, addr);
	if (!link_peer || !link_peer->peer_stats.rx_stats)
		return;

	rx_stats = link_peer->peer_stats.rx_stats;
	if (rx_stats)
		memset(rx_stats, 0, sizeof(*rx_stats));
}

int ath12k_dp_peer_fixup_peer_id(struct ath12k_base *ab,
				 const u8 *peer_addr, u16 peer_id)
{
	struct ath12k_dp_link_peer *link_peer;
	struct ath12k_dp_peer *dp_peer = NULL;
	struct ath12k_hw_group *ag = ab->ag;
	struct ath12k_dp_hw *dp_hw = NULL;
	struct ath12k_hw *ah;
	int i;

	if (peer_id >= (ATH12K_PEER_ML_ID_VALID | ATH12K_MAX_MLO_PEERS))
		return -EINVAL;

	for (i = 0; i < ag->num_hw; i++) {
		ah = ag->ah[i];
		if (!ah)
			continue;

		spin_lock_bh(&ah->dp_hw.peer_lock);
		dp_peer = ath12k_dp_peer_find_by_addr(&ah->dp_hw,
						      (u8 *)peer_addr);
		if (dp_peer) {
			dp_hw = &ah->dp_hw;
			break;
		}
		spin_unlock_bh(&ah->dp_hw.peer_lock);
	}

	if (!dp_peer)
		return -ENOENT;

	/* dp_hw->peer_lock is held */

	dp_peer->peer_id = peer_id;
	rcu_assign_pointer(dp_hw->dp_peers[peer_id], dp_peer);

	for (i = 0; i < ATH12K_NUM_MAX_LINKS; i++) {
		link_peer = rcu_dereference_protected(dp_peer->link_peers[i],
						      lockdep_is_held(&dp_hw->peer_lock));
		if (link_peer)
			link_peer->ml_id = peer_id;
	}

	ath12k_sta_to_ahsta(dp_peer->sta)->ml_peer_id = peer_id;

	spin_unlock_bh(&dp_hw->peer_lock);

	complete(&ah->peer_ml_id_done);

	return 0;
}
