// SPDX-License-Identifier: BSD-3-Clause-Clear
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include <linux/module.h>
#include "../pci.h"
#include "pci.h"

static int ath12k_wifi8_init(void)
{
	int ret;

	ret = ath12k_wifi8_pci_init();
	if (ret)
		pr_warn("Failed to register ath12k Wi-Fi 8 PCI driver: %d\n",
			ret);

	return ret;
}

static void ath12k_wifi8_exit(void)
{
	ath12k_wifi8_pci_exit();
}

module_init(ath12k_wifi8_init);
module_exit(ath12k_wifi8_exit);

MODULE_DESCRIPTION("Driver support for Qualcomm Technologies 802.11bn WLAN devices");
MODULE_LICENSE("Dual BSD/GPL");
