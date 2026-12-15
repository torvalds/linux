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

static const struct ethtool_ops mpnic_ethtool_ops = {
	.get_rx_ring_count	= mpnic_get_rx_ring_count,
	.get_rxfh_key_size	= mpnic_get_rxfh_key_size,
	.get_rxfh_indir_size	= mpnic_get_rxfh_indir_size,
	.get_rxfh		= mpnic_get_rxfh,
	.set_rxfh		= mpnic_set_rxfh,
};

void mpnic_set_ethtool_ops(struct net_device *dev)
{
	dev->ethtool_ops = &mpnic_ethtool_ops;
}
