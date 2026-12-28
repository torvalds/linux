// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests
 *
 * Copyright (C) 2020, Intel Corporation
 * Author: Mika Westerberg <mika.westerberg@linux.intel.com>
 */

#include <kunit/test.h>
#include <linux/idr.h>

#include "tb.h"
#include "tunnel.h"

static int __ida_init(struct kunit_resource *res, void *context)
{
	struct ida *ida = context;

	ida_init(ida);
	res->data = ida;
	return 0;
}

static void __ida_destroy(struct kunit_resource *res)
{
	struct ida *ida = res->data;

	ida_destroy(ida);
}

static void kunit_ida_init(struct kunit *test, struct ida *ida)
{
	kunit_alloc_resource(test, __ida_init, __ida_destroy, GFP_KERNEL, ida);
}

static void tb_test_switch_release(struct device *dev)
{
	/* The memory is owned by KUnit, nothing to do here */
}

static void tb_test_switch_put(void *data)
{
	struct tb_switch *sw = data;

	put_device(&sw->dev);
}

static struct tb_switch *alloc_switch(struct kunit *test, u64 route,
				      u8 upstream_port, u8 max_port_number)
{
	struct tb_switch *sw;
	size_t size;
	int i;

	sw = kunit_kzalloc(test, sizeof(*sw), GFP_KERNEL);
	if (!sw)
		return NULL;

	/*
	 * HopID allocations take a reference to their routers and those devices
	 * have to be initialized for that to work.
	 */
	sw->dev.release = tb_test_switch_release;
	device_initialize(&sw->dev);
	if (kunit_add_action_or_reset(test, tb_test_switch_put, sw))
		return NULL;

	sw->config.upstream_port_number = upstream_port;
	sw->config.depth = tb_route_length(route);
	sw->config.route_hi = upper_32_bits(route);
	sw->config.route_lo = lower_32_bits(route);
	sw->config.max_port_number = max_port_number;
	sw->config.enabled = true;

	size = (sw->config.max_port_number + 1) * sizeof(*sw->ports);
	sw->ports = kunit_kzalloc(test, size, GFP_KERNEL);
	if (!sw->ports)
		return NULL;

	for (i = 0; i <= sw->config.max_port_number; i++) {
		sw->ports[i].sw = sw;
		sw->ports[i].port = i;
		sw->ports[i].config.port_number = i;
		if (i) {
			kunit_ida_init(test, &sw->ports[i].in_hopids);
			kunit_ida_init(test, &sw->ports[i].out_hopids);
		}
	}

	return sw;
}

/*
 * Allocates a domain for the host router. The routers of the domain need
 * to be able to reach the host router as some of the parameters, such as
 * the buffer allocation, are read from it.
 */
static int alloc_domain(struct kunit *test, struct tb_switch *host)
{
	struct tb *tb;

	tb = kunit_kzalloc(test, sizeof(*tb), GFP_KERNEL);
	if (!tb)
		return -ENOMEM;

	tb->root_switch = host;
	host->tb = tb;
	return 0;
}

static struct tb_switch *alloc_host(struct kunit *test)
{
	struct tb_switch *sw;

	sw = alloc_switch(test, 0, 7, 13);
	if (!sw)
		return NULL;

	if (alloc_domain(test, sw))
		return NULL;

	sw->config.vendor_id = 0x8086;
	sw->config.device_id = 0x9a1b;

	sw->ports[0].config.type = TB_TYPE_PORT;
	sw->ports[0].config.max_in_hop_id = 7;
	sw->ports[0].config.max_out_hop_id = 7;

	sw->ports[1].config.type = TB_TYPE_PORT;
	sw->ports[1].config.max_in_hop_id = 19;
	sw->ports[1].config.max_out_hop_id = 19;
	sw->ports[1].total_credits = 60;
	sw->ports[1].ctl_credits = 2;
	sw->ports[1].dual_link_port = &sw->ports[2];

	sw->ports[2].config.type = TB_TYPE_PORT;
	sw->ports[2].config.max_in_hop_id = 19;
	sw->ports[2].config.max_out_hop_id = 19;
	sw->ports[2].total_credits = 60;
	sw->ports[2].ctl_credits = 2;
	sw->ports[2].dual_link_port = &sw->ports[1];
	sw->ports[2].link_nr = 1;

	sw->ports[3].config.type = TB_TYPE_PORT;
	sw->ports[3].config.max_in_hop_id = 19;
	sw->ports[3].config.max_out_hop_id = 19;
	sw->ports[3].total_credits = 60;
	sw->ports[3].ctl_credits = 2;
	sw->ports[3].dual_link_port = &sw->ports[4];

	sw->ports[4].config.type = TB_TYPE_PORT;
	sw->ports[4].config.max_in_hop_id = 19;
	sw->ports[4].config.max_out_hop_id = 19;
	sw->ports[4].total_credits = 60;
	sw->ports[4].ctl_credits = 2;
	sw->ports[4].dual_link_port = &sw->ports[3];
	sw->ports[4].link_nr = 1;

	sw->ports[5].config.type = TB_TYPE_DP_HDMI_IN;
	sw->ports[5].config.max_in_hop_id = 9;
	sw->ports[5].config.max_out_hop_id = 9;
	sw->ports[5].cap_adap = -1;

	sw->ports[6].config.type = TB_TYPE_DP_HDMI_IN;
	sw->ports[6].config.max_in_hop_id = 9;
	sw->ports[6].config.max_out_hop_id = 9;
	sw->ports[6].cap_adap = -1;

	sw->ports[7].config.type = TB_TYPE_NHI;
	sw->ports[7].config.max_in_hop_id = 11;
	sw->ports[7].config.max_out_hop_id = 11;
	sw->ports[7].config.nfc_credits = 0x41800000;

	sw->ports[8].config.type = TB_TYPE_PCIE_DOWN;
	sw->ports[8].config.max_in_hop_id = 8;
	sw->ports[8].config.max_out_hop_id = 8;

	sw->ports[9].config.type = TB_TYPE_PCIE_DOWN;
	sw->ports[9].config.max_in_hop_id = 8;
	sw->ports[9].config.max_out_hop_id = 8;

	sw->ports[10].disabled = true;
	sw->ports[11].disabled = true;

	sw->ports[12].config.type = TB_TYPE_USB3_DOWN;
	sw->ports[12].config.max_in_hop_id = 8;
	sw->ports[12].config.max_out_hop_id = 8;

	sw->ports[13].config.type = TB_TYPE_USB3_DOWN;
	sw->ports[13].config.max_in_hop_id = 8;
	sw->ports[13].config.max_out_hop_id = 8;

	return sw;
}

static struct tb_switch *alloc_host_usb4(struct kunit *test)
{
	struct tb_switch *sw;

	sw = alloc_host(test);
	if (!sw)
		return NULL;

	sw->config.thunderbolt_version = 0x20;

	sw->generation = 4;
	sw->credit_allocation = true;
	sw->max_usb3_credits = 32;
	sw->min_dp_aux_credits = 1;
	sw->min_dp_main_credits = 0;
	sw->max_pcie_credits = 64;
	sw->max_dma_credits = 14;

	return sw;
}

static struct tb_switch *alloc_host_br(struct kunit *test)
{
	struct tb_switch *sw;

	sw = alloc_host_usb4(test);
	if (!sw)
		return NULL;

	sw->config.thunderbolt_version = 0x40;

	sw->ports[10].config.type = TB_TYPE_DP_HDMI_IN;
	sw->ports[10].config.max_in_hop_id = 9;
	sw->ports[10].config.max_out_hop_id = 9;
	sw->ports[10].cap_adap = -1;
	sw->ports[10].disabled = false;

	return sw;
}

static struct tb_switch *alloc_dev_default(struct kunit *test,
					   struct tb_switch *parent,
					   u64 route, bool bonded)
{
	struct tb_port *port, *upstream_port;
	struct tb_switch *sw;

	sw = alloc_switch(test, route, 1, 19);
	if (!sw)
		return NULL;

	sw->config.vendor_id = 0x8086;
	sw->config.device_id = 0x15ef;

	sw->ports[0].config.type = TB_TYPE_PORT;
	sw->ports[0].config.max_in_hop_id = 8;
	sw->ports[0].config.max_out_hop_id = 8;

	sw->ports[1].config.type = TB_TYPE_PORT;
	sw->ports[1].config.max_in_hop_id = 19;
	sw->ports[1].config.max_out_hop_id = 19;
	sw->ports[1].total_credits = 60;
	sw->ports[1].ctl_credits = 2;
	sw->ports[1].dual_link_port = &sw->ports[2];

	sw->ports[2].config.type = TB_TYPE_PORT;
	sw->ports[2].config.max_in_hop_id = 19;
	sw->ports[2].config.max_out_hop_id = 19;
	sw->ports[2].total_credits = 60;
	sw->ports[2].ctl_credits = 2;
	sw->ports[2].dual_link_port = &sw->ports[1];
	sw->ports[2].link_nr = 1;

	sw->ports[3].config.type = TB_TYPE_PORT;
	sw->ports[3].config.max_in_hop_id = 19;
	sw->ports[3].config.max_out_hop_id = 19;
	sw->ports[3].total_credits = 60;
	sw->ports[3].ctl_credits = 2;
	sw->ports[3].dual_link_port = &sw->ports[4];

	sw->ports[4].config.type = TB_TYPE_PORT;
	sw->ports[4].config.max_in_hop_id = 19;
	sw->ports[4].config.max_out_hop_id = 19;
	sw->ports[4].total_credits = 60;
	sw->ports[4].ctl_credits = 2;
	sw->ports[4].dual_link_port = &sw->ports[3];
	sw->ports[4].link_nr = 1;

	sw->ports[5].config.type = TB_TYPE_PORT;
	sw->ports[5].config.max_in_hop_id = 19;
	sw->ports[5].config.max_out_hop_id = 19;
	sw->ports[5].total_credits = 60;
	sw->ports[5].ctl_credits = 2;
	sw->ports[5].dual_link_port = &sw->ports[6];

	sw->ports[6].config.type = TB_TYPE_PORT;
	sw->ports[6].config.max_in_hop_id = 19;
	sw->ports[6].config.max_out_hop_id = 19;
	sw->ports[6].total_credits = 60;
	sw->ports[6].ctl_credits = 2;
	sw->ports[6].dual_link_port = &sw->ports[5];
	sw->ports[6].link_nr = 1;

	sw->ports[7].config.type = TB_TYPE_PORT;
	sw->ports[7].config.max_in_hop_id = 19;
	sw->ports[7].config.max_out_hop_id = 19;
	sw->ports[7].total_credits = 60;
	sw->ports[7].ctl_credits = 2;
	sw->ports[7].dual_link_port = &sw->ports[8];

	sw->ports[8].config.type = TB_TYPE_PORT;
	sw->ports[8].config.max_in_hop_id = 19;
	sw->ports[8].config.max_out_hop_id = 19;
	sw->ports[8].total_credits = 60;
	sw->ports[8].ctl_credits = 2;
	sw->ports[8].dual_link_port = &sw->ports[7];
	sw->ports[8].link_nr = 1;

	sw->ports[9].config.type = TB_TYPE_PCIE_UP;
	sw->ports[9].config.max_in_hop_id = 8;
	sw->ports[9].config.max_out_hop_id = 8;

	sw->ports[10].config.type = TB_TYPE_PCIE_DOWN;
	sw->ports[10].config.max_in_hop_id = 8;
	sw->ports[10].config.max_out_hop_id = 8;

	sw->ports[11].config.type = TB_TYPE_PCIE_DOWN;
	sw->ports[11].config.max_in_hop_id = 8;
	sw->ports[11].config.max_out_hop_id = 8;

	sw->ports[12].config.type = TB_TYPE_PCIE_DOWN;
	sw->ports[12].config.max_in_hop_id = 8;
	sw->ports[12].config.max_out_hop_id = 8;

	sw->ports[13].config.type = TB_TYPE_DP_HDMI_OUT;
	sw->ports[13].config.max_in_hop_id = 9;
	sw->ports[13].config.max_out_hop_id = 9;
	sw->ports[13].cap_adap = -1;

	sw->ports[14].config.type = TB_TYPE_DP_HDMI_OUT;
	sw->ports[14].config.max_in_hop_id = 9;
	sw->ports[14].config.max_out_hop_id = 9;
	sw->ports[14].cap_adap = -1;

	sw->ports[15].disabled = true;

	sw->ports[16].config.type = TB_TYPE_USB3_UP;
	sw->ports[16].config.max_in_hop_id = 8;
	sw->ports[16].config.max_out_hop_id = 8;

	sw->ports[17].config.type = TB_TYPE_USB3_DOWN;
	sw->ports[17].config.max_in_hop_id = 8;
	sw->ports[17].config.max_out_hop_id = 8;

	sw->ports[18].config.type = TB_TYPE_USB3_DOWN;
	sw->ports[18].config.max_in_hop_id = 8;
	sw->ports[18].config.max_out_hop_id = 8;

	sw->ports[19].config.type = TB_TYPE_USB3_DOWN;
	sw->ports[19].config.max_in_hop_id = 8;
	sw->ports[19].config.max_out_hop_id = 8;

	if (!parent)
		return sw;

	sw->tb = parent->tb;

	/* Link them */
	upstream_port = tb_upstream_port(sw);
	port = tb_port_at(route, parent);
	port->remote = upstream_port;
	upstream_port->remote = port;
	if (port->dual_link_port && upstream_port->dual_link_port) {
		port->dual_link_port->remote = upstream_port->dual_link_port;
		upstream_port->dual_link_port->remote = port->dual_link_port;

		if (bonded) {
			/* Bonding is used */
			port->bonded = true;
			port->total_credits *= 2;
			port->dual_link_port->bonded = true;
			port->dual_link_port->total_credits = 0;
			upstream_port->bonded = true;
			upstream_port->total_credits *= 2;
			upstream_port->dual_link_port->bonded = true;
			upstream_port->dual_link_port->total_credits = 0;
		}
	}

	return sw;
}

static struct tb_switch *alloc_dev_with_dpin(struct kunit *test,
					     struct tb_switch *parent,
					     u64 route, bool bonded)
{
	struct tb_switch *sw;

	sw = alloc_dev_default(test, parent, route, bonded);
	if (!sw)
		return NULL;

	sw->ports[13].config.type = TB_TYPE_DP_HDMI_IN;
	sw->ports[13].config.max_in_hop_id = 9;
	sw->ports[13].config.max_out_hop_id = 9;

	sw->ports[14].config.type = TB_TYPE_DP_HDMI_IN;
	sw->ports[14].config.max_in_hop_id = 9;
	sw->ports[14].config.max_out_hop_id = 9;

	return sw;
}

static struct tb_switch *alloc_dev_without_dp(struct kunit *test,
					      struct tb_switch *parent,
					      u64 route, bool bonded)
{
	struct tb_switch *sw;
	int i;

	sw = alloc_dev_default(test, parent, route, bonded);
	if (!sw)
		return NULL;
	/*
	 * Device with:
	 * 2x USB4 Adapters (adapters 1,2 and 3,4),
	 * 1x PCIe Upstream (adapter 9),
	 * 1x PCIe Downstream (adapter 10),
	 * 1x USB3 Upstream (adapter 16),
	 * 1x USB3 Downstream (adapter 17)
	 */
	for (i = 5; i <= 8; i++)
		sw->ports[i].disabled = true;

	for (i = 11; i <= 14; i++)
		sw->ports[i].disabled = true;

	sw->ports[13].cap_adap = 0;
	sw->ports[14].cap_adap = 0;

	for (i = 18; i <= 19; i++)
		sw->ports[i].disabled = true;

	sw->config.thunderbolt_version = 0x40;

	sw->generation = 4;
	sw->credit_allocation = true;
	sw->max_usb3_credits = 109;
	sw->min_dp_aux_credits = 0;
	sw->min_dp_main_credits = 0;
	sw->max_pcie_credits = 30;

	return sw;
}

static struct tb_switch *alloc_dev_usb4(struct kunit *test,
					struct tb_switch *parent,
					u64 route, bool bonded)
{
	struct tb_switch *sw;

	sw = alloc_dev_default(test, parent, route, bonded);
	if (!sw)
		return NULL;

	sw->config.thunderbolt_version = 0x20;

	sw->generation = 4;
	sw->credit_allocation = true;
	sw->max_usb3_credits = 14;
	sw->min_dp_aux_credits = 1;
	sw->min_dp_main_credits = 18;
	sw->max_pcie_credits = 32;

	return sw;
}

static void tb_test_path_basic(struct kunit *test)
{
	struct tb_port *src_port, *dst_port, *p;
	struct tb_switch *host;

	host = alloc_host(test);

	src_port = &host->ports[5];
	dst_port = src_port;

	p = tb_next_port_on_path(src_port, dst_port, NULL);
	KUNIT_EXPECT_PTR_EQ(test, p, dst_port);

	p = tb_next_port_on_path(src_port, dst_port, p);
	KUNIT_EXPECT_TRUE(test, !p);
}

static void tb_test_path_not_connected_walk(struct kunit *test)
{
	struct tb_port *src_port, *dst_port, *p;
	struct tb_switch *host, *dev;

	host = alloc_host(test);
	/* No connection between host and dev */
	dev = alloc_dev_default(test, NULL, 3, true);

	src_port = &host->ports[12];
	dst_port = &dev->ports[16];

	p = tb_next_port_on_path(src_port, dst_port, NULL);
	KUNIT_EXPECT_PTR_EQ(test, p, src_port);

	p = tb_next_port_on_path(src_port, dst_port, p);
	KUNIT_EXPECT_PTR_EQ(test, p, &host->ports[3]);

	p = tb_next_port_on_path(src_port, dst_port, p);
	KUNIT_EXPECT_TRUE(test, !p);

	/* Other direction */

	p = tb_next_port_on_path(dst_port, src_port, NULL);
	KUNIT_EXPECT_PTR_EQ(test, p, dst_port);

	p = tb_next_port_on_path(dst_port, src_port, p);
	KUNIT_EXPECT_PTR_EQ(test, p, &dev->ports[1]);

	p = tb_next_port_on_path(dst_port, src_port, p);
	KUNIT_EXPECT_TRUE(test, !p);
}

struct port_expectation {
	u64 route;
	u8 port;
	enum tb_port_type type;
};

static void tb_test_path_single_hop_walk(struct kunit *test)
{
	/*
	 * Walks from Host PCIe downstream port to Device #1 PCIe
	 * upstream port.
	 *
	 *   [Host]
	 *   1 |
	 *   1 |
	 *  [Device]
	 */
	static const struct port_expectation test_data[] = {
		{ .route = 0x0, .port = 8, .type = TB_TYPE_PCIE_DOWN },
		{ .route = 0x0, .port = 1, .type = TB_TYPE_PORT },
		{ .route = 0x1, .port = 1, .type = TB_TYPE_PORT },
		{ .route = 0x1, .port = 9, .type = TB_TYPE_PCIE_UP },
	};
	struct tb_port *src_port, *dst_port, *p;
	struct tb_switch *host, *dev;
	int i;

	host = alloc_host(test);
	dev = alloc_dev_default(test, host, 1, true);

	src_port = &host->ports[8];
	dst_port = &dev->ports[9];

	/* Walk both directions */

	i = 0;
	tb_for_each_port_on_path(src_port, dst_port, p) {
		KUNIT_EXPECT_TRUE(test, i < ARRAY_SIZE(test_data));
		KUNIT_EXPECT_EQ(test, tb_route(p->sw), test_data[i].route);
		KUNIT_EXPECT_EQ(test, p->port, test_data[i].port);
		KUNIT_EXPECT_EQ(test, (enum tb_port_type)p->config.type,
				test_data[i].type);
		i++;
	}

	KUNIT_EXPECT_EQ(test, i, ARRAY_SIZE(test_data));

	i = ARRAY_SIZE(test_data) - 1;
	tb_for_each_port_on_path(dst_port, src_port, p) {
		KUNIT_EXPECT_TRUE(test, i < ARRAY_SIZE(test_data));
		KUNIT_EXPECT_EQ(test, tb_route(p->sw), test_data[i].route);
		KUNIT_EXPECT_EQ(test, p->port, test_data[i].port);
		KUNIT_EXPECT_EQ(test, (enum tb_port_type)p->config.type,
				test_data[i].type);
		i--;
	}

	KUNIT_EXPECT_EQ(test, i, -1);
}

static void tb_test_path_daisy_chain_walk(struct kunit *test)
{
	/*
	 * Walks from Host DP IN to Device #2 DP OUT.
	 *
	 *           [Host]
	 *            1 |
	 *            1 |
	 *         [Device #1]
	 *       3 /
	 *      1 /
	 * [Device #2]
	 */
	static const struct port_expectation test_data[] = {
		{ .route = 0x0, .port = 5, .type = TB_TYPE_DP_HDMI_IN },
		{ .route = 0x0, .port = 1, .type = TB_TYPE_PORT },
		{ .route = 0x1, .port = 1, .type = TB_TYPE_PORT },
		{ .route = 0x1, .port = 3, .type = TB_TYPE_PORT },
		{ .route = 0x301, .port = 1, .type = TB_TYPE_PORT },
		{ .route = 0x301, .port = 13, .type = TB_TYPE_DP_HDMI_OUT },
	};
	struct tb_port *src_port, *dst_port, *p;
	struct tb_switch *host, *dev1, *dev2;
	int i;

	host = alloc_host(test);
	dev1 = alloc_dev_default(test, host, 0x1, true);
	dev2 = alloc_dev_default(test, dev1, 0x301, true);

	src_port = &host->ports[5];
	dst_port = &dev2->ports[13];

	/* Walk both directions */

	i = 0;
	tb_for_each_port_on_path(src_port, dst_port, p) {
		KUNIT_EXPECT_TRUE(test, i < ARRAY_SIZE(test_data));
		KUNIT_EXPECT_EQ(test, tb_route(p->sw), test_data[i].route);
		KUNIT_EXPECT_EQ(test, p->port, test_data[i].port);
		KUNIT_EXPECT_EQ(test, (enum tb_port_type)p->config.type,
				test_data[i].type);
		i++;
	}

	KUNIT_EXPECT_EQ(test, i, ARRAY_SIZE(test_data));

	i = ARRAY_SIZE(test_data) - 1;
	tb_for_each_port_on_path(dst_port, src_port, p) {
		KUNIT_EXPECT_TRUE(test, i < ARRAY_SIZE(test_data));
		KUNIT_EXPECT_EQ(test, tb_route(p->sw), test_data[i].route);
		KUNIT_EXPECT_EQ(test, p->port, test_data[i].port);
		KUNIT_EXPECT_EQ(test, (enum tb_port_type)p->config.type,
				test_data[i].type);
		i--;
	}

	KUNIT_EXPECT_EQ(test, i, -1);
}

