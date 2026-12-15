/* SPDX-License-Identifier: BSD-3-Clause-Clear */
/*
 * Copyright (c) 2018-2021 The Linux Foundation. All rights reserved.
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef ATH12K_DP_PEER_WIFI7_H
#define ATH12K_DP_PEER_WIFI7_H

#include "../dp_cmn.h"
#include "hw.h"

int ath12k_wifi7_dp_peer_create(struct ath12k_hw *ah,
				struct ath12k_dp_peer_create_params *params);
void ath12k_wifi7_dp_peer_delete(struct ath12k_hw *ah, u8 *addr,
				 struct ieee80211_sta *sta);

#endif /* ATH12K_DP_PEER_WIFI7_H */
