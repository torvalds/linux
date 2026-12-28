// SPDX-License-Identifier: GPL-2.0
/*
 * Credit allocation support
 *
 * Copyright (C) 2026, Intel Corporation
 * Authors: Gil Fine <gil.fine@linux.intel.com>
 *	    Mika Westerberg <westeri@kernel.org>
 */

#include "tb.h"

#define MIN_PCIE_CREDITS	6
/*
 * According to CM guide minimum amount of buffers for 1.5 Gbps can be
 * calculated as:
 *
 *   Number of buffers = 1.5 * 10^9 * 2 * 10^-6 / (256 * 8)
 *
 * That gives us the minimum of 2 buffers.
 */
#define MIN_USB3_CREDITS	2
#define MIN_DMA_CREDITS		1

/* Default credits if host router does not provide them */
#define DEFAULT_DMA_CREDITS	14
/* Path Credits Allocated is 7-bits */
#define MAX_PATH_CREDITS	127

/**
 * struct credit_policy - Policy for credit allocation
 * @pool: Which pool to use
 * @common_first: Try first from the common pool
 * @single_user: At most one tunnel of this type goes through a lane
 *		 adapter (only meaningful with @common_first)
 * @shared: Allow shared buffering to be used
 *
 * If @common_first is true then allocations are first tried from
 * %USB4_CREDIT_POOL_COMMON and if there is not enough room then the
 * reserved pool is tried. From the reserved pool the minimum is taken.
 *
 * If it is false then maximum allocation is done from the reserved pool
 * first and if there is no room the same allocation is tried from the
 * %USB4_CREDIT_POOL_COMMON.
 *
 * If @single_user is true and the allocation was done from
 * %USB4_CREDIT_POOL_COMMON, the reserved pool is returned to the
 * common pool until the credits are released.
 */
struct credit_policy {
	enum usb4_credit_pool_type pool;
	bool common_first;
	bool single_user;
	bool shared;
};

static const struct credit_policy credit_policy[] = {
	[TB_CREDITS_DP_MAIN] = {
		.pool = USB4_CREDIT_POOL_DP,
	},
	[TB_CREDITS_DP_AUX] = {
		.pool = USB4_CREDIT_POOL_DP,
	},
	[TB_CREDITS_PCI] = {
		.pool = USB4_CREDIT_POOL_PCI,
		.common_first = true,
		.single_user = true,
	},
	[TB_CREDITS_USB3] = {
		.pool = USB4_CREDIT_POOL_USB3,
		.common_first = true,
		.single_user = true,
	},
	[TB_CREDITS_DMA] = {
		.pool = USB4_CREDIT_POOL_DMA,
		.common_first = true,
		.shared = true,
	},
};

static const char * const pool_names[] = {
	[USB4_CREDIT_POOL_COMMON] = "common",
	[USB4_CREDIT_POOL_DP] = "DP",
	[USB4_CREDIT_POOL_PCI] = "PCIe",
	[USB4_CREDIT_POOL_USB3] = "USB3",
	[USB4_CREDIT_POOL_DMA] = "DMA",
};

static unsigned int dma_credits;
module_param(dma_credits, uint, 0444);
MODULE_PARM_DESC(dma_credits,
		 "specify custom credits for DMA tunnels, 0 uses host baMaxHI (default: 0)");

/* Protects lane adapter credit pools */
static DEFINE_MUTEX(credits_lock);

static void usb4_credit_pool_init(struct usb4_credit_pool *pool, const char *name)
{
	pool->name = name;
	pool->total = 0;
	pool->used = 0;
}

static void usb4_credit_pool_set_total(struct usb4_credit_pool *pool,
				       unsigned int credits)
{
	pool->total = credits;
}

static int usb4_credit_pool_alloc(struct usb4_credit_pool *pool,
				  unsigned int min, unsigned int max)
{
	if (WARN_ON(min > max))
		return -EINVAL;

	max = min(max, usb4_credit_pool_available(pool));
	if (max < min)
		return -ENOBUFS;

	pool->used += max;
	return max;
}

static void usb4_credit_pool_free(struct usb4_credit_pool *pool,
				  unsigned int credits)
{
	if (WARN_ON(pool->used < credits))
		return;
	pool->used -= credits;
}