static void tb_test_path_simple_tree_walk(struct kunit *test)
{
	/*
	 * Walks from Host DP IN to Device #3 DP OUT.
	 *
	 *           [Host]
	 *            1 |
	 *            1 |
	 *         [Device #1]
	 *       3 /   | 5  \ 7
	 *      1 /    |     \ 1
	 * [Device #2] |    [Device #4]
	 *             | 1
	 *         [Device #3]
	 */
	static const struct port_expectation test_data[] = {
		{ .route = 0x0, .port = 5, .type = TB_TYPE_DP_HDMI_IN },
		{ .route = 0x0, .port = 1, .type = TB_TYPE_PORT },
		{ .route = 0x1, .port = 1, .type = TB_TYPE_PORT },
		{ .route = 0x1, .port = 5, .type = TB_TYPE_PORT },
		{ .route = 0x501, .port = 1, .type = TB_TYPE_PORT },
		{ .route = 0x501, .port = 13, .type = TB_TYPE_DP_HDMI_OUT },
	};
	struct tb_port *src_port, *dst_port, *p;
	struct tb_switch *host, *dev1, *dev3;
	int i;

	host = alloc_host(test);
	dev1 = alloc_dev_default(test, host, 0x1, true);
	alloc_dev_default(test, dev1, 0x301, true);
	dev3 = alloc_dev_default(test, dev1, 0x501, true);
	alloc_dev_default(test, dev1, 0x701, true);

	src_port = &host->ports[5];
	dst_port = &dev3->ports[13];

	/* Walk both directions */

	i = 0;
	tb_for_each_port_on_path(src_port, dst_port, p) {
		KUNIT_EXPECT_TRUE(test, i < ARRAY_SIZE(test_data));
		KUNIT_EXPECT_EQ(test, tb_route(p->sw), test_data[i].route);
		KUNIT_EXPECT_EQ(test, p->port, test_data[i].port);
		KUNIT_EXPECT_EQ(test, (enum tb_port_type)p->config.type,
				test_data[i].type);
		i++;
	}

	KUNIT_EXPECT_EQ(test, i, ARRAY_SIZE(test_data));

	i = ARRAY_SIZE(test_data) - 1;
	tb_for_each_port_on_path(dst_port, src_port, p) {
		KUNIT_EXPECT_TRUE(test, i < ARRAY_SIZE(test_data));
		KUNIT_EXPECT_EQ(test, tb_route(p->sw), test_data[i].route);
		KUNIT_EXPECT_EQ(test, p->port, test_data[i].port);
		KUNIT_EXPECT_EQ(test, (enum tb_port_type)p->config.type,
				test_data[i].type);
		i--;
	}

	KUNIT_EXPECT_EQ(test, i, -1);
}

static void tb_test_path_complex_tree_walk(struct kunit *test)
{
	/*
	 * Walks from Device #3 DP IN to Device #9 DP OUT.
	 *
	 *           [Host]
	 *            1 |
	 *            1 |
	 *         [Device #1]
	 *       3 /   | 5  \ 7
	 *      1 /    |     \ 1
	 * [Device #2] |    [Device #5]
	 *    5 |      | 1         \ 7
	 *    1 |  [Device #4]      \ 1
	 * [Device #3]             [Device #6]
	 *                       3 /
	 *                      1 /
	 *                    [Device #7]
	 *                  3 /      | 5
	 *                 1 /       |
	 *               [Device #8] | 1
	 *                       [Device #9]
	 */
	static const struct port_expectation test_data[] = {
		{ .route = 0x50301, .port = 13, .type = TB_TYPE_DP_HDMI_IN },
		{ .route = 0x50301, .port = 1, .type = TB_TYPE_PORT },
		{ .route = 0x301, .port = 5, .type = TB_TYPE_PORT },
		{ .route = 0x301, .port = 1, .type = TB_TYPE_PORT },
		{ .route = 0x1, .port = 3, .type = TB_TYPE_PORT },
		{ .route = 0x1, .port = 7, .type = TB_TYPE_PORT },
		{ .route = 0x701, .port = 1, .type = TB_TYPE_PORT },
		{ .route = 0x701, .port = 7, .type = TB_TYPE_PORT },
		{ .route = 0x70701, .port = 1, .type = TB_TYPE_PORT },
		{ .route = 0x70701, .port = 3, .type = TB_TYPE_PORT },
		{ .route = 0x3070701, .port = 1, .type = TB_TYPE_PORT },
		{ .route = 0x3070701, .port = 5, .type = TB_TYPE_PORT },
		{ .route = 0x503070701, .port = 1, .type = TB_TYPE_PORT },
		{ .route = 0x503070701, .port = 14, .type = TB_TYPE_DP_HDMI_OUT },
	};
	struct tb_switch *host, *dev1, *dev2, *dev3, *dev5, *dev6, *dev7, *dev9;
	struct tb_port *src_port, *dst_port, *p;
	int i;

	host = alloc_host(test);
	dev1 = alloc_dev_default(test, host, 0x1, true);
	dev2 = alloc_dev_default(test, dev1, 0x301, true);
	dev3 = alloc_dev_with_dpin(test, dev2, 0x50301, true);
	alloc_dev_default(test, dev1, 0x501, true);
	dev5 = alloc_dev_default(test, dev1, 0x701, true);
	dev6 = alloc_dev_default(test, dev5, 0x70701, true);
	dev7 = alloc_dev_default(test, dev6, 0x3070701, true);
	alloc_dev_default(test, dev7, 0x303070701, true);
	dev9 = alloc_dev_default(test, dev7, 0x503070701, true);

	src_port = &dev3->ports[13];
	dst_port = &dev9->ports[14];

	/* Walk both directions */

	i = 0;
	tb_for_each_port_on_path(src_port, dst_port, p) {
		KUNIT_EXPECT_TRUE(test, i < ARRAY_SIZE(test_data));
		KUNIT_EXPECT_EQ(test, tb_route(p->sw), test_data[i].route);
		KUNIT_EXPECT_EQ(test, p->port, test_data[i].port);
		KUNIT_EXPECT_EQ(test, (enum tb_port_type)p->config.type,
				test_data[i].type);
		i++;
	}

	KUNIT_EXPECT_EQ(test, i, ARRAY_SIZE(test_data));

	i = ARRAY_SIZE(test_data) - 1;
	tb_for_each_port_on_path(dst_port, src_port, p) {
		KUNIT_EXPECT_TRUE(test, i < ARRAY_SIZE(test_data));
		KUNIT_EXPECT_EQ(test, tb_route(p->sw), test_data[i].route);
		KUNIT_EXPECT_EQ(test, p->port, test_data[i].port);
		KUNIT_EXPECT_EQ(test, (enum tb_port_type)p->config.type,
				test_data[i].type);
		i--;
	}

	KUNIT_EXPECT_EQ(test, i, -1);
}

static void tb_test_path_max_length_walk(struct kunit *test)
{
	struct tb_switch *host, *dev1, *dev2, *dev3, *dev4, *dev5, *dev6;
	struct tb_switch *dev7, *dev8, *dev9, *dev10, *dev11, *dev12;
	struct tb_port *src_port, *dst_port, *p;
	int i;

	/*
	 * Walks from Device #6 DP IN to Device #12 DP OUT.
	 *
	 *          [Host]
	 *         1 /  \ 3
	 *        1 /    \ 1
	 * [Device #1]   [Device #7]
	 *     3 |           | 3
	 *     1 |           | 1
	 * [Device #2]   [Device #8]
	 *     3 |           | 3
	 *     1 |           | 1
	 * [Device #3]   [Device #9]
	 *     3 |           | 3
	 *     1 |           | 1
	 * [Device #4]   [Device #10]
	 *     3 |           | 3
	 *     1 |           | 1
	 * [Device #5]   [Device #11]
	 *     3 |           | 3
	 *     1 |           | 1
	 * [Device #6]   [Device #12]
	 */
	static const struct port_expectation test_data[] = {
		{ .route = 0x30303030301, .port = 13, .type = TB_TYPE_DP_HDMI_IN },
		{ .route = 0x30303030301, .port = 1, .type = TB_TYPE_PORT },
		{ .route = 0x303030301, .port = 3, .type = TB_TYPE_PORT },
		{ .route = 0x303030301, .port = 1, .type = TB_TYPE_PORT },
		{ .route = 0x3030301, .port = 3, .type = TB_TYPE_PORT },
		{ .route = 0x3030301, .port = 1, .type = TB_TYPE_PORT },
		{ .route = 0x30301, .port = 3, .type = TB_TYPE_PORT },
		{ .route = 0x30301, .port = 1, .type = TB_TYPE_PORT },
		{ .route = 0x301, .port = 3, .type = TB_TYPE_PORT },
		{ .route = 0x301, .port = 1, .type = TB_TYPE_PORT },
		{ .route = 0x1, .port = 3, .type = TB_TYPE_PORT },
		{ .route = 0x1, .port = 1, .type = TB_TYPE_PORT },
		{ .route = 0x0, .port = 1, .type = TB_TYPE_PORT },
		{ .route = 0x0, .port = 3, .type = TB_TYPE_PORT },
		{ .route = 0x3, .port = 1, .type = TB_TYPE_PORT },
		{ .route = 0x3, .port = 3, .type = TB_TYPE_PORT },
		{ .route = 0x303, .port = 1, .type = TB_TYPE_PORT },
		{ .route = 0x303, .port = 3, .type = TB_TYPE_PORT },
		{ .route = 0x30303, .port = 1, .type = TB_TYPE_PORT },
		{ .route = 0x30303, .port = 3, .type = TB_TYPE_PORT },
		{ .route = 0x3030303, .port = 1, .type = TB_TYPE_PORT },
		{ .route = 0x3030303, .port = 3, .type = TB_TYPE_PORT },
		{ .route = 0x303030303, .port = 1, .type = TB_TYPE_PORT },
		{ .route = 0x303030303, .port = 3, .type = TB_TYPE_PORT },
		{ .route = 0x30303030303, .port = 1, .type = TB_TYPE_PORT },
		{ .route = 0x30303030303, .port = 13, .type = TB_TYPE_DP_HDMI_OUT },
	};

	host = alloc_host(test);
	dev1 = alloc_dev_default(test, host, 0x1, true);
	dev2 = alloc_dev_default(test, dev1, 0x301, true);
	dev3 = alloc_dev_default(test, dev2, 0x30301, true);
	dev4 = alloc_dev_default(test, dev3, 0x3030301, true);
	dev5 = alloc_dev_default(test, dev4, 0x303030301, true);
	dev6 = alloc_dev_with_dpin(test, dev5, 0x30303030301, true);
	dev7 = alloc_dev_default(test, host, 0x3, true);
	dev8 = alloc_dev_default(test, dev7, 0x303, true);
	dev9 = alloc_dev_default(test, dev8, 0x30303, true);
	dev10 = alloc_dev_default(test, dev9, 0x3030303, true);
	dev11 = alloc_dev_default(test, dev10, 0x303030303, true);
	dev12 = alloc_dev_default(test, dev11, 0x30303030303, true);

	src_port = &dev6->ports[13];
	dst_port = &dev12->ports[13];

	/* Walk both directions */

	i = 0;
	tb_for_each_port_on_path(src_port, dst_port, p) {
		KUNIT_EXPECT_TRUE(test, i < ARRAY_SIZE(test_data));
		KUNIT_EXPECT_EQ(test, tb_route(p->sw), test_data[i].route);
		KUNIT_EXPECT_EQ(test, p->port, test_data[i].port);
		KUNIT_EXPECT_EQ(test, (enum tb_port_type)p->config.type,
				test_data[i].type);
		i++;
	}

	KUNIT_EXPECT_EQ(test, i, ARRAY_SIZE(test_data));

	i = ARRAY_SIZE(test_data) - 1;
	tb_for_each_port_on_path(dst_port, src_port, p) {
		KUNIT_EXPECT_TRUE(test, i < ARRAY_SIZE(test_data));
		KUNIT_EXPECT_EQ(test, tb_route(p->sw), test_data[i].route);
		KUNIT_EXPECT_EQ(test, p->port, test_data[i].port);
		KUNIT_EXPECT_EQ(test, (enum tb_port_type)p->config.type,
				test_data[i].type);
		i--;
	}

	KUNIT_EXPECT_EQ(test, i, -1);
}

static void tb_test_path_not_connected(struct kunit *test)
{
	struct tb_switch *host, *dev1, *dev2;
	struct tb_port *down, *up;
	struct tb_path *path;

	host = alloc_host(test);
	dev1 = alloc_dev_default(test, host, 0x3, false);
	/* Not connected to anything */
	dev2 = alloc_dev_default(test, NULL, 0x303, false);

	down = &dev1->ports[10];
	up = &dev2->ports[9];

	path = tb_path_alloc(NULL, down, 8, up, 8, 0, "PCIe Down");
	KUNIT_ASSERT_NULL(test, path);
	path = tb_path_alloc(NULL, down, 8, up, 8, 1, "PCIe Down");
	KUNIT_ASSERT_NULL(test, path);
}

struct hop_expectation {
	u64 route;
	u8 in_port;
	enum tb_port_type in_type;
	u8 out_port;
	enum tb_port_type out_type;
};

static void tb_test_path_not_bonded_lane0(struct kunit *test)
{
	/*
	 * PCIe path from host to device using lane 0.
	 *
	 *   [Host]
	 *   3 |: 4
	 *   1 |: 2
	 *  [Device]
	 */
	static const struct hop_expectation test_data[] = {
		{
			.route = 0x0,
			.in_port = 9,
			.in_type = TB_TYPE_PCIE_DOWN,
			.out_port = 3,
			.out_type = TB_TYPE_PORT,
		},
		{
			.route = 0x3,
			.in_port = 1,
			.in_type = TB_TYPE_PORT,
			.out_port = 9,
			.out_type = TB_TYPE_PCIE_UP,
		},
	};
	struct tb_switch *host, *dev;
	struct tb_port *down, *up;
	struct tb_path *path;
	int i;

	host = alloc_host(test);
	dev = alloc_dev_default(test, host, 0x3, false);

	down = &host->ports[9];
	up = &dev->ports[9];

	path = tb_path_alloc(NULL, down, 8, up, 8, 0, "PCIe Down");
	KUNIT_ASSERT_NOT_NULL(test, path);
	KUNIT_ASSERT_EQ(test, path->path_length, ARRAY_SIZE(test_data));
	for (i = 0; i < ARRAY_SIZE(test_data); i++) {
		const struct tb_port *in_port, *out_port;

		in_port = path->hops[i].in_port;
		out_port = path->hops[i].out_port;

		KUNIT_EXPECT_EQ(test, tb_route(in_port->sw), test_data[i].route);
		KUNIT_EXPECT_EQ(test, in_port->port, test_data[i].in_port);
		KUNIT_EXPECT_EQ(test, (enum tb_port_type)in_port->config.type,
				test_data[i].in_type);
		KUNIT_EXPECT_EQ(test, tb_route(out_port->sw), test_data[i].route);
		KUNIT_EXPECT_EQ(test, out_port->port, test_data[i].out_port);
		KUNIT_EXPECT_EQ(test, (enum tb_port_type)out_port->config.type,
				test_data[i].out_type);
	}
	tb_path_free(path);
}

static void tb_test_path_not_bonded_lane1(struct kunit *test)
{
	/*
	 * DP Video path from host to device using lane 1. Paths like
	 * these are only used with Thunderbolt 1 devices where lane
	 * bonding is not possible. USB4 specifically does not allow
	 * paths like this (you either use lane 0 where lane 1 is
	 * disabled or both lanes are bonded).
	 *
	 *   [Host]
	 *   1 :| 2
	 *   1 :| 2
	 *  [Device]
	 */
	static const struct hop_expectation test_data[] = {
		{
			.route = 0x0,
			.in_port = 5,
			.in_type = TB_TYPE_DP_HDMI_IN,
			.out_port = 2,
			.out_type = TB_TYPE_PORT,
		},
		{
			.route = 0x1,
			.in_port = 2,
			.in_type = TB_TYPE_PORT,
			.out_port = 13,
			.out_type = TB_TYPE_DP_HDMI_OUT,
		},
	};
	struct tb_switch *host, *dev;
	struct tb_port *in, *out;
	struct tb_path *path;
	int i;

	host = alloc_host(test);
	dev = alloc_dev_default(test, host, 0x1, false);

	in = &host->ports[5];
	out = &dev->ports[13];

	path = tb_path_alloc(NULL, in, 9, out, 9, 1, "Video");
	KUNIT_ASSERT_NOT_NULL(test, path);
	KUNIT_ASSERT_EQ(test, path->path_length, ARRAY_SIZE(test_data));
	for (i = 0; i < ARRAY_SIZE(test_data); i++) {
		const struct tb_port *in_port, *out_port;

		in_port = path->hops[i].in_port;
		out_port = path->hops[i].out_port;

		KUNIT_EXPECT_EQ(test, tb_route(in_port->sw), test_data[i].route);
		KUNIT_EXPECT_EQ(test, in_port->port, test_data[i].in_port);
		KUNIT_EXPECT_EQ(test, (enum tb_port_type)in_port->config.type,
				test_data[i].in_type);
		KUNIT_EXPECT_EQ(test, tb_route(out_port->sw), test_data[i].route);
		KUNIT_EXPECT_EQ(test, out_port->port, test_data[i].out_port);
		KUNIT_EXPECT_EQ(test, (enum tb_port_type)out_port->config.type,
				test_data[i].out_type);
	}
	tb_path_free(path);
}

static void tb_test_path_not_bonded_lane1_chain(struct kunit *test)
{
	/*
	 * DP Video path from host to device 3 using lane 1.
	 *
	 *    [Host]
	 *    1 :| 2
	 *    1 :| 2
	 *  [Device #1]
	 *    7 :| 8
	 *    1 :| 2
	 *  [Device #2]
	 *    5 :| 6
	 *    1 :| 2
	 *  [Device #3]
	 */
	static const struct hop_expectation test_data[] = {
		{
			.route = 0x0,
			.in_port = 5,
			.in_type = TB_TYPE_DP_HDMI_IN,
			.out_port = 2,
			.out_type = TB_TYPE_PORT,
		},
		{
			.route = 0x1,
			.in_port = 2,
			.in_type = TB_TYPE_PORT,
			.out_port = 8,
			.out_type = TB_TYPE_PORT,
		},
		{
			.route = 0x701,
			.in_port = 2,
			.in_type = TB_TYPE_PORT,
			.out_port = 6,
			.out_type = TB_TYPE_PORT,
		},
		{
			.route = 0x50701,
			.in_port = 2,
			.in_type = TB_TYPE_PORT,
			.out_port = 13,
			.out_type = TB_TYPE_DP_HDMI_OUT,
		},
	};
	struct tb_switch *host, *dev1, *dev2, *dev3;
	struct tb_port *in, *out;
	struct tb_path *path;
	int i;

	host = alloc_host(test);
	dev1 = alloc_dev_default(test, host, 0x1, false);
	dev2 = alloc_dev_default(test, dev1, 0x701, false);
	dev3 = alloc_dev_default(test, dev2, 0x50701, false);

	in = &host->ports[5];
	out = &dev3->ports[13];

	path = tb_path_alloc(NULL, in, 9, out, 9, 1, "Video");
	KUNIT_ASSERT_NOT_NULL(test, path);
	KUNIT_ASSERT_EQ(test, path->path_length, ARRAY_SIZE(test_data));
	for (i = 0; i < ARRAY_SIZE(test_data); i++) {
		const struct tb_port *in_port, *out_port;

		in_port = path->hops[i].in_port;
		out_port = path->hops[i].out_port;

		KUNIT_EXPECT_EQ(test, tb_route(in_port->sw), test_data[i].route);
		KUNIT_EXPECT_EQ(test, in_port->port, test_data[i].in_port);
		KUNIT_EXPECT_EQ(test, (enum tb_port_type)in_port->config.type,
				test_data[i].in_type);
		KUNIT_EXPECT_EQ(test, tb_route(out_port->sw), test_data[i].route);
		KUNIT_EXPECT_EQ(test, out_port->port, test_data[i].out_port);
		KUNIT_EXPECT_EQ(test, (enum tb_port_type)out_port->config.type,
				test_data[i].out_type);
	}
	tb_path_free(path);
}

static void tb_test_path_not_bonded_lane1_chain_reverse(struct kunit *test)
{
	/*
	 * DP Video path from device 3 to host using lane 1.
	 *
	 *    [Host]
	 *    1 :| 2
	 *    1 :| 2
	 *  [Device #1]
	 *    7 :| 8
	 *    1 :| 2
	 *  [Device #2]
	 *    5 :| 6
	 *    1 :| 2
	 *  [Device #3]
	 */
	static const struct hop_expectation test_data[] = {
		{
			.route = 0x50701,
			.in_port = 13,
			.in_type = TB_TYPE_DP_HDMI_IN,
			.out_port = 2,
			.out_type = TB_TYPE_PORT,
		},
		{
			.route = 0x701,
			.in_port = 6,
			.in_type = TB_TYPE_PORT,
			.out_port = 2,
			.out_type = TB_TYPE_PORT,
		},
		{
			.route = 0x1,
			.in_port = 8,
			.in_type = TB_TYPE_PORT,
			.out_port = 2,
			.out_type = TB_TYPE_PORT,
		},
		{
			.route = 0x0,
			.in_port = 2,
			.in_type = TB_TYPE_PORT,
			.out_port = 5,
			.out_type = TB_TYPE_DP_HDMI_IN,
		},
	};
	struct tb_switch *host, *dev1, *dev2, *dev3;
	struct tb_port *in, *out;
	struct tb_path *path;
	int i;

	host = alloc_host(test);
	dev1 = alloc_dev_default(test, host, 0x1, false);
	dev2 = alloc_dev_default(test, dev1, 0x701, false);
	dev3 = alloc_dev_with_dpin(test, dev2, 0x50701, false);

	in = &dev3->ports[13];
	out = &host->ports[5];

	path = tb_path_alloc(NULL, in, 9, out, 9, 1, "Video");
	KUNIT_ASSERT_NOT_NULL(test, path);
	KUNIT_ASSERT_EQ(test, path->path_length, ARRAY_SIZE(test_data));
	for (i = 0; i < ARRAY_SIZE(test_data); i++) {
		const struct tb_port *in_port, *out_port;

		in_port = path->hops[i].in_port;
		out_port = path->hops[i].out_port;

		KUNIT_EXPECT_EQ(test, tb_route(in_port->sw), test_data[i].route);
		KUNIT_EXPECT_EQ(test, in_port->port, test_data[i].in_port);
		KUNIT_EXPECT_EQ(test, (enum tb_port_type)in_port->config.type,
				test_data[i].in_type);
		KUNIT_EXPECT_EQ(test, tb_route(out_port->sw), test_data[i].route);
		KUNIT_EXPECT_EQ(test, out_port->port, test_data[i].out_port);
		KUNIT_EXPECT_EQ(test, (enum tb_port_type)out_port->config.type,
				test_data[i].out_type);
	}
	tb_path_free(path);
}

