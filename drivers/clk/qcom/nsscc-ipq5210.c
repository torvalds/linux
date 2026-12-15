// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/err.h>
#include <linux/interconnect-provider.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_clock.h>
#include <linux/pm_runtime.h>
#include <linux/regmap.h>

#include <dt-bindings/clock/qcom,ipq5210-nsscc.h>
#include <dt-bindings/interconnect/qcom,ipq5210.h>
#include <dt-bindings/reset/qcom,ipq5210-nsscc.h>

#include "clk-branch.h"
#include "clk-rcg.h"
#include "clk-regmap.h"
#include "clk-regmap-divider.h"
#include "clk-regmap-mux.h"
#include "common.h"
#include "reset.h"

/* Need to match the order of clocks in DT binding */
enum {
	DT_XO,
	DT_CMN_PLL_NSS_CLK_375M,
	DT_CMN_PLL_NSS_CLK_429M,
	DT_GCC_GPLL0,
	DT_UNIPHY0_NSS_RX_CLK,
	DT_UNIPHY0_NSS_TX_CLK,
	DT_UNIPHY1_NSS_RX_CLK,
	DT_UNIPHY1_NSS_TX_CLK,
	DT_UNIPHY2_NSS_RX_CLK,
	DT_UNIPHY2_NSS_TX_CLK,
	DT_GCC_NSSCC_CLK,
	DT_EPHY_RX_CLK,
	DT_EPHY_TX_CLK,
};

enum {
	P_XO,
	P_CMN_PLL_NSS_CLK_375M,
	P_CMN_PLL_NSS_CLK_429M,
	P_GCC_GPLL0,
	P_UNIPHY0_NSS_RX_CLK,
	P_UNIPHY0_NSS_TX_CLK,
	P_UNIPHY1_NSS_RX_CLK,
	P_UNIPHY1_NSS_TX_CLK,
	P_UNIPHY2_NSS_RX_CLK,
	P_UNIPHY2_NSS_TX_CLK,
	P_EPHY_RX_CLK,
	P_EPHY_TX_CLK,
};

static const struct parent_map nss_cc_parent_map_ppe_cfg[] = {
	{ P_XO, 0 },
	{ P_GCC_GPLL0, 2 },
};

static const struct parent_map nss_cc_parent_map_ppe[] = {
	{ P_XO, 0 },
	{ P_CMN_PLL_NSS_CLK_429M, 6 },
};

static const struct clk_parent_data nss_cc_ppe_parent_data_ppe_cfg[] = {
	{ .index = DT_XO },
	{ .index = DT_GCC_GPLL0 },
};

static const struct clk_parent_data nss_cc_ppe_parent_data_ppe[] = {
	{ .index = DT_XO },
	{ .index = DT_CMN_PLL_NSS_CLK_429M },
};

static const struct clk_parent_data nss_cc_ppe_parent_data_eip[] = {
	{ .index = DT_XO },
	{ .index = DT_CMN_PLL_NSS_CLK_375M },
};

static const struct parent_map nss_cc_parent_map_port1_3_rx[] = {
	{ P_XO, 0 },
	{ P_UNIPHY0_NSS_RX_CLK, 3 },
};

static const struct parent_map nss_cc_parent_map_port1_3_tx[] = {
	{ P_XO, 0 },
	{ P_UNIPHY0_NSS_TX_CLK, 4 },
};

static const struct parent_map nss_cc_parent_map_port4_rx[] = {
	{ P_XO, 0 },
	{ P_EPHY_RX_CLK, 1 },
	{ P_UNIPHY0_NSS_RX_CLK, 3 },
};

static const struct parent_map nss_cc_parent_map_port4_tx[] = {
	{ P_XO, 0 },
	{ P_UNIPHY0_NSS_TX_CLK, 4 },
	{ P_EPHY_TX_CLK, 5 },
};

static const struct clk_parent_data gcc_xo_ephy_uniphy0_rx[] = {
	{ .index = DT_XO },
	{ .index = DT_EPHY_RX_CLK },
	{ .index = DT_UNIPHY0_NSS_RX_CLK },
};

static const struct clk_parent_data gcc_xo_ephy_uniphy0_tx[] = {
	{ .index = DT_XO },
	{ .index = DT_UNIPHY0_NSS_TX_CLK },
	{ .index = DT_EPHY_TX_CLK },
};

static const struct clk_parent_data gcc_xo_uniphy0_gcc_rx[] = {
	{ .index = DT_XO },
	{ .index = DT_UNIPHY0_NSS_RX_CLK },
};

static const struct clk_parent_data gcc_xo_uniphy0_gcc_tx[] = {
	{ .index = DT_XO },
	{ .index = DT_UNIPHY0_NSS_TX_CLK },
};

static const struct parent_map nss_cc_parent_map_port5_rx[] = {
	{ P_XO, 0 },
	{ P_EPHY_RX_CLK, 1 },
	{ P_UNIPHY1_NSS_RX_CLK, 3 },
};

static const struct parent_map nss_cc_parent_map_port5_tx[] = {
	{ P_XO, 0 },
	{ P_UNIPHY1_NSS_TX_CLK, 4 },
	{ P_EPHY_TX_CLK, 5 },
};

static const struct clk_parent_data gcc_xo_ephy_uniphy1_rx[] = {
	{ .index = DT_XO },
	{ .index = DT_EPHY_RX_CLK },
	{ .index = DT_UNIPHY1_NSS_RX_CLK },
};

static const struct clk_parent_data gcc_xo_ephy_uniphy1_tx[] = {
	{ .index = DT_XO },
	{ .index = DT_UNIPHY1_NSS_TX_CLK },
	{ .index = DT_EPHY_TX_CLK },
};

static const struct parent_map nss_cc_parent_map_port6_rx[] = {
	{ P_XO, 0 },
	{ P_UNIPHY2_NSS_RX_CLK, 3 },
};

static const struct parent_map nss_cc_parent_map_port6_tx[] = {
	{ P_XO, 0 },
	{ P_UNIPHY2_NSS_TX_CLK, 4 },
};

static const struct clk_parent_data gcc_xo_uniphy2_rx[] = {
	{ .index = DT_XO },
	{ .index = DT_UNIPHY2_NSS_RX_CLK },
};

static const struct clk_parent_data gcc_xo_uniphy2_tx[] = {
	{ .index = DT_XO },
	{ .index = DT_UNIPHY2_NSS_TX_CLK },
};

static const struct freq_tbl ftbl_nss_cc_ppe_clk_src[] = {
	F(24000000, P_XO, 1, 0, 0),
	F(429000000, P_CMN_PLL_NSS_CLK_429M, 1, 0, 0),
	{ }
};

static struct clk_rcg2 nss_cc_ppe_clk_src = {
	.cmd_rcgr = 0x3ec,
	.mnd_width = 0,
	.hid_width = 5,
	.parent_map = nss_cc_parent_map_ppe,
	.freq_tbl = ftbl_nss_cc_ppe_clk_src,
	.clkr.hw.init = &(const struct clk_init_data){
		.name = "nss_cc_ppe_clk_src",
		.parent_data = nss_cc_ppe_parent_data_ppe,
		.num_parents = ARRAY_SIZE(nss_cc_ppe_parent_data_ppe),
		.ops = &clk_rcg2_ops,
	},
};

/*
 * The XGMAC PTP reference clock rate needs to be configurable, so the
 * PTP reference dividers use the writable divider ops. CLK_SET_RATE_PARENT
 * is not set, so that the rate change only updates the divider and does
 * not change the shared PPE clock.
 */
static struct clk_regmap_div nss_cc_xgmac0_ptp_ref_div_clk_src = {
	.reg = 0x3f4,
	.shift = 0,
	.width = 4,
	.clkr.hw.init = &(const struct clk_init_data) {
		.name = "nss_cc_xgmac0_ptp_ref_div_clk_src",
		.parent_hws = (const struct clk_hw*[]){
			&nss_cc_ppe_clk_src.clkr.hw,
		},
		.num_parents = 1,
		.ops = &clk_regmap_div_ops,
	},
};

static struct clk_regmap_div nss_cc_xgmac1_ptp_ref_div_clk_src = {
	.reg = 0x3f8,
	.shift = 0,
	.width = 4,
	.clkr.hw.init = &(const struct clk_init_data) {
		.name = "nss_cc_xgmac1_ptp_ref_div_clk_src",
		.parent_hws = (const struct clk_hw*[]){
			&nss_cc_ppe_clk_src.clkr.hw,
		},
		.num_parents = 1,
		.ops = &clk_regmap_div_ops,
	},
};

static struct clk_regmap_div nss_cc_xgmac2_ptp_ref_div_clk_src = {
	.reg = 0x3fc,
	.shift = 0,
	.width = 4,
	.clkr.hw.init = &(const struct clk_init_data) {
		.name = "nss_cc_xgmac2_ptp_ref_div_clk_src",
		.parent_hws = (const struct clk_hw*[]){
			&nss_cc_ppe_clk_src.clkr.hw,
		},
		.num_parents = 1,
		.ops = &clk_regmap_div_ops,
	},
};

