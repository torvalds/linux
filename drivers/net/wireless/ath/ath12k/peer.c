// SPDX-License-Identifier: BSD-3-Clause-Clear
/*
 * Copyright (c) 2018-2021 The Linux Foundation. All rights reserved.
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include "core.h"
#include "peer.h"
#include "debug.h"
#include "debugfs.h"

static void ath12k_peer_delete_wait_register(struct ath12k *ar,
					     struct ath12k_peer_delete_wait *wait,
					     u32 vdev_id, const u8 *addr)
{
	wait->vdev_id = vdev_id;
	ether_addr_copy(wait->addr, addr);
	init_completion(&wait->done);

	spin_lock_bh(&ar->data_lock);
	list_add(&wait->list, &ar->peer_delete_waits);
	spin_unlock_bh(&ar->data_lock);
}

static void ath12k_peer_delete_wait_unregister(struct ath12k *ar,
					       struct ath12k_peer_delete_wait *wait)
{
	spin_lock_bh(&ar->data_lock);
	list_del(&wait->list);
	spin_unlock_bh(&ar->data_lock);
}

void ath12k_peer_delete_resp_signal(struct ath12k *ar, u32 vdev_id, const u8 *addr)
{
	struct ath12k_peer_delete_wait *wait;

	guard(spinlock_bh)(&ar->data_lock);

	list_for_each_entry(wait, &ar->peer_delete_waits, list) {
		if (wait->vdev_id == vdev_id &&
		    ether_addr_equal(wait->addr, addr)) {
			complete(&wait->done);
			return;
		}
	}

	ath12k_warn(ar->ab, "failed to find link peer with vdev id %u addr %pM\n",
		    vdev_id, addr);
}

void ath12k_peer_delete_wait_flush(struct ath12k *ar)
{
	struct ath12k_peer_delete_wait *wait;

	spin_lock_bh(&ar->data_lock);
	list_for_each_entry(wait, &ar->peer_delete_waits, list)
		complete(&wait->done);
	spin_unlock_bh(&ar->data_lock);
}

static int ath12k_wait_for_dp_link_peer_common(struct ath12k_base *ab, int vdev_id,
					       const u8 *addr, bool expect_mapped)
{
	int ret;
	struct ath12k_dp *dp = ath12k_ab_to_dp(ab);

	ret = wait_event_timeout(ab->peer_mapping_wq, ({
				bool mapped;

				spin_lock_bh(&dp->dp_lock);
				mapped = !!ath12k_dp_link_peer_find_by_vdev_and_addr(dp,
										vdev_id,
										addr);
				spin_unlock_bh(&dp->dp_lock);

				(mapped == expect_mapped ||
				 test_bit(ATH12K_FLAG_CRASH_FLUSH, &ab->dev_flags));
				}), 3 * HZ);

	if (ret <= 0)
		return -ETIMEDOUT;

	return 0;
}

void ath12k_peer_cleanup(struct ath12k *ar, u32 vdev_id)
{
	struct ath12k_dp_link_peer *peer, *tmp;
	struct ath12k_base *ab = ar->ab;
	struct ath12k_dp *dp = ath12k_ab_to_dp(ab);

	lockdep_assert_wiphy(ath12k_ar_to_hw(ar)->wiphy);

	spin_lock_bh(&dp->dp_lock);
	list_for_each_entry_safe(peer, tmp, &dp->peers, list) {
		if (peer->vdev_id != vdev_id)
			continue;

		ath12k_warn(ab, "removing stale peer %pM from vdev_id %d\n",
			    peer->addr, vdev_id);

		ath12k_dp_link_peer_free(peer);
		ar->num_peers--;
	}

	spin_unlock_bh(&dp->dp_lock);
}

static int ath12k_wait_for_peer_deleted(struct ath12k *ar, int vdev_id, const u8 *addr)
{
	return ath12k_wait_for_dp_link_peer_common(ar->ab, vdev_id, addr, false);
}

int ath12k_wait_for_peer_delete_done(struct ath12k *ar,
				     struct ath12k_peer_delete_wait *wait)
{
	unsigned long time_left;
	int ret;

	ret = ath12k_wait_for_peer_deleted(ar, wait->vdev_id, wait->addr);
	if (ret) {
		ath12k_warn(ar->ab, "failed wait for peer deleted\n");
		return ret;
	}

	time_left = wait_for_completion_timeout(&wait->done, 3 * HZ);
	if (time_left == 0) {
		ath12k_warn(ar->ab, "Timeout in receiving peer delete response\n");
		return -ETIMEDOUT;
	}

	return 0;
}

static int ath12k_peer_delete_send(struct ath12k *ar, u32 vdev_id, const u8 *addr)
{
	struct ath12k_base *ab = ar->ab;
	int ret;

	lockdep_assert_wiphy(ath12k_ar_to_hw(ar)->wiphy);

	ret = ath12k_wmi_send_peer_delete_cmd(ar, addr, vdev_id);
	if (ret) {
		ath12k_warn(ab,
			    "failed to delete peer vdev_id %d addr %pM ret %d\n",
			    vdev_id, addr, ret);
		return ret;
	}

	return 0;
}

int ath12k_peer_delete(struct ath12k *ar, u32 vdev_id, u8 *addr)
{
	struct ath12k_peer_delete_wait wait;
	int ret;

	lockdep_assert_wiphy(ath12k_ar_to_hw(ar)->wiphy);

	ath12k_dp_link_peer_unassign(ath12k_ab_to_dp(ar->ab),
				     &(ath12k_ar_to_ah(ar)->dp_hw), vdev_id,
				     addr, ar->hw_link_id);

	/*
	 * Register the stack waiter before sending so the resp_event for
	 * this peer cannot arrive while no waiter is queued.
	 */
	ath12k_peer_delete_wait_register(ar, &wait, vdev_id, addr);

	ret = ath12k_peer_delete_send(ar, vdev_id, addr);
	if (ret)
		goto out;

	ret = ath12k_wait_for_peer_delete_done(ar, &wait);
	if (ret)
		goto out;

	ar->num_peers--;