static void tb_test_path_mixed_chain(struct kunit *test)
{
	/*
	 * DP Video path from host to device 4 where first and last link
	 * is bonded.
	 *
	 *    [Host]
	 *    1 |
	 *    1 |
	 *  [Device #1]
	 *    7 :| 8
	 *    1 :| 2
	 *  [Device #2]
	 *    5 :| 6
	 *    1 :| 2
	 *  [Device #3]
	 *    3 |
	 *    1 |
	 *  [Device #4]
	 */
	static const struct hop_expectation test_data[] = {
		{
			.route = 0x0,
			.in_port = 5,
			.in_type = TB_TYPE_DP_HDMI_IN,
			.out_port = 1,
			.out_type = TB_TYPE_PORT,
		},
		{
			.route = 0x1,
			.in_port = 1,
			.in_type = TB_TYPE_PORT,
			.out_port = 8,
			.out_type = TB_TYPE_PORT,
		},
		{
			.route = 0x701,
			.in_port = 2,
			.in_type = TB_TYPE_PORT,
			.out_port = 6,
			.out_type = TB_TYPE_PORT,
		},
		{
			.route = 0x50701,
			.in_port = 2,
			.in_type = TB_TYPE_PORT,
			.out_port = 3,
			.out_type = TB_TYPE_PORT,
		},
		{
			.route = 0x3050701,
			.in_port = 1,
			.in_type = TB_TYPE_PORT,
			.out_port = 13,
			.out_type = TB_TYPE_DP_HDMI_OUT,
		},
	};
	struct tb_switch *host, *dev1, *dev2, *dev3, *dev4;
	struct tb_port *in, *out;
	struct tb_path *path;
	int i;

	host = alloc_host(test);
	dev1 = alloc_dev_default(test, host, 0x1, true);
	dev2 = alloc_dev_default(test, dev1, 0x701, false);
	dev3 = alloc_dev_default(test, dev2, 0x50701, false);
	dev4 = alloc_dev_default(test, dev3, 0x3050701, true);

	in = &host->ports[5];
	out = &dev4->ports[13];

	path = tb_path_alloc(NULL, in, 9, out, 9, 1, "Video");
	KUNIT_ASSERT_NOT_NULL(test, path);
	KUNIT_ASSERT_EQ(test, path->path_length, ARRAY_SIZE(test_data));
	for (i = 0; i < ARRAY_SIZE(test_data); i++) {
		const struct tb_port *in_port, *out_port;

		in_port = path->hops[i].in_port;
		out_port = path->hops[i].out_port;

		KUNIT_EXPECT_EQ(test, tb_route(in_port->sw), test_data[i].route);
		KUNIT_EXPECT_EQ(test, in_port->port, test_data[i].in_port);
		KUNIT_EXPECT_EQ(test, (enum tb_port_type)in_port->config.type,
				test_data[i].in_type);
		KUNIT_EXPECT_EQ(test, tb_route(out_port->sw), test_data[i].route);
		KUNIT_EXPECT_EQ(test, out_port->port, test_data[i].out_port);
		KUNIT_EXPECT_EQ(test, (enum tb_port_type)out_port->config.type,
				test_data[i].out_type);
	}
	tb_path_free(path);
}

static void tb_test_path_mixed_chain_reverse(struct kunit *test)
{
	/*
	 * DP Video path from device 4 to host where first and last link
	 * is bonded.
	 *
	 *    [Host]
	 *    1 |
	 *    1 |
	 *  [Device #1]
	 *    7 :| 8
	 *    1 :| 2
	 *  [Device #2]
	 *    5 :| 6
	 *    1 :| 2
	 *  [Device #3]
	 *    3 |
	 *    1 |
	 *  [Device #4]
	 */
	static const struct hop_expectation test_data[] = {
		{
			.route = 0x3050701,
			.in_port = 13,
			.in_type = TB_TYPE_DP_HDMI_OUT,
			.out_port = 1,
			.out_type = TB_TYPE_PORT,
		},
		{
			.route = 0x50701,
			.in_port = 3,
			.in_type = TB_TYPE_PORT,
			.out_port = 2,
			.out_type = TB_TYPE_PORT,
		},
		{
			.route = 0x701,
			.in_port = 6,
			.in_type = TB_TYPE_PORT,
			.out_port = 2,
			.out_type = TB_TYPE_PORT,
		},
		{
			.route = 0x1,
			.in_port = 8,
			.in_type = TB_TYPE_PORT,
			.out_port = 1,
			.out_type = TB_TYPE_PORT,
		},
		{
			.route = 0x0,
			.in_port = 1,
			.in_type = TB_TYPE_PORT,
			.out_port = 5,
			.out_type = TB_TYPE_DP_HDMI_IN,
		},
	};
	struct tb_switch *host, *dev1, *dev2, *dev3, *dev4;
	struct tb_port *in, *out;
	struct tb_path *path;
	int i;

	host = alloc_host(test);
	dev1 = alloc_dev_default(test, host, 0x1, true);
	dev2 = alloc_dev_default(test, dev1, 0x701, false);
	dev3 = alloc_dev_default(test, dev2, 0x50701, false);
	dev4 = alloc_dev_default(test, dev3, 0x3050701, true);

	in = &dev4->ports[13];
	out = &host->ports[5];

	path = tb_path_alloc(NULL, in, 9, out, 9, 1, "Video");
	KUNIT_ASSERT_NOT_NULL(test, path);
	KUNIT_ASSERT_EQ(test, path->path_length, ARRAY_SIZE(test_data));
	for (i = 0; i < ARRAY_SIZE(test_data); i++) {
		const struct tb_port *in_port, *out_port;

		in_port = path->hops[i].in_port;
		out_port = path->hops[i].out_port;

		KUNIT_EXPECT_EQ(test, tb_route(in_port->sw), test_data[i].route);
		KUNIT_EXPECT_EQ(test, in_port->port, test_data[i].in_port);
		KUNIT_EXPECT_EQ(test, (enum tb_port_type)in_port->config.type,
				test_data[i].in_type);
		KUNIT_EXPECT_EQ(test, tb_route(out_port->sw), test_data[i].route);
		KUNIT_EXPECT_EQ(test, out_port->port, test_data[i].out_port);
		KUNIT_EXPECT_EQ(test, (enum tb_port_type)out_port->config.type,
				test_data[i].out_type);
	}
	tb_path_free(path);
}

static void tb_test_check_path_fc(struct kunit *test,
				  const struct tb_path *path, bool last_efc)
{
	int i;

	for (i = 0; i < path->path_length; i++) {
		bool efc = i < path->path_length - 1 ? true : last_efc;

		KUNIT_EXPECT_TRUE(test, path->hops[i].ingress_fc_enable);
		KUNIT_EXPECT_EQ(test, path->hops[i].egress_fc_enable, efc);
	}
}

static void tb_test_check_path_nfc(struct kunit *test,
				   const struct tb_path *path)
{
	int i;

	for (i = 0; i < path->path_length; i++) {
		KUNIT_EXPECT_FALSE(test, path->hops[i].ingress_fc_enable);
		KUNIT_EXPECT_FALSE(test, path->hops[i].egress_fc_enable);
	}
}

static void tb_test_tunnel_pcie(struct kunit *test)
{
	struct tb_switch *host, *dev1, *dev2;
	struct tb_tunnel *tunnel1, *tunnel2;
	struct tb_port *down, *up;

	/*
	 * Create PCIe tunnel between host and two devices.
	 *
	 *   [Host]
	 *    1 |
	 *    1 |
	 *  [Device #1]
	 *    5 |
	 *    1 |
	 *  [Device #2]
	 */
	host = alloc_host(test);
	dev1 = alloc_dev_default(test, host, 0x1, true);
	dev2 = alloc_dev_default(test, dev1, 0x501, true);

	down = &host->ports[8];
	up = &dev1->ports[9];
	tunnel1 = tb_tunnel_alloc_pci(NULL, up, down);
	KUNIT_ASSERT_NOT_NULL(test, tunnel1);
	KUNIT_EXPECT_EQ(test, tunnel1->type, TB_TUNNEL_PCI);
	KUNIT_EXPECT_PTR_EQ(test, tunnel1->src_port, down);
	KUNIT_EXPECT_PTR_EQ(test, tunnel1->dst_port, up);
	KUNIT_ASSERT_EQ(test, tunnel1->npaths, 2);
	KUNIT_ASSERT_EQ(test, tunnel1->paths[0]->path_length, 2);
	KUNIT_EXPECT_PTR_EQ(test, tunnel1->paths[0]->hops[0].in_port, down);
	KUNIT_EXPECT_PTR_EQ(test, tunnel1->paths[0]->hops[1].out_port, up);
	KUNIT_ASSERT_EQ(test, tunnel1->paths[1]->path_length, 2);
	KUNIT_EXPECT_PTR_EQ(test, tunnel1->paths[1]->hops[0].in_port, up);
	KUNIT_EXPECT_PTR_EQ(test, tunnel1->paths[1]->hops[1].out_port, down);

	down = &dev1->ports[10];
	up = &dev2->ports[9];
	tunnel2 = tb_tunnel_alloc_pci(NULL, up, down);
	KUNIT_ASSERT_NOT_NULL(test, tunnel2);
	KUNIT_EXPECT_EQ(test, tunnel2->type, TB_TUNNEL_PCI);
	KUNIT_EXPECT_PTR_EQ(test, tunnel2->src_port, down);
	KUNIT_EXPECT_PTR_EQ(test, tunnel2->dst_port, up);
	KUNIT_ASSERT_EQ(test, tunnel2->npaths, 2);
	KUNIT_ASSERT_EQ(test, tunnel2->paths[0]->path_length, 2);
	KUNIT_EXPECT_PTR_EQ(test, tunnel2->paths[0]->hops[0].in_port, down);
	KUNIT_EXPECT_PTR_EQ(test, tunnel2->paths[0]->hops[1].out_port, up);
	KUNIT_ASSERT_EQ(test, tunnel2->paths[1]->path_length, 2);
	KUNIT_EXPECT_PTR_EQ(test, tunnel2->paths[1]->hops[0].in_port, up);
	KUNIT_EXPECT_PTR_EQ(test, tunnel2->paths[1]->hops[1].out_port, down);

	tb_tunnel_put(tunnel2);
	tb_tunnel_put(tunnel1);
}

static void tb_test_dp_tunnel_active(struct tb_tunnel *tunnel)
{
}

static void tb_test_tunnel_dp(struct kunit *test)
{
	struct tb_switch *host, *dev;
	struct tb_port *in, *out;
	struct tb_tunnel *tunnel;

	/*
	 * Create DP tunnel between Host and Device
	 *
	 *   [Host]
	 *   1 |
	 *   1 |
	 *  [Device]
	 */
	host = alloc_host(test);
	dev = alloc_dev_default(test, host, 0x3, true);

	in = &host->ports[5];
	out = &dev->ports[13];

	tunnel = tb_tunnel_alloc_dp(NULL, in, out, 1, 0, 0,
				    tb_test_dp_tunnel_active);
	KUNIT_ASSERT_NOT_NULL(test, tunnel);
	KUNIT_EXPECT_EQ(test, tunnel->type, TB_TUNNEL_DP);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->src_port, in);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->dst_port, out);
	KUNIT_ASSERT_EQ(test, tunnel->npaths, 3);
	KUNIT_ASSERT_EQ(test, tunnel->paths[0]->path_length, 2);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[0]->hops[0].in_port, in);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[0]->hops[1].out_port, out);
	KUNIT_ASSERT_EQ(test, tunnel->paths[1]->path_length, 2);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[1]->hops[0].in_port, in);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[1]->hops[1].out_port, out);
	KUNIT_ASSERT_EQ(test, tunnel->paths[2]->path_length, 2);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[2]->hops[0].in_port, out);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[2]->hops[1].out_port, in);
	tb_tunnel_put(tunnel);
}

static void tb_test_tunnel_dp_chain(struct kunit *test)
{
	struct tb_switch *host, *dev1, *dev4;
	struct tb_port *in, *out;
	struct tb_tunnel *tunnel;

	/*
	 * Create DP tunnel from Host DP IN to Device #4 DP OUT.
	 *
	 *           [Host]
	 *            1 |
	 *            1 |
	 *         [Device #1]
	 *       3 /   | 5  \ 7
	 *      1 /    |     \ 1
	 * [Device #2] |    [Device #4]
	 *             | 1
	 *         [Device #3]
	 */
	host = alloc_host(test);
	dev1 = alloc_dev_default(test, host, 0x1, true);
	alloc_dev_default(test, dev1, 0x301, true);
	alloc_dev_default(test, dev1, 0x501, true);
	dev4 = alloc_dev_default(test, dev1, 0x701, true);

	in = &host->ports[5];
	out = &dev4->ports[14];

	tunnel = tb_tunnel_alloc_dp(NULL, in, out, 1, 0, 0,
				    tb_test_dp_tunnel_active);
	KUNIT_ASSERT_NOT_NULL(test, tunnel);
	KUNIT_EXPECT_EQ(test, tunnel->type, TB_TUNNEL_DP);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->src_port, in);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->dst_port, out);
	KUNIT_ASSERT_EQ(test, tunnel->npaths, 3);
	KUNIT_ASSERT_EQ(test, tunnel->paths[0]->path_length, 3);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[0]->hops[0].in_port, in);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[0]->hops[2].out_port, out);
	KUNIT_ASSERT_EQ(test, tunnel->paths[1]->path_length, 3);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[1]->hops[0].in_port, in);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[1]->hops[2].out_port, out);
	KUNIT_ASSERT_EQ(test, tunnel->paths[2]->path_length, 3);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[2]->hops[0].in_port, out);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[2]->hops[2].out_port, in);
	tb_test_check_path_nfc(test, tunnel->paths[0]);
	tb_test_check_path_fc(test, tunnel->paths[1], false);
	tb_test_check_path_fc(test, tunnel->paths[2], false);

	tb_tunnel_put(tunnel);
}

static void tb_test_tunnel_dp_tree(struct kunit *test)
{
	struct tb_switch *host, *dev1, *dev2, *dev3, *dev5;
	struct tb_port *in, *out;
	struct tb_tunnel *tunnel;

	/*
	 * Create DP tunnel from Device #2 DP IN to Device #5 DP OUT.
	 *
	 *          [Host]
	 *           3 |
	 *           1 |
	 *         [Device #1]
	 *       3 /   | 5  \ 7
	 *      1 /    |     \ 1
	 * [Device #2] |    [Device #4]
	 *             | 1
	 *         [Device #3]
	 *             | 5
	 *             | 1
	 *         [Device #5]
	 */
	host = alloc_host(test);
	dev1 = alloc_dev_default(test, host, 0x3, true);
	dev2 = alloc_dev_with_dpin(test, dev1, 0x303, true);
	dev3 = alloc_dev_default(test, dev1, 0x503, true);
	alloc_dev_default(test, dev1, 0x703, true);
	dev5 = alloc_dev_default(test, dev3, 0x50503, true);

	in = &dev2->ports[13];
	out = &dev5->ports[13];

	tunnel = tb_tunnel_alloc_dp(NULL, in, out, 1, 0, 0,
				    tb_test_dp_tunnel_active);
	KUNIT_ASSERT_NOT_NULL(test, tunnel);
	KUNIT_EXPECT_EQ(test, tunnel->type, TB_TUNNEL_DP);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->src_port, in);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->dst_port, out);
	KUNIT_ASSERT_EQ(test, tunnel->npaths, 3);
	KUNIT_ASSERT_EQ(test, tunnel->paths[0]->path_length, 4);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[0]->hops[0].in_port, in);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[0]->hops[3].out_port, out);
	KUNIT_ASSERT_EQ(test, tunnel->paths[1]->path_length, 4);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[1]->hops[0].in_port, in);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[1]->hops[3].out_port, out);
	KUNIT_ASSERT_EQ(test, tunnel->paths[2]->path_length, 4);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[2]->hops[0].in_port, out);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[2]->hops[3].out_port, in);
	tb_tunnel_put(tunnel);
}

static void tb_test_tunnel_dp_max_length(struct kunit *test)
{
	struct tb_switch *host, *dev1, *dev2, *dev3, *dev4, *dev5, *dev6;
	struct tb_switch *dev7, *dev8, *dev9, *dev10, *dev11, *dev12;
	struct tb_port *in, *out;
	struct tb_tunnel *tunnel;

	/*
	 * Creates DP tunnel from Device #6 to Device #12.
	 *
	 *          [Host]
	 *         1 /  \ 3
	 *        1 /    \ 1
	 * [Device #1]   [Device #7]
	 *     3 |           | 3
	 *     1 |           | 1
	 * [Device #2]   [Device #8]
	 *     3 |           | 3
	 *     1 |           | 1
	 * [Device #3]   [Device #9]
	 *     3 |           | 3
	 *     1 |           | 1
	 * [Device #4]   [Device #10]
	 *     3 |           | 3
	 *     1 |           | 1
	 * [Device #5]   [Device #11]
	 *     3 |           | 3
	 *     1 |           | 1
	 * [Device #6]   [Device #12]
	 */
	host = alloc_host(test);
	dev1 = alloc_dev_default(test, host, 0x1, true);
	dev2 = alloc_dev_default(test, dev1, 0x301, true);
	dev3 = alloc_dev_default(test, dev2, 0x30301, true);
	dev4 = alloc_dev_default(test, dev3, 0x3030301, true);
	dev5 = alloc_dev_default(test, dev4, 0x303030301, true);
	dev6 = alloc_dev_with_dpin(test, dev5, 0x30303030301, true);
	dev7 = alloc_dev_default(test, host, 0x3, true);
	dev8 = alloc_dev_default(test, dev7, 0x303, true);
	dev9 = alloc_dev_default(test, dev8, 0x30303, true);
	dev10 = alloc_dev_default(test, dev9, 0x3030303, true);
	dev11 = alloc_dev_default(test, dev10, 0x303030303, true);
	dev12 = alloc_dev_default(test, dev11, 0x30303030303, true);

	in = &dev6->ports[13];
	out = &dev12->ports[13];

	tunnel = tb_tunnel_alloc_dp(NULL, in, out, 1, 0, 0,
				    tb_test_dp_tunnel_active);
	KUNIT_ASSERT_NOT_NULL(test, tunnel);
	KUNIT_EXPECT_EQ(test, tunnel->type, TB_TUNNEL_DP);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->src_port, in);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->dst_port, out);
	KUNIT_ASSERT_EQ(test, tunnel->npaths, 3);
	KUNIT_ASSERT_EQ(test, tunnel->paths[0]->path_length, 13);
	/* First hop */
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[0]->hops[0].in_port, in);
	/* Middle */
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[0]->hops[6].in_port,
			    &host->ports[1]);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[0]->hops[6].out_port,
			    &host->ports[3]);
	/* Last */
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[0]->hops[12].out_port, out);
	KUNIT_ASSERT_EQ(test, tunnel->paths[1]->path_length, 13);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[1]->hops[0].in_port, in);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[1]->hops[6].in_port,
			    &host->ports[1]);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[1]->hops[6].out_port,
			    &host->ports[3]);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[1]->hops[12].out_port, out);
	KUNIT_ASSERT_EQ(test, tunnel->paths[2]->path_length, 13);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[2]->hops[0].in_port, out);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[2]->hops[6].in_port,
			    &host->ports[3]);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[2]->hops[6].out_port,
			    &host->ports[1]);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[2]->hops[12].out_port, in);
	tb_test_check_path_nfc(test, tunnel->paths[0]);
	tb_test_check_path_fc(test, tunnel->paths[1], false);
	tb_test_check_path_fc(test, tunnel->paths[2], false);

	tb_tunnel_put(tunnel);
}

static void tb_test_tunnel_3dp(struct kunit *test)
{
	struct tb_switch *host, *dev1, *dev2, *dev3, *dev4, *dev5;
	struct tb_port *in1, *in2, *in3, *out1, *out2, *out3;
	struct tb_tunnel *tunnel1, *tunnel2, *tunnel3;

	/*
	 * Create 3 DP tunnels from Host to Devices #2, #5 and #4.
	 *
	 *          [Host]
	 *           3 |
	 *           1 |
	 *         [Device #1]
	 *       3 /   | 5  \ 7
	 *      1 /    |     \ 1
	 * [Device #2] |    [Device #4]
	 *             | 1
	 *         [Device #3]
	 *             | 5
	 *             | 1
	 *         [Device #5]
	 */
	host = alloc_host_br(test);
	dev1 = alloc_dev_usb4(test, host, 0x3, true);
	dev2 = alloc_dev_usb4(test, dev1, 0x303, true);
	dev3 = alloc_dev_usb4(test, dev1, 0x503, true);
	dev4 = alloc_dev_usb4(test, dev1, 0x703, true);
	dev5 = alloc_dev_usb4(test, dev3, 0x50503, true);

	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(host), 0);
	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(dev1), 0);
	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(dev2), 0);
	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(dev3), 0);
	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(dev4), 0);
	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(dev5), 0);

	in1 = &host->ports[5];
	in2 = &host->ports[6];
	in3 = &host->ports[10];

	out1 = &dev2->ports[13];
	out2 = &dev5->ports[13];
	out3 = &dev4->ports[14];

	tunnel1 = tb_tunnel_alloc_dp(NULL, in1, out1, 1, 0, 0,
				     tb_test_dp_tunnel_active);
	KUNIT_ASSERT_TRUE(test, tunnel1 != NULL);
	KUNIT_EXPECT_EQ(test, tunnel1->type, TB_TUNNEL_DP);
	KUNIT_EXPECT_PTR_EQ(test, tunnel1->src_port, in1);
	KUNIT_EXPECT_PTR_EQ(test, tunnel1->dst_port, out1);
	KUNIT_ASSERT_EQ(test, tunnel1->npaths, 3);
	KUNIT_ASSERT_EQ(test, tunnel1->paths[0]->path_length, 3);

	tunnel2 = tb_tunnel_alloc_dp(NULL, in2, out2, 1, 0, 0,
				     tb_test_dp_tunnel_active);
	KUNIT_ASSERT_TRUE(test, tunnel2 != NULL);
	KUNIT_EXPECT_EQ(test, tunnel2->type, TB_TUNNEL_DP);
	KUNIT_EXPECT_PTR_EQ(test, tunnel2->src_port, in2);
	KUNIT_EXPECT_PTR_EQ(test, tunnel2->dst_port, out2);
	KUNIT_ASSERT_EQ(test, tunnel2->npaths, 3);
	KUNIT_ASSERT_EQ(test, tunnel2->paths[0]->path_length, 4);

	tunnel3 = tb_tunnel_alloc_dp(NULL, in3, out3, 1, 0, 0,
				     tb_test_dp_tunnel_active);
	KUNIT_ASSERT_TRUE(test, tunnel3 != NULL);
	KUNIT_EXPECT_EQ(test, tunnel3->type, TB_TUNNEL_DP);
	KUNIT_EXPECT_PTR_EQ(test, tunnel3->src_port, in3);
	KUNIT_EXPECT_PTR_EQ(test, tunnel3->dst_port, out3);
	KUNIT_ASSERT_EQ(test, tunnel3->npaths, 3);
	KUNIT_ASSERT_EQ(test, tunnel3->paths[0]->path_length, 3);

	tb_tunnel_put(tunnel3);
	tb_tunnel_put(tunnel2);
	tb_tunnel_put(tunnel1);

	usb4_switch_free_credit_pools(dev5);
	usb4_switch_free_credit_pools(dev4);
	usb4_switch_free_credit_pools(dev3);
	usb4_switch_free_credit_pools(dev2);
	usb4_switch_free_credit_pools(dev1);
	usb4_switch_free_credit_pools(host);
}

