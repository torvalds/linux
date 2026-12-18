// SPDX-License-Identifier: GPL-2.0
/* Copyright (c) Meta Platforms, Inc. and affiliates. */

#include <linux/bitfield.h>
#include <linux/etherdevice.h>
#include <linux/ethtool.h>
#include <linux/log2.h>
#include <linux/unaligned.h>

#include "mpnic.h"
#include "mpnic_netdev.h"
#include "mpnic_rpc.h"

static bool mpnic_macda_free(struct mpnic_mac_addr *mac_addr)
{
	return mac_addr->state == MPNIC_TCAM_S_DISABLED ||
	       mac_addr->state == MPNIC_TCAM_S_DELETE;
}

int mpnic_macda_sync(struct mpnic_dev *mpd, const u8 *addr)
{
	struct mpnic_mac_addr *avail_addr = NULL;
	unsigned int i;

	for (i = MPNIC_TCAM_MACDA_BROADCAST_IDX + 1;
	     i < MPNIC_TCAM_MACDA_HOST_ADDR_IDX; i++) {
		struct mpnic_mac_addr *mac_addr = &mpd->mac_addr[i];

		if (mac_addr->state != MPNIC_TCAM_S_DISABLED &&
		    ether_addr_equal(mac_addr->value, addr)) {
			avail_addr = mac_addr;
			break;
		}

		if (!avail_addr && mpnic_macda_free(mac_addr))
			avail_addr = mac_addr;
	}

	if (!avail_addr)
		return -ENOSPC;

	if (mpnic_macda_free(avail_addr)) {
		ether_addr_copy(avail_addr->value, addr);
		eth_broadcast_addr(avail_addr->mask);
		avail_addr->state = MPNIC_TCAM_S_ADD;
	}

	avail_addr->users++;

	return 0;
}

int mpnic_macda_unsync(struct mpnic_dev *mpd, const u8 *addr)
{
	unsigned int i;

	for (i = MPNIC_TCAM_MACDA_BROADCAST_IDX + 1;
	     i < MPNIC_TCAM_MACDA_HOST_ADDR_IDX; i++) {
		struct mpnic_mac_addr *mac_addr = &mpd->mac_addr[i];

		if (mpnic_macda_free(mac_addr) ||
		    !ether_addr_equal(mac_addr->value, addr))
			continue;

		if (!--mac_addr->users)
			mac_addr->state = MPNIC_TCAM_S_DELETE;

		return 0;
	}

	return -ENOENT;
}

void mpnic_promisc_sync(struct mpnic_dev *mpd, bool uc_promisc,
			bool mc_promisc)
{
	struct mpnic_mac_addr *mac_addr;

	mac_addr = &mpd->mac_addr[MPNIC_TCAM_MACDA_PROMISC_IDX];
	if (uc_promisc) {
		if (!is_zero_ether_addr(mac_addr->value) ||
		    mac_addr->state != MPNIC_TCAM_S_VALID) {
			eth_zero_addr(mac_addr->value);
			eth_zero_addr(mac_addr->mask);
			mac_addr->state = MPNIC_TCAM_S_ADD;
		}
	} else if (mc_promisc) {
		if (!is_multicast_ether_addr(mac_addr->value) ||
		    mac_addr->state != MPNIC_TCAM_S_VALID) {
			eth_zero_addr(mac_addr->value);
			eth_zero_addr(mac_addr->mask);
			mac_addr->value[0] ^= 1;
			mac_addr->mask[0] ^= 1;
			mac_addr->state = MPNIC_TCAM_S_ADD;
		}
	} else if (mac_addr->state == MPNIC_TCAM_S_VALID) {
		mac_addr->state = MPNIC_TCAM_S_DELETE;
	}
}

static void mpnic_write_macda_entry(struct mpnic_dev *mpd, unsigned int idx,
				    struct mpnic_mac_addr *mac_addr)
{
	mpnic_wr64(mpd, MPNIC_RXB_DMAC_TCAM(idx),
		   FIELD_PREP(MPNIC_RXB_DMAC_TCAM_DMAC,
			      ether_addr_to_u64(mac_addr->value)));
	mpnic_wr64(mpd, MPNIC_RXB_DMAC_TCAM_MASK(idx),
		   FIELD_PREP(MPNIC_RXB_DMAC_TCAM_DMAC,
			      ether_addr_to_u64(mac_addr->mask)));
}