static void
usb4_port_remove_credit_pool(struct tb_port *port, unsigned int type)
{
	unsigned int credits;

	WARN_ON(port->credit_pool[type].used);

	credits = usb4_credit_pool_total(&port->credit_pool[type]);
	usb4_credit_pool_set_total(&port->credit_pool[type], 0);
	/* Release the credits to the common pool */
	usb4_credit_pool_free(&port->credit_pool[USB4_CREDIT_POOL_COMMON],
			      credits);
}

static void usb4_port_remove_credit_pools(struct tb_port *port)
{
	int i;

	if (!port->credit_pool)
		return;

	for (i = USB4_CREDIT_NUM_POOLS - 1; i > 0; i--)
		usb4_port_remove_credit_pool(port, i);
}

static unsigned int usb4_port_dp_credits(const struct tb_port *port)
{
	const struct tb_switch *sw = port->sw;
	unsigned int credits = 0, dp_streams = 0;
	struct tb_port *p;

	if (!tb_acpi_may_tunnel_dp())
		return 0;

	tb_switch_for_each_port(sw->tb->root_switch, p) {
		if (tb_port_is_dpin(p))
			dp_streams++;
	}

	/* Only the device router upstream port carries DP main */
	if (sw->min_dp_main_credits > 0 && tb_is_upstream_port(port))
		credits = dp_streams * sw->min_dp_main_credits;
	if (sw->min_dp_aux_credits > 0)
		credits += dp_streams * sw->min_dp_aux_credits;

	return credits;
}

static unsigned int usb4_port_pool_min_credits(const struct tb_port *port,
					       enum usb4_credit_pool_type type)
{
	const struct tb_switch *sw = port->sw;

	switch (type) {
	case USB4_CREDIT_POOL_DP:
		return usb4_port_dp_credits(port);
	case USB4_CREDIT_POOL_PCI:
		if (tb_acpi_may_tunnel_pcie() && sw->max_pcie_credits > 0)
			return min(MIN_PCIE_CREDITS, sw->max_pcie_credits);
		break;
	case USB4_CREDIT_POOL_USB3:
		if (tb_acpi_may_tunnel_usb3() && sw->max_usb3_credits > 0)
			return min(MIN_USB3_CREDITS, sw->max_usb3_credits);
		break;
	case USB4_CREDIT_POOL_DMA:
		if (tb_acpi_is_xdomain_allowed())
			return MIN_DMA_CREDITS;
		break;
	default:
		break;
	}

	return 0;
}

static void usb4_port_reserve_credits(struct tb_port *port, unsigned int type)
{
	struct usb4_credit_pool *common =
			&port->credit_pool[USB4_CREDIT_POOL_COMMON];
	unsigned int credits = usb4_port_pool_min_credits(port, type);

	if (WARN_ON(port->credit_pool[type].total))
		return;

	if (credits > usb4_credit_pool_available(common)) {
		/*
		 * If we cannot get the minimum there is no point
		 * wasting those credits as the allocation would fail
		 * anyway.
		 */
		if (type != USB4_CREDIT_POOL_DP)
			return;
		credits = usb4_credit_pool_available(common);
	}

	usb4_credit_pool_alloc(common, credits, credits);
	usb4_credit_pool_set_total(&port->credit_pool[type], credits);
}

/*
 * Reserves credits from the lane adapter common credit pool for the
 * protocol tunnels, that's DP, USB3, PCIe and DMA (depending on what
 * tunneling is allowed).
 *
 * What is left in the common pool is available as first come first
 * served.
 */
static void usb4_port_init_credit_pools(struct tb_port *port)
{
	struct usb4_credit_pool *pool;
	int i;

	if (!port->credit_pool)
		return;

	for (i = 0; i < USB4_CREDIT_NUM_POOLS; i++)
		usb4_credit_pool_init(&port->credit_pool[i], pool_names[i]);

	/* Happens to lane 1 adapter when lanes are bonded */
	if (!port->total_credits)
		return;

	/* Initialize the common pool */
	pool = &port->credit_pool[USB4_CREDIT_POOL_COMMON];
	usb4_credit_pool_set_total(pool, port->total_credits -
				   port->ctl_credits);

	/*
	 * When XDomain is connected then there cannot be any other
	 * tunnels through the ingress adapter than DMA so all credits
	 * are available.
	 */
	if (port->xdomain)
		return;

	/* The order sets the priority when there are not enough credits */
	usb4_port_reserve_credits(port, USB4_CREDIT_POOL_DP);
	usb4_port_reserve_credits(port, USB4_CREDIT_POOL_PCI);
	usb4_port_reserve_credits(port, USB4_CREDIT_POOL_USB3);
	usb4_port_reserve_credits(port, USB4_CREDIT_POOL_DMA);
}