static void tb_test_tunnel_usb3(struct kunit *test)
{
	struct tb_switch *host, *dev1, *dev2;
	struct tb_tunnel *tunnel1, *tunnel2;
	struct tb_port *down, *up;

	/*
	 * Create USB3 tunnel between host and two devices.
	 *
	 *   [Host]
	 *    1 |
	 *    1 |
	 *  [Device #1]
	 *          \ 7
	 *           \ 1
	 *         [Device #2]
	 */
	host = alloc_host_usb4(test);
	dev1 = alloc_dev_usb4(test, host, 0x1, true);
	dev2 = alloc_dev_usb4(test, dev1, 0x701, true);

	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(host), 0);
	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(dev1), 0);
	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(dev2), 0);

	down = &host->ports[12];
	up = &dev1->ports[16];
	tunnel1 = tb_tunnel_alloc_usb3(NULL, up, down, 0, 0);
	KUNIT_ASSERT_NOT_NULL(test, tunnel1);
	KUNIT_EXPECT_EQ(test, tunnel1->type, TB_TUNNEL_USB3);
	KUNIT_EXPECT_PTR_EQ(test, tunnel1->src_port, down);
	KUNIT_EXPECT_PTR_EQ(test, tunnel1->dst_port, up);
	KUNIT_ASSERT_EQ(test, tunnel1->npaths, 2);
	KUNIT_ASSERT_EQ(test, tunnel1->paths[0]->path_length, 2);
	KUNIT_EXPECT_PTR_EQ(test, tunnel1->paths[0]->hops[0].in_port, down);
	KUNIT_EXPECT_PTR_EQ(test, tunnel1->paths[0]->hops[1].out_port, up);
	KUNIT_ASSERT_EQ(test, tunnel1->paths[1]->path_length, 2);
	KUNIT_EXPECT_PTR_EQ(test, tunnel1->paths[1]->hops[0].in_port, up);
	KUNIT_EXPECT_PTR_EQ(test, tunnel1->paths[1]->hops[1].out_port, down);

	down = &dev1->ports[17];
	up = &dev2->ports[16];
	tunnel2 = tb_tunnel_alloc_usb3(NULL, up, down, 0, 0);
	KUNIT_ASSERT_NOT_NULL(test, tunnel2);
	KUNIT_EXPECT_EQ(test, tunnel2->type, TB_TUNNEL_USB3);
	KUNIT_EXPECT_PTR_EQ(test, tunnel2->src_port, down);
	KUNIT_EXPECT_PTR_EQ(test, tunnel2->dst_port, up);
	KUNIT_ASSERT_EQ(test, tunnel2->npaths, 2);
	KUNIT_ASSERT_EQ(test, tunnel2->paths[0]->path_length, 2);
	KUNIT_EXPECT_PTR_EQ(test, tunnel2->paths[0]->hops[0].in_port, down);
	KUNIT_EXPECT_PTR_EQ(test, tunnel2->paths[0]->hops[1].out_port, up);
	KUNIT_ASSERT_EQ(test, tunnel2->paths[1]->path_length, 2);
	KUNIT_EXPECT_PTR_EQ(test, tunnel2->paths[1]->hops[0].in_port, up);
	KUNIT_EXPECT_PTR_EQ(test, tunnel2->paths[1]->hops[1].out_port, down);

	tb_tunnel_put(tunnel2);
	tb_tunnel_put(tunnel1);

	usb4_switch_free_credit_pools(dev2);
	usb4_switch_free_credit_pools(dev1);
	usb4_switch_free_credit_pools(host);
}

static void tb_test_tunnel_port_on_path(struct kunit *test)
{
	struct tb_switch *host, *dev1, *dev2, *dev3, *dev4, *dev5;
	struct tb_port *in, *out, *port;
	struct tb_tunnel *dp_tunnel;

	/*
	 *          [Host]
	 *           3 |
	 *           1 |
	 *         [Device #1]
	 *       3 /   | 5  \ 7
	 *      1 /    |     \ 1
	 * [Device #2] |    [Device #4]
	 *             | 1
	 *         [Device #3]
	 *             | 5
	 *             | 1
	 *         [Device #5]
	 */
	host = alloc_host(test);
	dev1 = alloc_dev_default(test, host, 0x3, true);
	dev2 = alloc_dev_with_dpin(test, dev1, 0x303, true);
	dev3 = alloc_dev_default(test, dev1, 0x503, true);
	dev4 = alloc_dev_default(test, dev1, 0x703, true);
	dev5 = alloc_dev_default(test, dev3, 0x50503, true);

	in = &dev2->ports[13];
	out = &dev5->ports[13];

	dp_tunnel = tb_tunnel_alloc_dp(NULL, in, out, 1, 0, 0,
				       tb_test_dp_tunnel_active);
	KUNIT_ASSERT_NOT_NULL(test, dp_tunnel);

	KUNIT_EXPECT_TRUE(test, tb_tunnel_port_on_path(dp_tunnel, in));
	KUNIT_EXPECT_TRUE(test, tb_tunnel_port_on_path(dp_tunnel, out));

	port = &host->ports[8];
	KUNIT_EXPECT_FALSE(test, tb_tunnel_port_on_path(dp_tunnel, port));

	port = &host->ports[3];
	KUNIT_EXPECT_FALSE(test, tb_tunnel_port_on_path(dp_tunnel, port));

	port = &dev1->ports[1];
	KUNIT_EXPECT_FALSE(test, tb_tunnel_port_on_path(dp_tunnel, port));

	port = &dev1->ports[3];
	KUNIT_EXPECT_TRUE(test, tb_tunnel_port_on_path(dp_tunnel, port));

	port = &dev1->ports[5];
	KUNIT_EXPECT_TRUE(test, tb_tunnel_port_on_path(dp_tunnel, port));

	port = &dev1->ports[7];
	KUNIT_EXPECT_FALSE(test, tb_tunnel_port_on_path(dp_tunnel, port));

	port = &dev3->ports[1];
	KUNIT_EXPECT_TRUE(test, tb_tunnel_port_on_path(dp_tunnel, port));

	port = &dev5->ports[1];
	KUNIT_EXPECT_TRUE(test, tb_tunnel_port_on_path(dp_tunnel, port));

	port = &dev4->ports[1];
	KUNIT_EXPECT_FALSE(test, tb_tunnel_port_on_path(dp_tunnel, port));

	tb_tunnel_put(dp_tunnel);
}

static void tb_test_tunnel_dma(struct kunit *test)
{
	struct tb_port *nhi, *port;
	struct tb_tunnel *tunnel;
	struct tb_switch *host;

	/*
	 * Create DMA tunnel from NHI to port 1 and back.
	 *
	 *   [Host 1]
	 *    1 ^ In HopID 1 -> Out HopID 8
	 *      |
	 *      v In HopID 8 -> Out HopID 1
	 * ............ Domain border
	 *      |
	 *   [Host 2]
	 */
	host = alloc_host(test);
	nhi = &host->ports[7];
	port = &host->ports[1];

	tunnel = tb_tunnel_alloc_dma(NULL, nhi, 1, 1, port, 8, 8);
	KUNIT_ASSERT_NOT_NULL(test, tunnel);
	KUNIT_EXPECT_EQ(test, tunnel->type, TB_TUNNEL_DMA);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->src_port, nhi);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->dst_port, port);
	KUNIT_ASSERT_EQ(test, tunnel->npaths, 2);
	/* RX path */
	KUNIT_ASSERT_EQ(test, tunnel->paths[0]->path_length, 1);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[0]->hops[0].in_port, port);
	KUNIT_EXPECT_EQ(test, tunnel->paths[0]->hops[0].in_hop_index, 8);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[0]->hops[0].out_port, nhi);
	KUNIT_EXPECT_EQ(test, tunnel->paths[0]->hops[0].next_hop_index, 1);
	/* TX path */
	KUNIT_ASSERT_EQ(test, tunnel->paths[1]->path_length, 1);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[1]->hops[0].in_port, nhi);
	KUNIT_EXPECT_EQ(test, tunnel->paths[1]->hops[0].in_hop_index, 1);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[1]->hops[0].out_port, port);
	KUNIT_EXPECT_EQ(test, tunnel->paths[1]->hops[0].next_hop_index, 8);

	tb_tunnel_put(tunnel);
}

static void tb_test_tunnel_dma_rx(struct kunit *test)
{
	struct tb_port *nhi, *port;
	struct tb_tunnel *tunnel;
	struct tb_switch *host;

	/*
	 * Create DMA RX tunnel from port 1 to NHI.
	 *
	 *   [Host 1]
	 *    1 ^
	 *      |
	 *      | In HopID 15 -> Out HopID 2
	 * ............ Domain border
	 *      |
	 *   [Host 2]
	 */
	host = alloc_host(test);
	nhi = &host->ports[7];
	port = &host->ports[1];

	tunnel = tb_tunnel_alloc_dma(NULL, nhi, -1, 2, port, 15, -1);
	KUNIT_ASSERT_NOT_NULL(test, tunnel);
	KUNIT_EXPECT_EQ(test, tunnel->type, TB_TUNNEL_DMA);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->src_port, nhi);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->dst_port, port);
	KUNIT_ASSERT_EQ(test, tunnel->npaths, 1);
	/* RX path */
	KUNIT_ASSERT_EQ(test, tunnel->paths[0]->path_length, 1);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[0]->hops[0].in_port, port);
	KUNIT_EXPECT_EQ(test, tunnel->paths[0]->hops[0].in_hop_index, 15);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[0]->hops[0].out_port, nhi);
	KUNIT_EXPECT_EQ(test, tunnel->paths[0]->hops[0].next_hop_index, 2);

	tb_test_check_path_fc(test, tunnel->paths[0], false);

	tb_tunnel_put(tunnel);
}

static void tb_test_tunnel_dma_tx(struct kunit *test)
{
	struct tb_port *nhi, *port;
	struct tb_tunnel *tunnel;
	struct tb_switch *host;

	/*
	 * Create DMA TX tunnel from NHI to port 1.
	 *
	 *   [Host 1]
	 *    1 | In HopID 2 -> Out HopID 15
	 *      |
	 *      v
	 * ............ Domain border
	 *      |
	 *   [Host 2]
	 */
	host = alloc_host(test);
	nhi = &host->ports[7];
	port = &host->ports[1];

	tunnel = tb_tunnel_alloc_dma(NULL, nhi, 2, -1, port, -1, 15);
	KUNIT_ASSERT_NOT_NULL(test, tunnel);
	KUNIT_EXPECT_EQ(test, tunnel->type, TB_TUNNEL_DMA);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->src_port, nhi);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->dst_port, port);
	KUNIT_ASSERT_EQ(test, tunnel->npaths, 1);
	/* TX path */
	KUNIT_ASSERT_EQ(test, tunnel->paths[0]->path_length, 1);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[0]->hops[0].in_port, nhi);
	KUNIT_EXPECT_EQ(test, tunnel->paths[0]->hops[0].in_hop_index, 2);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[0]->hops[0].out_port, port);
	KUNIT_EXPECT_EQ(test, tunnel->paths[0]->hops[0].next_hop_index, 15);

	tb_test_check_path_fc(test, tunnel->paths[0], true);

	tb_tunnel_put(tunnel);
}

static void tb_test_tunnel_dma_chain(struct kunit *test)
{
	struct tb_switch *host, *dev1, *dev2;
	struct tb_port *nhi, *port;
	struct tb_tunnel *tunnel;

	/*
	 * Create DMA tunnel from NHI to Device #2 port 3 and back.
	 *
	 *   [Host 1]
	 *    1 ^ In HopID 1 -> Out HopID x
	 *      |
	 *    1 | In HopID x -> Out HopID 1
	 *  [Device #1]
	 *         7 \
	 *          1 \
	 *         [Device #2]
	 *           3 | In HopID x -> Out HopID 8
	 *             |
	 *             v In HopID 8 -> Out HopID x
	 * ............ Domain border
	 *             |
	 *          [Host 2]
	 */
	host = alloc_host(test);
	dev1 = alloc_dev_default(test, host, 0x1, true);
	dev2 = alloc_dev_default(test, dev1, 0x701, true);

	nhi = &host->ports[7];
	port = &dev2->ports[3];
	tunnel = tb_tunnel_alloc_dma(NULL, nhi, 1, 1, port, 8, 8);
	KUNIT_ASSERT_NOT_NULL(test, tunnel);
	KUNIT_EXPECT_EQ(test, tunnel->type, TB_TUNNEL_DMA);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->src_port, nhi);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->dst_port, port);
	KUNIT_ASSERT_EQ(test, tunnel->npaths, 2);
	/* RX path */
	KUNIT_ASSERT_EQ(test, tunnel->paths[0]->path_length, 3);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[0]->hops[0].in_port, port);
	KUNIT_EXPECT_EQ(test, tunnel->paths[0]->hops[0].in_hop_index, 8);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[0]->hops[0].out_port,
			    &dev2->ports[1]);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[0]->hops[1].in_port,
			    &dev1->ports[7]);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[0]->hops[1].out_port,
			    &dev1->ports[1]);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[0]->hops[2].in_port,
			    &host->ports[1]);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[0]->hops[2].out_port, nhi);
	KUNIT_EXPECT_EQ(test, tunnel->paths[0]->hops[2].next_hop_index, 1);
	/* TX path */
	KUNIT_ASSERT_EQ(test, tunnel->paths[1]->path_length, 3);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[1]->hops[0].in_port, nhi);
	KUNIT_EXPECT_EQ(test, tunnel->paths[1]->hops[0].in_hop_index, 1);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[1]->hops[1].in_port,
			    &dev1->ports[1]);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[1]->hops[1].out_port,
			    &dev1->ports[7]);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[1]->hops[2].in_port,
			    &dev2->ports[1]);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[1]->hops[2].out_port, port);
	KUNIT_EXPECT_EQ(test, tunnel->paths[1]->hops[2].next_hop_index, 8);

	tb_test_check_path_fc(test, tunnel->paths[0], false);
	tb_test_check_path_fc(test, tunnel->paths[1], true);

	tb_tunnel_put(tunnel);
}

static void tb_test_tunnel_dma_match(struct kunit *test)
{
	struct tb_port *nhi, *port;
	struct tb_tunnel *tunnel;
	struct tb_switch *host;

	host = alloc_host(test);
	nhi = &host->ports[7];
	port = &host->ports[1];

	tunnel = tb_tunnel_alloc_dma(NULL, nhi, 1, 1, port, 15, 15);
	KUNIT_ASSERT_NOT_NULL(test, tunnel);

#define MATCH(src, src_in, src_out, dst, dst_in, dst_out) \
	tb_tunnel_match_dma(tunnel, src, src_in, src_out, dst, dst_in, dst_out)

	KUNIT_ASSERT_TRUE(test, MATCH(nhi, 1, 1, port, 15, 15));
	KUNIT_ASSERT_FALSE(test, MATCH(nhi, 1, 1, port, 15, 8));
	KUNIT_ASSERT_TRUE(test, MATCH(nhi, -1, 1, port, 15, -1));
	KUNIT_ASSERT_TRUE(test, MATCH(nhi, 1, -1, port, -1, 15));
	KUNIT_ASSERT_TRUE(test, MATCH(nhi, -1, -1, port, -1, 15));
	KUNIT_ASSERT_TRUE(test, MATCH(nhi, 1, -1, port, -1, -1));
	KUNIT_ASSERT_TRUE(test, MATCH(nhi, -1, -1, port, 15, -1));
	KUNIT_ASSERT_TRUE(test, MATCH(nhi, -1, 1, port, -1, -1));
	KUNIT_ASSERT_TRUE(test, MATCH(nhi, -1, -1, port, -1, -1));
	KUNIT_ASSERT_TRUE(test, MATCH(NULL, -1, -1, NULL, -1, -1));
	KUNIT_ASSERT_FALSE(test, MATCH(nhi, -1, -1, port, 8, 8));
	/* The two ends can be given in either order */
	KUNIT_ASSERT_TRUE(test, MATCH(port, 15, 15, nhi, 1, 1));
	/* The tunnel does not end to this port */
	KUNIT_ASSERT_FALSE(test, MATCH(nhi, -1, -1, &host->ports[3], -1, -1));

	tb_tunnel_put(tunnel);

	tunnel = tb_tunnel_alloc_dma(NULL, nhi, 1, -1, port, -1, 15);
	KUNIT_ASSERT_NOT_NULL(test, tunnel);
	KUNIT_ASSERT_TRUE(test, MATCH(nhi, 1, -1, port, -1, 15));
	KUNIT_ASSERT_TRUE(test, MATCH(nhi, -1, -1, port, -1, 15));
	KUNIT_ASSERT_TRUE(test, MATCH(nhi, 1, -1, port, -1, -1));
	KUNIT_ASSERT_TRUE(test, MATCH(nhi, -1, -1, port, -1, -1));
	KUNIT_ASSERT_FALSE(test, MATCH(nhi, 1, 1, port, 15, 15));
	KUNIT_ASSERT_FALSE(test, MATCH(nhi, -1, 1, port, 15, -1));
	KUNIT_ASSERT_FALSE(test, MATCH(nhi, 11, -1, port, -1, 15));

	tb_tunnel_put(tunnel);

	tunnel = tb_tunnel_alloc_dma(NULL, nhi, -1, 11, port, 15, -1);
	KUNIT_ASSERT_NOT_NULL(test, tunnel);
	KUNIT_ASSERT_TRUE(test, MATCH(nhi, -1, 11, port, 15, -1));
	KUNIT_ASSERT_TRUE(test, MATCH(nhi, -1, -1, port, 15, -1));
	KUNIT_ASSERT_TRUE(test, MATCH(nhi, -1, 11, port, -1, -1));
	KUNIT_ASSERT_TRUE(test, MATCH(nhi, -1, -1, port, -1, -1));
	KUNIT_ASSERT_FALSE(test, MATCH(nhi, -1, 1, port, 15, -1));
	KUNIT_ASSERT_FALSE(test, MATCH(nhi, -1, 11, port, 10, -1));
	KUNIT_ASSERT_FALSE(test, MATCH(nhi, 11, -1, port, -1, 15));

	tb_tunnel_put(tunnel);

#undef MATCH
}

static void tb_test_tunnel_dma_lane2lane(struct kunit *test)
{
	struct tb_port *src_port, *dst_port;
	struct tb_tunnel *tunnel;
	struct tb_switch *host;

	/*
	 * Create DMA tunnel between two hosts that are connected to lane
	 * adapters 1 and 3 of this host.
	 *
	 *   [Host 2]                     [Host 3]
	 * ............ Domain border ............
	 *      |                             |
	 *    1 v In HopID 8 -> Out HopID 8   |
	 *    1 ^ Out HopID 8 <- In HopID 8   v 3
	 *              [Host 1]
	 */
	host = alloc_host(test);
	src_port = &host->ports[1];
	dst_port = &host->ports[3];

	tunnel = tb_tunnel_alloc_dma(NULL, src_port, 8, 8, dst_port, 8, 8);
	KUNIT_ASSERT_NOT_NULL(test, tunnel);
	KUNIT_EXPECT_EQ(test, tunnel->type, TB_TUNNEL_DMA);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->src_port, src_port);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->dst_port, dst_port);
	KUNIT_ASSERT_EQ(test, tunnel->npaths, 2);
	/* Path from the second host to the first one */
	KUNIT_ASSERT_EQ(test, tunnel->paths[0]->path_length, 1);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[0]->hops[0].in_port, dst_port);
	KUNIT_EXPECT_EQ(test, tunnel->paths[0]->hops[0].in_hop_index, 8);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[0]->hops[0].out_port, src_port);
	KUNIT_EXPECT_EQ(test, tunnel->paths[0]->hops[0].next_hop_index, 8);
	KUNIT_EXPECT_TRUE(test, tunnel->paths[0]->hops[0].ingress_fc_enable);
	KUNIT_EXPECT_TRUE(test, tunnel->paths[0]->hops[0].egress_fc_enable);
	/* Path from the first host to the second one */
	KUNIT_ASSERT_EQ(test, tunnel->paths[1]->path_length, 1);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[1]->hops[0].in_port, src_port);
	KUNIT_EXPECT_EQ(test, tunnel->paths[1]->hops[0].in_hop_index, 8);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[1]->hops[0].out_port, dst_port);
	KUNIT_EXPECT_EQ(test, tunnel->paths[1]->hops[0].next_hop_index, 8);
	KUNIT_EXPECT_TRUE(test, tunnel->paths[1]->hops[0].ingress_fc_enable);
	KUNIT_EXPECT_TRUE(test, tunnel->paths[1]->hops[0].egress_fc_enable);

	tb_tunnel_put(tunnel);
}

static void tb_test_tunnel_dma_lane2lane_one_way(struct kunit *test)
{
	struct tb_port *src_port, *dst_port;
	struct tb_tunnel *tunnel;
	struct tb_switch *host;

	/*
	 * Create uni-directional DMA tunnels between two hosts that are
	 * connected to lane adapters 1 and 3 of this host.
	 *
	 *   [Host 2]                     [Host 3]
	 * ............ Domain border ............
	 *      |                             |
	 *    1 v In HopID 8 -> Out HopID 8   v 3
	 *              [Host 1]
	 */
	host = alloc_host(test);
	src_port = &host->ports[1];
	dst_port = &host->ports[3];

	tunnel = tb_tunnel_alloc_dma(NULL, src_port, 8, -1, dst_port, -1, 8);
	KUNIT_ASSERT_NOT_NULL(test, tunnel);
	KUNIT_ASSERT_EQ(test, tunnel->npaths, 1);
	KUNIT_ASSERT_EQ(test, tunnel->paths[0]->path_length, 1);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[0]->hops[0].in_port, src_port);
	KUNIT_EXPECT_EQ(test, tunnel->paths[0]->hops[0].in_hop_index, 8);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[0]->hops[0].out_port, dst_port);
	KUNIT_EXPECT_EQ(test, tunnel->paths[0]->hops[0].next_hop_index, 8);

	tb_tunnel_put(tunnel);

	/* Now the other way around */
	tunnel = tb_tunnel_alloc_dma(NULL, src_port, -1, 8, dst_port, 8, -1);
	KUNIT_ASSERT_NOT_NULL(test, tunnel);
	KUNIT_ASSERT_EQ(test, tunnel->npaths, 1);
	KUNIT_ASSERT_EQ(test, tunnel->paths[0]->path_length, 1);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[0]->hops[0].in_port, dst_port);
	KUNIT_EXPECT_EQ(test, tunnel->paths[0]->hops[0].in_hop_index, 8);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[0]->hops[0].out_port, src_port);
	KUNIT_EXPECT_EQ(test, tunnel->paths[0]->hops[0].next_hop_index, 8);

	tb_tunnel_put(tunnel);
}

