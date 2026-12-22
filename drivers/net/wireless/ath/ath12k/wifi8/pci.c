// SPDX-License-Identifier: BSD-3-Clause-Clear
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include <linux/pci.h>

#include "../core.h"
#include "../hal.h"
#include "../hif.h"
#include "../mhi.h"
#include "../pci.h"
#include "hal.h"
#include "hw.h"
#include "mhi.h"
#include "pci.h"

#define QCN9575_DEVICE_ID		0x1113
#define WINDOW_REG_ADDRESS		0x3278

#define WINDOW_VALUE_MASK		GENMASK(25, 19)
#define WINDOW_STATIC_MASK		GENMASK(31, 7)
#define CE_WINDOW_MASK			GENMASK(13, 7)
#define UMAC_WINDOW_MASK		GENMASK(20, 14)

static const struct pci_device_id ath12k_wifi8_pci_id_table[] = {
	{}
};

MODULE_DEVICE_TABLE(pci, ath12k_wifi8_pci_id_table);

static const struct ath12k_pci_ops ath12k_wifi8_pci_ops_qcn9575 = {
	.wakeup = NULL,
	.release = NULL,
};

static int ath12k_wifi8_pci_probe(struct pci_dev *pdev,
				  const struct pci_device_id *pci_dev)
{
	struct ath12k_pci *ab_pci;
	struct ath12k_base *ab;
	int ret;

	ab = pci_get_drvdata(pdev);
	ab_pci = ath12k_pci_priv(ab);

	switch (pci_dev->device) {
	case QCN9575_DEVICE_ID:
		ab->msi.config = &ath12k_msi_config[ATH12K_MSI_CONFIG_PCI];
		ab->static_window_map = true;
		ab_pci->pci_ops = &ath12k_wifi8_pci_ops_qcn9575;
		ab_pci->window_reg_addr = WINDOW_REG_ADDRESS;
		ab->hw_rev = ATH12K_HW_QCN9575_HW20;
		ab->target_mem_mode = ath12k_core_get_memory_mode(ab);
		break;

	default:
		dev_err(&pdev->dev, "Unknown Wi-Fi 8 PCI device found: 0x%x\n",
			pci_dev->device);
		return -EOPNOTSUPP;
	}

	ret = ath12k_wifi8_hw_init(ab);
	if (ret) {
		dev_err(&pdev->dev, "Wi-Fi 8 hw_init failed: %d\n", ret);
		return ret;
	}

	return 0;
}

static const struct ath12k_pci_reg_base ath12k_wifi8_reg_base = {
	.umac_base = HAL_SEQ_WCSS_UMAC_OFFSET,
	.ce_reg_base = HAL_CE_WFSS_CE_REG_BASE,
	.window_value_mask = WINDOW_VALUE_MASK,
	.window_static_mask = WINDOW_STATIC_MASK,
	.ce_window_mask = CE_WINDOW_MASK,
	.umac_window_mask = UMAC_WINDOW_MASK,
};

static struct ath12k_pci_driver ath12k_wifi8_pci_driver = {
	.name = "ath12k_wifi8_pci",
	.id_table = ath12k_wifi8_pci_id_table,
	.ops.probe = ath12k_wifi8_pci_probe,
	.reg_base = &ath12k_wifi8_reg_base,
};

int ath12k_wifi8_pci_init(void)
{
	int ret;

	ret = ath12k_pci_register_driver(ATH12K_DEVICE_FAMILY_WIFI8,
					 &ath12k_wifi8_pci_driver);
	if (ret) {
		pr_err("Failed to register ath12k Wi-Fi 8 driver: %d\n", ret);
		return ret;
	}

	return 0;
}

void ath12k_wifi8_pci_exit(void)
{
	ath12k_pci_unregister_driver(ATH12K_DEVICE_FAMILY_WIFI8);
}
