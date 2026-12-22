// SPDX-License-Identifier: BSD-3-Clause-Clear
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */
#include "hal.h"
#include "hal_desc.h"
#include "hal_qcn9575.h"

static const struct hal_srng_config hw_srng_config_template[] = {
	[HAL_CE_SRC] = {
		.start_ring_id = HAL_SRNG_RING_ID_CE0_SRC,
		.max_rings = 16,
		.entry_size = sizeof(struct hal_ce_srng_src_desc) >> 2,
		.mac_type = ATH12K_HAL_SRNG_UMAC,
		.ring_dir = HAL_SRNG_DIR_SRC,
		.max_size = HAL_CE_SRC_RING_BASE_MSB_RING_SIZE,
	},
	[HAL_CE_DST] = {
		.start_ring_id = HAL_SRNG_RING_ID_CE0_DST,
		.max_rings = 16,
		.entry_size = sizeof(struct hal_ce_srng_dest_desc) >> 2,
		.mac_type = ATH12K_HAL_SRNG_UMAC,
		.ring_dir = HAL_SRNG_DIR_SRC,
		.max_size = HAL_CE_DST_RING_BASE_MSB_RING_SIZE,
	},
	[HAL_CE_DST_STATUS] = {
		.start_ring_id = HAL_SRNG_RING_ID_CE0_DST_STATUS,
		.max_rings = 16,
		.entry_size = sizeof(struct hal_ce_srng_dst_status_desc) >> 2,
		.mac_type = ATH12K_HAL_SRNG_UMAC,
		.ring_dir = HAL_SRNG_DIR_DST,
		.max_size = HAL_CE_DST_STATUS_RING_BASE_MSB_RING_SIZE,
	},
};

const struct ath12k_hw_regs qcn9575_regs = {
	/* SW2TCL(x) R0 ring configuration address */
	.tcl1_ring_id = 0x00001604,
	.tcl1_ring_misc = 0x0000160c,
	.tcl1_ring_tp_addr_lsb = 0x00001618,
	.tcl1_ring_tp_addr_msb = 0x0000161c,
	.tcl1_ring_consumer_int_setup_ix0 = 0x0000162c,
	.tcl1_ring_consumer_int_setup_ix1 = 0x00001630,
	.tcl1_ring_msi1_base_lsb = 0x00001644,
	.tcl1_ring_msi1_base_msb = 0x00001648,
	.tcl1_ring_msi1_data = 0x0000164c,
	.tcl1_ring_base_lsb = 0x000015fc,
	.tcl1_ring_base_msb = 0x00001600,

	/* REO DEST ring address */
	.reo1_ring_base_lsb = 0x00000848,
	.reo1_ring_base_msb = 0x0000084c,
	.reo1_ring_id = 0x00000850,
	.reo1_ring_misc = 0x00000858,
	.reo1_ring_hp_addr_lsb = 0x0000085c,
	.reo1_ring_hp_addr_msb = 0x00000860,
	.reo1_ring_producer_int_setup = 0x0000086c,
	.reo1_ring_msi1_base_lsb = 0x00000890,
	.reo1_ring_msi1_base_msb = 0x00000894,
	.reo1_ring_msi1_data = 0x00000898,

	/* CE base address */
	.umac_ce0_src_reg_base = 0x01b80000,
	.umac_ce0_dest_reg_base = 0x01b81000,
	.umac_ce1_src_reg_base = 0x01b82000,
	.umac_ce1_dest_reg_base = 0x01b83000,

	.gcc_gcc_pcie_hot_rst = 0x1e38438,

	.qrtr_node_id = 0x01e03300,
	.unified_fw_board_id_reg = 0x1e03304,
};

static int ath12k_hal_srng_create_config_qcn9575(struct ath12k_hal *hal)
{
	struct hal_srng_config *s;

	hal->srng_config = kmemdup(hw_srng_config_template,
				   sizeof(hw_srng_config_template),
				   GFP_KERNEL);
	if (!hal->srng_config)
		return -ENOMEM;

	s = &hal->srng_config[HAL_CE_SRC];
	s->reg_start[0] = HAL_SEQ_WCSS_UMAC_CE0_SRC_REG(hal) + HAL_CE_DST_RING_BASE_LSB;
	s->reg_start[1] = HAL_SEQ_WCSS_UMAC_CE0_SRC_REG(hal) + HAL_CE_DST_RING_HP;
	s->reg_size[0] = HAL_SEQ_WCSS_UMAC_CE1_SRC_REG(hal) -
		HAL_SEQ_WCSS_UMAC_CE0_SRC_REG(hal);
	s->reg_size[1] = HAL_SEQ_WCSS_UMAC_CE1_SRC_REG(hal) -
		HAL_SEQ_WCSS_UMAC_CE0_SRC_REG(hal);

	s = &hal->srng_config[HAL_CE_DST];
	s->reg_start[0] = HAL_SEQ_WCSS_UMAC_CE0_DST_REG(hal) + HAL_CE_DST_RING_BASE_LSB;
	s->reg_start[1] = HAL_SEQ_WCSS_UMAC_CE0_DST_REG(hal) + HAL_CE_DST_RING_HP;
	s->reg_size[0] = HAL_SEQ_WCSS_UMAC_CE1_DST_REG(hal) -
		HAL_SEQ_WCSS_UMAC_CE0_DST_REG(hal);
	s->reg_size[1] = HAL_SEQ_WCSS_UMAC_CE1_DST_REG(hal) -
		HAL_SEQ_WCSS_UMAC_CE0_DST_REG(hal);

	s = &hal->srng_config[HAL_CE_DST_STATUS];
	s->reg_start[0] = HAL_SEQ_WCSS_UMAC_CE0_DST_REG(hal) +
		HAL_CE_DST_STATUS_RING_BASE_LSB;
	s->reg_start[1] = HAL_SEQ_WCSS_UMAC_CE0_DST_REG(hal) + HAL_CE_DST_STATUS_RING_HP;
	s->reg_size[0] = HAL_SEQ_WCSS_UMAC_CE1_DST_REG(hal) -
		HAL_SEQ_WCSS_UMAC_CE0_DST_REG(hal);
	s->reg_size[1] = HAL_SEQ_WCSS_UMAC_CE1_DST_REG(hal) -
		HAL_SEQ_WCSS_UMAC_CE0_DST_REG(hal);

	return 0;
}

const struct hal_ops hal_qcn9575_ops = {
	.create_srng_config = ath12k_hal_srng_create_config_qcn9575,
	.ce_dst_setup = ath12k_wifi8_hal_ce_dst_setup,
	.srng_src_hw_init = ath12k_wifi8_hal_srng_src_hw_init,
	.srng_dst_hw_init = ath12k_wifi8_hal_srng_dst_hw_init,
	.set_umac_srng_ptr_addr = ath12k_wifi8_hal_set_umac_srng_ptr_addr,
	.srng_update_shadow_config = ath12k_wifi8_hal_srng_update_shadow_config,
	.srng_get_ring_id = ath12k_wifi8_hal_srng_get_ring_id,
	.ce_get_desc_size = ath12k_wifi8_hal_ce_get_desc_size,
	.ce_src_set_desc = ath12k_wifi8_hal_ce_src_set_desc,
	.ce_dst_set_desc = ath12k_wifi8_hal_ce_dst_set_desc,
	.ce_dst_status_get_length = ath12k_wifi8_hal_ce_dst_status_get_length,
};