static void tb_test_tunnel_dma_lane2lane_chain(struct kunit *test)
{
	struct tb_port *src_port, *dst_port;
	struct tb_switch *host, *dev;
	struct tb_tunnel *tunnel;

	/*
	 * Create DMA tunnel between a host connected to lane adapter 1 of
	 * this host and another one that is behind a device router.
	 *
	 *   [Host 2]
	 * ............ Domain border
	 *      |
	 *    1 | In and Out HopID 8
	 *  [Host 1]
	 *      3 \
	 *        1 \
	 *      [Device #1]
	 *          3 | In and Out HopID 8
	 *            v
	 * ............ Domain border
	 *            |
	 *         [Host 3]
	 */
	host = alloc_host(test);
	dev = alloc_dev_default(test, host, 0x3, true);

	src_port = &host->ports[1];
	dst_port = &dev->ports[3];

	tunnel = tb_tunnel_alloc_dma(NULL, src_port, 8, 8, dst_port, 8, 8);
	KUNIT_ASSERT_NOT_NULL(test, tunnel);
	KUNIT_ASSERT_EQ(test, tunnel->npaths, 2);
	/* Path from the second host to the first one */
	KUNIT_ASSERT_EQ(test, tunnel->paths[0]->path_length, 2);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[0]->hops[0].in_port, dst_port);
	KUNIT_EXPECT_EQ(test, tunnel->paths[0]->hops[0].in_hop_index, 8);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[0]->hops[0].out_port,
			    &dev->ports[1]);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[0]->hops[1].in_port,
			    &host->ports[3]);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[0]->hops[1].out_port, src_port);
	KUNIT_EXPECT_EQ(test, tunnel->paths[0]->hops[1].next_hop_index, 8);
	/* Path from the first host to the second one */
	KUNIT_ASSERT_EQ(test, tunnel->paths[1]->path_length, 2);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[1]->hops[0].in_port, src_port);
	KUNIT_EXPECT_EQ(test, tunnel->paths[1]->hops[0].in_hop_index, 8);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[1]->hops[0].out_port,
			    &host->ports[3]);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[1]->hops[1].in_port,
			    &dev->ports[1]);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[1]->hops[1].out_port, dst_port);
	KUNIT_EXPECT_EQ(test, tunnel->paths[1]->hops[1].next_hop_index, 8);

	tb_tunnel_put(tunnel);
}

static void tb_test_tunnel_dma_lane2lane_hub(struct kunit *test)
{
	struct tb_port *src_port, *dst_port;
	struct tb_switch *host, *hub;
	struct tb_tunnel *tunnel;

	/*
	 * Create DMA tunnel between two hosts that are both connected to a
	 * hub below this host. Now the path goes directly from one downstream
	 * port of the hub to the other one and does not reach this host at
	 * all.
	 *
	 *              [Host 1]
	 *                  1 |
	 *                  1 |
	 *               [Hub #1]
	 *   3 v In HopID 8 -> Out HopID 8 v 5
	 *   3 ^ Out HopID 8 <- In HopID 8 ^ 5
	 * ............ Domain border ............
	 *     |                              |
	 *  [Host 2]                      [Host 3]
	 */
	host = alloc_host(test);
	hub = alloc_dev_default(test, host, 0x1, true);

	src_port = &hub->ports[3];
	dst_port = &hub->ports[5];

	tunnel = tb_tunnel_alloc_dma(NULL, src_port, 8, 8, dst_port, 8, 8);
	KUNIT_ASSERT_NOT_NULL(test, tunnel);
	KUNIT_ASSERT_EQ(test, tunnel->npaths, 2);
	/* Path from the second host to the first one */
	KUNIT_ASSERT_EQ(test, tunnel->paths[0]->path_length, 1);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[0]->hops[0].in_port, dst_port);
	KUNIT_EXPECT_EQ(test, tunnel->paths[0]->hops[0].in_hop_index, 8);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[0]->hops[0].out_port, src_port);
	KUNIT_EXPECT_EQ(test, tunnel->paths[0]->hops[0].next_hop_index, 8);
	/* Path from the first host to the second one */
	KUNIT_ASSERT_EQ(test, tunnel->paths[1]->path_length, 1);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[1]->hops[0].in_port, src_port);
	KUNIT_EXPECT_EQ(test, tunnel->paths[1]->hops[0].in_hop_index, 8);
	KUNIT_EXPECT_PTR_EQ(test, tunnel->paths[1]->hops[0].out_port, dst_port);
	KUNIT_EXPECT_EQ(test, tunnel->paths[1]->hops[0].next_hop_index, 8);

	tb_tunnel_put(tunnel);
}

static void tb_test_tunnel_dma_lane2lane_match(struct kunit *test)
{
	struct tb_port *src_port, *dst_port, *nhi;
	struct tb_tunnel *tunnel;
	struct tb_switch *host;

	host = alloc_host(test);
	nhi = &host->ports[7];
	src_port = &host->ports[1];
	dst_port = &host->ports[3];

	/*
	 * Use a different HopID for each end and direction, which is what
	 * happens when there are already other tunnels going through, so
	 * that mixing them up gets caught below.
	 */
	tunnel = tb_tunnel_alloc_dma(NULL, src_port, 8, 9, dst_port, 10, 11);
	KUNIT_ASSERT_NOT_NULL(test, tunnel);

#define MATCH(src, src_in, src_out, dst, dst_in, dst_out) \
	tb_tunnel_match_dma(tunnel, src, src_in, src_out, dst, dst_in, dst_out)

	KUNIT_EXPECT_TRUE(test, MATCH(src_port, 8, 9, dst_port, 10, 11));
	KUNIT_EXPECT_TRUE(test, MATCH(src_port, 8, -1, NULL, -1, -1));
	KUNIT_EXPECT_TRUE(test, MATCH(dst_port, 10, -1, NULL, -1, -1));
	KUNIT_EXPECT_TRUE(test, MATCH(src_port, -1, -1, dst_port, -1, -1));
	/* The HopIDs of the two ends cannot be mixed up */
	KUNIT_EXPECT_FALSE(test, MATCH(src_port, 10, 11, dst_port, 8, 9));
	KUNIT_EXPECT_FALSE(test, MATCH(src_port, 9, -1, NULL, -1, -1));
	KUNIT_EXPECT_FALSE(test, MATCH(dst_port, -1, 10, NULL, -1, -1));
	/* Neither end is at the host interface */
	KUNIT_EXPECT_FALSE(test, MATCH(nhi, -1, -1, NULL, -1, -1));

	tb_tunnel_put(tunnel);

#undef MATCH
}

static void tb_test_credit_alloc_legacy_not_bonded(struct kunit *test)
{
	struct tb_switch *host, *dev;
	struct tb_port *up, *down;
	struct tb_tunnel *tunnel;
	struct tb_path *path;

	host = alloc_host(test);
	dev = alloc_dev_default(test, host, 0x1, false);

	down = &host->ports[8];
	up = &dev->ports[9];
	tunnel = tb_tunnel_alloc_pci(NULL, up, down);
	KUNIT_ASSERT_NOT_NULL(test, tunnel);
	KUNIT_ASSERT_EQ(test, tunnel->npaths, (size_t)2);

	path = tunnel->paths[0];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	tb_test_check_path_fc(test, path, false);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 7U);
	KUNIT_EXPECT_EQ(test, path->hops[1].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].initial_credits, 16U);

	path = tunnel->paths[1];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	tb_test_check_path_fc(test, path, false);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 7U);
	KUNIT_EXPECT_EQ(test, path->hops[1].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].initial_credits, 16U);

	tb_tunnel_put(tunnel);
}

static void tb_test_credit_alloc_legacy_bonded(struct kunit *test)
{
	struct tb_switch *host, *dev;
	struct tb_port *up, *down;
	struct tb_tunnel *tunnel;
	struct tb_path *path;

	host = alloc_host(test);
	dev = alloc_dev_default(test, host, 0x1, true);

	down = &host->ports[8];
	up = &dev->ports[9];
	tunnel = tb_tunnel_alloc_pci(NULL, up, down);
	KUNIT_ASSERT_NOT_NULL(test, tunnel);
	KUNIT_ASSERT_EQ(test, tunnel->npaths, (size_t)2);

	path = tunnel->paths[0];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	tb_test_check_path_fc(test, path, false);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 7U);
	KUNIT_EXPECT_EQ(test, path->hops[1].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].initial_credits, 32U);

	path = tunnel->paths[1];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	tb_test_check_path_fc(test, path, false);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 7U);
	KUNIT_EXPECT_EQ(test, path->hops[1].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].initial_credits, 32U);

	tb_tunnel_put(tunnel);
}

static void tb_test_credit_alloc_pcie(struct kunit *test)
{
	struct tb_switch *host, *dev;
	struct tb_port *up, *down;
	struct tb_tunnel *tunnel;
	struct tb_path *path;

	host = alloc_host_usb4(test);
	dev = alloc_dev_usb4(test, host, 0x1, true);

	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(host), 0);
	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(dev), 0);

	down = &host->ports[8];
	up = &dev->ports[9];
	tunnel = tb_tunnel_alloc_pci(NULL, up, down);
	KUNIT_ASSERT_NOT_NULL(test, tunnel);
	KUNIT_ASSERT_EQ(test, tunnel->npaths, (size_t)2);

	path = tunnel->paths[0];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	tb_test_check_path_fc(test, path, false);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].initial_credits, 32U);

	path = tunnel->paths[1];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	tb_test_check_path_fc(test, path, false);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].initial_credits, 64U);

	tb_tunnel_put(tunnel);

	usb4_switch_free_credit_pools(dev);
	usb4_switch_free_credit_pools(host);
}

static unsigned int tb_test_common_used(const struct tb_port *port)
{
	return usb4_credit_pool_used(&port->credit_pool[USB4_CREDIT_POOL_COMMON]);
}

static void tb_test_check_reserve(struct kunit *test,
				  const struct tb_port *port,
				  enum usb4_credit_pool_type type,
				  unsigned int total, unsigned int common_used)
{
	const struct usb4_credit_pool *pool = &port->credit_pool[type];

	KUNIT_EXPECT_EQ(test, usb4_credit_pool_total(pool), total);
	KUNIT_EXPECT_EQ(test, usb4_credit_pool_used(pool), 0U);
	KUNIT_EXPECT_EQ(test, tb_test_common_used(port), common_used);
}

static void tb_test_credit_alloc_pcie_reserve(struct kunit *test)
{
	unsigned int host_used, dev_used;
	struct tb_port *host_port, *dev_port;
	struct tb_switch *host, *dev;
	struct tb_tunnel *tunnel;
	int i;

	host = alloc_host_usb4(test);
	dev = alloc_dev_usb4(test, host, 0x1, true);

	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(host), 0);
	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(dev), 0);

	host_port = &host->ports[1];
	dev_port = &dev->ports[1];
	host_used = tb_test_common_used(host_port);
	dev_used = tb_test_common_used(dev_port);

	tb_test_check_reserve(test, host_port, USB4_CREDIT_POOL_PCI, 6,
			      host_used);
	tb_test_check_reserve(test, dev_port, USB4_CREDIT_POOL_PCI, 6,
			      dev_used);

	/* The second round makes sure the release put everything back */
	for (i = 0; i < 2; i++) {
		tunnel = tb_tunnel_alloc_pci(NULL, &dev->ports[9],
					     &host->ports[8]);
		KUNIT_ASSERT_NOT_NULL(test, tunnel);
		KUNIT_ASSERT_EQ(test, tunnel->npaths, (size_t)2);
		KUNIT_ASSERT_PTR_EQ(test, tunnel->paths[0]->hops[1].in_port,
				    dev_port);
		KUNIT_ASSERT_PTR_EQ(test, tunnel->paths[1]->hops[1].in_port,
				    host_port);

		/*
		 * Both sides got their credits from the common pool so
		 * the PCIe reserves were returned there.
		 */
		tb_test_check_reserve(test, host_port, USB4_CREDIT_POOL_PCI, 0,
				      host_used - 6 + 64);
		tb_test_check_reserve(test, dev_port, USB4_CREDIT_POOL_PCI, 0,
				      dev_used - 6 + 32);

		tb_tunnel_put(tunnel);

		tb_test_check_reserve(test, host_port, USB4_CREDIT_POOL_PCI, 6,
				      host_used);
		tb_test_check_reserve(test, dev_port, USB4_CREDIT_POOL_PCI, 6,
				      dev_used);
	}

	usb4_switch_free_credit_pools(dev);
	usb4_switch_free_credit_pools(host);
}

static void tb_test_credit_alloc_pcie_from_reserve(struct kunit *test)
{
	struct usb4_credit_pool *common, *pci;
	struct tb_switch *host, *dev;
	struct tb_tunnel *tunnel;
	unsigned int common_used;
	struct tb_path_hop *hop;
	struct tb_port *port;

	host = alloc_host_usb4(test);
	dev = alloc_dev_usb4(test, host, 0x1, true);

	/*
	 * Leave only enough buffers on the device upstream adapter for
	 * the control path and the reservations:
	 *
	 *   2 + 2 * (1 + 18) + 2 + 6 + 1 = 49
	 */
	port = &dev->ports[1];
	port->total_credits = 49;

	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(host), 0);
	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(dev), 0);

	common = &port->credit_pool[USB4_CREDIT_POOL_COMMON];
	pci = &port->credit_pool[USB4_CREDIT_POOL_PCI];
	KUNIT_ASSERT_EQ(test, usb4_credit_pool_available(common), 0U);
	KUNIT_ASSERT_EQ(test, usb4_credit_pool_total(pci), 6U);
	common_used = usb4_credit_pool_used(common);

	tunnel = tb_tunnel_alloc_pci(NULL, &dev->ports[9], &host->ports[8]);
	KUNIT_ASSERT_NOT_NULL(test, tunnel);
	KUNIT_ASSERT_EQ(test, tunnel->npaths, (size_t)2);

	/* The minimum comes from the reserve and the reserve stays */
	hop = &tunnel->paths[0]->hops[1];
	KUNIT_ASSERT_PTR_EQ(test, hop->in_port, port);
	KUNIT_EXPECT_PTR_EQ(test, hop->credit_pool, pci);
	KUNIT_EXPECT_EQ(test, hop->initial_credits, 6U);
	KUNIT_EXPECT_EQ(test, usb4_credit_pool_total(pci), 6U);
	KUNIT_EXPECT_EQ(test, usb4_credit_pool_used(pci), 6U);
	KUNIT_EXPECT_EQ(test, usb4_credit_pool_used(common), common_used);

	tb_tunnel_put(tunnel);

	tb_test_check_reserve(test, port, USB4_CREDIT_POOL_PCI, 6, common_used);

	usb4_switch_free_credit_pools(dev);
	usb4_switch_free_credit_pools(host);
}

static void tb_test_credit_alloc_reserve_below_min(struct kunit *test)
{
	struct usb4_credit_pool *common;
	struct tb_switch *host, *dev;
	struct tb_port *port;

	host = alloc_host_usb4(test);
	dev = alloc_dev_usb4(test, host, 0x1, true);

	/*
	 * Leave 3 buffers after the control path and DP. That is less
	 * than the PCIe minimum but enough for USB3 and DMA:
	 *
	 *   2 + 2 * (1 + 18) + 3 = 43
	 */
	port = &dev->ports[1];
	port->total_credits = 43;

	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(host), 0);
	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(dev), 0);

	common = &port->credit_pool[USB4_CREDIT_POOL_COMMON];
	KUNIT_EXPECT_EQ(test,
		usb4_credit_pool_total(&port->credit_pool[USB4_CREDIT_POOL_DP]),
		38U);
	KUNIT_EXPECT_EQ(test,
		usb4_credit_pool_total(&port->credit_pool[USB4_CREDIT_POOL_PCI]),
		0U);
	KUNIT_EXPECT_EQ(test,
		usb4_credit_pool_total(&port->credit_pool[USB4_CREDIT_POOL_USB3]),
		2U);
	KUNIT_EXPECT_EQ(test,
		usb4_credit_pool_total(&port->credit_pool[USB4_CREDIT_POOL_DMA]),
		1U);
	KUNIT_EXPECT_EQ(test, usb4_credit_pool_available(common), 0U);

	usb4_switch_free_credit_pools(dev);
	usb4_switch_free_credit_pools(host);
}

static void tb_test_credit_alloc_without_dp(struct kunit *test)
{
	struct tb_switch *host, *dev;
	struct tb_port *up, *down;
	struct tb_tunnel *tunnel;
	struct tb_path *path;

	host = alloc_host_usb4(test);
	dev = alloc_dev_without_dp(test, host, 0x1, true);

	/*
	 * The device has no DP therefore baMinDPmain = baMinDPaux = 0
	 *
	 * For a device with buffers configurations:
	 * baMaxUSB3 = 109
	 * baMinDPaux = 0
	 * baMinDPmain = 0
	 * baMaxPCIe = 30
	 * Remaining Buffers = Total - (CP + DP + Reserve)
	 * Remaining Buffers = 120 - (2 + (2 * 0) + 2 + 6 + 1) = 109
	 * PCIe Credits = Min(Remaining Buffers, baMaxPCIe)
	 * PCIe Credits = Min(109, 30) = 30
	 */
	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(host), 0);
	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(dev), 0);

	down = &host->ports[8];
	up = &dev->ports[9];
	tunnel = tb_tunnel_alloc_pci(NULL, up, down);
	KUNIT_ASSERT_TRUE(test, tunnel != NULL);
	KUNIT_ASSERT_EQ(test, tunnel->npaths, (size_t)2);

	/* PCIe downstream path */
	path = tunnel->paths[0];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	tb_test_check_path_fc(test, path, false);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].initial_credits, 30U);

	/* PCIe upstream path */
	path = tunnel->paths[1];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	tb_test_check_path_fc(test, path, false);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].initial_credits, 64U);

	tb_tunnel_put(tunnel);

	usb4_switch_free_credit_pools(dev);
	usb4_switch_free_credit_pools(host);
}

static void tb_test_credit_alloc_dp(struct kunit *test)
{
	struct tb_switch *host, *dev;
	struct tb_port *in, *out;
	struct tb_tunnel *tunnel;
	struct tb_path *path;

	host = alloc_host_usb4(test);
	dev = alloc_dev_usb4(test, host, 0x1, true);

	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(host), 0);
	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(dev), 0);

	in = &host->ports[5];
	out = &dev->ports[14];

	tunnel = tb_tunnel_alloc_dp(NULL, in, out, 1, 0, 0,
				    tb_test_dp_tunnel_active);
	KUNIT_ASSERT_NOT_NULL(test, tunnel);
	KUNIT_ASSERT_EQ(test, tunnel->npaths, (size_t)3);

	/* Video (main) path */
	path = tunnel->paths[0];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	tb_test_check_path_nfc(test, path);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].nfc_credits, 18U);
	KUNIT_EXPECT_EQ(test, path->hops[1].initial_credits, 0U);

	/* AUX TX */
	path = tunnel->paths[1];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	tb_test_check_path_fc(test, path, false);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].initial_credits, 1U);

	/* AUX RX */
	path = tunnel->paths[2];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	tb_test_check_path_fc(test, path, false);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].initial_credits, 1U);

	tb_tunnel_put(tunnel);

	usb4_switch_free_credit_pools(dev);
	usb4_switch_free_credit_pools(host);
}

static void tb_test_credit_alloc_usb3(struct kunit *test)
{
	struct tb_switch *host, *dev;
	struct tb_port *up, *down;
	struct tb_tunnel *tunnel;
	struct tb_path *path;

	host = alloc_host_usb4(test);
	dev = alloc_dev_usb4(test, host, 0x1, true);

	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(host), 0);
	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(dev), 0);

	down = &host->ports[12];
	up = &dev->ports[16];
	tunnel = tb_tunnel_alloc_usb3(NULL, up, down, 0, 0);
	KUNIT_ASSERT_NOT_NULL(test, tunnel);
	KUNIT_ASSERT_EQ(test, tunnel->npaths, (size_t)2);

	path = tunnel->paths[0];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	tb_test_check_path_fc(test, path, false);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].initial_credits, 14U);

	path = tunnel->paths[1];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	tb_test_check_path_fc(test, path, false);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].initial_credits, 32U);

	tb_tunnel_put(tunnel);

	usb4_switch_free_credit_pools(dev);
	usb4_switch_free_credit_pools(host);
}

static void tb_test_credit_alloc_usb3_reserve(struct kunit *test)
{
	unsigned int host_used, dev_used;
	struct tb_port *host_port, *dev_port;
	struct tb_switch *host, *dev;
	struct tb_tunnel *tunnel;
	int i;

	host = alloc_host_usb4(test);
	dev = alloc_dev_usb4(test, host, 0x1, true);

	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(host), 0);
	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(dev), 0);

	host_port = &host->ports[1];
	dev_port = &dev->ports[1];
	host_used = tb_test_common_used(host_port);
	dev_used = tb_test_common_used(dev_port);

	tb_test_check_reserve(test, host_port, USB4_CREDIT_POOL_USB3, 2,
			      host_used);
	tb_test_check_reserve(test, dev_port, USB4_CREDIT_POOL_USB3, 2,
			      dev_used);

	/* The second round makes sure the release put everything back */
	for (i = 0; i < 2; i++) {
		tunnel = tb_tunnel_alloc_usb3(NULL, &dev->ports[16],
					      &host->ports[12], 0, 0);
		KUNIT_ASSERT_NOT_NULL(test, tunnel);
		KUNIT_ASSERT_EQ(test, tunnel->npaths, (size_t)2);
		KUNIT_ASSERT_PTR_EQ(test, tunnel->paths[0]->hops[1].in_port,
				    dev_port);
		KUNIT_ASSERT_PTR_EQ(test, tunnel->paths[1]->hops[1].in_port,
				    host_port);

		/*
		 * Both sides got their credits from the common pool so
		 * the USB3 reserves were returned there.
		 */
		tb_test_check_reserve(test, host_port, USB4_CREDIT_POOL_USB3, 0,
				      host_used - 2 + 32);
		tb_test_check_reserve(test, dev_port, USB4_CREDIT_POOL_USB3, 0,
				      dev_used - 2 + 14);

		tb_tunnel_put(tunnel);

		tb_test_check_reserve(test, host_port, USB4_CREDIT_POOL_USB3, 2,
				      host_used);
		tb_test_check_reserve(test, dev_port, USB4_CREDIT_POOL_USB3, 2,
				      dev_used);
	}

	usb4_switch_free_credit_pools(dev);
	usb4_switch_free_credit_pools(host);
}

static void tb_test_credit_alloc_dma(struct kunit *test)
{
	struct tb_switch *host, *dev;
	struct tb_port *nhi, *port;
	struct tb_tunnel *tunnel;
	struct tb_path *path;

	host = alloc_host_usb4(test);
	dev = alloc_dev_usb4(test, host, 0x1, true);

	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(host), 0);
	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(dev), 0);

	nhi = &host->ports[7];
	port = &dev->ports[3];

	tunnel = tb_tunnel_alloc_dma(NULL, nhi, 1, 1, port, 8, 8);
	KUNIT_ASSERT_NOT_NULL(test, tunnel);
	KUNIT_ASSERT_EQ(test, tunnel->npaths, (size_t)2);

	/* DMA RX */
	path = tunnel->paths[0];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	tb_test_check_path_fc(test, path, false);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 14U);
	KUNIT_EXPECT_EQ(test, path->hops[1].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].initial_credits, 14U);

	/* DMA TX */
	path = tunnel->paths[1];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	tb_test_check_path_fc(test, path, true);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].initial_credits, 14U);

	tb_tunnel_put(tunnel);

	usb4_switch_free_credit_pools(dev);
	usb4_switch_free_credit_pools(host);
}