void mpnic_write_macda(struct mpnic_dev *mpd)
{
	for (int i = 0; i < ARRAY_SIZE(mpd->mac_addr); i++) {
		u64 tcam_op = FIELD_PREP(MPNIC_RXB_DMAC_TCAM_OP_TCAM_ENTRY, i);
		struct mpnic_mac_addr *mac_addr = &mpd->mac_addr[i];

		if (mac_addr->state != MPNIC_TCAM_S_ADD &&
		    mac_addr->state != MPNIC_TCAM_S_DELETE)
			continue;

		if (mac_addr->state == MPNIC_TCAM_S_DELETE) {
			memset(mac_addr, 0, sizeof(*mac_addr));
			tcam_op |= MPNIC_RXB_DMAC_TCAM_OP_UNLOAD_TRIG;
		} else {
			mpnic_write_macda_entry(mpd, i, mac_addr);
			mac_addr->state = MPNIC_TCAM_S_VALID;
			tcam_op |= MPNIC_RXB_DMAC_TCAM_OP_RELOAD_TRIG;
		}

		mpnic_wr64(mpd, MPNIC_RXB_DMAC_TCAM_OP, tcam_op);
	}
}

u32 mpnic_rss_indir_size(unsigned int num_rx_queues)
{
	return max(MPNIC_RSS_TBL_MIN, roundup_pow_of_two(4 * num_rx_queues));
}

void mpnic_rss_init(struct mpnic_net *mpn)
{
	u32 l4 = RXH_IP_SRC | RXH_IP_DST | RXH_L4_B_0_1 | RXH_L4_B_2_3;
	u32 size = mpnic_rss_indir_size(mpn->num_rx_queues);
	u32 l3 = RXH_IP_SRC | RXH_IP_DST;

	netdev_rss_key_fill(mpn->rss_key, sizeof(mpn->rss_key));

	mpn->rss_flow_hash[MPNIC_ETHER_HASH_OPT] = RXH_L2DA;
	mpn->rss_flow_hash[MPNIC_IPV4_HASH_OPT] = l3;
	mpn->rss_flow_hash[MPNIC_IPV6_HASH_OPT] = l3;
	mpn->rss_flow_hash[MPNIC_TCP4_HASH_OPT] = l4;
	mpn->rss_flow_hash[MPNIC_TCP6_HASH_OPT] = l4;
	mpn->rss_flow_hash[MPNIC_UDP4_HASH_OPT] = l4;
	mpn->rss_flow_hash[MPNIC_UDP6_HASH_OPT] = l4;

	for (int i = 0; i < size; i++)
		mpn->rss_indir[i] =
			ethtool_rxfh_indir_default(i, mpn->num_rx_queues);
}

static u64 mpnic_flow_hash_to_rss_en(u32 flow_hash)
{
	u64 en = 0;

	if (flow_hash & RXH_L2DA)
		en |= MPNIC_RSS_ENA_L2_DA;
	if (flow_hash & RXH_IP_SRC)
		en |= MPNIC_RSS_ENA_IP_SRC;
	if (flow_hash & RXH_IP_DST)
		en |= MPNIC_RSS_ENA_IP_DST;
	if (flow_hash & RXH_L4_B_0_1)
		en |= MPNIC_RSS_ENA_L4_SRC;
	if (flow_hash & RXH_L4_B_2_3)
		en |= MPNIC_RSS_ENA_L4_DST;
	if (flow_hash & RXH_IP6_FL)
		en |= MPNIC_RSS_ENA_IV6_FL_LBL | MPNIC_RSS_ENA_OV6_FL_LBL;

	return en;
}

