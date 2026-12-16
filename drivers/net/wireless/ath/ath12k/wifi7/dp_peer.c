// SPDX-License-Identifier: BSD-3-Clause-Clear
/*
 * Copyright (c) 2018-2021 The Linux Foundation. All rights reserved.
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */
#include "../core.h"
#include "../debug.h"
#include "../dp_cmn.h"
#include "../dp_peer.h"
#include "dp_peer.h"

int ath12k_wifi7_dp_peer_create(struct ath12k_hw *ah,
				struct ath12k_dp_peer_create_params *params)
{
	struct ath12k_dp_hw *dp_hw = &ah->dp_hw;
	struct ath12k_dp_peer *dp_peer;

	spin_lock_bh(&dp_hw->peer_lock);
	dp_peer = ath12k_dp_peer_create_find(dp_hw, params->addr, params->sta,
					     params->is_mlo);
	if (dp_peer) {
		spin_unlock_bh(&dp_hw->peer_lock);
		return -EEXIST;
	}
	spin_unlock_bh(&dp_hw->peer_lock);

	dp_peer = kzalloc_obj(*dp_peer, GFP_ATOMIC);
	if (!dp_peer)
		return -ENOMEM;

	ether_addr_copy(dp_peer->addr, params->addr);
	dp_peer->sta = params->sta;
	dp_peer->is_mlo = params->is_mlo;

	/*
	 * For MLO client, the ML peer ID, either known or PENDING, needs to be
	 * initialized here since the following logic depends on it.
	 *
	 * For non-MLO client, host gets link peer ID from firmware and will be
	 * assigned at the time of link peer creation
	 */
	dp_peer->peer_id = params->is_mlo ? params->peer_id : ATH12K_DP_PEER_ID_INVALID;
	dp_peer->sta_id = ATH12K_STA_ID_INVALID;
	dp_peer->ucast_ra_only = params->ucast_ra_only;

	dp_peer->sec_type = HAL_ENCRYPT_TYPE_OPEN;
	dp_peer->sec_type_grp = HAL_ENCRYPT_TYPE_OPEN;

	dp_peer->free_slot_map = U16_MAX;

	spin_lock_bh(&dp_hw->peer_lock);

	ath12k_dp_peer_hash_table_add(dp_hw, dp_peer);

	/*
	 * For an MLO client whose ML peer ID is allocated by the host, the
	 * peer_id is known here and the dp_peer can be added to the RCU
	 * table using it. For an MLO client on chips where the firmware
	 * allocates the ID, peer_id is ATH12K_MLO_PEER_ID_PENDING and the
	 * RCU table publish is deferred to the
	 * HTT_T2H_MSG_TYPE_MLO_RX_PEER_MAP handler. For a non-MLO client
	 * the publish happens later, at the time of assignment of
	 * ath12k_dp_link_peer to ath12k_dp_peer.
	 */
	if (dp_peer->is_mlo &&
	    dp_peer->peer_id != ATH12K_MLO_PEER_ID_PENDING)
		rcu_assign_pointer(dp_hw->dp_peers[dp_peer->peer_id], dp_peer);

	spin_unlock_bh(&dp_hw->peer_lock);

	return 0;
}

void ath12k_wifi7_dp_peer_delete(struct ath12k_hw *ah,
				 u8 *addr, struct ieee80211_sta *sta)
{
	struct ath12k_dp_hw *dp_hw = &ah->dp_hw;
	struct ath12k_dp_peer *dp_peer;

	spin_lock_bh(&dp_hw->peer_lock);

	dp_peer = ath12k_dp_peer_find_by_addr_and_sta(dp_hw, addr, sta);
	if (!dp_peer) {
		spin_unlock_bh(&dp_hw->peer_lock);
		return;
	}

	if (dp_peer->is_mlo &&
	    dp_peer->peer_id != ATH12K_MLO_PEER_ID_PENDING)
		rcu_assign_pointer(dp_hw->dp_peers[dp_peer->peer_id], NULL);

	ath12k_dp_peer_hash_table_delete(dp_hw, dp_peer);

	spin_unlock_bh(&dp_hw->peer_lock);

	synchronize_rcu();
	kfree(dp_peer);
}
