// SPDX-License-Identifier: BSD-3-Clause-Clear
/*
 * Copyright (c) 2018-2019 The Linux Foundation. All rights reserved.
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include <linux/of_device.h>
#include <linux/platform_device.h>
#include <linux/soc/qcom/mdt_loader.h>
#include "../ahb.h"
#include "ahb.h"
#include "../debug.h"
#include "../hif.h"
#include "hw.h"
#include "dp.h"
#include "core.h"
#include "hal.h"
#include "pci.h"

static const struct ath12k_ahb_userpd_map ath12k_wifi7_ahb_userpd_map[] = {
	{ .io_start = 0x0c000000, .upd_id = ATH12K_AHB_USERPD_ID_0 },
	{ .io_start = 0x21e00000, .upd_id = ATH12K_AHB_USERPD_ID_1 },
	{ .io_start = 0x19e00000, .upd_id = ATH12K_AHB_USERPD_ID_2 },
};

static const struct ath12k_ahb_desc ath12k_wifi7_ahb_desc[] = {
	[ATH12K_HW_IPQ5332_HW10] = {
		.hw_rev = ATH12K_HW_IPQ5332_HW10,
		.auth_enabled = true,
		.ops = &ath12k_ahb_hif_ops,
		.supports_multipd = true,
	},
	[ATH12K_HW_IPQ5424_HW10] = {
		.hw_rev = ATH12K_HW_IPQ5424_HW10,
		.auth_enabled = false,
		.ops = &ath12k_ahb_hif_ops,
		.supports_multipd = false,
	},
	[ATH12K_HW_QCN6432_HW10] = {
		.hw_rev = ATH12K_HW_QCN6432_HW10,
		.auth_enabled = true,
		.ops = &ath12k_ahb_hif_ops_qcn6432,
		.supports_multipd = true,
	},
};

static const struct of_device_id ath12k_wifi7_ahb_of_match[] = {
	{ .compatible = "qcom,ipq5332-wifi",
	  .data = (void *)&ath12k_wifi7_ahb_desc[ATH12K_HW_IPQ5332_HW10],
	},
	{ .compatible = "qcom,ipq5424-wifi",
	  .data = (void *)&ath12k_wifi7_ahb_desc[ATH12K_HW_IPQ5424_HW10],
	},
	{ .compatible = "qcom,qcn6432",
	  .data = (void *)&ath12k_wifi7_ahb_desc[ATH12K_HW_QCN6432_HW10],
	},
	{ }
};

MODULE_DEVICE_TABLE(of, ath12k_wifi7_ahb_of_match);

static u32 ath12k_wifi7_ahb_get_userpd_id(struct ath12k_base *ab)
{
	const struct ath12k_ahb_userpd_map *map;
	struct resource *res;
	size_t i;

	res = platform_get_resource(ab->pdev, IORESOURCE_MEM, 0);
	if (!res)
		return 0;

	for (i = 0; i < ARRAY_SIZE(ath12k_wifi7_ahb_userpd_map); i++) {
		map = &ath12k_wifi7_ahb_userpd_map[i];

		if (map->io_start == res->start)
			return map->upd_id;
	}

	return 0;
}

static int ath12k_wifi7_ahb_probe(struct platform_device *pdev)
{
	const struct ath12k_ahb_desc *desc;
	struct ath12k_ahb *ab_ahb;
	struct ath12k_base *ab;
	int ret;

	ab = platform_get_drvdata(pdev);
	ab_ahb = ath12k_ab_to_ahb(ab);
	desc = of_device_get_match_data(&pdev->dev);
	if (!desc)
		return -EOPNOTSUPP;

	ab_ahb->window_reg_addr = WINDOW_REG_ADDRESS;
	ab->target_mem_mode = ATH12K_QMI_MEMORY_MODE_DEFAULT;
	ab->hw_rev = desc->hw_rev;
	ab->hif.ops = desc->ops;
	ab_ahb->scm_auth_enabled = desc->auth_enabled;
	ab_ahb->supports_multipd = desc->supports_multipd;
	ab_ahb->userpd_id = ath12k_wifi7_ahb_get_userpd_id(ab);
	if (!ab_ahb->userpd_id)
		return -EOPNOTSUPP;

	ret = ath12k_wifi7_hw_init(ab);
	if (ret) {
		ath12k_err(ab, "WiFi-7 hw_init for AHB failed: %d\n", ret);
		return ret;
	}

	return 0;
}

static const struct ath12k_ahb_reg_base ath12k_wifi7_ahb_reg_base = {
	.umac_base = HAL_SEQ_WCSS_UMAC_OFFSET,
	.ce_reg_base = HAL_CE_WFSS_CE_REG_BASE,
	.window_value_mask = WINDOW_VALUE_MASK,
	.window_static_mask = WINDOW_STATIC_MASK,
	.ce_window_mask = CE_WINDOW_MASK,
	.umac_window_mask = UMAC_WINDOW_MASK,
};

static struct ath12k_ahb_driver ath12k_wifi7_ahb_driver = {
	.name = "ath12k_wifi7_ahb",
	.id_table = ath12k_wifi7_ahb_of_match,
	.reg_base = &ath12k_wifi7_ahb_reg_base,
	.ops.probe = ath12k_wifi7_ahb_probe,
	.ops.arch_init = ath12k_wifi7_arch_init,
	.ops.arch_deinit = ath12k_wifi7_arch_deinit,
};

int ath12k_wifi7_ahb_init(void)
{
	return ath12k_ahb_register_driver(ATH12K_DEVICE_FAMILY_WIFI7,
					  &ath12k_wifi7_ahb_driver);
}

void ath12k_wifi7_ahb_exit(void)
{
	ath12k_ahb_unregister_driver(ATH12K_DEVICE_FAMILY_WIFI7);
}