static const u8 mpnic_pkt_hash_opt[MPNIC_PKT_IDX_DEFAULT + 1] = {
	[MPNIC_PKT_IDX_L3_OTH] = MPNIC_ETHER_HASH_OPT,
	[MPNIC_PKT_IDX_L3_V4_L4_OTH] = MPNIC_IPV4_HASH_OPT,
	[MPNIC_PKT_IDX_L3_V4_L4_OTH_PSP_TRAN] = MPNIC_IPV4_HASH_OPT,
	[MPNIC_PKT_IDX_L3_V4_L4_TCP] = MPNIC_TCP4_HASH_OPT,
	[MPNIC_PKT_IDX_L3_V4_L4_TCP_PSP_TRAN] = MPNIC_TCP4_HASH_OPT,
	[MPNIC_PKT_IDX_L3_V4_L4_UDP] = MPNIC_UDP4_HASH_OPT,
	[MPNIC_PKT_IDX_L3_V4_L4_UDP_PSP_TRAN] = MPNIC_UDP4_HASH_OPT,
	[MPNIC_PKT_IDX_L3_V6_L4_OTH] = MPNIC_IPV6_HASH_OPT,
	[MPNIC_PKT_IDX_L3_V6_L4_OTH_PSP_TRAN] = MPNIC_IPV6_HASH_OPT,
	[MPNIC_PKT_IDX_L3_V6_L4_TCP] = MPNIC_TCP6_HASH_OPT,
	[MPNIC_PKT_IDX_L3_V6_L4_TCP_PSP_TRAN] = MPNIC_TCP6_HASH_OPT,
	[MPNIC_PKT_IDX_L3_V6_L4_UDP] = MPNIC_UDP6_HASH_OPT,
	[MPNIC_PKT_IDX_L3_V6_L4_UDP_PSP_TRAN] = MPNIC_UDP6_HASH_OPT,
	[MPNIC_PKT_IDX_L3_V6INV6_L4_OTH] = MPNIC_IPV6_HASH_OPT,
	[MPNIC_PKT_IDX_L3_V6INV6_L4_OTH_PSP_TRAN] = MPNIC_IPV6_HASH_OPT,
	[MPNIC_PKT_IDX_L3_V6INV6_L4_OTH_PSP_TUNL] = MPNIC_IPV6_HASH_OPT,
	[MPNIC_PKT_IDX_L3_V6INV6_L4_TCP] = MPNIC_TCP6_HASH_OPT,
	[MPNIC_PKT_IDX_L3_V6INV6_L4_TCP_PSP_TRAN] = MPNIC_TCP6_HASH_OPT,
	[MPNIC_PKT_IDX_L3_V6INV6_L4_TCP_PSP_TUNL] = MPNIC_TCP6_HASH_OPT,
	[MPNIC_PKT_IDX_L3_V6INV6_L4_UDP] = MPNIC_UDP6_HASH_OPT,
	[MPNIC_PKT_IDX_L3_V6INV6_L4_UDP_PSP_TRAN] = MPNIC_UDP6_HASH_OPT,
	[MPNIC_PKT_IDX_L3_V6INV6_L4_UDP_PSP_TUNL] = MPNIC_UDP6_HASH_OPT,
	[MPNIC_PKT_IDX_L3_V4INV6_L4_OTH] = MPNIC_IPV4_HASH_OPT,
	[MPNIC_PKT_IDX_L3_V4INV6_L4_OTH_PSP_TRAN] = MPNIC_IPV4_HASH_OPT,
	[MPNIC_PKT_IDX_L3_V4INV6_L4_OTH_PSP_TUNL] = MPNIC_IPV4_HASH_OPT,
	[MPNIC_PKT_IDX_L3_V4INV6_L4_TCP] = MPNIC_TCP4_HASH_OPT,
	[MPNIC_PKT_IDX_L3_V4INV6_L4_TCP_PSP_TRAN] = MPNIC_TCP4_HASH_OPT,
	[MPNIC_PKT_IDX_L3_V4INV6_L4_TCP_PSP_TUNL] = MPNIC_TCP4_HASH_OPT,
	[MPNIC_PKT_IDX_L3_V4INV6_L4_UDP] = MPNIC_UDP4_HASH_OPT,
	[MPNIC_PKT_IDX_L3_V4INV6_L4_UDP_PSP_TRAN] = MPNIC_UDP4_HASH_OPT,
	[MPNIC_PKT_IDX_L3_V4INV6_L4_UDP_PSP_TUNL] = MPNIC_UDP4_HASH_OPT,
	[MPNIC_PKT_IDX_DEFAULT] = MPNIC_ETHER_HASH_OPT,
};