static struct clk_branch nss_cc_ppe_switch_ipe_clk = {
	.halt_reg = 0x424,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x424,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_ppe_switch_ipe_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_ppe_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_ppe_switch_btq_clk = {
	.halt_reg = 0x42c,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x42c,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_ppe_switch_btq_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_ppe_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_ppe_switch_clk = {
	.halt_reg = 0x434,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x434,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_ppe_switch_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_ppe_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_ppe_switch_cfg_clk = {
	.halt_reg = 0x43c,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x43c,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_ppe_switch_cfg_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_ppe_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_ppe_edma_clk = {
	.halt_reg = 0x440,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x440,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_ppe_edma_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_ppe_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_ppe_edma_cfg_clk = {
	.halt_reg = 0x448,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x448,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_ppe_edma_cfg_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_ppe_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_port1_mac_clk = {
	.halt_reg = 0x44c,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x44c,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_port1_mac_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_ppe_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_port2_mac_clk = {
	.halt_reg = 0x454,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x454,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_port2_mac_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_ppe_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_port3_mac_clk = {
	.halt_reg = 0x45c,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x45c,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_port3_mac_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_ppe_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_port4_mac_clk = {
	.halt_reg = 0x464,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x464,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_port4_mac_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_ppe_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_port5_mac_clk = {
	.halt_reg = 0x46c,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x46c,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_port5_mac_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_ppe_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_port6_mac_clk = {
	.halt_reg = 0x474,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x474,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_port6_mac_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_ppe_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_pon_clk = {
	.halt_reg = 0x47c,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x47c,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_pon_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_ppe_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_xgmac0_ptp_ref_clk = {
	.halt_reg = 0x488,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x488,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_xgmac0_ptp_ref_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_xgmac0_ptp_ref_div_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_xgmac1_ptp_ref_clk = {
	.halt_reg = 0x48c,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x48c,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_xgmac1_ptp_ref_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_xgmac1_ptp_ref_div_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_xgmac2_ptp_ref_clk = {
	.halt_reg = 0x490,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x490,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_xgmac2_ptp_ref_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_xgmac2_ptp_ref_div_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_nssnoc_ppe_clk = {
	.halt_reg = 0x4a4,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x4a4,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_nssnoc_ppe_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_ppe_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_nssnoc_ppe_cfg_clk = {
	.halt_reg = 0x4a8,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x4a8,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_nssnoc_ppe_cfg_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_ppe_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static const struct freq_conf ftbl_nss_cc_port1_rx_clk_src_25[] = {
	C(P_UNIPHY0_NSS_RX_CLK, 12.5, 0, 0),
	C(P_UNIPHY0_NSS_RX_CLK, 5, 0, 0),
};

static const struct freq_conf ftbl_nss_cc_port1_rx_clk_src_125[] = {
	C(P_UNIPHY0_NSS_RX_CLK, 2.5, 0, 0),
	C(P_UNIPHY0_NSS_RX_CLK, 1, 0, 0),
};

static const struct freq_multi_tbl ftbl_nss_cc_port1_3_rx_clk_src[] = {
	FMS(24000000, P_XO, 1, 0, 0),
	FM(25000000, ftbl_nss_cc_port1_rx_clk_src_25),
	FM(125000000, ftbl_nss_cc_port1_rx_clk_src_125),
	FMS(156250000, P_UNIPHY0_NSS_RX_CLK, 2, 0, 0),
	FMS(312500000, P_UNIPHY0_NSS_RX_CLK, 1, 0, 0),
	FMS(378788000, P_UNIPHY0_NSS_RX_CLK, 1, 0, 0),
	{ }
};

static struct clk_rcg2 nss_cc_port1_rx_clk_src = {
	.cmd_rcgr = 0x4b4,
	.mnd_width = 0,
	.hid_width = 5,
	.parent_map = nss_cc_parent_map_port1_3_rx,
	.freq_multi_tbl = ftbl_nss_cc_port1_3_rx_clk_src,
	.clkr.hw.init = &(const struct clk_init_data){
		.name = "nss_cc_port1_rx_clk_src",
		.parent_data = gcc_xo_uniphy0_gcc_rx,
		.num_parents = ARRAY_SIZE(gcc_xo_uniphy0_gcc_rx),
		.ops = &clk_rcg2_fm_ops,
	},
};

static struct clk_regmap_div nss_cc_port1_rx_div_clk_src = {
	.reg = 0x4bc,
	.shift = 0,
	.width = 9,
	.clkr.hw.init = &(const struct clk_init_data) {
		.name = "nss_cc_port1_rx_div_clk_src",
		.parent_hws = (const struct clk_hw*[]){
			&nss_cc_port1_rx_clk_src.clkr.hw,
		},
		.num_parents = 1,
		.flags = CLK_SET_RATE_PARENT,
		.ops = &clk_regmap_div_ops,
	},
};

static const struct freq_conf ftbl_nss_cc_port1_tx_clk_src_25[] = {
	C(P_UNIPHY0_NSS_TX_CLK, 12.5, 0, 0),
	C(P_UNIPHY0_NSS_TX_CLK, 5, 0, 0),
};

static const struct freq_conf ftbl_nss_cc_port1_tx_clk_src_125[] = {
	C(P_UNIPHY0_NSS_TX_CLK, 2.5, 0, 0),
	C(P_UNIPHY0_NSS_TX_CLK, 1, 0, 0),
};

static const struct freq_multi_tbl ftbl_nss_cc_port1_3_tx_clk_src[] = {
	FMS(24000000, P_XO, 1, 0, 0),
	FM(25000000, ftbl_nss_cc_port1_tx_clk_src_25),
	FM(125000000, ftbl_nss_cc_port1_tx_clk_src_125),
	FMS(156250000, P_UNIPHY0_NSS_TX_CLK, 2, 0, 0),
	FMS(312500000, P_UNIPHY0_NSS_TX_CLK, 1, 0, 0),
	FMS(378788000, P_UNIPHY0_NSS_TX_CLK, 1, 0, 0),
	{ }
};

static struct clk_rcg2 nss_cc_port1_tx_clk_src = {
	.cmd_rcgr = 0x4c0,
	.mnd_width = 0,
	.hid_width = 5,
	.parent_map = nss_cc_parent_map_port1_3_tx,
	.freq_multi_tbl = ftbl_nss_cc_port1_3_tx_clk_src,
	.clkr.hw.init = &(const struct clk_init_data){
		.name = "nss_cc_port1_tx_clk_src",
		.parent_data = gcc_xo_uniphy0_gcc_tx,
		.num_parents = ARRAY_SIZE(gcc_xo_uniphy0_gcc_tx),
		.ops = &clk_rcg2_fm_ops,
	},
};

static struct clk_regmap_div nss_cc_port1_tx_div_clk_src = {
	.reg = 0x4c8,
	.shift = 0,
	.width = 9,
	.clkr.hw.init = &(const struct clk_init_data) {
		.name = "nss_cc_port1_tx_div_clk_src",
		.parent_hws = (const struct clk_hw*[]){
			&nss_cc_port1_tx_clk_src.clkr.hw,
		},
		.num_parents = 1,
		.flags = CLK_SET_RATE_PARENT,
		.ops = &clk_regmap_div_ops,
	},
};

static struct clk_rcg2 nss_cc_port2_rx_clk_src = {
	.cmd_rcgr = 0x4cc,
	.mnd_width = 0,
	.hid_width = 5,
	.parent_map = nss_cc_parent_map_port1_3_rx,
	.freq_multi_tbl = ftbl_nss_cc_port1_3_rx_clk_src,
	.clkr.hw.init = &(const struct clk_init_data){
		.name = "nss_cc_port2_rx_clk_src",
		.parent_data = gcc_xo_uniphy0_gcc_rx,
		.num_parents = ARRAY_SIZE(gcc_xo_uniphy0_gcc_rx),
		.ops = &clk_rcg2_fm_ops,
	},
};

static struct clk_regmap_div nss_cc_port2_rx_div_clk_src = {
	.reg = 0x4d4,
	.shift = 0,
	.width = 9,
	.clkr.hw.init = &(const struct clk_init_data) {
		.name = "nss_cc_port2_rx_div_clk_src",
		.parent_hws = (const struct clk_hw*[]){
			&nss_cc_port2_rx_clk_src.clkr.hw,
		},
		.num_parents = 1,
		.flags = CLK_SET_RATE_PARENT,
		.ops = &clk_regmap_div_ops,
	},
};

static struct clk_rcg2 nss_cc_port2_tx_clk_src = {
	.cmd_rcgr = 0x4d8,
	.mnd_width = 0,
	.hid_width = 5,
	.parent_map = nss_cc_parent_map_port1_3_tx,
	.freq_multi_tbl = ftbl_nss_cc_port1_3_tx_clk_src,
	.clkr.hw.init = &(const struct clk_init_data){
		.name = "nss_cc_port2_tx_clk_src",
		.parent_data = gcc_xo_uniphy0_gcc_tx,
		.num_parents = ARRAY_SIZE(gcc_xo_uniphy0_gcc_tx),
		.ops = &clk_rcg2_fm_ops,
	},
};

static struct clk_regmap_div nss_cc_port2_tx_div_clk_src = {
	.reg = 0x4e0,
	.shift = 0,
	.width = 9,
	.clkr.hw.init = &(const struct clk_init_data) {
		.name = "nss_cc_port2_tx_div_clk_src",
		.parent_hws = (const struct clk_hw*[]){
			&nss_cc_port2_tx_clk_src.clkr.hw,
		},
		.num_parents = 1,
		.flags = CLK_SET_RATE_PARENT,
		.ops = &clk_regmap_div_ops,
	},
};

static struct clk_rcg2 nss_cc_port3_rx_clk_src = {
	.cmd_rcgr = 0x4e4,
	.mnd_width = 0,
	.hid_width = 5,
	.parent_map = nss_cc_parent_map_port1_3_rx,
	.freq_multi_tbl = ftbl_nss_cc_port1_3_rx_clk_src,
	.clkr.hw.init = &(const struct clk_init_data){
		.name = "nss_cc_port3_rx_clk_src",
		.parent_data = gcc_xo_uniphy0_gcc_rx,
		.num_parents = ARRAY_SIZE(gcc_xo_uniphy0_gcc_rx),
		.ops = &clk_rcg2_fm_ops,
	},
};

static struct clk_regmap_div nss_cc_port3_rx_div_clk_src = {
	.reg = 0x4ec,
	.shift = 0,
	.width = 9,
	.clkr.hw.init = &(const struct clk_init_data) {
		.name = "nss_cc_port3_rx_div_clk_src",
		.parent_hws = (const struct clk_hw*[]){
			&nss_cc_port3_rx_clk_src.clkr.hw,
		},
		.num_parents = 1,
		.flags = CLK_SET_RATE_PARENT,
		.ops = &clk_regmap_div_ops,
	},
};

static struct clk_rcg2 nss_cc_port3_tx_clk_src = {
	.cmd_rcgr = 0x4f0,
	.mnd_width = 0,
	.hid_width = 5,
	.parent_map = nss_cc_parent_map_port1_3_tx,
	.freq_multi_tbl = ftbl_nss_cc_port1_3_tx_clk_src,
	.clkr.hw.init = &(const struct clk_init_data){
		.name = "nss_cc_port3_tx_clk_src",
		.parent_data = gcc_xo_uniphy0_gcc_tx,
		.num_parents = ARRAY_SIZE(gcc_xo_uniphy0_gcc_tx),
		.ops = &clk_rcg2_fm_ops,
	},
};

static struct clk_regmap_div nss_cc_port3_tx_div_clk_src = {
	.reg = 0x4f8,
	.shift = 0,
	.width = 9,
	.clkr.hw.init = &(const struct clk_init_data) {
		.name = "nss_cc_port3_tx_div_clk_src",
		.parent_hws = (const struct clk_hw*[]){
			&nss_cc_port3_tx_clk_src.clkr.hw,
		},
		.num_parents = 1,
		.flags = CLK_SET_RATE_PARENT,
		.ops = &clk_regmap_div_ops,
	},
};

static const struct freq_conf ftbl_nss_cc_port4_rx_clk_src_25[] = {
	C(P_UNIPHY0_NSS_RX_CLK, 12.5, 0, 0),
	C(P_UNIPHY0_NSS_RX_CLK, 5, 0, 0),
	C(P_EPHY_RX_CLK, 5, 0, 0),
};

static const struct freq_conf ftbl_nss_cc_port4_rx_clk_src_125[] = {
	C(P_UNIPHY0_NSS_RX_CLK, 2.5, 0, 0),
	C(P_UNIPHY0_NSS_RX_CLK, 1, 0, 0),
	C(P_EPHY_RX_CLK, 1, 0, 0),
};

static const struct freq_conf ftbl_nss_cc_port4_rx_clk_src_312p5[] = {
	C(P_UNIPHY0_NSS_RX_CLK, 1, 0, 0),
	C(P_EPHY_RX_CLK, 1, 0, 0),
};

static const struct freq_multi_tbl ftbl_nss_cc_port4_rx_clk_src[] = {
	FMS(24000000, P_XO, 1, 0, 0),
	FM(25000000, ftbl_nss_cc_port4_rx_clk_src_25),
	FM(125000000, ftbl_nss_cc_port4_rx_clk_src_125),
	FMS(156250000, P_UNIPHY0_NSS_RX_CLK, 2, 0, 0),
	FM(312500000, ftbl_nss_cc_port4_rx_clk_src_312p5),
	{ }
};

static struct clk_rcg2 nss_cc_port4_rx_clk_src = {
	.cmd_rcgr = 0x4fc,
	.mnd_width = 0,
	.hid_width = 5,
	.parent_map = nss_cc_parent_map_port4_rx,
	.freq_multi_tbl = ftbl_nss_cc_port4_rx_clk_src,
	.clkr.hw.init = &(const struct clk_init_data){
		.name = "nss_cc_port4_rx_clk_src",
		.parent_data = gcc_xo_ephy_uniphy0_rx,
		.num_parents = ARRAY_SIZE(gcc_xo_ephy_uniphy0_rx),
		.ops = &clk_rcg2_fm_ops,
	},
};

static struct clk_regmap_div nss_cc_port4_rx_div_clk_src = {
	.reg = 0x504,
	.shift = 0,
	.width = 9,
	.clkr.hw.init = &(const struct clk_init_data) {
		.name = "nss_cc_port4_rx_div_clk_src",
		.parent_hws = (const struct clk_hw*[]){
			&nss_cc_port4_rx_clk_src.clkr.hw,
		},
		.num_parents = 1,
		.flags = CLK_SET_RATE_PARENT,
		.ops = &clk_regmap_div_ops,
	},
};

static const struct freq_conf ftbl_nss_cc_port4_tx_clk_src_25[] = {
	C(P_UNIPHY0_NSS_TX_CLK, 12.5, 0, 0),
	C(P_UNIPHY0_NSS_TX_CLK, 5, 0, 0),
	C(P_EPHY_TX_CLK, 5, 0, 0),
};

static const struct freq_conf ftbl_nss_cc_port4_tx_clk_src_125[] = {
	C(P_UNIPHY0_NSS_TX_CLK, 2.5, 0, 0),
	C(P_UNIPHY0_NSS_TX_CLK, 1, 0, 0),
	C(P_EPHY_TX_CLK, 1, 0, 0),
};

static const struct freq_conf ftbl_nss_cc_port4_tx_clk_src_312p5[] = {
	C(P_UNIPHY0_NSS_TX_CLK, 1, 0, 0),
	C(P_EPHY_TX_CLK, 1, 0, 0),
};

static const struct freq_multi_tbl ftbl_nss_cc_port4_tx_clk_src[] = {
	FMS(24000000, P_XO, 1, 0, 0),
	FM(25000000, ftbl_nss_cc_port4_tx_clk_src_25),
	FM(125000000, ftbl_nss_cc_port4_tx_clk_src_125),
	FMS(156250000, P_UNIPHY0_NSS_TX_CLK, 2, 0, 0),
	FM(312500000, ftbl_nss_cc_port4_tx_clk_src_312p5),
	{ }
};

static struct clk_rcg2 nss_cc_port4_tx_clk_src = {
	.cmd_rcgr = 0x508,
	.mnd_width = 0,
	.hid_width = 5,
	.parent_map = nss_cc_parent_map_port4_tx,
	.freq_multi_tbl = ftbl_nss_cc_port4_tx_clk_src,
	.clkr.hw.init = &(const struct clk_init_data){
		.name = "nss_cc_port4_tx_clk_src",
		.parent_data = gcc_xo_ephy_uniphy0_tx,
		.num_parents = ARRAY_SIZE(gcc_xo_ephy_uniphy0_tx),
		.ops = &clk_rcg2_fm_ops,
	},
};

static struct clk_regmap_div nss_cc_port4_tx_div_clk_src = {
	.reg = 0x510,
	.shift = 0,
	.width = 9,
	.clkr.hw.init = &(const struct clk_init_data) {
		.name = "nss_cc_port4_tx_div_clk_src",
		.parent_hws = (const struct clk_hw*[]){
			&nss_cc_port4_tx_clk_src.clkr.hw,
		},
		.num_parents = 1,
		.flags = CLK_SET_RATE_PARENT,
		.ops = &clk_regmap_div_ops,
	},
};

static const struct freq_conf ftbl_nss_cc_port5_rx_clk_src_25[] = {
	C(P_UNIPHY1_NSS_RX_CLK, 12.5, 0, 0),
	C(P_UNIPHY1_NSS_RX_CLK, 5, 0, 0),
	C(P_EPHY_RX_CLK, 5, 0, 0),
};

static const struct freq_conf ftbl_nss_cc_port5_rx_clk_src_125[] = {
	C(P_UNIPHY1_NSS_RX_CLK, 2.5, 0, 0),
	C(P_UNIPHY1_NSS_RX_CLK, 1, 0, 0),
	C(P_EPHY_RX_CLK, 1, 0, 0),
};

static const struct freq_conf ftbl_nss_cc_port5_rx_clk_src_312p5[] = {
	C(P_UNIPHY1_NSS_RX_CLK, 1, 0, 0),
	C(P_EPHY_RX_CLK, 1, 0, 0),
};

static const struct freq_multi_tbl ftbl_nss_cc_port5_rx_clk_src[] = {
	FMS(24000000, P_XO, 1, 0, 0),
	FM(25000000, ftbl_nss_cc_port5_rx_clk_src_25),
	FM(125000000, ftbl_nss_cc_port5_rx_clk_src_125),
	FMS(156250000, P_UNIPHY1_NSS_RX_CLK, 2, 0, 0),
	FM(312500000, ftbl_nss_cc_port5_rx_clk_src_312p5),
	{ }
};

static struct clk_rcg2 nss_cc_port5_rx_clk_src = {
	.cmd_rcgr = 0x514,
	.mnd_width = 0,
	.hid_width = 5,
	.parent_map = nss_cc_parent_map_port5_rx,
	.freq_multi_tbl = ftbl_nss_cc_port5_rx_clk_src,
	.clkr.hw.init = &(const struct clk_init_data){
		.name = "nss_cc_port5_rx_clk_src",
		.parent_data = gcc_xo_ephy_uniphy1_rx,
		.num_parents = ARRAY_SIZE(gcc_xo_ephy_uniphy1_rx),
		.ops = &clk_rcg2_fm_ops,
	},
};

static struct clk_regmap_div nss_cc_port5_rx_div_clk_src = {
	.reg = 0x51c,
	.shift = 0,
	.width = 9,
	.clkr.hw.init = &(const struct clk_init_data) {
		.name = "nss_cc_port5_rx_div_clk_src",
		.parent_hws = (const struct clk_hw*[]){
			&nss_cc_port5_rx_clk_src.clkr.hw,
		},
		.num_parents = 1,
		.flags = CLK_SET_RATE_PARENT,
		.ops = &clk_regmap_div_ops,
	},
};

static const struct freq_conf ftbl_nss_cc_port5_tx_clk_src_25[] = {
	C(P_UNIPHY1_NSS_TX_CLK, 12.5, 0, 0),
	C(P_UNIPHY1_NSS_TX_CLK, 5, 0, 0),
	C(P_EPHY_TX_CLK, 5, 0, 0),
};

static const struct freq_conf ftbl_nss_cc_port5_tx_clk_src_125[] = {
	C(P_UNIPHY1_NSS_TX_CLK, 2.5, 0, 0),
	C(P_UNIPHY1_NSS_TX_CLK, 1, 0, 0),
	C(P_EPHY_TX_CLK, 1, 0, 0),
};

static const struct freq_conf ftbl_nss_cc_port5_tx_clk_src_312p5[] = {
	C(P_UNIPHY1_NSS_TX_CLK, 1, 0, 0),
	C(P_EPHY_TX_CLK, 1, 0, 0),
};

static const struct freq_multi_tbl ftbl_nss_cc_port5_tx_clk_src[] = {
	FMS(24000000, P_XO, 1, 0, 0),
	FM(25000000, ftbl_nss_cc_port5_tx_clk_src_25),
	FM(125000000, ftbl_nss_cc_port5_tx_clk_src_125),
	FMS(156250000, P_UNIPHY1_NSS_TX_CLK, 2, 0, 0),
	FM(312500000, ftbl_nss_cc_port5_tx_clk_src_312p5),
	{ }
};

static struct clk_rcg2 nss_cc_port5_tx_clk_src = {
	.cmd_rcgr = 0x520,
	.mnd_width = 0,
	.hid_width = 5,
	.parent_map = nss_cc_parent_map_port5_tx,
	.freq_multi_tbl = ftbl_nss_cc_port5_tx_clk_src,
	.clkr.hw.init = &(const struct clk_init_data){
		.name = "nss_cc_port5_tx_clk_src",
		.parent_data = gcc_xo_ephy_uniphy1_tx,
		.num_parents = ARRAY_SIZE(gcc_xo_ephy_uniphy1_tx),
		.ops = &clk_rcg2_fm_ops,
	},
};

static struct clk_regmap_div nss_cc_port5_tx_div_clk_src = {
	.reg = 0x528,
	.shift = 0,
	.width = 9,
	.clkr.hw.init = &(const struct clk_init_data) {
		.name = "nss_cc_port5_tx_div_clk_src",
		.parent_hws = (const struct clk_hw*[]){
			&nss_cc_port5_tx_clk_src.clkr.hw,
		},
		.num_parents = 1,
		.flags = CLK_SET_RATE_PARENT,
		.ops = &clk_regmap_div_ops,
	},
};

static const struct freq_conf ftbl_nss_cc_port6_rx_clk_src_25[] = {
	C(P_UNIPHY2_NSS_RX_CLK, 12.5, 0, 0),
	C(P_UNIPHY2_NSS_RX_CLK, 5, 0, 0),
};

static const struct freq_conf ftbl_nss_cc_port6_rx_clk_src_125[] = {
	C(P_UNIPHY2_NSS_RX_CLK, 2.5, 0, 0),
	C(P_UNIPHY2_NSS_RX_CLK, 1, 0, 0),
};

static const struct freq_multi_tbl ftbl_nss_cc_port6_rx_clk_src[] = {
	FMS(24000000, P_XO, 1, 0, 0),
	FM(25000000, ftbl_nss_cc_port6_rx_clk_src_25),
	FM(125000000, ftbl_nss_cc_port6_rx_clk_src_125),
	FMS(156250000, P_UNIPHY2_NSS_RX_CLK, 2, 0, 0),
	FMS(312500000, P_UNIPHY2_NSS_RX_CLK, 1, 0, 0),
	{ }
};

static struct clk_rcg2 nss_cc_port6_rx_clk_src = {
	.cmd_rcgr = 0x52c,
	.mnd_width = 0,
	.hid_width = 5,
	.parent_map = nss_cc_parent_map_port6_rx,
	.freq_multi_tbl = ftbl_nss_cc_port6_rx_clk_src,
	.clkr.hw.init = &(const struct clk_init_data){
		.name = "nss_cc_port6_rx_clk_src",
		.parent_data = gcc_xo_uniphy2_rx,
		.num_parents = ARRAY_SIZE(gcc_xo_uniphy2_rx),
		.ops = &clk_rcg2_fm_ops,
	},
};

static struct clk_regmap_div nss_cc_port6_rx_div_clk_src = {
	.reg = 0x534,
	.shift = 0,
	.width = 9,
	.clkr.hw.init = &(const struct clk_init_data) {
		.name = "nss_cc_port6_rx_div_clk_src",
		.parent_hws = (const struct clk_hw*[]){
			&nss_cc_port6_rx_clk_src.clkr.hw,
		},
		.num_parents = 1,
		.flags = CLK_SET_RATE_PARENT,
		.ops = &clk_regmap_div_ops,
	},
};

static const struct freq_conf ftbl_nss_cc_port6_tx_clk_src_25[] = {
	C(P_UNIPHY2_NSS_TX_CLK, 12.5, 0, 0),
	C(P_UNIPHY2_NSS_TX_CLK, 5, 0, 0),
};

static const struct freq_conf ftbl_nss_cc_port6_tx_clk_src_125[] = {
	C(P_UNIPHY2_NSS_TX_CLK, 2.5, 0, 0),
	C(P_UNIPHY2_NSS_TX_CLK, 1, 0, 0),
};

static const struct freq_multi_tbl ftbl_nss_cc_port6_tx_clk_src[] = {
	FMS(24000000, P_XO, 1, 0, 0),
	FM(25000000, ftbl_nss_cc_port6_tx_clk_src_25),
	FM(125000000, ftbl_nss_cc_port6_tx_clk_src_125),
	FMS(156250000, P_UNIPHY2_NSS_TX_CLK, 2, 0, 0),
	FMS(312500000, P_UNIPHY2_NSS_TX_CLK, 1, 0, 0),
	{ }
};

static struct clk_rcg2 nss_cc_port6_tx_clk_src = {
	.cmd_rcgr = 0x538,
	.mnd_width = 0,
	.hid_width = 5,
	.parent_map = nss_cc_parent_map_port6_tx,
	.freq_multi_tbl = ftbl_nss_cc_port6_tx_clk_src,
	.clkr.hw.init = &(const struct clk_init_data){
		.name = "nss_cc_port6_tx_clk_src",
		.parent_data = gcc_xo_uniphy2_tx,
		.num_parents = ARRAY_SIZE(gcc_xo_uniphy2_tx),
		.ops = &clk_rcg2_fm_ops,
	},
};

static struct clk_regmap_div nss_cc_port6_tx_div_clk_src = {
	.reg = 0x540,
	.shift = 0,
	.width = 9,
	.clkr.hw.init = &(const struct clk_init_data) {
		.name = "nss_cc_port6_tx_div_clk_src",
		.parent_hws = (const struct clk_hw*[]){
			&nss_cc_port6_tx_clk_src.clkr.hw,
		},
		.num_parents = 1,
		.flags = CLK_SET_RATE_PARENT,
		.ops = &clk_regmap_div_ops,
	},
};

static struct clk_branch nss_cc_port1_rx_clk = {
	.halt_reg = 0x548,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x548,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_port1_rx_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_port1_rx_div_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_port1_tx_clk = {
	.halt_reg = 0x550,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x550,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_port1_tx_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_port1_tx_div_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_port2_rx_clk = {
	.halt_reg = 0x558,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x558,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_port2_rx_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_port2_rx_div_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_port2_tx_clk = {
	.halt_reg = 0x560,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x560,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_port2_tx_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_port2_tx_div_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_port3_rx_clk = {
	.halt_reg = 0x568,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x568,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_port3_rx_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_port3_rx_div_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_port3_tx_clk = {
	.halt_reg = 0x570,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x570,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_port3_tx_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_port3_tx_div_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_port4_rx_clk = {
	.halt_reg = 0x578,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x578,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_port4_rx_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_port4_rx_div_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_port4_tx_clk = {
	.halt_reg = 0x580,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x580,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_port4_tx_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_port4_tx_div_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_port5_rx_clk = {
	.halt_reg = 0x588,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x588,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_port5_rx_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_port5_rx_div_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_port5_tx_clk = {
	.halt_reg = 0x590,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x590,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_port5_tx_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_port5_tx_div_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_port6_rx_clk = {
	.halt_reg = 0x598,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x598,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_port6_rx_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_port6_rx_div_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_port6_tx_clk = {
	.halt_reg = 0x5a0,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x5a0,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_port6_tx_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_port6_tx_div_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_uniphy_port1_rx_clk = {
	.halt_reg = 0x5e0,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x5e0,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_uniphy_port1_rx_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_port1_rx_div_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_uniphy_port1_tx_clk = {
	.halt_reg = 0x5e4,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x5e4,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_uniphy_port1_tx_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_port1_tx_div_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_uniphy_port2_rx_clk = {
	.halt_reg = 0x5e8,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x5e8,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_uniphy_port2_rx_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_port2_rx_div_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_uniphy_port2_tx_clk = {
	.halt_reg = 0x5ec,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x5ec,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_uniphy_port2_tx_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_port2_tx_div_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_uniphy_port3_rx_clk = {
	.halt_reg = 0x5f0,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x5f0,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_uniphy_port3_rx_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_port3_rx_div_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_uniphy_port3_tx_clk = {
	.halt_reg = 0x5f4,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x5f4,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_uniphy_port3_tx_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_port3_tx_div_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_uniphy_port4_rx_clk = {
	.halt_reg = 0x5f8,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x5f8,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_uniphy_port4_rx_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_port4_rx_div_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_uniphy_port4_tx_clk = {
	.halt_reg = 0x5fc,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x5fc,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_uniphy_port4_tx_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_port4_tx_div_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_uniphy_port5_rx_clk = {
	.halt_reg = 0x600,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x600,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_uniphy_port5_rx_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_port5_rx_div_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_uniphy_port5_tx_clk = {
	.halt_reg = 0x604,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x604,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_uniphy_port5_tx_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_port5_tx_div_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_uniphy_port6_rx_clk = {
	.halt_reg = 0x608,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x608,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_uniphy_port6_rx_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_port6_rx_div_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_uniphy_port6_tx_clk = {
	.halt_reg = 0x60c,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x60c,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_uniphy_port6_tx_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_port6_tx_div_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_regmap_mux nss_cc_ephy_rx_mux_clk_src = {
	.reg = 0x610,
	.shift = 0,
	.width = 1,
	.clkr = {
		.hw.init = &(const struct clk_init_data) {
			.name = "nss_cc_ephy_rx_mux_clk_src",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_port4_rx_div_clk_src.clkr.hw,
				&nss_cc_port5_rx_div_clk_src.clkr.hw,
			},
			.num_parents = 2,
			.flags = CLK_SET_RATE_PARENT | CLK_SET_RATE_NO_REPARENT,
			.ops = &clk_regmap_mux_closest_ops,
		},
	},
};

static struct clk_branch nss_cc_ephy_rx_clk = {
	.halt_reg = 0x618,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x618,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_ephy_rx_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_ephy_rx_mux_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_regmap_mux nss_cc_ephy_tx_mux_clk_src = {
	.reg = 0x614,
	.shift = 0,
	.width = 1,
	.clkr = {
		.hw.init = &(const struct clk_init_data) {
			.name = "nss_cc_ephy_tx_mux_clk_src",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_port4_tx_div_clk_src.clkr.hw,
				&nss_cc_port5_tx_div_clk_src.clkr.hw,
			},
			.num_parents = 2,
			.flags = CLK_SET_RATE_PARENT | CLK_SET_RATE_NO_REPARENT,
			.ops = &clk_regmap_mux_closest_ops,
		},
	},
};

static struct clk_branch nss_cc_ephy_tx_clk = {
	.halt_reg = 0x61c,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x61c,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_ephy_tx_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_ephy_tx_mux_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_regmap_div nss_cc_uniphy_port1_rx_div4_clk_src = {
	.reg = 0x624,
	.shift = 0,
	.width = 4,
	.clkr.hw.init = &(const struct clk_init_data) {
		.name = "nss_cc_uniphy_port1_rx_div4_clk_src",
		.parent_hws = (const struct clk_hw*[]){
			&nss_cc_port1_rx_div_clk_src.clkr.hw,
		},
		.num_parents = 1,
		.ops = &clk_regmap_div_ops,
	},
};

static struct clk_regmap_div nss_cc_uniphy_port1_tx_div4_clk_src = {
	.reg = 0x628,
	.shift = 0,
	.width = 4,
	.clkr.hw.init = &(const struct clk_init_data) {
		.name = "nss_cc_uniphy_port1_tx_div4_clk_src",
		.parent_hws = (const struct clk_hw*[]){
			&nss_cc_port1_tx_div_clk_src.clkr.hw,
		},
		.num_parents = 1,
		.ops = &clk_regmap_div_ops,
	},
};

static struct clk_regmap_div nss_cc_uniphy_port2_rx_div4_clk_src = {
	.reg = 0x62c,
	.shift = 0,
	.width = 4,
	.clkr.hw.init = &(const struct clk_init_data) {
		.name = "nss_cc_uniphy_port2_rx_div4_clk_src",
		.parent_hws = (const struct clk_hw*[]){
			&nss_cc_port2_rx_div_clk_src.clkr.hw,
		},
		.num_parents = 1,
		.ops = &clk_regmap_div_ops,
	},
};

static struct clk_regmap_div nss_cc_uniphy_port2_tx_div4_clk_src = {
	.reg = 0x630,
	.shift = 0,
	.width = 4,
	.clkr.hw.init = &(const struct clk_init_data) {
		.name = "nss_cc_uniphy_port2_tx_div4_clk_src",
		.parent_hws = (const struct clk_hw*[]){
			&nss_cc_port2_tx_div_clk_src.clkr.hw,
		},
		.num_parents = 1,
		.ops = &clk_regmap_div_ops,
	},
};

static struct clk_regmap_div nss_cc_uniphy_port3_rx_div4_clk_src = {
	.reg = 0x634,
	.shift = 0,
	.width = 4,
	.clkr.hw.init = &(const struct clk_init_data) {
		.name = "nss_cc_uniphy_port3_rx_div4_clk_src",
		.parent_hws = (const struct clk_hw*[]){
			&nss_cc_port3_rx_div_clk_src.clkr.hw,
		},
		.num_parents = 1,
		.ops = &clk_regmap_div_ops,
	},
};

static struct clk_regmap_div nss_cc_uniphy_port3_tx_div4_clk_src = {
	.reg = 0x638,
	.shift = 0,
	.width = 4,
	.clkr.hw.init = &(const struct clk_init_data) {
		.name = "nss_cc_uniphy_port3_tx_div4_clk_src",
		.parent_hws = (const struct clk_hw*[]){
			&nss_cc_port3_tx_div_clk_src.clkr.hw,
		},
		.num_parents = 1,
		.ops = &clk_regmap_div_ops,
	},
};

static struct clk_regmap_div nss_cc_uniphy_port4_rx_div4_clk_src = {
	.reg = 0x63c,
	.shift = 0,
	.width = 4,
	.clkr.hw.init = &(const struct clk_init_data) {
		.name = "nss_cc_uniphy_port4_rx_div4_clk_src",
		.parent_hws = (const struct clk_hw*[]){
			&nss_cc_port4_rx_div_clk_src.clkr.hw,
		},
		.num_parents = 1,
		.ops = &clk_regmap_div_ops,
	},
};

static struct clk_regmap_div nss_cc_uniphy_port4_tx_div4_clk_src = {
	.reg = 0x640,
	.shift = 0,
	.width = 4,
	.clkr.hw.init = &(const struct clk_init_data) {
		.name = "nss_cc_uniphy_port4_tx_div4_clk_src",
		.parent_hws = (const struct clk_hw*[]){
			&nss_cc_port4_tx_div_clk_src.clkr.hw,
		},
		.num_parents = 1,
		.ops = &clk_regmap_div_ops,
	},
};

static struct clk_branch nss_cc_uniphy_port1_rx_div4_clk = {
	.halt_reg = 0x644,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x644,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_uniphy_port1_rx_div4_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_uniphy_port1_rx_div4_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_uniphy_port1_tx_div4_clk = {
	.halt_reg = 0x648,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x648,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_uniphy_port1_tx_div4_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_uniphy_port1_tx_div4_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_uniphy_port2_rx_div4_clk = {
	.halt_reg = 0x64c,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x64c,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_uniphy_port2_rx_div4_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_uniphy_port2_rx_div4_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_uniphy_port2_tx_div4_clk = {
	.halt_reg = 0x650,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x650,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_uniphy_port2_tx_div4_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_uniphy_port2_tx_div4_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_uniphy_port3_rx_div4_clk = {
	.halt_reg = 0x654,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x654,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_uniphy_port3_rx_div4_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_uniphy_port3_rx_div4_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_uniphy_port3_tx_div4_clk = {
	.halt_reg = 0x658,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x658,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_uniphy_port3_tx_div4_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_uniphy_port3_tx_div4_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_uniphy_port4_rx_div4_clk = {
	.halt_reg = 0x65c,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x65c,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_uniphy_port4_rx_div4_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_uniphy_port4_rx_div4_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_uniphy_port4_tx_div4_clk = {
	.halt_reg = 0x660,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x660,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_uniphy_port4_tx_div4_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_uniphy_port4_tx_div4_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static const struct freq_tbl ftbl_nss_cc_eip_bfdcd_clk_src[] = {
	F(375000000, P_CMN_PLL_NSS_CLK_375M, 1, 0, 0),
	{ }
};

static const struct parent_map nss_cc_parent_map_eip[] = {
	{ P_XO, 0 },
	{ P_CMN_PLL_NSS_CLK_375M, 5 },
};

static struct clk_rcg2 nss_cc_eip_bfdcd_clk_src = {
	.cmd_rcgr = 0x6a8,
	.mnd_width = 0,
	.hid_width = 5,
	.parent_map = nss_cc_parent_map_eip,
	.freq_tbl = ftbl_nss_cc_eip_bfdcd_clk_src,
	.clkr.hw.init = &(const struct clk_init_data){
		.name = "nss_cc_eip_bfdcd_clk_src",
		.parent_data = nss_cc_ppe_parent_data_eip,
		.num_parents = ARRAY_SIZE(nss_cc_ppe_parent_data_eip),
		.ops = &clk_rcg2_ops,
	},
};

static struct clk_branch nss_cc_eip_clk = {
	.halt_reg = 0x6bc,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x6bc,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_eip_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_eip_bfdcd_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_nssnoc_eip_clk = {
	.halt_reg = 0x6c4,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x6c4,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_nssnoc_eip_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_eip_bfdcd_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static const struct freq_tbl ftbl_nss_cc_cfg_clk_ppe_cfg[] = {
	F(100000000, P_GCC_GPLL0, 8, 0, 0),
	{ }
};

static struct clk_rcg2 nss_cc_cfg_clk_src = {
	.cmd_rcgr = 0x70c,
	.mnd_width = 0,
	.hid_width = 5,
	.parent_map = nss_cc_parent_map_ppe_cfg,
	.freq_tbl = ftbl_nss_cc_cfg_clk_ppe_cfg,
	.clkr.hw.init = &(const struct clk_init_data){
		.name = "nss_cc_cfg_clk_src",
		.parent_data = nss_cc_ppe_parent_data_ppe_cfg,
		.num_parents = ARRAY_SIZE(nss_cc_ppe_parent_data_ppe_cfg),
		.flags = CLK_SET_RATE_PARENT,
		.ops = &clk_rcg2_ops,
	},
};

static struct clk_branch nss_cc_nss_csr_clk = {
	.halt_reg = 0x714,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x714,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_nss_csr_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_cfg_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch nss_cc_nssnoc_nss_csr_clk = {
	.halt_reg = 0x718,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x718,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data){
			.name = "nss_cc_nssnoc_nss_csr_clk",
			.parent_hws = (const struct clk_hw*[]){
				&nss_cc_cfg_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_regmap *nss_cc_ipq5210_clocks[] = {
	[NSS_CC_PPE_CLK_SRC] = &nss_cc_ppe_clk_src.clkr,
	[NSS_CC_PPE_SWITCH_IPE_CLK] = &nss_cc_ppe_switch_ipe_clk.clkr,
	[NSS_CC_PPE_SWITCH_BTQ_CLK] = &nss_cc_ppe_switch_btq_clk.clkr,
	[NSS_CC_PPE_SWITCH_CLK] = &nss_cc_ppe_switch_clk.clkr,
	[NSS_CC_PPE_SWITCH_CFG_CLK] = &nss_cc_ppe_switch_cfg_clk.clkr,
	[NSS_CC_PPE_EDMA_CLK] = &nss_cc_ppe_edma_clk.clkr,
	[NSS_CC_PPE_EDMA_CFG_CLK] = &nss_cc_ppe_edma_cfg_clk.clkr,
	[NSS_CC_PORT1_MAC_CLK] = &nss_cc_port1_mac_clk.clkr,
	[NSS_CC_PORT1_RX_CLK] = &nss_cc_port1_rx_clk.clkr,
	[NSS_CC_PORT1_RX_CLK_SRC] = &nss_cc_port1_rx_clk_src.clkr,
	[NSS_CC_PORT1_RX_DIV_CLK_SRC] = &nss_cc_port1_rx_div_clk_src.clkr,
	[NSS_CC_PORT1_TX_CLK] = &nss_cc_port1_tx_clk.clkr,
	[NSS_CC_PORT1_TX_CLK_SRC] = &nss_cc_port1_tx_clk_src.clkr,
	[NSS_CC_PORT1_TX_DIV_CLK_SRC] = &nss_cc_port1_tx_div_clk_src.clkr,
	[NSS_CC_PORT2_MAC_CLK] = &nss_cc_port2_mac_clk.clkr,
	[NSS_CC_PORT2_RX_CLK] = &nss_cc_port2_rx_clk.clkr,
	[NSS_CC_PORT2_RX_CLK_SRC] = &nss_cc_port2_rx_clk_src.clkr,
	[NSS_CC_PORT2_RX_DIV_CLK_SRC] = &nss_cc_port2_rx_div_clk_src.clkr,
	[NSS_CC_PORT2_TX_CLK] = &nss_cc_port2_tx_clk.clkr,
	[NSS_CC_PORT2_TX_CLK_SRC] = &nss_cc_port2_tx_clk_src.clkr,
	[NSS_CC_PORT2_TX_DIV_CLK_SRC] = &nss_cc_port2_tx_div_clk_src.clkr,
	[NSS_CC_PORT3_MAC_CLK] = &nss_cc_port3_mac_clk.clkr,
	[NSS_CC_PORT3_RX_CLK] = &nss_cc_port3_rx_clk.clkr,
	[NSS_CC_PORT3_RX_CLK_SRC] = &nss_cc_port3_rx_clk_src.clkr,
	[NSS_CC_PORT3_RX_DIV_CLK_SRC] = &nss_cc_port3_rx_div_clk_src.clkr,
	[NSS_CC_PORT3_TX_CLK] = &nss_cc_port3_tx_clk.clkr,
	[NSS_CC_PORT3_TX_CLK_SRC] = &nss_cc_port3_tx_clk_src.clkr,
	[NSS_CC_PORT3_TX_DIV_CLK_SRC] = &nss_cc_port3_tx_div_clk_src.clkr,
	[NSS_CC_PORT4_MAC_CLK] = &nss_cc_port4_mac_clk.clkr,
	[NSS_CC_PORT4_RX_CLK] = &nss_cc_port4_rx_clk.clkr,
	[NSS_CC_PORT4_RX_CLK_SRC] = &nss_cc_port4_rx_clk_src.clkr,
	[NSS_CC_PORT4_RX_DIV_CLK_SRC] = &nss_cc_port4_rx_div_clk_src.clkr,
	[NSS_CC_PORT4_TX_CLK] = &nss_cc_port4_tx_clk.clkr,
	[NSS_CC_PORT4_TX_CLK_SRC] = &nss_cc_port4_tx_clk_src.clkr,
	[NSS_CC_PORT4_TX_DIV_CLK_SRC] = &nss_cc_port4_tx_div_clk_src.clkr,
	[NSS_CC_PORT5_MAC_CLK] = &nss_cc_port5_mac_clk.clkr,
	[NSS_CC_PORT5_RX_CLK] = &nss_cc_port5_rx_clk.clkr,
	[NSS_CC_PORT5_RX_CLK_SRC] = &nss_cc_port5_rx_clk_src.clkr,
	[NSS_CC_PORT5_RX_DIV_CLK_SRC] = &nss_cc_port5_rx_div_clk_src.clkr,
	[NSS_CC_PORT5_TX_CLK] = &nss_cc_port5_tx_clk.clkr,
	[NSS_CC_PORT5_TX_CLK_SRC] = &nss_cc_port5_tx_clk_src.clkr,
	[NSS_CC_PORT5_TX_DIV_CLK_SRC] = &nss_cc_port5_tx_div_clk_src.clkr,
	[NSS_CC_PORT6_MAC_CLK] = &nss_cc_port6_mac_clk.clkr,
	[NSS_CC_PORT6_RX_CLK] = &nss_cc_port6_rx_clk.clkr,
	[NSS_CC_PORT6_RX_CLK_SRC] = &nss_cc_port6_rx_clk_src.clkr,
	[NSS_CC_PORT6_RX_DIV_CLK_SRC] = &nss_cc_port6_rx_div_clk_src.clkr,
	[NSS_CC_PORT6_TX_CLK] = &nss_cc_port6_tx_clk.clkr,
	[NSS_CC_PORT6_TX_CLK_SRC] = &nss_cc_port6_tx_clk_src.clkr,
	[NSS_CC_PORT6_TX_DIV_CLK_SRC] = &nss_cc_port6_tx_div_clk_src.clkr,
	[NSS_CC_NSSNOC_PPE_CLK] = &nss_cc_nssnoc_ppe_clk.clkr,
	[NSS_CC_NSSNOC_PPE_CFG_CLK] = &nss_cc_nssnoc_ppe_cfg_clk.clkr,
	[NSS_CC_UNIPHY_PORT1_RX_CLK] = &nss_cc_uniphy_port1_rx_clk.clkr,
	[NSS_CC_UNIPHY_PORT1_TX_CLK] = &nss_cc_uniphy_port1_tx_clk.clkr,
	[NSS_CC_UNIPHY_PORT2_RX_CLK] = &nss_cc_uniphy_port2_rx_clk.clkr,
	[NSS_CC_UNIPHY_PORT2_TX_CLK] = &nss_cc_uniphy_port2_tx_clk.clkr,
	[NSS_CC_UNIPHY_PORT3_RX_CLK] = &nss_cc_uniphy_port3_rx_clk.clkr,
	[NSS_CC_UNIPHY_PORT3_TX_CLK] = &nss_cc_uniphy_port3_tx_clk.clkr,
	[NSS_CC_UNIPHY_PORT4_RX_CLK] = &nss_cc_uniphy_port4_rx_clk.clkr,
	[NSS_CC_UNIPHY_PORT4_TX_CLK] = &nss_cc_uniphy_port4_tx_clk.clkr,
	[NSS_CC_UNIPHY_PORT5_RX_CLK] = &nss_cc_uniphy_port5_rx_clk.clkr,
	[NSS_CC_UNIPHY_PORT5_TX_CLK] = &nss_cc_uniphy_port5_tx_clk.clkr,
	[NSS_CC_UNIPHY_PORT6_RX_CLK] = &nss_cc_uniphy_port6_rx_clk.clkr,
	[NSS_CC_UNIPHY_PORT6_TX_CLK] = &nss_cc_uniphy_port6_tx_clk.clkr,
	[NSS_CC_XGMAC0_PTP_REF_CLK] = &nss_cc_xgmac0_ptp_ref_clk.clkr,
	[NSS_CC_XGMAC0_PTP_REF_DIV_CLK_SRC] = &nss_cc_xgmac0_ptp_ref_div_clk_src.clkr,
	[NSS_CC_XGMAC1_PTP_REF_CLK] = &nss_cc_xgmac1_ptp_ref_clk.clkr,
	[NSS_CC_XGMAC1_PTP_REF_DIV_CLK_SRC] = &nss_cc_xgmac1_ptp_ref_div_clk_src.clkr,
	[NSS_CC_XGMAC2_PTP_REF_CLK] = &nss_cc_xgmac2_ptp_ref_clk.clkr,
	[NSS_CC_XGMAC2_PTP_REF_DIV_CLK_SRC] = &nss_cc_xgmac2_ptp_ref_div_clk_src.clkr,
	[NSS_CC_PON_CLK] = &nss_cc_pon_clk.clkr,
	[NSS_CC_EPHY_RX_CLK_SRC] = &nss_cc_ephy_rx_mux_clk_src.clkr,
	[NSS_CC_EPHY_RX_CLK] = &nss_cc_ephy_rx_clk.clkr,
	[NSS_CC_EPHY_TX_CLK_SRC] = &nss_cc_ephy_tx_mux_clk_src.clkr,
	[NSS_CC_EPHY_TX_CLK] = &nss_cc_ephy_tx_clk.clkr,
	[NSS_CC_UNIPHY_PORT1_RX_DIV4_CLK_SRC] = &nss_cc_uniphy_port1_rx_div4_clk_src.clkr,
	[NSS_CC_UNIPHY_PORT1_TX_DIV4_CLK_SRC] = &nss_cc_uniphy_port1_tx_div4_clk_src.clkr,
	[NSS_CC_UNIPHY_PORT2_RX_DIV4_CLK_SRC] = &nss_cc_uniphy_port2_rx_div4_clk_src.clkr,
	[NSS_CC_UNIPHY_PORT2_TX_DIV4_CLK_SRC] = &nss_cc_uniphy_port2_tx_div4_clk_src.clkr,
	[NSS_CC_UNIPHY_PORT3_RX_DIV4_CLK_SRC] = &nss_cc_uniphy_port3_rx_div4_clk_src.clkr,
	[NSS_CC_UNIPHY_PORT3_TX_DIV4_CLK_SRC] = &nss_cc_uniphy_port3_tx_div4_clk_src.clkr,
	[NSS_CC_UNIPHY_PORT4_RX_DIV4_CLK_SRC] = &nss_cc_uniphy_port4_rx_div4_clk_src.clkr,
	[NSS_CC_UNIPHY_PORT4_TX_DIV4_CLK_SRC] = &nss_cc_uniphy_port4_tx_div4_clk_src.clkr,
	[NSS_CC_UNIPHY_PORT1_RX_DIV4_CLK] = &nss_cc_uniphy_port1_rx_div4_clk.clkr,
	[NSS_CC_UNIPHY_PORT1_TX_DIV4_CLK] = &nss_cc_uniphy_port1_tx_div4_clk.clkr,
	[NSS_CC_UNIPHY_PORT2_RX_DIV4_CLK] = &nss_cc_uniphy_port2_rx_div4_clk.clkr,
	[NSS_CC_UNIPHY_PORT2_TX_DIV4_CLK] = &nss_cc_uniphy_port2_tx_div4_clk.clkr,
	[NSS_CC_UNIPHY_PORT3_RX_DIV4_CLK] = &nss_cc_uniphy_port3_rx_div4_clk.clkr,
	[NSS_CC_UNIPHY_PORT3_TX_DIV4_CLK] = &nss_cc_uniphy_port3_tx_div4_clk.clkr,
	[NSS_CC_UNIPHY_PORT4_RX_DIV4_CLK] = &nss_cc_uniphy_port4_rx_div4_clk.clkr,
	[NSS_CC_UNIPHY_PORT4_TX_DIV4_CLK] = &nss_cc_uniphy_port4_tx_div4_clk.clkr,
	[NSS_CC_EIP_BFDCD_CLK_SRC] = &nss_cc_eip_bfdcd_clk_src.clkr,
	[NSS_CC_EIP_CLK] = &nss_cc_eip_clk.clkr,
	[NSS_CC_NSSNOC_EIP_CLK] = &nss_cc_nssnoc_eip_clk.clkr,
	[NSS_CC_CFG_CLK_SRC] = &nss_cc_cfg_clk_src.clkr,
	[NSS_CC_NSS_CSR_CLK] = &nss_cc_nss_csr_clk.clkr,
	[NSS_CC_NSSNOC_NSS_CSR_CLK] = &nss_cc_nssnoc_nss_csr_clk.clkr,
};

static const struct qcom_reset_map nss_cc_ipq5210_resets[] = {
	[NSS_CC_PPE_BCR] = { 0x3e8 },
	[NSS_CC_PPE_SWITCH_IPE_CLK_ARES] = { 0x424, 2 },
	[NSS_CC_PPE_SWITCH_BTQ_CLK_ARES] = { 0x42c, 2 },
	[NSS_CC_PPE_SWITCH_CLK_ARES] = { 0x434, 2 },
	[NSS_CC_PPE_SWITCH_CFG_CLK_ARES] = { 0x43c, 2 },
	[NSS_CC_PPE_EDMA_CLK_ARES] = { 0x440, 2 },
	[NSS_CC_PPE_EDMA_CFG_CLK_ARES] = { 0x448, 2 },
	[NSS_CC_PORT1_MAC_CLK_ARES] = { 0x44c, 2 },
	[NSS_CC_PORT2_MAC_CLK_ARES] = { 0x454, 2 },
	[NSS_CC_PORT3_MAC_CLK_ARES] = { 0x45c, 2 },
	[NSS_CC_PORT4_MAC_CLK_ARES] = { 0x464, 2 },
	[NSS_CC_PORT5_MAC_CLK_ARES] = { 0x46c, 2 },
	[NSS_CC_PORT6_MAC_CLK_ARES] = { 0x474, 2 },
	[NSS_CC_PON_CLK_ARES] = { 0x47c, 2 },
	[NSS_CC_XGMAC0_PTP_REF_CLK_ARES] = { 0x488, 2 },
	[NSS_CC_XGMAC1_PTP_REF_CLK_ARES] = { 0x48c, 2 },
	[NSS_CC_XGMAC2_PTP_REF_CLK_ARES] = { 0x490, 2 },
	[NSS_CC_NSSNOC_PPE_CLK_ARES] = { 0x4a4, 2 },
	[NSS_CC_NSSNOC_PPE_CFG_CLK_ARES] = { 0x4a8, 2 },
	[NSS_CC_PORT1_RX_CLK_ARES] = { 0x548, 2 },
	[NSS_CC_PORT1_TX_CLK_ARES] = { 0x550, 2 },
	[NSS_CC_PORT2_RX_CLK_ARES] = { 0x558, 2 },
	[NSS_CC_PORT2_TX_CLK_ARES] = { 0x560, 2 },
	[NSS_CC_PORT3_RX_CLK_ARES] = { 0x568, 2 },
	[NSS_CC_PORT3_TX_CLK_ARES] = { 0x570, 2 },
	[NSS_CC_PORT4_RX_CLK_ARES] = { 0x578, 2 },
	[NSS_CC_PORT4_TX_CLK_ARES] = { 0x580, 2 },
	[NSS_CC_PORT5_RX_CLK_ARES] = { 0x588, 2 },
	[NSS_CC_PORT5_TX_CLK_ARES] = { 0x590, 2 },
	[NSS_CC_PORT6_RX_CLK_ARES] = { 0x598, 2 },
	[NSS_CC_PORT6_TX_CLK_ARES] = { 0x5a0, 2 },
	[NSS_CC_EPHY_RX_CLK_ARES] = { 0x618, 2 },
	[NSS_CC_EPHY_TX_CLK_ARES] = { 0x61c, 2 },
	[NSS_CC_UNIPHY_PORT1_RX_CLK_ARES] = { 0x5e0, 2 },
	[NSS_CC_UNIPHY_PORT1_TX_CLK_ARES] = { 0x5e4, 2 },
	[NSS_CC_UNIPHY_PORT2_RX_CLK_ARES] = { 0x5e8, 2 },
	[NSS_CC_UNIPHY_PORT2_TX_CLK_ARES] = { 0x5ec, 2 },
	[NSS_CC_UNIPHY_PORT3_RX_CLK_ARES] = { 0x5f0, 2 },
	[NSS_CC_UNIPHY_PORT3_TX_CLK_ARES] = { 0x5f4, 2 },
	[NSS_CC_UNIPHY_PORT4_RX_CLK_ARES] = { 0x5f8, 2 },
	[NSS_CC_UNIPHY_PORT4_TX_CLK_ARES] = { 0x5fc, 2 },
	[NSS_CC_UNIPHY_PORT5_RX_CLK_ARES] = { 0x600, 2 },
	[NSS_CC_UNIPHY_PORT5_TX_CLK_ARES] = { 0x604, 2 },
	[NSS_CC_UNIPHY_PORT6_RX_CLK_ARES] = { 0x608, 2 },
	[NSS_CC_UNIPHY_PORT6_TX_CLK_ARES] = { 0x60c, 2 },
	[NSS_CC_EIP_CLK_ARES] = { 0x6bc, 2 },
	[NSS_CC_NSSNOC_EIP_CLK_ARES] = { 0x6c4, 2 },
	[NSS_CC_NSS_CSR_CLK_ARES] = { 0x714, 2 },
	[NSS_CC_NSSNOC_NSS_CSR_CLK_ARES] = { 0x718, 2 },
	[NSS_CC_DEBUG_CLK_ARES] = { 0x770, 2 },
};

static const struct regmap_config nss_cc_ipq5210_regmap_config = {
	.reg_bits = 32,
	.reg_stride = 4,
	.val_bits = 32,
	.max_register = 0x800,
	.fast_io = true,
};

static const struct qcom_icc_hws_data icc_ipq5210_nss_hws[] = {
	{ MASTER_NSSNOC_PPE, SLAVE_NSSNOC_PPE, NSS_CC_NSSNOC_PPE_CLK },
	{ MASTER_NSSNOC_PPE_CFG, SLAVE_NSSNOC_PPE_CFG, NSS_CC_NSSNOC_PPE_CFG_CLK },
	{ MASTER_NSSNOC_NSS_CSR, SLAVE_NSSNOC_NSS_CSR, NSS_CC_NSSNOC_NSS_CSR_CLK },
	{ MASTER_NSSNOC_EIP, SLAVE_NSSNOC_EIP, NSS_CC_NSSNOC_EIP_CLK },
};

#define IPQ_NSSCC_ID	(5210 * 2) /* some unique value */

static const struct qcom_cc_desc nss_cc_ipq5210_desc = {
	.config = &nss_cc_ipq5210_regmap_config,
	.clks = nss_cc_ipq5210_clocks,
	.num_clks = ARRAY_SIZE(nss_cc_ipq5210_clocks),
	.resets = nss_cc_ipq5210_resets,
	.num_resets = ARRAY_SIZE(nss_cc_ipq5210_resets),
	.icc_hws = icc_ipq5210_nss_hws,
	.num_icc_hws = ARRAY_SIZE(icc_ipq5210_nss_hws),
	.icc_first_node_id = IPQ_NSSCC_ID,
};

static const struct dev_pm_ops nss_cc_ipq5210_pm_ops = {
	RUNTIME_PM_OPS(pm_clk_suspend, pm_clk_resume, NULL)
};

static const struct of_device_id nss_cc_ipq5210_match_table[] = {
	{ .compatible = "qcom,ipq5210-nsscc" },
	{ }
};
MODULE_DEVICE_TABLE(of, nss_cc_ipq5210_match_table);

static int nss_cc_ipq5210_probe(struct platform_device *pdev)
{
	int ret;

	ret = devm_pm_runtime_enable(&pdev->dev);
	if (ret)
		return dev_err_probe(&pdev->dev, ret, "Fail to enable runtime PM\n");

	ret = devm_pm_clk_create(&pdev->dev);
	if (ret)
		return dev_err_probe(&pdev->dev, ret, "Fail to create PM clock\n");

	ret = pm_clk_add(&pdev->dev, "bus");
	if (ret)
		return dev_err_probe(&pdev->dev, ret, "Fail to add bus clock\n");

	ret = pm_runtime_resume_and_get(&pdev->dev);
	if (ret)
		return dev_err_probe(&pdev->dev, ret, "Fail to resume\n");

	ret = qcom_cc_probe(pdev, &nss_cc_ipq5210_desc);
	pm_runtime_put(&pdev->dev);

	return ret;
}

static struct platform_driver nss_cc_ipq5210_driver = {
	.probe = nss_cc_ipq5210_probe,
	.driver = {
		.name = "qcom,ipq5210-nsscc",
		.of_match_table = nss_cc_ipq5210_match_table,
		.pm = pm_ptr(&nss_cc_ipq5210_pm_ops),
		.sync_state = icc_sync_state,
	},
};
module_platform_driver(nss_cc_ipq5210_driver);

MODULE_DESCRIPTION("Qualcomm Technologies, Inc. NSSCC IPQ5210 Driver");
MODULE_LICENSE("GPL");