out:
	ath12k_peer_delete_wait_unregister(ar, &wait);
	return ret;
}

static int ath12k_wait_for_peer_map_event(struct ath12k *ar, int vdev_id, const u8 *addr)
{
	return ath12k_wait_for_dp_link_peer_common(ar->ab, vdev_id, addr, true);
}

static int ath12k_wait_for_peer_create_done(struct ath12k *ar, u32 vdev_id,
					    const u8 *addr)
{
	struct ath12k_base *ab = ar->ab;
	unsigned long time_left;

	/*
	 * On devices that confirm peer creation via the HTT peer-map event,
	 * peer_create_done is not used - the peer-map is the exclusive signal.
	 */
	if (ab->hw_params->map_event_required)
		return ath12k_wait_for_peer_map_event(ar, vdev_id, addr);

	/* On devices that use WMI PEER_CREATE_CONF instead of HTT peer-map. */
	time_left = wait_for_completion_timeout(&ar->peer_create_done, 3 * HZ);
	if (!time_left) {
		ath12k_warn(ar->ab,
			    "timeout waiting for peer_create_done peer_addr:%pM\n",
			    addr);
		return -ETIMEDOUT;
	}

	return 0;
}

int ath12k_peer_create(struct ath12k *ar, struct ath12k_link_vif *arvif,
		       struct ieee80211_sta *sta,
		       struct ath12k_wmi_peer_create_arg *arg)
{
	struct ieee80211_vif *vif = ath12k_ahvif_to_vif(arvif->ahvif);
	struct ath12k_vif *ahvif = arvif->ahvif;
	struct ath12k_dp_link_vif *dp_link_vif;
	struct ath12k_link_sta *arsta;
	u8 link_id = arvif->link_id;
	struct ath12k_dp_link_peer *peer;
	struct ath12k_sta *ahsta;
	u16 ml_peer_id;
	int ret;
	struct ath12k_dp *dp = ath12k_ab_to_dp(ar->ab);

	lockdep_assert_wiphy(ath12k_ar_to_hw(ar)->wiphy);

	dp_link_vif = ath12k_dp_vif_to_dp_link_vif(&ahvif->dp_vif, link_id);

	if (ar->num_peers > (ar->max_num_peers - 1)) {
		ath12k_warn(ar->ab,
			    "failed to create peer due to insufficient peer entry resource in firmware\n");
		return -ENOBUFS;
	}

	spin_lock_bh(&dp->dp_lock);
	peer = ath12k_dp_link_peer_find_by_pdev_and_addr(dp, ar->pdev_idx,
							 arg->peer_addr);
	if (peer) {
		spin_unlock_bh(&dp->dp_lock);
		return -EINVAL;
	}
	spin_unlock_bh(&dp->dp_lock);

	reinit_completion(&ar->peer_create_done);

