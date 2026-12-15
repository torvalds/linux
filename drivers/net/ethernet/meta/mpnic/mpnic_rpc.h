/* SPDX-License-Identifier: GPL-2.0 */
/* Copyright (c) Meta Platforms, Inc. and affiliates. */

#ifndef _MPNIC_RPC_H_
#define _MPNIC_RPC_H_

#include <linux/if_ether.h>
#include <linux/types.h>

#include "mpnic_csr.h"

struct mpnic_dev;
struct mpnic_net;

/*  The TCAM state definitions follow an expected ordering.
 *  They start out disabled, then move through the following states:
 *  Disabled  0	-> Add	      2
 *  Add	      2	-> Valid      1
 *
 *  Valid     1	-> Add	      2
 *  Add	      2	-> Valid      1
 *
 *  Valid     1	-> Delete     3
 *  Delete    3	-> Disabled   0
 *
 *  Delete    3	-> Add	      2
 */
enum {
	MPNIC_TCAM_S_DISABLED	= 0,
	MPNIC_TCAM_S_VALID	= 1,
	MPNIC_TCAM_S_ADD	= 2,
	MPNIC_TCAM_S_DELETE	= 3,
};

#define MPNIC_TCAM_MACDA_BROADCAST_IDX	0
#define MPNIC_TCAM_MACDA_HOST_ADDR_IDX	(MPNIC_RXB_DMAC_TCAM_CNT - 2)
#define MPNIC_TCAM_MACDA_PROMISC_IDX	(MPNIC_RXB_DMAC_TCAM_CNT - 1)

enum {
	MPNIC_ETHER_HASH_OPT,
	MPNIC_IPV4_HASH_OPT,
	MPNIC_IPV6_HASH_OPT,
	MPNIC_TCP4_HASH_OPT,
	MPNIC_TCP6_HASH_OPT,
	MPNIC_UDP4_HASH_OPT,
	MPNIC_UDP6_HASH_OPT,
	MPNIC_NUM_HASH_OPT,
};

struct mpnic_mac_addr {
	u8 mask[ETH_ALEN];
	u8 value[ETH_ALEN];
	u8 state;
	u8 users;
} __aligned(2);

int mpnic_macda_sync(struct mpnic_dev *mpd, const u8 *addr);
int mpnic_macda_unsync(struct mpnic_dev *mpd, const u8 *addr);
void mpnic_promisc_sync(struct mpnic_dev *mpd, bool uc_promisc,
			bool mc_promisc);
void mpnic_write_macda(struct mpnic_dev *mpd);

u32 mpnic_rss_indir_size(unsigned int num_rx_queues);
void mpnic_rss_init(struct mpnic_net *mpn);
void mpnic_rss_write(struct mpnic_net *mpn);

#endif /* _MPNIC_RPC_H_ */
