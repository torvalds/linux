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

#define BNGE_MBUF_REG_START	0x3800
#define BNGE_MBUF_REG_LEN	0x12c

/* Reserved gap between the RX and TX MBUF blocks, never written */
#define BNGE_MBUF_REG_GAP	0x64

#define BNGE_RX_MBUF_REG_OFFSET	BNGE_MBUF_REG_START
#define BNGE_TX_MBUF_REG_OFFSET	(BNGE_RX_MBUF_REG_OFFSET + BNGE_MBUF_REG_GAP + \
				 sizeof(struct queue_adptv_qos_rx_info))

void bnge_set_ethtool_ops(struct net_device *dev);

#endif /* _BNGE_ETHTOOL_H_ */
