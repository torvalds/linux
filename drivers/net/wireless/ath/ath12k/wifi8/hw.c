// SPDX-License-Identifier: BSD-3-Clause-Clear
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include <linux/bitfield.h>
#include <linux/bitops.h>
#include <linux/types.h>

#include "../core.h"
#include "../ce.h"
#include "../debug.h"
#include "../debugfs.h"
#include "../debugfs_sta.h"
#include "../hw.h"
#include "../mhi.h"
#include "../testmode.h"
#include "ce.h"
#include "hal.h"
#include "hw.h"
#include "mhi.h"
#include "wmi.h"

static u8 ath12k_wifi8_hw_qcn9575_mac_from_pdev_id(int pdev_idx)
{
	return pdev_idx;
}

static int
ath12k_wifi8_hw_mac_id_to_pdev_id_qcn9575(const struct ath12k_hw_params *hw,
					  int mac_id)
{
	return mac_id;
}

static int
ath12k_wifi8_hw_mac_id_to_srng_id_qcn9575(const struct ath12k_hw_params *hw,
					  int mac_id)
{
	/*
	 * TODO: QCN9575 supports 2 radios (max_radios = 2). This currently
	 * maps both radios to srng 0; per-radio srng mapping will be wired
	 * in by an upcoming DP patch.
	 */
	return 0;
}

static u8 ath12k_wifi8_hw_get_ring_selector_qcn9575(struct sk_buff *skb)
{
	return smp_processor_id();
}

static const struct ath12k_hw_ops qcn9575_ops = {
	.get_hw_mac_from_pdev_id = ath12k_wifi8_hw_qcn9575_mac_from_pdev_id,
	.mac_id_to_pdev_id = ath12k_wifi8_hw_mac_id_to_pdev_id_qcn9575,
	.mac_id_to_srng_id = ath12k_wifi8_hw_mac_id_to_srng_id_qcn9575,
	.get_ring_selector = ath12k_wifi8_hw_get_ring_selector_qcn9575,
};

static const struct ath12k_hw_params ath12k_wifi8_hw_params[] = {
	{
		.name = "qcn9575 hw2.0",
		.hw_rev = ATH12K_HW_QCN9575_HW20,
		.fw = {
			.dir = "QCN9575/hw2.0",
			.board_size = 256 * 1024,
			.cal_offset = 128 * 1024,
			.m3_loader = ath12k_m3_fw_loader_driver,
			.download_aux_ucode = false,
			.unified_fw_image = true,
		},
		.max_radios = 2,
		.max_htc_eps = 13,
		.single_pdev_only = false,
		.qmi_service_ins_id = ATH12K_QMI_WLFW_SERVICE_INS_ID_V01_QCN9575,
		.qmi_max_chunk_size = SZ_2M,
		.internal_sleep_clock = false,

		.hw_ops = &qcn9575_ops,
		.ring_mask = NULL,

		.host_ce_config = ath12k_wifi8_host_ce_config_qcn9575,
		.ce_count = 16,
		.target_ce_config = ath12k_wifi8_target_ce_config_wlan_qcn9575,
		.target_ce_count = 13,
		.svc_to_ce_map = ath12k_wifi8_target_service_to_ce_map_wlan_qcn9575,
		.svc_to_ce_map_len = 21,

		.rxdma1_enable = false,
		.num_rxdma_per_pdev = 0,
		.num_rxdma_dst_ring = 0,
		.rx_mac_buf_ring = false,
		.vdev_start_delay = false,

		.interface_modes = BIT(NL80211_IFTYPE_STATION) |
					BIT(NL80211_IFTYPE_AP) |
					BIT(NL80211_IFTYPE_MESH_POINT),
		.supports_monitor = false,
		.supports_cong_ctrl_max_msdus = false,

		.idle_ps = false,
		.download_calib = true,
		.supports_suspend = false,
		.tcl_ring_retry = false,
		.reoq_lut_support = false,
		.supports_shadow_regs = false,

		.num_tcl_banks = 0,
		.max_tx_ring = 0,

		.mhi_config = &ath12k_wifi8_mhi_config_qcn9575,

		.wmi_init = ath12k_wifi8_wmi_init_qcn9575,

		.qmi_cnss_feature_bitmap = BIT(CNSS_QDSS_CFG_MISS_V01),

		.rfkill_pin = 0,
		.rfkill_cfg = 0,
		.rfkill_on_level = 0,

		.rddm_size = 0x600000,

		.def_num_link = 0,
		.max_mlo_peer = 256,

		.otp_board_id_register = QCN9575_QFPROM_RAW_RFA_PDET_ROW13_LSB,

		.supports_sta_ps = false,

		.acpi_guid = NULL,
		.supports_dynamic_smps_6ghz = true,

		.iova_mask = 0,

		.supports_aspm = true,

		.ce_ie_addr = NULL,
		.ce_remap = NULL,
		.bdf_addr_offset = 0,

		.current_cc_support = false,

		.dp_primary_link_only = false,
		.client = {
			.max_client_single = 0,
			.max_client_dbs = 0,
			.max_client_dbs_sbs = 0,
		},

		.host_alloc_ml_id = false,
		.advertise_iface_mac_pool = false,
		.hybrid_bus_type = false,

		.support_hw_link_id = true,
	},
};