	ret = ath12k_wmi_send_peer_create_cmd(ar, arg);
	if (ret) {
		ath12k_warn(ar->ab,
			    "failed to send peer create vdev_id %d ret %d\n",
			    arg->vdev_id, ret);
		return ret;
	}

	ret = ath12k_wait_for_peer_create_done(ar, arg->vdev_id,
					       arg->peer_addr);
	if (ret)
		return ret;

	spin_lock_bh(&dp->dp_lock);

	peer = ath12k_dp_link_peer_find_by_vdev_and_addr(dp, arg->vdev_id,
							 arg->peer_addr);
	if (!peer) {
		struct ath12k_peer_delete_wait wait;

		spin_unlock_bh(&dp->dp_lock);
		ath12k_warn(ar->ab, "failed to find peer %pM on vdev %i after creation\n",
			    arg->peer_addr, arg->vdev_id);

		ath12k_peer_delete_wait_register(ar, &wait, arg->vdev_id,
						 arg->peer_addr);

		ret = ath12k_wmi_send_peer_delete_cmd(ar, arg->peer_addr,
						      arg->vdev_id);
		if (ret) {
			ath12k_warn(ar->ab, "failed to delete peer vdev_id %d addr %pM\n",
				    arg->vdev_id, arg->peer_addr);
			ath12k_peer_delete_wait_unregister(ar, &wait);
			return ret;
		}

		ret = ath12k_wait_for_peer_delete_done(ar, &wait);
		ath12k_peer_delete_wait_unregister(ar, &wait);
		if (ret)
			return ret;

		return -ENOENT;
	}

	peer->pdev_idx = ar->pdev_idx;
	if (vif->type == NL80211_IFTYPE_STATION) {
		dp_link_vif->ast_hash = peer->ast_hash;
		dp_link_vif->ast_idx = peer->hw_peer_id;
	}

	if (sta) {
		ahsta = ath12k_sta_to_ahsta(sta);
		arsta = wiphy_dereference(ath12k_ar_to_hw(ar)->wiphy,
					  ahsta->link[link_id]);
		/* TODO: Split DP related field usage to DP peer structure */
		arsta->tcl_metadata = u16_encode_bits(0, HTT_TCL_META_DATA_TYPE) |
				      u16_encode_bits(peer->peer_id,
						      HTT_TCL_META_DATA_PEER_ID) |
				      u16_encode_bits(0, HTT_TCL_META_DATA_VALID_HTT);
		arsta->ast_hash = peer->ast_hash;
		arsta->ast_idx = peer->hw_peer_id;
		peer->link_id = arsta->link_id;

		/* Fill ML info into created peer */
		if (sta->mlo) {
			ml_peer_id = ahsta->ml_peer_id;
			/*
			 * For chips where firmware allocates the ML peer ID,
			 * ml_peer_id is ATH12K_MLO_PEER_ID_PENDING here. The
			 * MLO_RX_PEER_MAP HTT event handler fixes up
			 * peer->ml_id once the ID is known.
			 */
			if (ml_peer_id == ATH12K_MLO_PEER_ID_PENDING)
				peer->ml_id = ATH12K_MLO_PEER_ID_INVALID;
			else
				peer->ml_id = ml_peer_id;
			ether_addr_copy(peer->ml_addr, sta->addr);

			/* the assoc link is considered primary for now */
			peer->primary_link = arsta->is_assoc_link;
			peer->mlo = true;
		} else {
			peer->ml_id = ATH12K_MLO_PEER_ID_INVALID;
			peer->primary_link = true;
			peer->mlo = false;
		}
	}

	ar->num_peers++;

	spin_unlock_bh(&dp->dp_lock);

	if (arvif->link_id < IEEE80211_MLD_MAX_NUM_LINKS) {
		ret = ath12k_dp_link_peer_assign(ath12k_ab_to_dp(ar->ab),
						 &(ath12k_ar_to_ah(ar)->dp_hw),
						 arvif->vdev_id, sta,
						 (u8 *)arg->peer_addr, link_id,
						 ar->hw_link_id);
	}

	if (vif->type == NL80211_IFTYPE_AP && peer->dp_peer)
		peer->dp_peer->ucast_ra_only = true;

	return ret;
}