static bool usb4_port_credit_pools_empty(const struct tb_port *port)
{
	unsigned int reserved = 0;
	int i;

	for (i = 1; i < USB4_CREDIT_NUM_POOLS; i++) {
		if (port->credit_pool[i].used)
			return false;
		reserved += usb4_credit_pool_total(&port->credit_pool[i]);
	}

	return port->credit_pool[USB4_CREDIT_POOL_COMMON].used == reserved;
}

/**
 * usb4_switch_free_credit_pools() - Free router credit pools
 * @sw: USB4 router
 *
 * Releases credit pools allocated for each USB4 port of this router.
 */
void usb4_switch_free_credit_pools(struct tb_switch *sw)
{
	struct tb_port *port;

	if (tb_switch_is_icm(sw) || !tb_switch_is_usb4(sw))
		return;

	tb_switch_for_each_port(sw, port) {
		if (!port->credit_pool)
			continue;

		usb4_port_remove_credit_pools(port);
		WARN_ON(port->credit_pool[USB4_CREDIT_POOL_COMMON].used);
		kfree(port->credit_pool);
		port->credit_pool = NULL;
	}
}

/**
 * usb4_switch_alloc_credit_pools() - Allocate credit pools for this router
 * @sw: USB4 router
 *
 * Allocates credit pools for each USB4 port of this router.
 *
 * Return: %0 in case of success, negative errno in case of failure.
 */
int usb4_switch_alloc_credit_pools(struct tb_switch *sw)
{
	struct tb_port *port;
	int ret;

	if (tb_switch_is_icm(sw) || !tb_switch_is_usb4(sw))
		return 0;
	if (!sw->credit_allocation)
		return 0;

	/* Initialize credit pools for lane adapters */
	tb_switch_for_each_port(sw, port) {
		if (!tb_port_is_null(port))
			continue;

		port->credit_pool = kzalloc_objs(*port->credit_pool,
						 USB4_CREDIT_NUM_POOLS,
						 GFP_KERNEL);
		if (!port->credit_pool) {
			ret = -ENOMEM;
			goto err_remove;
		}

		usb4_port_init_credit_pools(port);
	}

	return 0;

err_remove:
	tb_sw_warn(sw, "credits: failed to allocate credit pools\n");
	usb4_switch_free_credit_pools(sw);
	sw->credit_allocation = false;

	return ret;
}

static unsigned int tb_switch_dma_credits(const struct tb_switch *sw)
{
	unsigned int credits;

	if (dma_credits)
		credits = dma_credits;
	else if (sw->tb->root_switch->max_dma_credits)
		credits = sw->tb->root_switch->max_dma_credits;
	else
		credits = DEFAULT_DMA_CREDITS;
	return min(credits, MAX_PATH_CREDITS);
}

static int __usb4_port_alloc_credits(struct tb_port *port,
				     const struct credit_policy *policy,
				     unsigned int min, unsigned int max,
				     struct usb4_credit_pool **ppool)
{
	enum usb4_credit_pool_type primary, secondary, resolved;
	int ret;

	if (policy->common_first) {
		primary = USB4_CREDIT_POOL_COMMON;
		secondary = policy->pool;
	} else {
		primary = policy->pool;
		secondary = USB4_CREDIT_POOL_COMMON;
	}

	ret = usb4_credit_pool_alloc(&port->credit_pool[primary], min, max);
	if (ret < 0) {
		if (ret != -ENOBUFS)
			return ret;
		/* Only take the minimum out of the pool */
		if (secondary != USB4_CREDIT_POOL_COMMON)
			max = min;
		ret = usb4_credit_pool_alloc(&port->credit_pool[secondary], min,
					     max);
		if (ret < 0)
			return ret;
		resolved = secondary;
	} else {
		resolved = primary;
	}

	*ppool = &port->credit_pool[resolved];
	return ret;
}