static void tb_test_credit_alloc_dma_multiple(struct kunit *test)
{
	struct tb_tunnel *tunnel1, *tunnel2, *tunnel3, *tunnel4;
	struct tb_tunnel *tunnel5, *tunnel6;
	struct tb_switch *host, *dev;
	struct tb_port *nhi, *port;
	struct tb_path *path;

	host = alloc_host_br(test);
	dev = alloc_dev_usb4(test, host, 0x1, true);

	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(host), 0);
	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(dev), 0);

	nhi = &host->ports[7];
	port = &dev->ports[3];

	/*
	 * Create six DMA tunnels through the same ports. With the
	 * default reserved buffers we should be able to create five and
	 * the last one fails.
	 *
	 * For default host we have following buffers for DMA:
	 *
	 *   120 - (2 + 3 * (1 + 0) + 2 + 6 + 1) = 106
	 *
	 * For device we have following:
	 *
	 *  120 - (2 + 3 * (1 + 18) + 2 + 6 + 1) = 52
	 *
	 * For the first 3 tunnels we get the full 14 credits both
	 * directions.
	 *
	 * For the tunnel 4 we get 10 for the device ingres and 14 for
	 * the host ingress.
	 *
	 * For the tunnel 5 we get 1 for the device ingres and 14 for
	 * the host ingress.
	 *
	 * Tunnel 6 fails initially then we release tunnel 1 and then
	 * tunnel 6 gets full 14 for both sides.
	 */
	tunnel1 = tb_tunnel_alloc_dma(NULL, nhi, 1, 1, port, 8, 8);
	KUNIT_ASSERT_NOT_NULL(test, tunnel1);
	KUNIT_ASSERT_EQ(test, tunnel1->npaths, (size_t)2);

	path = tunnel1->paths[0];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	tb_test_check_path_fc(test, path, false);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 14U);
	KUNIT_EXPECT_EQ(test, path->hops[1].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].initial_credits, 14U);

	path = tunnel1->paths[1];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	tb_test_check_path_fc(test, path, true);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].initial_credits, 14U);

	tunnel2 = tb_tunnel_alloc_dma(NULL, nhi, 2, 2, port, 9, 9);
	KUNIT_ASSERT_NOT_NULL(test, tunnel2);
	KUNIT_ASSERT_EQ(test, tunnel2->npaths, (size_t)2);

	path = tunnel2->paths[0];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	tb_test_check_path_fc(test, path, false);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 14U);
	KUNIT_EXPECT_EQ(test, path->hops[1].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].initial_credits, 14U);

	path = tunnel2->paths[1];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	tb_test_check_path_fc(test, path, true);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].initial_credits, 14U);

	tunnel3 = tb_tunnel_alloc_dma(NULL, nhi, 3, 3, port, 10, 10);
	KUNIT_ASSERT_NOT_NULL(test, tunnel3);
	KUNIT_ASSERT_EQ(test, tunnel3->npaths, (size_t)2);

	path = tunnel3->paths[0];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	tb_test_check_path_fc(test, path, false);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 14U);
	KUNIT_EXPECT_EQ(test, path->hops[1].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].initial_credits, 14U);

	path = tunnel3->paths[1];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	tb_test_check_path_fc(test, path, true);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].initial_credits, 14U);

	tunnel4 = tb_tunnel_alloc_dma(NULL, nhi, 4, 4, port, 11, 11);
	KUNIT_ASSERT_NOT_NULL(test, tunnel4);
	KUNIT_ASSERT_EQ(test, tunnel4->npaths, (size_t)2);

	path = tunnel4->paths[0];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	tb_test_check_path_fc(test, path, false);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 4U);
	KUNIT_EXPECT_EQ(test, path->hops[1].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].initial_credits, 14U);

	path = tunnel4->paths[1];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	tb_test_check_path_fc(test, path, true);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].initial_credits, 10U);

	tunnel5 = tb_tunnel_alloc_dma(NULL, nhi, 5, 5, port, 12, 12);
	KUNIT_ASSERT_NOT_NULL(test, tunnel5);
	KUNIT_ASSERT_EQ(test, tunnel5->npaths, (size_t)2);

	path = tunnel5->paths[0];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	tb_test_check_path_fc(test, path, false);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 1U);
	KUNIT_EXPECT_EQ(test, path->hops[1].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].initial_credits, 14U);

	path = tunnel5->paths[1];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	tb_test_check_path_fc(test, path, true);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].initial_credits, 1U);

	tunnel6 = tb_tunnel_alloc_dma(NULL, nhi, 6, 6, port, 13, 13);
	KUNIT_ASSERT_NULL(test, tunnel6);

	tb_tunnel_put(tunnel1);

	tunnel6 = tb_tunnel_alloc_dma(NULL, nhi, 6, 6, port, 13, 13);
	KUNIT_ASSERT_NOT_NULL(test, tunnel6);
	KUNIT_ASSERT_EQ(test, tunnel6->npaths, (size_t)2);

	path = tunnel6->paths[0];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	tb_test_check_path_fc(test, path, false);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 14U);
	KUNIT_EXPECT_EQ(test, path->hops[1].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].initial_credits, 14U);

	path = tunnel6->paths[1];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	tb_test_check_path_fc(test, path, true);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].initial_credits, 14U);

	tb_tunnel_put(tunnel6);
	tb_tunnel_put(tunnel5);
	tb_tunnel_put(tunnel4);
	tb_tunnel_put(tunnel3);
	tb_tunnel_put(tunnel2);

	usb4_switch_free_credit_pools(dev);
	usb4_switch_free_credit_pools(host);
}

static void tb_switch_enable_shared_buffering(struct tb_switch *sw)
{
	struct tb_port *port;

	tb_switch_for_each_port(sw, port) {
		if (tb_port_is_null(port))
			port->shared_buffering = true;
	}
}

static void tb_switch_disable_shared_buffering(struct tb_switch *sw)
{
	struct tb_port *port;

	tb_switch_for_each_port(sw, port)
		port->shared_buffering = false;
}

static void tb_test_check_hop(struct kunit *test, const struct tb_path_hop *hop,
			      unsigned int initial_credits, bool ingress_shared,
			      bool egress_shared)
{
	KUNIT_EXPECT_EQ(test, hop->nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, hop->initial_credits, initial_credits);
	KUNIT_EXPECT_EQ(test, hop->ingress_shared_buffer, ingress_shared);
	KUNIT_EXPECT_EQ(test, hop->egress_shared_buffer, egress_shared);
}

static void tb_test_check_shared(struct kunit *test, const struct tb_port *port,
				 unsigned int shared_credits,
				 unsigned int shared_users)
{
	KUNIT_EXPECT_EQ(test, port->shared_credits, shared_credits);
	KUNIT_EXPECT_EQ(test, port->shared_users, shared_users);
}

static void tb_test_check_dma_tunnel(struct kunit *test,
				     const struct tb_tunnel *tunnel,
				     unsigned int ingress_dev,
				     unsigned int ingress_host,
				     unsigned int egress_dev, bool shared)
{
	const struct tb_path *path;

	KUNIT_ASSERT_NOT_NULL(test, tunnel);
	KUNIT_ASSERT_EQ(test, tunnel->npaths, (size_t)2);

	/* DMA RX */
	path = tunnel->paths[0];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	tb_test_check_hop(test, &path->hops[0], ingress_dev, false, shared);
	tb_test_check_hop(test, &path->hops[1], ingress_host, shared, false);
	tb_test_check_path_fc(test, path, false);

	/* DMA TX */
	path = tunnel->paths[1];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	tb_test_check_hop(test, &path->hops[0], 0, false, shared);
	tb_test_check_hop(test, &path->hops[1], egress_dev, shared, false);
	tb_test_check_path_fc(test, path, true);
}

static void tb_test_credit_alloc_dma_shared(struct kunit *test)
{
	struct tb_switch *host, *dev;
	struct tb_port *nhi, *port;
	struct tb_tunnel *tunnel;

	host = alloc_host_usb4(test);
	dev = alloc_dev_usb4(test, host, 0x1, true);

	tb_switch_enable_shared_buffering(host);
	tb_switch_enable_shared_buffering(dev);

	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(host), 0);
	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(dev), 0);

	nhi = &host->ports[7];
	port = &dev->ports[3];

	/*
	 * The link between the host and the device uses shared
	 * buffering in both directions. The device ingress lane adapter
	 * (port 3) is not part of the link so it uses dedicated
	 * buffers.
	 */
	tunnel = tb_tunnel_alloc_dma(NULL, nhi, 1, 1, port, 8, 8);
	tb_test_check_dma_tunnel(test, tunnel, 14, 14, 14, true);

	tb_test_check_shared(test, &host->ports[1], 14, 1);
	tb_test_check_shared(test, &dev->ports[1], 14, 1);
	tb_test_check_shared(test, &dev->ports[3], 0, 0);

	tb_tunnel_put(tunnel);

	tb_test_check_shared(test, &host->ports[1], 0, 0);
	tb_test_check_shared(test, &dev->ports[1], 0, 0);

	usb4_switch_free_credit_pools(dev);
	usb4_switch_free_credit_pools(host);
}

static void tb_test_credit_alloc_dma_multiple_shared(struct kunit *test)
{
	struct tb_tunnel *tunnel1, *tunnel2, *tunnel3, *tunnel4;
	struct tb_tunnel *tunnel5, *tunnel6;
	struct tb_switch *host, *dev;
	struct tb_port *nhi, *port;

	host = alloc_host_br(test);
	dev = alloc_dev_usb4(test, host, 0x1, true);

	tb_switch_enable_shared_buffering(host);
	tb_switch_enable_shared_buffering(dev);

	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(host), 0);
	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(dev), 0);

	nhi = &host->ports[7];
	port = &dev->ports[3];

	/*
	 * Same as tb_test_credit_alloc_dma_multiple() but intra-domain
	 * links use shared buffering so they get the full credits. The
	 * dev ingress port (3) is still using dedicated for the
	 * inter-domain link (and runs out of credits the same way).
	 */
	tunnel1 = tb_tunnel_alloc_dma(NULL, nhi, 1, 1, port, 8, 8);
	tb_test_check_dma_tunnel(test, tunnel1, 14, 14, 14, true);
	tunnel2 = tb_tunnel_alloc_dma(NULL, nhi, 2, 2, port, 9, 9);
	tb_test_check_dma_tunnel(test, tunnel2, 14, 14, 14, true);
	tunnel3 = tb_tunnel_alloc_dma(NULL, nhi, 3, 3, port, 10, 10);
	tb_test_check_dma_tunnel(test, tunnel3, 14, 14, 14, true);
	tunnel4 = tb_tunnel_alloc_dma(NULL, nhi, 4, 4, port, 11, 11);
	tb_test_check_dma_tunnel(test, tunnel4, 4, 14, 14, true);
	tunnel5 = tb_tunnel_alloc_dma(NULL, nhi, 5, 5, port, 12, 12);
	tb_test_check_dma_tunnel(test, tunnel5, 1, 14, 14, true);

	tb_test_check_shared(test, &host->ports[1], 14, 5);
	tb_test_check_shared(test, &dev->ports[1], 14, 5);

	/*
	 * This fails at the first hop of the RX path, before any of the
	 * shared buffers are allocated. Releasing the failed tunnel
	 * must not drop the users of the shared buffers.
	 */
	tunnel6 = tb_tunnel_alloc_dma(NULL, nhi, 6, 6, port, 13, 13);
	KUNIT_ASSERT_NULL(test, tunnel6);

	tb_test_check_shared(test, &host->ports[1], 14, 5);
	tb_test_check_shared(test, &dev->ports[1], 14, 5);

	tb_tunnel_put(tunnel1);

	tb_test_check_shared(test, &host->ports[1], 14, 4);
	tb_test_check_shared(test, &dev->ports[1], 14, 4);

	tunnel6 = tb_tunnel_alloc_dma(NULL, nhi, 6, 6, port, 13, 13);
	tb_test_check_dma_tunnel(test, tunnel6, 14, 14, 14, true);

	tb_test_check_shared(test, &host->ports[1], 14, 5);
	tb_test_check_shared(test, &dev->ports[1], 14, 5);

	tb_tunnel_put(tunnel6);
	tb_tunnel_put(tunnel5);
	tb_tunnel_put(tunnel4);
	tb_tunnel_put(tunnel3);
	tb_tunnel_put(tunnel2);

	tb_test_check_shared(test, &host->ports[1], 0, 0);
	tb_test_check_shared(test, &dev->ports[1], 0, 0);

	/*
	 * All the shared buffers must have been returned to the common
	 * pool so with dedicated buffering we should get the same
	 * allocation as in tb_test_credit_alloc_dma_multiple().
	 */
	tb_switch_disable_shared_buffering(host);
	tb_switch_disable_shared_buffering(dev);

	tunnel1 = tb_tunnel_alloc_dma(NULL, nhi, 1, 1, port, 8, 8);
	tb_test_check_dma_tunnel(test, tunnel1, 14, 14, 14, false);
	tunnel2 = tb_tunnel_alloc_dma(NULL, nhi, 2, 2, port, 9, 9);
	tb_test_check_dma_tunnel(test, tunnel2, 14, 14, 14, false);
	tunnel3 = tb_tunnel_alloc_dma(NULL, nhi, 3, 3, port, 10, 10);
	tb_test_check_dma_tunnel(test, tunnel3, 14, 14, 14, false);
	tunnel4 = tb_tunnel_alloc_dma(NULL, nhi, 4, 4, port, 11, 11);
	tb_test_check_dma_tunnel(test, tunnel4, 4, 14, 10, false);
	tunnel5 = tb_tunnel_alloc_dma(NULL, nhi, 5, 5, port, 12, 12);
	tb_test_check_dma_tunnel(test, tunnel5, 1, 14, 1, false);
	tunnel6 = tb_tunnel_alloc_dma(NULL, nhi, 6, 6, port, 13, 13);
	KUNIT_ASSERT_NULL(test, tunnel6);

	tb_tunnel_put(tunnel5);
	tb_tunnel_put(tunnel4);
	tb_tunnel_put(tunnel3);
	tb_tunnel_put(tunnel2);
	tb_tunnel_put(tunnel1);

	usb4_switch_free_credit_pools(dev);
	usb4_switch_free_credit_pools(host);
}

static void tb_test_credit_alloc_dma_shared_partial(struct kunit *test)
{
	struct tb_tunnel *tunnel1, *tunnel2, *tunnel3, *tunnel4;
	struct tb_tunnel *tunnel5;
	struct tb_switch *host, *dev;
	struct tb_port *nhi, *port;

	host = alloc_host_br(test);
	dev = alloc_dev_usb4(test, host, 0x1, true);

	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(host), 0);
	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(dev), 0);

	nhi = &host->ports[7];
	port = &dev->ports[3];

	/*
	 * First take most of the device upstream port common pool
	 * with dedicated buffers. This leaves 52 - 3 * 14 = 10 credits
	 * there.
	 */
	tunnel1 = tb_tunnel_alloc_dma(NULL, nhi, 1, 1, port, 8, 8);
	tb_test_check_dma_tunnel(test, tunnel1, 14, 14, 14, false);
	tunnel2 = tb_tunnel_alloc_dma(NULL, nhi, 2, 2, port, 9, 9);
	tb_test_check_dma_tunnel(test, tunnel2, 14, 14, 14, false);
	tunnel3 = tb_tunnel_alloc_dma(NULL, nhi, 3, 3, port, 10, 10);
	tb_test_check_dma_tunnel(test, tunnel3, 14, 14, 14, false);

	/*
	 * Now enable shared buffering. The host side still has plenty
	 * so it gets 14 shared buffers but the device side only gets
	 * the remaining 10 and the path cannot use more than that.
	 */
	tb_switch_enable_shared_buffering(host);
	tb_switch_enable_shared_buffering(dev);

	tunnel4 = tb_tunnel_alloc_dma(NULL, nhi, 4, 4, port, 11, 11);
	tb_test_check_dma_tunnel(test, tunnel4, 4, 14, 10, true);

	tb_test_check_shared(test, &host->ports[1], 14, 1);
	tb_test_check_shared(test, &dev->ports[1], 10, 1);

	/* This one joins the existing shared buffers */
	tunnel5 = tb_tunnel_alloc_dma(NULL, nhi, 5, 5, port, 12, 12);
	tb_test_check_dma_tunnel(test, tunnel5, 1, 14, 10, true);

	tb_test_check_shared(test, &host->ports[1], 14, 2);
	tb_test_check_shared(test, &dev->ports[1], 10, 2);

	tb_tunnel_put(tunnel4);

	tb_test_check_shared(test, &host->ports[1], 14, 1);
	tb_test_check_shared(test, &dev->ports[1], 10, 1);

	tb_tunnel_put(tunnel5);

	tb_test_check_shared(test, &host->ports[1], 0, 0);
	tb_test_check_shared(test, &dev->ports[1], 0, 0);

	/*
	 * The 10 credits must be back in the device common pool so the
	 * dedicated allocation continues as in
	 * tb_test_credit_alloc_dma_multiple().
	 */
	tb_switch_disable_shared_buffering(host);
	tb_switch_disable_shared_buffering(dev);

	tunnel4 = tb_tunnel_alloc_dma(NULL, nhi, 4, 4, port, 11, 11);
	tb_test_check_dma_tunnel(test, tunnel4, 4, 14, 10, false);
	tunnel5 = tb_tunnel_alloc_dma(NULL, nhi, 5, 5, port, 12, 12);
	tb_test_check_dma_tunnel(test, tunnel5, 1, 14, 1, false);

	tb_tunnel_put(tunnel5);
	tb_tunnel_put(tunnel4);
	tb_tunnel_put(tunnel3);
	tb_tunnel_put(tunnel2);
	tb_tunnel_put(tunnel1);

	usb4_switch_free_credit_pools(dev);
	usb4_switch_free_credit_pools(host);
}

static void tb_test_credit_alloc_dma_shared_reserved(struct kunit *test)
{
	struct tb_tunnel *tunnel1, *tunnel2, *tunnel3, *tunnel4;
	struct tb_tunnel *tunnel5, *tunnel6;
	struct usb4_credit_pool *common, *dma;
	struct tb_port *nhi, *port, *up;
	struct tb_switch *host, *dev;
	unsigned int common_used;

	host = alloc_host_br(test);
	dev = alloc_dev_usb4(test, host, 0x1, true);

	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(host), 0);
	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(dev), 0);

	nhi = &host->ports[7];
	port = &dev->ports[3];
	up = &dev->ports[1];
	common = &up->credit_pool[USB4_CREDIT_POOL_COMMON];
	dma = &up->credit_pool[USB4_CREDIT_POOL_DMA];

	tunnel1 = tb_tunnel_alloc_dma(NULL, nhi, 1, 1, port, 8, 8);
	tb_test_check_dma_tunnel(test, tunnel1, 14, 14, 14, false);
	tunnel2 = tb_tunnel_alloc_dma(NULL, nhi, 2, 2, port, 9, 9);
	tb_test_check_dma_tunnel(test, tunnel2, 14, 14, 14, false);
	tunnel3 = tb_tunnel_alloc_dma(NULL, nhi, 3, 3, port, 10, 10);
	tb_test_check_dma_tunnel(test, tunnel3, 14, 14, 14, false);
	tunnel4 = tb_tunnel_alloc_dma(NULL, nhi, 4, 4, port, 11, 11);
	tb_test_check_dma_tunnel(test, tunnel4, 4, 14, 10, false);

	KUNIT_EXPECT_EQ(test, usb4_credit_pool_available(common), 0U);
	KUNIT_EXPECT_EQ(test, usb4_credit_pool_used(dma), 0U);
	common_used = usb4_credit_pool_used(common);

	tb_switch_enable_shared_buffering(host);
	tb_switch_enable_shared_buffering(dev);

	/*
	 * The common pool of the device upstream port is exhausted so
	 * the shared buffers get the minimum from the DMA pool, same as
	 * the dedicated buffers would.
	 */
	tunnel5 = tb_tunnel_alloc_dma(NULL, nhi, 5, 5, port, 12, 12);
	tb_test_check_dma_tunnel(test, tunnel5, 1, 14, 1, true);
	tb_test_check_shared(test, up, 1, 1);
	KUNIT_EXPECT_PTR_EQ(test, up->shared_pool, dma);
	KUNIT_EXPECT_PTR_EQ(test, tunnel5->paths[1]->hops[1].credit_pool, dma);
	KUNIT_EXPECT_EQ(test, usb4_credit_pool_used(dma), 1U);

	/* Port 3 has run out so this one goes through port 5 instead */
	tunnel6 = tb_tunnel_alloc_dma(NULL, nhi, 6, 6, &dev->ports[5], 8, 8);
	tb_test_check_dma_tunnel(test, tunnel6, 14, 14, 1, true);
	tb_test_check_shared(test, up, 1, 2);
	KUNIT_EXPECT_PTR_EQ(test, tunnel6->paths[1]->hops[1].credit_pool, dma);
	KUNIT_EXPECT_EQ(test, usb4_credit_pool_used(dma), 1U);

	/*
	 * Release the tunnel that allocated the shared buffers first so
	 * that the joiner returns them.
	 */
	tb_tunnel_put(tunnel5);
	tb_test_check_shared(test, up, 1, 1);
	KUNIT_EXPECT_EQ(test, usb4_credit_pool_used(dma), 1U);

	tb_tunnel_put(tunnel6);
	tb_test_check_shared(test, up, 0, 0);
	KUNIT_EXPECT_NULL(test, up->shared_pool);
	KUNIT_EXPECT_EQ(test, usb4_credit_pool_used(dma), 0U);
	KUNIT_EXPECT_EQ(test, usb4_credit_pool_used(common), common_used);

	tb_tunnel_put(tunnel4);
	tb_tunnel_put(tunnel3);
	tb_tunnel_put(tunnel2);
	tb_tunnel_put(tunnel1);

	usb4_switch_free_credit_pools(dev);
	usb4_switch_free_credit_pools(host);
}

static void tb_test_credit_alloc_dma_shared_mixed(struct kunit *test)
{
	struct tb_switch *host, *dev1, *dev2;
	struct tb_port *nhi, *port;
	struct tb_tunnel *tunnel;
	struct tb_path *path;

	/*
	 * Host <-> Dev1 link supports shared buffering but Dev1 <-> Dev2
	 * does not because Dev2 lacks support so that link must use
	 * dedicated buffers.
	 */
	host = alloc_host_usb4(test);
	dev1 = alloc_dev_usb4(test, host, 0x1, true);
	dev2 = alloc_dev_usb4(test, dev1, 0x301, true);

	tb_switch_enable_shared_buffering(host);
	tb_switch_enable_shared_buffering(dev1);

	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(host), 0);
	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(dev1), 0);
	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(dev2), 0);

	nhi = &host->ports[7];
	port = &dev2->ports[3];

	tunnel = tb_tunnel_alloc_dma(NULL, nhi, 1, 1, port, 8, 8);
	KUNIT_ASSERT_NOT_NULL(test, tunnel);
	KUNIT_ASSERT_EQ(test, tunnel->npaths, (size_t)2);

	/* DMA RX */
	path = tunnel->paths[0];
	KUNIT_ASSERT_EQ(test, path->path_length, 3);
	tb_test_check_hop(test, &path->hops[0], 14, false, false);
	tb_test_check_hop(test, &path->hops[1], 14, false, true);
	tb_test_check_hop(test, &path->hops[2], 14, true, false);
	tb_test_check_path_fc(test, path, false);

	/* DMA TX */
	path = tunnel->paths[1];
	KUNIT_ASSERT_EQ(test, path->path_length, 3);
	tb_test_check_hop(test, &path->hops[0], 0, false, true);
	tb_test_check_hop(test, &path->hops[1], 14, true, false);
	tb_test_check_hop(test, &path->hops[2], 14, false, false);
	tb_test_check_path_fc(test, path, true);

	tb_test_check_shared(test, &host->ports[1], 14, 1);
	tb_test_check_shared(test, &dev1->ports[1], 14, 1);
	tb_test_check_shared(test, &dev1->ports[3], 0, 0);
	tb_test_check_shared(test, &dev2->ports[1], 0, 0);

	tb_tunnel_put(tunnel);

	tb_test_check_shared(test, &host->ports[1], 0, 0);
	tb_test_check_shared(test, &dev1->ports[1], 0, 0);

	usb4_switch_free_credit_pools(dev2);
	usb4_switch_free_credit_pools(dev1);
	usb4_switch_free_credit_pools(host);
}