int ath12k_peer_ml_alloc(struct ath12k_hw *ah, struct ath12k_dp *dp, u16 *peer_id)
{
	u16 ml_peer_id;

	lockdep_assert_wiphy(ah->hw->wiphy);

	/*
	 * On devices that use globally unique peer IDs the peer ID is allocated
	 * at host and is used as a common id to represent ML peer and its link peers
	 * for MLO cases or just as the link peer id for non ML cases.
	 */
	if (dp->global_peer_id_supported) {
		*peer_id = ATH12K_MLO_PEER_ID_INVALID;
		return 0;
	}

	if (!ah->host_alloc_ml_id) {
		/*
		 * On devices where firmware assigns the ML peer ID, defer the
		 * RCU table publish to the HTT_T2H_MSG_TYPE_MLO_RX_PEER_MAP
		 * handler.
		 */
		*peer_id = ATH12K_MLO_PEER_ID_PENDING;
		return 0;
	}

	for (ml_peer_id = 0; ml_peer_id < ATH12K_MAX_MLO_PEERS; ml_peer_id++) {
		if (test_bit(ml_peer_id, ah->free_ml_peer_id_map))
			continue;

		set_bit(ml_peer_id, ah->free_ml_peer_id_map);
		break;
	}

	if (ml_peer_id == ATH12K_MAX_MLO_PEERS) {
		*peer_id = ATH12K_MLO_PEER_ID_INVALID;
		return -ENOMEM;
	}

	*peer_id = ml_peer_id | ATH12K_PEER_ML_ID_VALID;
	return 0;
}

void ath12k_peer_ml_free(struct ath12k_hw *ah, struct ath12k_sta *ahsta)
{
	lockdep_assert_wiphy(ah->hw->wiphy);

	/*
	 * Only devices that allocate the ID on the host own a slot in
	 * free_ml_peer_id_map.
	 */
	if (ah->host_alloc_ml_id &&
	    (ahsta->ml_peer_id <
	     (ATH12K_MAX_MLO_PEERS | ATH12K_PEER_ML_ID_VALID)))
		clear_bit(ahsta->ml_peer_id & ~ATH12K_PEER_ML_ID_VALID,
			  ah->free_ml_peer_id_map);
	ahsta->ml_peer_id = ATH12K_MLO_PEER_ID_INVALID;
	ahsta->ml_ready = false;
}

int ath12k_peer_mlo_link_peers_delete(struct ath12k_vif *ahvif, struct ath12k_sta *ahsta)
{
	DECLARE_BITMAP(registered, IEEE80211_MLD_MAX_NUM_LINKS);
	struct ieee80211_sta *sta = ath12k_ahsta_to_sta(ahsta);
	struct ath12k_hw *ah = ahvif->ah;
	struct ath12k_link_vif *arvif;
	struct ath12k_link_sta *arsta;
	int ret, err_ret = 0;
	unsigned long links;
	struct ath12k *ar;
	u8 link_id;

	lockdep_assert_wiphy(ah->hw->wiphy);

	if (!sta->mlo)
		return -EINVAL;

	struct ath12k_peer_delete_wait *waits __free(kfree) =
				kzalloc_objs(*waits, IEEE80211_MLD_MAX_NUM_LINKS);
	if (!waits)
		return -ENOMEM;

	bitmap_zero(registered, IEEE80211_MLD_MAX_NUM_LINKS);

	/*
	 * Firmware expects delete of all link peers at once before waiting
	 * for reception of peer unmap or delete responses. Phase 1 registers
	 * a per-link stack waiter and sends WMI peer delete for every
	 * link; the resp_event handler matches each response to its
	 * (vdev_id, addr) waiter on ar->peer_delete_waits.
	 */
	links = ahsta->links_map;
	for_each_set_bit(link_id, &links, IEEE80211_MLD_MAX_NUM_LINKS) {
		arvif = wiphy_dereference(ah->hw->wiphy, ahvif->link[link_id]);
		arsta = wiphy_dereference(ah->hw->wiphy, ahsta->link[link_id]);
		if (!arvif || !arsta)
			continue;

		ar = arvif->ar;
		if (!ar)
			continue;

		ath12k_dp_peer_cleanup(ar, arvif->vdev_id, arsta->addr);

		ath12k_dp_link_peer_unassign(ath12k_ab_to_dp(ar->ab),
					     &(ath12k_ar_to_ah(ar)->dp_hw),
					     arvif->vdev_id, arsta->addr,
					     ar->hw_link_id);

		ath12k_peer_delete_wait_register(ar, &waits[link_id],
						 arvif->vdev_id, arsta->addr);

		ret = ath12k_peer_delete_send(ar, arvif->vdev_id, arsta->addr);
		if (ret) {
			ath12k_warn(ar->ab,
				    "failed to delete peer vdev_id %d addr %pM ret %d\n",
				    arvif->vdev_id, arsta->addr, ret);
			err_ret = ret;
			ath12k_peer_delete_wait_unregister(ar, &waits[link_id]);
			continue;
		}

		set_bit(link_id, registered);
	}

	/*
	 * Phase 2: wait for unmap + delete_resp on each registered link
	 * and tear down the waiter.
	 */
	links = ahsta->links_map;
	for_each_set_bit(link_id, &links, IEEE80211_MLD_MAX_NUM_LINKS) {
		if (!test_bit(link_id, registered))
			continue;

		arvif = wiphy_dereference(ah->hw->wiphy, ahvif->link[link_id]);
		ar = arvif->ar;

		ret = ath12k_wait_for_peer_delete_done(ar, &waits[link_id]);
		ath12k_peer_delete_wait_unregister(ar, &waits[link_id]);
		if (ret) {
			err_ret = ret;
			continue;
		}
		ar->num_peers--;
	}

	return err_ret;
}

