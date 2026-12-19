// SPDX-License-Identifier: GPL-2.0

#include <kunit/test.h>

#include "utils.h"

static netdev_tx_t mctp_test_dup_start_xmit(struct sk_buff *skb,
					    struct net_device *ndev)
{
	kfree_skb(skb);
	return NETDEV_TX_OK;
}

static const struct net_device_ops mctp_test_dup_netdev_ops = {
	.ndo_start_xmit = mctp_test_dup_start_xmit,
};

static void mctp_test_dup_setup(struct net_device *ndev)
{
	ndev->type = ARPHRD_MCTP;
	ndev->mtu = MCTP_DEV_TEST_MTU;
	ndev->netdev_ops = &mctp_test_dup_netdev_ops;
}

/* Registering a duplicate name fails in register_netdevice() before the
 * NETDEV_REGISTER notifiers run, so mctp_register_netdevice() has to undo
 * mctp_add_dev() itself.
 */
static void mctp_test_register_dup_name(struct kunit *test)
{
	struct net_device *dup;
	int init_refs, rc;

	dup = alloc_netdev(0, "mctpdup", NET_NAME_PREDICTABLE,
			   mctp_test_dup_setup);
	KUNIT_ASSERT_NOT_NULL(test, dup);
	init_refs = netdev_refcnt_read(dup);

	/* RTNL stops a rename, and loopback cannot leave init_net */
	rtnl_lock();
	netdev_copy_name(init_net.loopback_dev, dup->name);
	rc = mctp_register_netdevice(dup, NULL, MCTP_PHYS_BINDING_SMBUS);
	KUNIT_EXPECT_EQ(test, rc, -EEXIST);
	if (rc) {
		KUNIT_EXPECT_NULL(test, rcu_access_pointer(dup->mctp_ptr));
		KUNIT_EXPECT_EQ(test, netdev_refcnt_read(dup), init_refs);
	} else {
		unregister_netdevice(dup);
	}
	rtnl_unlock();

	free_netdev(dup);
}

static struct kunit_case mctp_test_cases[] = {
	KUNIT_CASE(mctp_test_register_dup_name),
	{}
};

static struct kunit_suite mctp_test_suite = {
	.name = "mctp-device",
	.test_cases = mctp_test_cases,
};

kunit_test_suite(mctp_test_suite);