static inline unsigned int
usb4_port_total_shared_credits(const struct tb_port *port)
{
	/* For now only DMA uses shared credits so LCA == PCA */
	return tb_switch_dma_credits(port->sw);
}

static int usb4_port_alloc_shared_credits(struct tb_port *port,
					  const struct credit_policy *policy,
					  unsigned int min, unsigned int max,
					  struct usb4_credit_pool **ppool)
{
	int ret;

	if (WARN_ON(!policy->shared))
		return -EINVAL;

	if (!port->shared_users) {
		unsigned int lca = usb4_port_total_shared_credits(port);

		ret = __usb4_port_alloc_credits(port, policy, min, lca, ppool);
		if (ret < 0)
			return ret;
		port->shared_pool = *ppool;
		port->shared_credits = ret;
	} else if (min > port->shared_credits) {
		return -ENOBUFS;
	}

	port->shared_users++;
	ret = min(max, port->shared_credits);
	*ppool = port->shared_pool;

	tb_port_dbg(port, "credits: allocated shared: %u users: %u\n", ret,
		    port->shared_users);

	return ret;
}

static int usb4_port_alloc_dedicated_credits(struct tb_port *port,
					     const struct credit_policy *policy,
					     unsigned int min, unsigned int max,
					     struct usb4_credit_pool **ppool)
{
	int ret;

	ret = __usb4_port_alloc_credits(port, policy, min, max, ppool);
	if (ret < 0)
		return ret;

	/* Single user took from common, so return the minimum back there */
	if (policy->single_user &&
	    *ppool == &port->credit_pool[USB4_CREDIT_POOL_COMMON])
		usb4_port_remove_credit_pool(port, policy->pool);

	tb_port_dbg(port, "credits: allocated %s: %u\n",
		    usb4_credit_pool_name(*ppool), ret);

	return ret;
}

static int usb4_port_alloc_credits(struct tb_port *port,
				   const struct credit_policy *policy,
				   unsigned int min, unsigned int max,
				   bool shared, struct usb4_credit_pool **ppool)
{
	guard(mutex)(&credits_lock);

	if (shared)
		return usb4_port_alloc_shared_credits(port, policy, min, max,
						      ppool);
	return usb4_port_alloc_dedicated_credits(port, policy, min, max, ppool);
}

static void usb4_port_release_credits(struct tb_port *port,
				      unsigned int credits, bool shared,
				      struct usb4_credit_pool *pool,
				      const struct credit_policy *policy)
{
	guard(mutex)(&credits_lock);

	if (shared) {
		const struct usb4_credit_pool *shared_pool = port->shared_pool;
		unsigned int tmp = port->shared_credits;

		if (WARN_ON(!port->shared_users))
			return;

		if (!--port->shared_users) {
			usb4_credit_pool_free(port->shared_pool,
					      port->shared_credits);
			port->shared_pool = NULL;
			port->shared_credits = 0;
		}
		tb_port_dbg(port,
			    "credits: released shared %s: %u users: %u\n",
			    usb4_credit_pool_name(shared_pool), tmp,
			    port->shared_users);
	} else {
		usb4_credit_pool_free(pool, credits);
		/* The minimum went to common at allocation, reserve it again */
		if (policy->single_user &&
		    pool == &port->credit_pool[USB4_CREDIT_POOL_COMMON])
			usb4_port_reserve_credits(port, policy->pool);
		tb_port_dbg(port, "credits: released %s: %u\n",
			    usb4_credit_pool_name(pool), credits);
	}
}

/**
 * usb4_port_update_credit_pools() - Updates lane adapter credit pools
 * @port: Lane adapter
 *
 * Updates the lane adapter credit pools based on the available credits
 * on the hardware.
 */
void usb4_port_update_credit_pools(struct tb_port *port)
{
	guard(mutex)(&credits_lock);

	if (!port->credit_pool)
		return;

	if (!usb4_port_credit_pools_empty(port))
		return;

	usb4_port_remove_credit_pools(port);
	usb4_port_init_credit_pools(port);
}

/**
 * tb_hop_alloc_credits() - Allocate credits for path segment
 * @hop: Path segment
 * @type: Credit type to allocate
 * @flags: Flags specifying the flow control
 *
 * Tries to allocate credits from the ingress lane adapter using the
 * buffer allocation information the router provides (or fixed credits
 * in case of pre-USB4 router). Fills in @hop->initial_credits or
 * @hop->nfc_credits with the allocation.
 *
 * Call tb_hop_release_credits() to release the allocated credits back
 * to the adapter credit pool.
 *
 * Return: %0 in case of success, negative errno in case of error.
 */
