/* SPDX-License-Identifier: BSD-3-Clause-Clear */
/*
 * Copyright (c) 2019-2021 The Linux Foundation. All rights reserved.
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */
#ifndef ATH12K_PCI_WIFI7_H
#define ATH12K_PCI_WIFI7_H

#define WINDOW_REG_ADDRESS		0x310c
#define WINDOW_REG_ADDRESS_QCC2072	0x3278

#define WINDOW_VALUE_MASK		GENMASK(24, 19)
#define WINDOW_STATIC_MASK		GENMASK(31, 6)
#define CE_WINDOW_MASK			GENMASK(11, 6)
#define UMAC_WINDOW_MASK		GENMASK(17, 12)

int ath12k_wifi7_pci_init(void);
void ath12k_wifi7_pci_exit(void);

#endif /* ATH12K_PCI_WIFI7_H */
