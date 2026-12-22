/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Firmware layer for XilNVM APIs.
 *
 *  Copyright (C) 2014 - 2021 Xilinx, Inc.
 *  Copyright (C) 2022 - 2026 Advanced Micro Devices, Inc.
 */

#ifndef __FIRMWARE_ZYNQMP_NVM_H__
#define __FIRMWARE_ZYNQMP_NVM_H__

#ifndef __FIRMWARE_ZYNQMP_H__
# error "Do not include this file directly, use <linux/firmware/xlnx-zynqmp.h>"
#endif

#include <linux/errno.h>
#include <linux/types.h>

#if IS_REACHABLE(CONFIG_ZYNQMP_FIRMWARE)
int zynqmp_pm_efuse_access(const u64 address, u32 *out);
#else
static inline int zynqmp_pm_efuse_access(const u64 address, u32 *out)
{
	return -ENODEV;
}
#endif

#endif /* __FIRMWARE_ZYNQMP_NVM_H__ */
