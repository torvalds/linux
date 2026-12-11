/* SPDX-License-Identifier: GPL-2.0 */
/* Copyright (c) 2025 Broadcom */

#ifndef _BNGE_ETHTOOL_H_
#define _BNGE_ETHTOOL_H_

struct bnge_dev;

struct bnge_reg_desc {
	u8 size;
	u16 count;
};

void bnge_copy_regs(const u8 *src, u8 *dst, const struct bnge_reg_desc *desc,
		    int num_desc, int max_len);

#define BNGE_PXP_REG_LEN	0x3110

void bnge_set_ethtool_ops(struct net_device *dev);

#endif /* _BNGE_ETHTOOL_H_ */