static const u16 mpnic_l4_pkt_types[MPNIC_NUM_HASH_OPT] = {
	[MPNIC_TCP4_HASH_OPT] = BIT(MPNIC_RCD_META_PKT_TYPE_IPV4_TCP) |
				BIT(MPNIC_RCD_META_PKT_TYPE_V6V4_TCP),
	[MPNIC_TCP6_HASH_OPT] = BIT(MPNIC_RCD_META_PKT_TYPE_IPV6_TCP) |
				BIT(MPNIC_RCD_META_PKT_TYPE_V6V6_TCP),
	[MPNIC_UDP4_HASH_OPT] = BIT(MPNIC_RCD_META_PKT_TYPE_IPV4_UDP) |
				BIT(MPNIC_RCD_META_PKT_TYPE_V6V4_UDP),
	[MPNIC_UDP6_HASH_OPT] = BIT(MPNIC_RCD_META_PKT_TYPE_IPV6_UDP) |
				BIT(MPNIC_RCD_META_PKT_TYPE_V6V6_UDP),
};

void mpnic_rss_write(struct mpnic_net *mpn)
{
	u32 l4_fields = RXH_IP_SRC | RXH_IP_DST | RXH_L4_B_0_1 | RXH_L4_B_2_3;
	u32 size = mpnic_rss_indir_size(mpn->num_rx_queues);
	struct mpnic_dev *mpd = mpn->mpd;
	u32 l4_mask = 0;
	u64 key;

	/* RSS parameters for each packet are set by the device's Rx action
	 * metadata pipeline. To implement RSS, we set these actions for every
	 * packet: the hash key id, the indirection table offset and size, and
	 * the enabled hash fields. The key id and table offset/size are
	 * selected by the default action set. The set of hash fields is
	 * selected by the ACT_STG_PKT lookup table.
	 */
	for (int i = 0; i < MPNIC_NUM_HASH_OPT; i++) {
		u32 flow_hash = mpn->rss_flow_hash[i];

		mpnic_wr64(mpd, MPNIC_RSS_HASH_ENABLES(i),
			   mpnic_flow_hash_to_rss_en(flow_hash));
		if ((flow_hash & l4_fields) == l4_fields)
			l4_mask |= mpnic_l4_pkt_types[i];
	}
	WRITE_ONCE(mpn->rss_l4_hash_mask, l4_mask);

	for (int i = 0; i < ARRAY_SIZE(mpnic_pkt_hash_opt); i++) {
		mpnic_wr64(mpd, MPNIC_ACT_STG_PKT(i, 0),
			   FIELD_PREP(MPNIC_ACT_RSS_HASH_ENABLES_ID,
				      mpnic_pkt_hash_opt[i]));
		mpnic_wr64(mpd, MPNIC_ACT_STG_PKT(i, 1), 0);
	}
	mpnic_wr64(mpd, MPNIC_ACT_STG_EN_PKT, MPNIC_ACT_STG_EN_RSS_FIELD_SEL);

	/* Use key id 0 and indir offset 0 for the default RSS context. */
	mpnic_wr64(mpd, MPNIC_ACT_DEFAULT(0),
		   FIELD_PREP(MPNIC_ACT_RSS_TBL_OFFSET, 0) |
		   FIELD_PREP(MPNIC_ACT_RSS_HASH_KEY_ID, 0) |
		   FIELD_PREP(MPNIC_ACT_RSS_MASK_LEN, ilog2(size)));
	mpnic_wr64(mpd, MPNIC_ACT_DEFAULT(1), 0);

	for (int i = 0; i < size; i++)
		mpnic_wr64(mpd, MPNIC_RSS_IND(i), mpn->rss_indir[i]);

	for (int i = 0; i < MPNIC_RSS_KEY_QWORDS; i++) {
		key = get_unaligned_le64(&mpn->rss_key[i * 8]);
		if (i == MPNIC_RSS_KEY_QWORDS - 1)
			key &= MPNIC_RSS_KEY_LAST_MASK;
		mpnic_wr64(mpd, MPNIC_RSS_KEYS(0, i), key);
	}
}
