/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Firmware layer for XilPDI APIs.
 *
 *  Copyright (C) 2014 - 2021 Xilinx, Inc.
 *  Copyright (C) 2022 - 2026 Advanced Micro Devices, Inc.
 */

#ifndef __FIRMWARE_ZYNQMP_PDI_H__
#define __FIRMWARE_ZYNQMP_PDI_H__

#ifndef __FIRMWARE_ZYNQMP_H__
# error "Do not include this file directly, use <linux/firmware/xlnx-zynqmp.h>"
#endif

#include <linux/errno.h>
#include <linux/types.h>

/* Loader command */
#define PM_LOAD_PDI	0x701

/* PDI source identifier */
#define PDI_SRC_DDR	0xF

#if IS_REACHABLE(CONFIG_ZYNQMP_FIRMWARE)
int zynqmp_pm_load_pdi(const u32 src, const u64 address);
#else
static inline int zynqmp_pm_load_pdi(const u32 src, const u64 address)
{
	return -ENODEV;
}
#endif

#endif /* __FIRMWARE_ZYNQMP_PDI_H__ */