static u64 ath12k_link_sta_hash_key(const u8 *addr)
{
	return ether_addr_to_u64(addr);
}

static u32 ath12k_link_sta_hash_idx(struct ath12k *ar, const u8 *addr)
{
	u64 key = ath12k_link_sta_hash_key(addr);

	return hash_min(key, ar->arsta_hash_bits);
}

int ath12k_link_sta_hlist_add(struct ath12k *ar,
			      struct ath12k_link_sta *arsta)
{
	struct ath12k_link_sta *tmp;
	struct hlist_head *bucket;

	lockdep_assert_held(&ar->data_lock);

	bucket = &ar->arsta_hlist[ath12k_link_sta_hash_idx(ar, arsta->addr)];
	hlist_for_each_entry(tmp, bucket, hash_node) {
		if (ether_addr_equal(tmp->addr, arsta->addr)) {
			ath12k_warn(ar->ab, "arsta %pM already present in hash table\n",
				    arsta->addr);
			return -EEXIST;
		}
	}

	hlist_add_head(&arsta->hash_node, bucket);
	return 0;
}

void ath12k_link_sta_hlist_delete(struct ath12k *ar,
				  struct ath12k_link_sta *arsta)
{
	lockdep_assert_held(&ar->data_lock);

	hlist_del_init(&arsta->hash_node);
}

int ath12k_link_sta_hlist_allocate(struct ath12k *ar)
{
	struct hlist_head *arsta_hlist;
	u32 sta_max, buckets;
	u8 hash_bits;

	sta_max = ath12k_core_get_max_station_per_radio(ar->ab);
	hash_bits = order_base_2(sta_max);

	buckets = BIT(hash_bits);
	arsta_hlist = kcalloc(buckets, sizeof(*arsta_hlist), GFP_KERNEL);
	if (!arsta_hlist)
		return -ENOMEM;

	__hash_init(arsta_hlist, buckets);

	ar->arsta_hash_bits = hash_bits;
	ar->arsta_hlist = arsta_hlist;

	return 0;
}

void ath12k_link_sta_hlist_flush(struct ath12k *ar)
{
	struct ath12k_link_sta *arsta;
	struct hlist_node *tmp;
	u32 bkt;

	lockdep_assert_held(&ar->data_lock);

	for (bkt = 0; bkt < BIT(ar->arsta_hash_bits); bkt++) {
		hlist_for_each_entry_safe(arsta, tmp, &ar->arsta_hlist[bkt], hash_node)
			hlist_del_init(&arsta->hash_node);
	}
}

void ath12k_link_sta_hlist_destroy(struct ath12k *ar)
{
	kfree(ar->arsta_hlist);
	ar->arsta_hlist = NULL;
	ar->arsta_hash_bits = 0;
}

struct ath12k_link_sta *ath12k_link_sta_find_by_addr(struct ath12k *ar,
						     const u8 *addr)
{
	struct ath12k_link_sta *arsta;
	struct hlist_head *bucket;

	lockdep_assert_held(&ar->data_lock);

	bucket = &ar->arsta_hlist[ath12k_link_sta_hash_idx(ar, addr)];
	hlist_for_each_entry(arsta, bucket, hash_node) {
		if (ether_addr_equal(arsta->addr, addr))
			return arsta;
	}

	return NULL;
}