static void ath12k_wifi8_mac_op_tx(struct ieee80211_hw *hw,
				   struct ieee80211_tx_control *control,
				   struct sk_buff *skb)
{
	struct ath12k_hw *ah = ath12k_hw_to_ah(hw);

	__ath12k_warn(ah->dev, "wifi8: tx stub is a placeholder, dropping frame\n");
	ieee80211_free_txskb(hw, skb);
}

static const struct ieee80211_ops ath12k_ops_wifi8 = {
	.tx				= ath12k_wifi8_mac_op_tx,
	.wake_tx_queue			= ieee80211_handle_wake_tx_queue,
	.start				= ath12k_mac_op_start,
	.stop				= ath12k_mac_op_stop,
	.reconfig_complete		= ath12k_mac_op_reconfig_complete,
	.add_interface			= ath12k_mac_op_add_interface,
	.remove_interface		= ath12k_mac_op_remove_interface,
	.update_vif_offload		= ath12k_mac_op_update_vif_offload,
	.link_info_changed		= ath12k_mac_op_link_info_changed,
	.vif_cfg_changed		= ath12k_mac_op_vif_cfg_changed,
	.change_vif_links		= ath12k_mac_op_change_vif_links,
	.configure_filter		= ath12k_mac_op_configure_filter,
	.hw_scan			= ath12k_mac_op_hw_scan,
	.cancel_hw_scan			= ath12k_mac_op_cancel_hw_scan,
	.set_key			= ath12k_mac_op_set_key,
	.set_rekey_data			= ath12k_mac_op_set_rekey_data,
	.sta_state			= ath12k_mac_op_sta_state,
	.sta_set_txpwr			= ath12k_mac_op_sta_set_txpwr,
	.link_sta_rc_update		= ath12k_mac_op_link_sta_rc_update,
	.conf_tx			= ath12k_mac_op_conf_tx,
	.set_antenna			= ath12k_mac_op_set_antenna,
	.get_antenna			= ath12k_mac_op_get_antenna,
	.ampdu_action			= ath12k_mac_op_ampdu_action,
	.add_chanctx			= ath12k_mac_op_add_chanctx,
	.remove_chanctx			= ath12k_mac_op_remove_chanctx,
	.change_chanctx			= ath12k_mac_op_change_chanctx,
	.assign_vif_chanctx		= ath12k_mac_op_assign_vif_chanctx,
	.unassign_vif_chanctx		= ath12k_mac_op_unassign_vif_chanctx,
	.switch_vif_chanctx		= ath12k_mac_op_switch_vif_chanctx,
	.get_txpower			= ath12k_mac_op_get_txpower,
	.set_rts_threshold		= ath12k_mac_op_set_rts_threshold,
	.set_frag_threshold		= ath12k_mac_op_set_frag_threshold,
	.set_bitrate_mask		= ath12k_mac_op_set_bitrate_mask,
	.get_survey			= ath12k_mac_op_get_survey,
	.flush				= ath12k_mac_op_flush,
	.sta_statistics			= ath12k_mac_op_sta_statistics,
	.link_sta_statistics		= ath12k_mac_op_link_sta_statistics,
	.remain_on_channel		= ath12k_mac_op_remain_on_channel,
	.cancel_remain_on_channel	= ath12k_mac_op_cancel_remain_on_channel,
	.change_sta_links		= ath12k_mac_op_change_sta_links,
	.can_activate_links		= ath12k_mac_op_can_activate_links,
#ifdef CONFIG_PM
	.suspend			= ath12k_wow_op_suspend,
	.resume				= ath12k_wow_op_resume,
	.set_wakeup			= ath12k_wow_op_set_wakeup,
#endif
#ifdef CONFIG_ATH12K_DEBUGFS
	.vif_add_debugfs		= ath12k_debugfs_op_vif_add,
#endif
	CFG80211_TESTMODE_CMD(ath12k_tm_cmd)
#ifdef CONFIG_ATH12K_DEBUGFS
	.link_sta_add_debugfs		= ath12k_debugfs_link_sta_op_add,
#endif
};

int ath12k_wifi8_hw_init(struct ath12k_base *ab)
{
	const struct ath12k_hw_params *hw_params = NULL;
	int i;

	for (i = 0; i < ARRAY_SIZE(ath12k_wifi8_hw_params); i++) {
		hw_params = &ath12k_wifi8_hw_params[i];

		if (hw_params->hw_rev == ab->hw_rev)
			break;
	}

	if (i == ARRAY_SIZE(ath12k_wifi8_hw_params)) {
		ath12k_err(ab, "Unsupported Wi-Fi 8 hardware version: 0x%x\n",
			   ab->hw_rev);
		return -EINVAL;
	}

	ab->hw_params = hw_params;
	ab->ath12k_ops = &ath12k_ops_wifi8;

	ath12k_wifi8_hal_init(ab);

	ath12k_info(ab, "Wi-Fi 8 Hardware name: %s\n", ab->hw_params->name);

	return 0;
}