int tb_hop_alloc_credits(struct tb_path_hop *hop, enum tb_credit_type type,
			 unsigned int flags)
{
	struct tb_port *port = hop->in_port;
	struct tb_switch *sw = port->sw;
	bool dedicated, shared;
	int ret;

	/* Only DP main link is supposed to use flow control disabled */
	if (WARN_ON(flags && type == TB_CREDITS_DP_MAIN))
		return -EINVAL;

	dedicated = flags & TB_HOP_IFC;
	shared = flags & TB_HOP_ISE;

	if (tb_switch_is_usb4(sw) && !tb_port_is_null(port)) {
		/*
		 * USB4 protocol adapter path credits allocated and ISE
		 * bit are vendor defined.
		 */
		if (WARN_ON(shared))
			return -EINVAL;
		ret = 0;
	} else if (tb_port_use_credit_allocation(port)) {
		unsigned int min, max;

		switch (type) {
		case TB_CREDITS_DP_MAIN:
			min = sw->min_dp_main_credits;
			max = sw->min_dp_main_credits;
			break;
		case TB_CREDITS_DP_AUX:
			min = sw->min_dp_aux_credits;
			max = sw->min_dp_aux_credits;
			break;
		case TB_CREDITS_PCI:
			max = sw->max_pcie_credits;
			min = min(MIN_PCIE_CREDITS, max);
			break;
		case TB_CREDITS_USB3:
			max = sw->max_usb3_credits;
			min = min(MIN_USB3_CREDITS, max);
			break;
		case TB_CREDITS_DMA:
			max = tb_switch_dma_credits(sw);
			min = min(MIN_DMA_CREDITS, max);
			break;
		default:
			return -EINVAL;
		}

		if (!max)
			return -ENOBUFS;

		ret = usb4_port_alloc_credits(port, &credit_policy[type], min,
					      max, shared, &hop->credit_pool);
		if (ret < 0)
			return ret;
		hop->credit_type = type;
	} else {
		if (WARN_ON(shared))
			return -EINVAL;

		switch (type) {
		case TB_CREDITS_DP_MAIN:
			ret = min(port->total_credits - 2, 12U);
			break;
		case TB_CREDITS_DP_AUX:
			ret = 1;
			break;
		case TB_CREDITS_PCI:
		case TB_CREDITS_USB3:
			if (tb_port_is_null(port))
				ret = port->bonded ? 32 : 16;
			else
				ret = 7;
			break;
		case TB_CREDITS_DMA:
			if (tb_port_is_null(port))
				ret = port->bonded ? 14 : 6;
			else
				ret = min(port->total_credits,
					  tb_switch_dma_credits(sw));
			break;
		default:
			return -EINVAL;
		}
	}

	if (dedicated) {
		hop->initial_credits = ret;
		hop->ingress_fc_enable = true;
	}
	if (shared)
		hop->ingress_shared_buffer = true;
	if (flags & TB_HOP_EFC)
		hop->egress_fc_enable = true;
	if (flags & TB_HOP_ESE)
		hop->egress_shared_buffer = true;
	if (!flags)
		hop->nfc_credits = ret;

	return 0;
}

/**
 * tb_hop_release_credits() - Release credits allocated for path segment
 * @hop: Path segment
 *
 * Releases the previously allocated credits back to the lane adapter's
 * credit pools.
 */
void tb_hop_release_credits(struct tb_path_hop *hop)
{
	if (hop->credit_pool) {
		unsigned int credits;

		if (hop->nfc_credits)
			credits = hop->nfc_credits;
		else
			credits = hop->initial_credits;

		usb4_port_release_credits(hop->in_port, credits,
					  hop->ingress_shared_buffer,
					  hop->credit_pool,
					  &credit_policy[hop->credit_type]);
	}

	hop->ingress_fc_enable = false;
	hop->egress_fc_enable = false;
	hop->ingress_shared_buffer = false;
	hop->egress_shared_buffer = false;
	hop->credit_pool = NULL;
	hop->initial_credits = 0;
	hop->nfc_credits = 0;
}