static void tb_test_credit_alloc_dma_shared_no_credit_allocation(struct kunit *test)
{
	struct tb_switch *host, *dev;
	struct tb_port *nhi, *port;
	struct tb_tunnel *tunnel;
	struct tb_path *path;

	host = alloc_host_usb4(test);
	dev = alloc_dev_usb4(test, host, 0x1, true);
	dev->credit_allocation = false;

	tb_switch_enable_shared_buffering(host);
	tb_switch_enable_shared_buffering(dev);

	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(host), 0);
	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(dev), 0);

	nhi = &host->ports[7];
	port = &dev->ports[3];

	/*
	 * Shared buffering needs the credit allocation so only the
	 * host ingress (RX path) can use shared buffers. The device
	 * ingress uses the fixed dedicated credits.
	 */
	tunnel = tb_tunnel_alloc_dma(NULL, nhi, 1, 1, port, 8, 8);
	KUNIT_ASSERT_NOT_NULL(test, tunnel);
	KUNIT_ASSERT_EQ(test, tunnel->npaths, (size_t)2);

	/* DMA RX */
	path = tunnel->paths[0];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	tb_test_check_hop(test, &path->hops[0], 6, false, true);
	tb_test_check_hop(test, &path->hops[1], 14, true, false);
	tb_test_check_path_fc(test, path, false);

	/* DMA TX */
	path = tunnel->paths[1];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	tb_test_check_hop(test, &path->hops[0], 0, false, false);
	tb_test_check_hop(test, &path->hops[1], 14, false, false);
	tb_test_check_path_fc(test, path, true);

	tb_test_check_shared(test, &host->ports[1], 14, 1);
	tb_test_check_shared(test, &dev->ports[1], 0, 0);

	tb_tunnel_put(tunnel);

	tb_test_check_shared(test, &host->ports[1], 0, 0);

	usb4_switch_free_credit_pools(dev);
	usb4_switch_free_credit_pools(host);
}

static void tb_test_credit_alloc_shared_hop(struct kunit *test)
{
	struct tb_path_hop hop1 = {}, hop2 = {}, hop3 = {};
	struct tb_switch *host;
	struct tb_port *port;

	host = alloc_host_usb4(test);
	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(host), 0);

	port = &host->ports[1];

	/* Shared without dedicated buffers (PCA is not used) */
	hop1.in_port = port;
	KUNIT_ASSERT_EQ(test, tb_hop_alloc_credits(&hop1, TB_CREDITS_DMA,
						   TB_HOP_ISE), 0);
	KUNIT_EXPECT_EQ(test, hop1.initial_credits, 0U);
	KUNIT_EXPECT_EQ(test, hop1.nfc_credits, 0U);
	KUNIT_EXPECT_FALSE(test, hop1.ingress_fc_enable);
	KUNIT_EXPECT_TRUE(test, hop1.ingress_shared_buffer);
	tb_test_check_shared(test, port, 14, 1);

	/* Restricted shared joins the same shared buffers */
	hop2.in_port = port;
	KUNIT_ASSERT_EQ(test, tb_hop_alloc_credits(&hop2, TB_CREDITS_DMA,
						   TB_HOP_IFC | TB_HOP_ISE), 0);
	KUNIT_EXPECT_EQ(test, hop2.initial_credits, 14U);
	KUNIT_EXPECT_EQ(test, hop2.nfc_credits, 0U);
	KUNIT_EXPECT_TRUE(test, hop2.ingress_fc_enable);
	KUNIT_EXPECT_TRUE(test, hop2.ingress_shared_buffer);
	tb_test_check_shared(test, port, 14, 2);

	/* Releasing hop that was never allocated is a no-op */
	hop3.in_port = port;
	hop3.ingress_shared_buffer = true;
	tb_hop_release_credits(&hop3);
	tb_test_check_shared(test, port, 14, 2);

	tb_hop_release_credits(&hop1);
	tb_test_check_shared(test, port, 14, 1);
	tb_hop_release_credits(&hop2);
	tb_test_check_shared(test, port, 0, 0);
	KUNIT_EXPECT_EQ(test, hop2.initial_credits, 0U);

	usb4_switch_free_credit_pools(host);
}

/* Same as what tb_port_configure_xdomain() does for the credit pools */
static void tb_test_connect_xdomain(struct kunit *test, struct tb_port *port)
{
	port->xdomain = kunit_kzalloc(test, sizeof(*port->xdomain), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, port->xdomain);
	usb4_port_update_credit_pools(port);
}

static unsigned int tb_test_dma_credits_used(const struct tb_port *port)
{
	return usb4_credit_pool_used(&port->credit_pool[USB4_CREDIT_POOL_COMMON]);
}

static void tb_test_credit_alloc_dma_lane2lane(struct kunit *test)
{
	struct tb_port *src_port, *dst_port;
	struct tb_switch *host, *dev;
	struct tb_tunnel *tunnel;
	struct tb_path *path;

	host = alloc_host_usb4(test);
	dev = alloc_dev_usb4(test, host, 0x3, true);

	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(host), 0);
	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(dev), 0);

	src_port = &host->ports[1];
	dst_port = &dev->ports[3];

	tb_test_connect_xdomain(test, src_port);
	tb_test_connect_xdomain(test, dst_port);

	tunnel = tb_tunnel_alloc_dma(NULL, src_port, 8, 8, dst_port, 8, 8);
	KUNIT_ASSERT_NOT_NULL(test, tunnel);
	KUNIT_ASSERT_EQ(test, tunnel->npaths, (size_t)2);

	/*
	 * Both directions are treated the same way. The first hop is the
	 * lane adapter facing the remote host so all its buffers are
	 * available for DMA, the rest are allocated from the intermediate
	 * hops. Both paths end to a lane adapter so flow control is
	 * enabled on egress of every hop.
	 */
	path = tunnel->paths[0];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	tb_test_check_path_fc(test, path, true);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 14U);
	KUNIT_EXPECT_EQ(test, path->hops[1].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].initial_credits, 14U);

	path = tunnel->paths[1];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	tb_test_check_path_fc(test, path, true);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 14U);
	KUNIT_EXPECT_EQ(test, path->hops[1].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].initial_credits, 14U);

	tb_tunnel_put(tunnel);

	usb4_switch_free_credit_pools(dev);
	usb4_switch_free_credit_pools(host);
}

static void tb_test_credit_alloc_dma_lane2lane_multiple(struct kunit *test)
{
	struct tb_tunnel *tunnel1, *tunnel2, *tunnel3, *tunnel4, *tunnel5;
	struct tb_port *src_port, *dst_port;
	struct tb_tunnel *tunnel6;
	struct tb_switch *host;
	struct tb_path *path;

	host = alloc_host_usb4(test);

	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(host), 0);

	src_port = &host->ports[1];
	dst_port = &host->ports[3];

	tb_test_connect_xdomain(test, src_port);
	tb_test_connect_xdomain(test, dst_port);

	/*
	 * Couple the two hosts connected to lane adapters 1 and 3 several
	 * times, each coupling using different HopIDs.
	 *
	 * Neither lane adapter tunnels other protocols so all their
	 * buffers except the ones reserved for control traffic stay in
	 * the common pool:
	 *
	 *   60 - 2 = 58
	 *
	 * Each coupling takes 14 of those from both adapters, so the first
	 * four get what they asked for, the fifth gets the remaining 2 and
	 * after that we run out of buffers.
	 */
	tunnel1 = tb_tunnel_alloc_dma(NULL, src_port, 8, 8, dst_port, 8, 8);
	KUNIT_ASSERT_NOT_NULL(test, tunnel1);
	KUNIT_ASSERT_EQ(test, tunnel1->npaths, (size_t)2);

	path = tunnel1->paths[0];
	KUNIT_ASSERT_EQ(test, path->path_length, 1);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 14U);

	path = tunnel1->paths[1];
	KUNIT_ASSERT_EQ(test, path->path_length, 1);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 14U);

	tunnel2 = tb_tunnel_alloc_dma(NULL, src_port, 9, 9, dst_port, 9, 9);
	KUNIT_ASSERT_NOT_NULL(test, tunnel2);
	tunnel3 = tb_tunnel_alloc_dma(NULL, src_port, 10, 10, dst_port, 10, 10);
	KUNIT_ASSERT_NOT_NULL(test, tunnel3);
	tunnel4 = tb_tunnel_alloc_dma(NULL, src_port, 11, 11, dst_port, 11, 11);
	KUNIT_ASSERT_NOT_NULL(test, tunnel4);

	path = tunnel4->paths[0];
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 14U);
	path = tunnel4->paths[1];
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 14U);

	/* Both adapters have now handed out 4 * 14 = 56 of their 58 */
	KUNIT_EXPECT_EQ(test, tb_test_dma_credits_used(src_port), 56U);
	KUNIT_EXPECT_EQ(test, tb_test_dma_credits_used(dst_port), 56U);

	/* The fifth one has to make do with what is left */
	tunnel5 = tb_tunnel_alloc_dma(NULL, src_port, 12, 12, dst_port, 12, 12);
	KUNIT_ASSERT_NOT_NULL(test, tunnel5);

	path = tunnel5->paths[0];
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 2U);
	path = tunnel5->paths[1];
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 2U);

	KUNIT_EXPECT_EQ(test, tb_test_dma_credits_used(src_port), 58U);
	KUNIT_EXPECT_EQ(test, tb_test_dma_credits_used(dst_port), 58U);

	/* And the sixth one no longer fits */
	tunnel6 = tb_tunnel_alloc_dma(NULL, src_port, 13, 13, dst_port, 13, 13);
	KUNIT_ASSERT_NULL(test, tunnel6);

	/* Releasing the first one makes room for another */
	tb_tunnel_put(tunnel1);
	KUNIT_EXPECT_EQ(test, tb_test_dma_credits_used(src_port), 44U);
	KUNIT_EXPECT_EQ(test, tb_test_dma_credits_used(dst_port), 44U);

	tunnel1 = tb_tunnel_alloc_dma(NULL, src_port, 13, 13, dst_port, 13, 13);
	KUNIT_ASSERT_NOT_NULL(test, tunnel1);

	path = tunnel1->paths[0];
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 14U);
	path = tunnel1->paths[1];
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 14U);

	tb_tunnel_put(tunnel5);
	tb_tunnel_put(tunnel4);
	tb_tunnel_put(tunnel3);
	tb_tunnel_put(tunnel2);
	tb_tunnel_put(tunnel1);

	KUNIT_EXPECT_EQ(test, tb_test_dma_credits_used(src_port), 0U);
	KUNIT_EXPECT_EQ(test, tb_test_dma_credits_used(dst_port), 0U);

	usb4_switch_free_credit_pools(host);
}

static struct tb_tunnel *TB_TEST_PCIE_TUNNEL(struct kunit *test,
			struct tb_switch *host, struct tb_switch *dev)
{
	struct tb_port *up, *down;
	struct tb_tunnel *pcie_tunnel;
	struct tb_path *path;

	down = &host->ports[8];
	up = &dev->ports[9];
	pcie_tunnel = tb_tunnel_alloc_pci(NULL, up, down);
	KUNIT_ASSERT_NOT_NULL(test, pcie_tunnel);
	KUNIT_ASSERT_EQ(test, pcie_tunnel->npaths, (size_t)2);

	path = pcie_tunnel->paths[0];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].initial_credits, 32U);

	path = pcie_tunnel->paths[1];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].initial_credits, 64U);

	return pcie_tunnel;
}

static struct tb_tunnel *TB_TEST_DP_TUNNEL1(struct kunit *test,
			struct tb_switch *host, struct tb_switch *dev)
{
	struct tb_port *in, *out;
	struct tb_tunnel *dp_tunnel1;
	struct tb_path *path;

	in = &host->ports[5];
	out = &dev->ports[13];
	dp_tunnel1 = tb_tunnel_alloc_dp(NULL, in, out, 1, 0, 0,
					tb_test_dp_tunnel_active);
	KUNIT_ASSERT_NOT_NULL(test, dp_tunnel1);
	KUNIT_ASSERT_EQ(test, dp_tunnel1->npaths, (size_t)3);

	path = dp_tunnel1->paths[0];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].nfc_credits, 18U);
	KUNIT_EXPECT_EQ(test, path->hops[1].initial_credits, 0U);

	path = dp_tunnel1->paths[1];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].initial_credits, 1U);

	path = dp_tunnel1->paths[2];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].initial_credits, 1U);

	return dp_tunnel1;
}

static struct tb_tunnel *TB_TEST_DP_TUNNEL2(struct kunit *test,
			struct tb_switch *host, struct tb_switch *dev)
{
	struct tb_port *in, *out;
	struct tb_tunnel *dp_tunnel2;
	struct tb_path *path;

	in = &host->ports[6];
	out = &dev->ports[14];
	dp_tunnel2 = tb_tunnel_alloc_dp(NULL, in, out, 1, 0, 0,
					tb_test_dp_tunnel_active);
	KUNIT_ASSERT_NOT_NULL(test, dp_tunnel2);
	KUNIT_ASSERT_EQ(test, dp_tunnel2->npaths, (size_t)3);

	path = dp_tunnel2->paths[0];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].nfc_credits, 18U);
	KUNIT_EXPECT_EQ(test, path->hops[1].initial_credits, 0U);

	path = dp_tunnel2->paths[1];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].initial_credits, 1U);

	path = dp_tunnel2->paths[2];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].initial_credits, 1U);

	return dp_tunnel2;
}

static struct tb_tunnel *TB_TEST_USB3_TUNNEL(struct kunit *test,
			struct tb_switch *host, struct tb_switch *dev)
{
	struct tb_port *up, *down;
	struct tb_tunnel *usb3_tunnel;
	struct tb_path *path;

	down = &host->ports[12];
	up = &dev->ports[16];
	usb3_tunnel = tb_tunnel_alloc_usb3(NULL, up, down, 0, 0);
	KUNIT_ASSERT_NOT_NULL(test, usb3_tunnel);
	KUNIT_ASSERT_EQ(test, usb3_tunnel->npaths, (size_t)2);

	path = usb3_tunnel->paths[0];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].initial_credits, 14U);

	path = usb3_tunnel->paths[1];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].initial_credits, 32U);

	return usb3_tunnel;
}

static struct tb_tunnel *TB_TEST_DMA_TUNNEL1(struct kunit *test,
			struct tb_switch *host, struct tb_switch *dev)
{
	struct tb_port *nhi, *port;
	struct tb_tunnel *dma_tunnel1;
	struct tb_path *path;

	nhi = &host->ports[7];
	port = &dev->ports[3];
	dma_tunnel1 = tb_tunnel_alloc_dma(NULL, nhi, 1, 1, port, 8, 8);
	KUNIT_ASSERT_NOT_NULL(test, dma_tunnel1);
	KUNIT_ASSERT_EQ(test, dma_tunnel1->npaths, (size_t)2);

	path = dma_tunnel1->paths[0];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 14U);
	KUNIT_EXPECT_EQ(test, path->hops[1].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].initial_credits, 14U);

	path = dma_tunnel1->paths[1];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].initial_credits, 14U);

	return dma_tunnel1;
}

static struct tb_tunnel *TB_TEST_DMA_TUNNEL2(struct kunit *test,
			struct tb_switch *host, struct tb_switch *dev)
{
	struct tb_port *nhi, *port;
	struct tb_tunnel *dma_tunnel2;
	struct tb_path *path;

	nhi = &host->ports[7];
	port = &dev->ports[3];
	dma_tunnel2 = tb_tunnel_alloc_dma(NULL, nhi, 2, 2, port, 9, 9);
	KUNIT_ASSERT_NOT_NULL(test, dma_tunnel2);
	KUNIT_ASSERT_EQ(test, dma_tunnel2->npaths, (size_t)2);

	path = dma_tunnel2->paths[0];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 14U);
	KUNIT_EXPECT_EQ(test, path->hops[1].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].initial_credits, 5U);

	path = dma_tunnel2->paths[1];
	KUNIT_ASSERT_EQ(test, path->path_length, 2);
	KUNIT_EXPECT_EQ(test, path->hops[0].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[0].initial_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].nfc_credits, 0U);
	KUNIT_EXPECT_EQ(test, path->hops[1].initial_credits, 14U);

	return dma_tunnel2;
}

static void tb_test_credit_alloc_all(struct kunit *test)
{
	struct tb_tunnel *pcie_tunnel, *dp_tunnel1, *dp_tunnel2, *usb3_tunnel;
	struct tb_tunnel *dma_tunnel1, *dma_tunnel2;
	struct tb_switch *host, *dev;

	/*
	 * Create PCIe, 2 x DP, USB 3.x and two DMA tunnels from host to
	 * device. Expectation is that all these can be established with
	 * the default credit allocation found in Intel hardware.
	 */

	host = alloc_host_usb4(test);
	dev = alloc_dev_usb4(test, host, 0x1, true);

	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(host), 0);
	KUNIT_ASSERT_EQ(test, usb4_switch_alloc_credit_pools(dev), 0);

	pcie_tunnel = TB_TEST_PCIE_TUNNEL(test, host, dev);
	dp_tunnel1 = TB_TEST_DP_TUNNEL1(test, host, dev);
	dp_tunnel2 = TB_TEST_DP_TUNNEL2(test, host, dev);
	usb3_tunnel = TB_TEST_USB3_TUNNEL(test, host, dev);
	/*
	 * PCIe and USB3 Gen X got their credits from the common pool so
	 * their minimum (6 + 2) is back there. After all the above we
	 * get for DMA:
	 *
	 *   120 - (2 + 2 * (1 + 0) + 1) - (32 + 64) = 19
	 *
	 * For device we have following:
	 *
	 *  120 - (2 + 2 * (1 + 18) + 1) - (14 + 32) = 33
	 */
	dma_tunnel1 = TB_TEST_DMA_TUNNEL1(test, host, dev);
	dma_tunnel2 = TB_TEST_DMA_TUNNEL2(test, host, dev);

	tb_tunnel_put(dma_tunnel2);
	tb_tunnel_put(dma_tunnel1);
	tb_tunnel_put(usb3_tunnel);
	tb_tunnel_put(dp_tunnel2);
	tb_tunnel_put(dp_tunnel1);
	tb_tunnel_put(pcie_tunnel);

	usb4_switch_free_credit_pools(dev);
	usb4_switch_free_credit_pools(host);
}

static const u32 root_directory[] = {
	0x55584401,	/* "UXD" v1 */
	0x00000018,	/* Root directory length */
	0x76656e64,	/* "vend" */
	0x6f726964,	/* "orid" */
	0x76000001,	/* "v" R 1 */
	0x00000a27,	/* Immediate value, ! Vendor ID */
	0x76656e64,	/* "vend" */
	0x6f726964,	/* "orid" */
	0x74000003,	/* "t" R 3 */
	0x0000001a,	/* Text leaf offset, (“Apple Inc.”) */
	0x64657669,	/* "devi" */
	0x63656964,	/* "ceid" */
	0x76000001,	/* "v" R 1 */
	0x0000000a,	/* Immediate value, ! Device ID */
	0x64657669,	/* "devi" */
	0x63656964,	/* "ceid" */
	0x74000003,	/* "t" R 3 */
	0x0000001d,	/* Text leaf offset, (“Macintosh”) */
	0x64657669,	/* "devi" */
	0x63657276,	/* "cerv" */
	0x76000001,	/* "v" R 1 */
	0x80000100,	/* Immediate value, Device Revision */
	0x6e657477,	/* "netw" */
	0x6f726b00,	/* "ork" */
	0x44000014,	/* "D" R 20 */
	0x00000021,	/* Directory data offset, (Network Directory) */
	0x4170706c,	/* "Appl" */
	0x6520496e,	/* "e In" */
	0x632e0000,	/* "c." ! */
	0x4d616369,	/* "Maci" */
	0x6e746f73,	/* "ntos" */
	0x68000000,	/* "h" */
	0x00000000,	/* padding */
	0xca8961c6,	/* Directory UUID, Network Directory */
	0x9541ce1c,	/* Directory UUID, Network Directory */
	0x5949b8bd,	/* Directory UUID, Network Directory */
	0x4f5a5f2e,	/* Directory UUID, Network Directory */
	0x70727463,	/* "prtc" */
	0x69640000,	/* "id" */
	0x76000001,	/* "v" R 1 */
	0x00000001,	/* Immediate value, Network Protocol ID */
	0x70727463,	/* "prtc" */
	0x76657273,	/* "vers" */
	0x76000001,	/* "v" R 1 */
	0x00000001,	/* Immediate value, Network Protocol Version */
	0x70727463,	/* "prtc" */
	0x72657673,	/* "revs" */
	0x76000001,	/* "v" R 1 */
	0x00000001,	/* Immediate value, Network Protocol Revision */
	0x70727463,	/* "prtc" */
	0x73746e73,	/* "stns" */
	0x76000001,	/* "v" R 1 */
	0x00000000,	/* Immediate value, Network Protocol Settings */
};

static const uuid_t network_dir_uuid =
	UUID_INIT(0xc66189ca, 0x1cce, 0x4195,
		  0xbd, 0xb8, 0x49, 0x59, 0x2e, 0x5f, 0x5a, 0x4f);

