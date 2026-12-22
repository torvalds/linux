// SPDX-License-Identifier: GPL-2.0
/* Copyright (c) Meta Platforms, Inc. and affiliates. */

#include <linux/ethtool.h>
#include <linux/netdevice.h>

#include "mpnic.h"
#include "mpnic_netdev.h"

static u32 mpnic_get_rx_ring_count(struct net_device *netdev)
{
	struct mpnic_net *mpn = netdev_priv(netdev);

	return mpn->num_rx_queues;
}

static u32 mpnic_get_rxfh_key_size(struct net_device *netdev)
{
	return MPNIC_RSS_KEY_BYTES;
}

static u32 mpnic_get_rxfh_indir_size(struct net_device *netdev)
{
	struct mpnic_net *mpn = netdev_priv(netdev);

	return mpnic_rss_indir_size(mpn->num_rx_queues);
}

static int mpnic_get_rxfh(struct net_device *netdev,
			  struct ethtool_rxfh_param *rxfh)
{
	struct mpnic_net *mpn = netdev_priv(netdev);
	u32 size = mpnic_rss_indir_size(mpn->num_rx_queues);

	rxfh->hfunc = ETH_RSS_HASH_TOP;

	if (rxfh->key)
		memcpy(rxfh->key, mpn->rss_key, sizeof(mpn->rss_key));
	if (rxfh->indir) {
		for (int i = 0; i < size; i++)
			rxfh->indir[i] = mpn->rss_indir[i];
	}

	return 0;
}

static int mpnic_set_rxfh(struct net_device *netdev,
			  struct ethtool_rxfh_param *rxfh,
			  struct netlink_ext_ack *extack)
{
	struct mpnic_net *mpn = netdev_priv(netdev);

	if (rxfh->hfunc != ETH_RSS_HASH_NO_CHANGE &&
	    rxfh->hfunc != ETH_RSS_HASH_TOP) {
		NL_SET_ERR_MSG_MOD(extack, "Only Toeplitz hash is supported");
		return -EOPNOTSUPP;
	}

	if (rxfh->key)
		memcpy(mpn->rss_key, rxfh->key, sizeof(mpn->rss_key));
	if (rxfh->indir) {
		for (int i = 0; i < rxfh->indir_size; i++)
			mpn->rss_indir[i] = rxfh->indir[i];
	}

	if (netif_running(netdev))
		mpnic_rss_write(mpn);

	return 0;
}

static int mpnic_rss_hash_opt(u32 flow_type)
{
	switch (flow_type) {
	case TCP_V4_FLOW:
		return MPNIC_TCP4_HASH_OPT;
	case TCP_V6_FLOW:
		return MPNIC_TCP6_HASH_OPT;
	case UDP_V4_FLOW:
		return MPNIC_UDP4_HASH_OPT;
	case UDP_V6_FLOW:
		return MPNIC_UDP6_HASH_OPT;
	case AH_V4_FLOW:
	case ESP_V4_FLOW:
	case AH_ESP_V4_FLOW:
	case SCTP_V4_FLOW:
	case IPV4_FLOW:
		return MPNIC_IPV4_HASH_OPT;
	case AH_V6_FLOW:
	case ESP_V6_FLOW:
	case AH_ESP_V6_FLOW:
	case SCTP_V6_FLOW:
	case IPV6_FLOW:
		return MPNIC_IPV6_HASH_OPT;
	case ETHER_FLOW:
		return MPNIC_ETHER_HASH_OPT;
	}

	return -1;
}

static u32 mpnic_rss_hash_opt_fields(int opt)
{
	u32 fields = RXH_L2DA;

	if (opt == MPNIC_ETHER_HASH_OPT)
		return fields;

	fields |= RXH_IP_SRC | RXH_IP_DST | RXH_IP6_FL;
	if (opt >= MPNIC_TCP4_HASH_OPT)
		fields |= RXH_L4_B_0_1 | RXH_L4_B_2_3;

	return fields;
}

static int mpnic_get_rxfh_fields(struct net_device *netdev,
				 struct ethtool_rxfh_fields *cmd)
{
	struct mpnic_net *mpn = netdev_priv(netdev);
	int opt = mpnic_rss_hash_opt(cmd->flow_type);

	if (opt < 0)
		return -EOPNOTSUPP;

	cmd->data = mpn->rss_flow_hash[opt];

	return 0;
}

static int mpnic_set_rxfh_fields(struct net_device *netdev,
				 const struct ethtool_rxfh_fields *cmd,
				 struct netlink_ext_ack *extack)
{
	struct mpnic_net *mpn = netdev_priv(netdev);
	int opt = mpnic_rss_hash_opt(cmd->flow_type);

	if (opt < 0) {
		NL_SET_ERR_MSG_MOD(extack, "Unsupported flow type");
		return -EOPNOTSUPP;
	}
	if (!cmd->data || cmd->data & ~mpnic_rss_hash_opt_fields(opt)) {
		NL_SET_ERR_MSG_MOD(extack, "Unsupported hash fields for flow type");
		return -EINVAL;
	}

	mpn->rss_flow_hash[opt] = cmd->data;

	if (netif_running(netdev))
		mpnic_rss_write(mpn);

	return 0;
}

static const struct ethtool_ops mpnic_ethtool_ops = {
	.get_rx_ring_count	= mpnic_get_rx_ring_count,
	.get_rxfh_key_size	= mpnic_get_rxfh_key_size,
	.get_rxfh_indir_size	= mpnic_get_rxfh_indir_size,
	.get_rxfh		= mpnic_get_rxfh,
	.set_rxfh		= mpnic_set_rxfh,
	.get_rxfh_fields	= mpnic_get_rxfh_fields,
	.set_rxfh_fields	= mpnic_set_rxfh_fields,
};

void mpnic_set_ethtool_ops(struct net_device *dev)
{
	dev->ethtool_ops = &mpnic_ethtool_ops;
}