static void tb_test_property_parse(struct kunit *test)
{
	struct tb_property_dir *dir, *network_dir;
	struct tb_property *p;

	dir = tb_property_parse_dir(root_directory, ARRAY_SIZE(root_directory));
	KUNIT_ASSERT_NOT_NULL(test, dir);

	p = tb_property_find(dir, "foo", TB_PROPERTY_TYPE_TEXT);
	KUNIT_ASSERT_NULL(test, p);

	p = tb_property_find(dir, "vendorid", TB_PROPERTY_TYPE_TEXT);
	KUNIT_ASSERT_NOT_NULL(test, p);
	KUNIT_EXPECT_STREQ(test, p->value.text, "Apple Inc.");

	p = tb_property_find(dir, "vendorid", TB_PROPERTY_TYPE_VALUE);
	KUNIT_ASSERT_NOT_NULL(test, p);
	KUNIT_EXPECT_EQ(test, p->value.immediate, 0xa27);

	p = tb_property_find(dir, "deviceid", TB_PROPERTY_TYPE_TEXT);
	KUNIT_ASSERT_NOT_NULL(test, p);
	KUNIT_EXPECT_STREQ(test, p->value.text, "Macintosh");

	p = tb_property_find(dir, "deviceid", TB_PROPERTY_TYPE_VALUE);
	KUNIT_ASSERT_NOT_NULL(test, p);
	KUNIT_EXPECT_EQ(test, p->value.immediate, 0xa);

	p = tb_property_find(dir, "missing", TB_PROPERTY_TYPE_DIRECTORY);
	KUNIT_ASSERT_NULL(test, p);

	p = tb_property_find(dir, "network", TB_PROPERTY_TYPE_DIRECTORY);
	KUNIT_ASSERT_NOT_NULL(test, p);

	network_dir = p->value.dir;
	KUNIT_EXPECT_TRUE(test, uuid_equal(network_dir->uuid, &network_dir_uuid));

	p = tb_property_find(network_dir, "prtcid", TB_PROPERTY_TYPE_VALUE);
	KUNIT_ASSERT_NOT_NULL(test, p);
	KUNIT_EXPECT_EQ(test, p->value.immediate, 0x1);

	p = tb_property_find(network_dir, "prtcvers", TB_PROPERTY_TYPE_VALUE);
	KUNIT_ASSERT_NOT_NULL(test, p);
	KUNIT_EXPECT_EQ(test, p->value.immediate, 0x1);

	p = tb_property_find(network_dir, "prtcrevs", TB_PROPERTY_TYPE_VALUE);
	KUNIT_ASSERT_NOT_NULL(test, p);
	KUNIT_EXPECT_EQ(test, p->value.immediate, 0x1);

	p = tb_property_find(network_dir, "prtcstns", TB_PROPERTY_TYPE_VALUE);
	KUNIT_ASSERT_NOT_NULL(test, p);
	KUNIT_EXPECT_EQ(test, p->value.immediate, 0x0);

	p = tb_property_find(network_dir, "deviceid", TB_PROPERTY_TYPE_VALUE);
	KUNIT_EXPECT_TRUE(test, !p);
	p = tb_property_find(network_dir, "deviceid", TB_PROPERTY_TYPE_TEXT);
	KUNIT_EXPECT_TRUE(test, !p);

	tb_property_free_dir(dir);
}

static void tb_test_property_format(struct kunit *test)
{
	struct tb_property_dir *dir;
	ssize_t block_len;
	u32 *block;
	int ret, i;

	dir = tb_property_parse_dir(root_directory, ARRAY_SIZE(root_directory));
	KUNIT_ASSERT_NOT_NULL(test, dir);

	ret = tb_property_format_dir(dir, NULL, 0);
	KUNIT_ASSERT_EQ(test, ret, ARRAY_SIZE(root_directory));

	block_len = ret;

	block = kunit_kzalloc(test, block_len * sizeof(u32), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, block);

	ret = tb_property_format_dir(dir, block, block_len);
	KUNIT_EXPECT_EQ(test, ret, 0);

	for (i = 0; i < ARRAY_SIZE(root_directory); i++)
		KUNIT_EXPECT_EQ(test, root_directory[i], block[i]);

	tb_property_free_dir(dir);
}

static void compare_dirs(struct kunit *test, struct tb_property_dir *d1,
			 struct tb_property_dir *d2)
{
	struct tb_property *p1, *p2, *tmp;
	int n1, n2, i;

	if (d1->uuid) {
		KUNIT_ASSERT_NOT_NULL(test, d2->uuid);
		KUNIT_ASSERT_TRUE(test, uuid_equal(d1->uuid, d2->uuid));
	} else {
		KUNIT_ASSERT_NULL(test, d2->uuid);
	}

	n1 = 0;
	tb_property_for_each(d1, tmp)
		n1++;
	KUNIT_ASSERT_NE(test, n1, 0);

	n2 = 0;
	tb_property_for_each(d2, tmp)
		n2++;
	KUNIT_ASSERT_NE(test, n2, 0);

	KUNIT_ASSERT_EQ(test, n1, n2);

	p1 = NULL;
	p2 = NULL;
	for (i = 0; i < n1; i++) {
		p1 = tb_property_get_next(d1, p1);
		KUNIT_ASSERT_NOT_NULL(test, p1);
		p2 = tb_property_get_next(d2, p2);
		KUNIT_ASSERT_NOT_NULL(test, p2);

		KUNIT_ASSERT_STREQ(test, &p1->key[0], &p2->key[0]);
		KUNIT_ASSERT_EQ(test, p1->type, p2->type);
		KUNIT_ASSERT_EQ(test, p1->length, p2->length);

		switch (p1->type) {
		case TB_PROPERTY_TYPE_DIRECTORY:
			KUNIT_ASSERT_NOT_NULL(test, p1->value.dir);
			KUNIT_ASSERT_NOT_NULL(test, p2->value.dir);
			compare_dirs(test, p1->value.dir, p2->value.dir);
			break;

		case TB_PROPERTY_TYPE_DATA:
			KUNIT_ASSERT_NOT_NULL(test, p1->value.data);
			KUNIT_ASSERT_NOT_NULL(test, p2->value.data);
			KUNIT_ASSERT_TRUE(test,
				!memcmp(p1->value.data, p2->value.data,
					p1->length * 4)
			);
			break;

		case TB_PROPERTY_TYPE_TEXT:
			KUNIT_ASSERT_NOT_NULL(test, p1->value.text);
			KUNIT_ASSERT_NOT_NULL(test, p2->value.text);
			KUNIT_ASSERT_STREQ(test, p1->value.text, p2->value.text);
			break;

		case TB_PROPERTY_TYPE_VALUE:
			KUNIT_ASSERT_EQ(test, p1->value.immediate,
					p2->value.immediate);
			break;
		default:
			KUNIT_FAIL(test, "unexpected property type");
			break;
		}
	}
}

static void tb_test_property_copy(struct kunit *test)
{
	struct tb_property_dir *src, *dst;
	u32 *block;
	int ret, i;

	src = tb_property_parse_dir(root_directory, ARRAY_SIZE(root_directory));
	KUNIT_ASSERT_NOT_NULL(test, src);

	dst = tb_property_copy_dir(src);
	KUNIT_ASSERT_NOT_NULL(test, dst);

	/* Compare the structures */
	compare_dirs(test, src, dst);

	/* Compare the resulting property block */
	ret = tb_property_format_dir(dst, NULL, 0);
	KUNIT_ASSERT_EQ(test, ret, ARRAY_SIZE(root_directory));

	block = kunit_kzalloc(test, sizeof(root_directory), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, block);

	ret = tb_property_format_dir(dst, block, ARRAY_SIZE(root_directory));
	KUNIT_EXPECT_TRUE(test, !ret);

	for (i = 0; i < ARRAY_SIZE(root_directory); i++)
		KUNIT_EXPECT_EQ(test, root_directory[i], block[i]);

	tb_property_free_dir(dst);
	tb_property_free_dir(src);
}

/*
 * Reproducers for three memory-safety defects in
 * drivers/thunderbolt/property.c reached from a crafted XDomain
 * PROPERTIES_RESPONSE payload.  Without the fix these trip KASAN or
 * smash the kernel stack; with the fix each returns NULL cleanly.
 *
 * The on-wire entry layout matches struct tb_property_entry in
 * property.c (private to that translation unit): u32 key_hi, u32
 * key_lo, then a packed u32 = (type << 24) | (reserved << 16) |
 * length, then u32 value.  Each entry is 4 dwords.
 */

static void tb_test_property_parse_u32_wrap(struct kunit *test)
{
	/*
	 * 0x102 dwords: enough for the entry's length field (0x100) to
	 * pass the "entry->length > block_len" gate so the wrap check
	 * is actually exercised.  parse_dwdata's downstream OOB read
	 * lands ~16 GiB past the allocation regardless.
	 */
	u32 *block = kunit_kzalloc(test, 0x102 * sizeof(u32), GFP_KERNEL);
	struct tb_property_dir *dir;

	KUNIT_ASSERT_NOT_NULL(test, block);

	block[0] = 0x55584401;	/* "UXD" v1 magic */
	block[1] = 0x00000004;	/* Root directory length: one entry */

	/*
	 * DATA entry whose value 0xffffff00 + length 0x100 wrap to 0
	 * in u32, passing the sum <= block_len guard even though the
	 * real offset is far past the allocation.
	 */
	block[2] = 0x61616161;	/* key_hi */
	block[3] = 0x61616161;	/* key_lo */
	block[4] = 0x64000100;	/* type=DATA, reserved=0, length=0x100 */
	block[5] = 0xffffff00;	/* value */

	dir = tb_property_parse_dir(block, 0x102);
	KUNIT_EXPECT_NULL(test, dir);
	tb_property_free_dir(dir);
}

static void tb_test_property_parse_recursion(struct kunit *test)
{
	/*
	 * 10 dwords: rootdir header (2) + parent DIRECTORY entry (4) +
	 * the child entry that lives at dir_offset(2) + UUID(4) = 6,
	 * occupying block[6..9].  Each recursive level re-reads the
	 * same block[6..9] as its first child entry, which is itself
	 * a DIRECTORY pointing at offset 2.
	 */
	u32 *block = kunit_kzalloc(test, 10 * sizeof(u32), GFP_KERNEL);
	struct tb_property_dir *dir;

	KUNIT_ASSERT_NOT_NULL(test, block);

	block[0] = 0x55584401;	/* "UXD" v1 magic */
	block[1] = 0x00000004;	/* Root directory length: one entry */

	/*
	 * DIRECTORY entry pointing at dir_offset = 2 with length = 8.
	 * Non-root parse derives content_offset = 6, content_len = 4,
	 * nentries = 1.  block[6..9] is read both as the parent's UUID
	 * (kmemdup'd into dir->uuid) and as the single child entry --
	 * which is itself a DIRECTORY pointing at offset 2, so the
	 * recursion never terminates and the kernel stack is exhausted.
	 */
	block[2] = 0x61616161;	/* key_hi */
	block[3] = 0x61616161;	/* key_lo */
	block[4] = 0x44000008;	/* type=DIRECTORY, reserved=0, length=8 */
	block[5] = 0x00000002;	/* value = dir_offset */

	block[6] = 0x62626262;	/* doubles as UUID dword 0 / child key_hi */
	block[7] = 0x62626262;	/* doubles as UUID dword 1 / child key_lo */
	block[8] = 0x44000008;	/* type=DIRECTORY, reserved=0, length=8 */
	block[9] = 0x00000002;	/* value = dir_offset (back at parent) */

	dir = tb_property_parse_dir(block, 10);
	KUNIT_EXPECT_NULL(test, dir);
	tb_property_free_dir(dir);
}

static void tb_test_property_parse_dir_len_underflow(struct kunit *test)
{
	/*
	 * Allocate exactly 7 dwords (28 bytes) so the kmalloc-32 chunk
	 * leaves a 4-byte slab redzone tail that KASAN-Generic can flag.
	 * With block_len = 7, dir_offset = 4, dir_len = 3, the non-root
	 * UUID kmemdup reads 16 bytes from byte 16, so bytes 28..31 fall
	 * in the redzone and trip a KASAN slab-out-of-bounds report on
	 * the pre-fix kernel.  Sizing the buffer at a power of two (32,
	 * 64, ...) puts the over-read into the slab cache tail where
	 * KASAN's generic shadow does not flag it, and the test reduces
	 * to the downstream content_len = dir_len - 4 underflow path
	 * which also returns NULL.
	 */
	u32 *block = kunit_kzalloc(test, 7 * sizeof(u32), GFP_KERNEL);
	struct tb_property_dir *dir;

	KUNIT_ASSERT_NOT_NULL(test, block);

	block[0] = 0x55584401;	/* "UXD" v1 magic */
	block[1] = 0x00000004;	/* Root directory length: one entry */

	/*
	 * DIRECTORY entry with length = 3 pointing at dir_offset = 4.
	 * tb_property_entry_valid() permits value(4) + length(3) <=
	 * block_len(7).  Non-root parse begins with a kmemdup of 4
	 * dwords from dir_offset for the UUID; that read runs past the
	 * 28-byte allocation before the dir_len < 4 reject would fire.
	 */
	block[2] = 0x61616161;	/* key_hi */
	block[3] = 0x61616161;	/* key_lo */
	block[4] = 0x44000003;	/* type=DIRECTORY, reserved=0, length=3 */
	block[5] = 0x00000004;	/* value = dir_offset */
	/* block[6] is the start of the four UUID dwords; block[7..] is OOB. */

	dir = tb_property_parse_dir(block, 7);
	KUNIT_EXPECT_NULL(test, dir);
	tb_property_free_dir(dir);
}

static void tb_test_property_parse_zero_length(struct kunit *test)
{
	u32 *block = kunit_kzalloc(test, 6 * sizeof(u32), GFP_KERNEL);
	struct tb_property_dir *dir;

	KUNIT_ASSERT_NOT_NULL(test, block);

	block[0] = 0x55584401;	/* rootdir magic */
	block[1] = 0x00000004;	/* root length: one entry */

	block[2] = 0x61616161;	/* key_hi */
	block[3] = 0x61616161;	/* key_lo */
	block[4] = 0x74000000;	/* type=TEXT, reserved=0, length=0 */
	block[5] = 0x00000000;	/* value */

	dir = tb_property_parse_dir(block, 6);
	KUNIT_EXPECT_NULL(test, dir);
	tb_property_free_dir(dir);
}

static void tb_test_property_parse_rootdir_overflow(struct kunit *test)
{
	u32 *block = kunit_kzalloc(test, 4 * sizeof(u32), GFP_KERNEL);
	struct tb_property_dir *dir;

	KUNIT_ASSERT_NOT_NULL(test, block);

	block[0] = 0x55584401;	/* rootdir magic */
	block[1] = 0x00000004;	/* root length claims 4 dwords of content */
	block[2] = 0x61616161;
	block[3] = 0x61616161;

	/* content_offset(2) + content_len(4) = 6 > block_len(4) */
	dir = tb_property_parse_dir(block, 4);
	KUNIT_EXPECT_NULL(test, dir);
	tb_property_free_dir(dir);
}

static void tb_test_property_merge(struct kunit *test)
{
	struct tb_property_dir *dir1, *dir2, *dir3;
	struct tb_property *p;
	uuid_t uuid;
	int ret;

	dir1 = tb_property_create_dir(&network_dir_uuid);
	KUNIT_ASSERT_NOT_NULL(test, dir1);
	ret = tb_property_add_immediate(dir1, "prtcid", 1);
	KUNIT_EXPECT_EQ(test, ret, 0);
	ret = tb_property_add_immediate(dir1, "prtcvers", 1);
	KUNIT_EXPECT_EQ(test, ret, 0);
	ret = tb_property_add_immediate(dir1, "prtcrevs", 0);
	KUNIT_EXPECT_EQ(test, ret, 0);
	ret = tb_property_add_immediate(dir1, "prtcstns", 0);
	KUNIT_EXPECT_EQ(test, ret, 0);

	dir2 = tb_property_create_dir(&network_dir_uuid);
	KUNIT_ASSERT_NOT_NULL(test, dir2);
	ret = tb_property_add_text(dir2, "descr", "This is text");
	KUNIT_EXPECT_EQ(test, ret, 0);
	/* This replaces the value in dir1 */
	ret = tb_property_add_immediate(dir2, "prtcvers", 0x1234);
	KUNIT_EXPECT_EQ(test, ret, 0);

	uuid_gen(&uuid);
	dir3 = tb_property_create_dir(&uuid);
	KUNIT_ASSERT_NOT_NULL(test, dir3);
	ret = tb_property_add_immediate(dir3, "value0", 0);
	KUNIT_EXPECT_EQ(test, ret, 0);
	ret = tb_property_add_text(dir3, "value1", "Text value");
	KUNIT_EXPECT_EQ(test, ret, 0);
	ret = tb_property_add_dir(dir2, "my", dir3);
	KUNIT_EXPECT_EQ(test, ret, 0);

	ret = tb_property_merge_dir(dir1, dir2, true);
	KUNIT_EXPECT_EQ(test, ret, 0);

	p = tb_property_get_next(dir1, NULL);
	KUNIT_ASSERT_NOT_NULL(test, p);
	KUNIT_ASSERT_STREQ(test, &p->key[0], "prtcid");
	KUNIT_ASSERT_EQ(test, p->type, TB_PROPERTY_TYPE_VALUE);
	KUNIT_ASSERT_EQ(test, p->length, 1);
	KUNIT_ASSERT_EQ(test, p->value.immediate, 1);
	p = tb_property_get_next(dir1, p);
	KUNIT_ASSERT_NOT_NULL(test, p);
	KUNIT_ASSERT_STREQ(test, &p->key[0], "prtcvers");
	KUNIT_ASSERT_EQ(test, p->type, TB_PROPERTY_TYPE_VALUE);
	KUNIT_ASSERT_EQ(test, p->length, 1);
	KUNIT_ASSERT_EQ(test, p->value.immediate, 0x1234);
	p = tb_property_get_next(dir1, p);
	KUNIT_ASSERT_NOT_NULL(test, p);
	KUNIT_ASSERT_STREQ(test, &p->key[0], "prtcrevs");
	KUNIT_ASSERT_EQ(test, p->type, TB_PROPERTY_TYPE_VALUE);
	KUNIT_ASSERT_EQ(test, p->length, 1);
	KUNIT_ASSERT_EQ(test, p->value.immediate, 0);
	p = tb_property_get_next(dir1, p);
	KUNIT_ASSERT_NOT_NULL(test, p);
	KUNIT_ASSERT_STREQ(test, &p->key[0], "prtcstns");
	KUNIT_ASSERT_EQ(test, p->type, TB_PROPERTY_TYPE_VALUE);
	KUNIT_ASSERT_EQ(test, p->length, 1);
	KUNIT_ASSERT_EQ(test, p->value.immediate, 0);
	p = tb_property_get_next(dir1, p);
	KUNIT_ASSERT_NOT_NULL(test, p);
	KUNIT_ASSERT_STREQ(test, &p->key[0], "descr");
	KUNIT_ASSERT_EQ(test, p->type, TB_PROPERTY_TYPE_TEXT);
	KUNIT_ASSERT_EQ(test, p->length, 4);
	KUNIT_ASSERT_STREQ(test, p->value.text, "This is text");
	p = tb_property_get_next(dir1, p);
	KUNIT_ASSERT_NOT_NULL(test, p);
	KUNIT_ASSERT_STREQ(test, &p->key[0], "my");
	KUNIT_ASSERT_EQ(test, p->type, TB_PROPERTY_TYPE_DIRECTORY);
	compare_dirs(test, p->value.dir, dir3);
	p = tb_property_get_next(dir1, p);
	KUNIT_ASSERT_NULL(test, p);

	tb_property_free_dir(dir2);
	tb_property_free_dir(dir1);
}

static struct kunit_case tb_test_cases[] = {
	KUNIT_CASE(tb_test_property_parse_u32_wrap),
	KUNIT_CASE(tb_test_property_parse_recursion),
	KUNIT_CASE(tb_test_property_parse_dir_len_underflow),
	KUNIT_CASE(tb_test_path_basic),
	KUNIT_CASE(tb_test_path_not_connected_walk),
	KUNIT_CASE(tb_test_path_single_hop_walk),
	KUNIT_CASE(tb_test_path_daisy_chain_walk),
	KUNIT_CASE(tb_test_path_simple_tree_walk),
	KUNIT_CASE(tb_test_path_complex_tree_walk),
	KUNIT_CASE(tb_test_path_max_length_walk),
	KUNIT_CASE(tb_test_path_not_connected),
	KUNIT_CASE(tb_test_path_not_bonded_lane0),
	KUNIT_CASE(tb_test_path_not_bonded_lane1),
	KUNIT_CASE(tb_test_path_not_bonded_lane1_chain),
	KUNIT_CASE(tb_test_path_not_bonded_lane1_chain_reverse),
	KUNIT_CASE(tb_test_path_mixed_chain),
	KUNIT_CASE(tb_test_path_mixed_chain_reverse),
	KUNIT_CASE(tb_test_tunnel_pcie),
	KUNIT_CASE(tb_test_tunnel_dp),
	KUNIT_CASE(tb_test_tunnel_dp_chain),
	KUNIT_CASE(tb_test_tunnel_dp_tree),
	KUNIT_CASE(tb_test_tunnel_dp_max_length),
	KUNIT_CASE(tb_test_tunnel_3dp),
	KUNIT_CASE(tb_test_tunnel_port_on_path),
	KUNIT_CASE(tb_test_tunnel_usb3),
	KUNIT_CASE(tb_test_tunnel_dma),
	KUNIT_CASE(tb_test_tunnel_dma_rx),
	KUNIT_CASE(tb_test_tunnel_dma_tx),
	KUNIT_CASE(tb_test_tunnel_dma_chain),
	KUNIT_CASE(tb_test_tunnel_dma_match),
	KUNIT_CASE(tb_test_tunnel_dma_lane2lane),
	KUNIT_CASE(tb_test_tunnel_dma_lane2lane_one_way),
	KUNIT_CASE(tb_test_tunnel_dma_lane2lane_chain),
	KUNIT_CASE(tb_test_tunnel_dma_lane2lane_hub),
	KUNIT_CASE(tb_test_tunnel_dma_lane2lane_match),
	KUNIT_CASE(tb_test_credit_alloc_legacy_not_bonded),
	KUNIT_CASE(tb_test_credit_alloc_legacy_bonded),
	KUNIT_CASE(tb_test_credit_alloc_pcie),
	KUNIT_CASE(tb_test_credit_alloc_pcie_reserve),
	KUNIT_CASE(tb_test_credit_alloc_pcie_from_reserve),
	KUNIT_CASE(tb_test_credit_alloc_reserve_below_min),
	KUNIT_CASE(tb_test_credit_alloc_usb3_reserve),
	KUNIT_CASE(tb_test_credit_alloc_without_dp),
	KUNIT_CASE(tb_test_credit_alloc_dp),
	KUNIT_CASE(tb_test_credit_alloc_usb3),
	KUNIT_CASE(tb_test_credit_alloc_dma),
	KUNIT_CASE(tb_test_credit_alloc_dma_multiple),
	KUNIT_CASE(tb_test_credit_alloc_dma_shared),
	KUNIT_CASE(tb_test_credit_alloc_dma_multiple_shared),
	KUNIT_CASE(tb_test_credit_alloc_dma_shared_partial),
	KUNIT_CASE(tb_test_credit_alloc_dma_shared_reserved),
	KUNIT_CASE(tb_test_credit_alloc_dma_shared_mixed),
	KUNIT_CASE(tb_test_credit_alloc_dma_shared_no_credit_allocation),
	KUNIT_CASE(tb_test_credit_alloc_shared_hop),
	KUNIT_CASE(tb_test_credit_alloc_dma_lane2lane),
	KUNIT_CASE(tb_test_credit_alloc_dma_lane2lane_multiple),
	KUNIT_CASE(tb_test_credit_alloc_all),
	KUNIT_CASE(tb_test_property_parse),
	KUNIT_CASE(tb_test_property_format),
	KUNIT_CASE(tb_test_property_copy),
	KUNIT_CASE(tb_test_property_parse_zero_length),
	KUNIT_CASE(tb_test_property_parse_rootdir_overflow),
	KUNIT_CASE(tb_test_property_merge),
	{ }
};

static struct kunit_suite tb_test_suite = {
	.name = "thunderbolt",
	.test_cases = tb_test_cases,
};

kunit_test_suite(tb_test_suite);
