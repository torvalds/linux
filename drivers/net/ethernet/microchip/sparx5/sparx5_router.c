// SPDX-License-Identifier: GPL-2.0+
/* Microchip Sparx5 Switch driver
 *
 * Copyright (c) 2026 Microchip Technology Inc. and its subsidiaries.
 */

#include <linux/etherdevice.h>
#include <linux/if_bridge.h>
#include <linux/if_ether.h>
#include <linux/inet.h>
#include <linux/inetdevice.h>
#include <linux/list.h>
#include <linux/rhashtable.h>
#include <net/addrconf.h>
#include <net/fib_notifier.h>
#include <net/ip6_fib.h>
#include <net/ipv6.h>
#include <net/nexthop.h>

#include "sparx5_main.h"
#include "sparx5_port.h"
#include "sparx5_vcap_ag_api.h"
#include "sparx5_vcap_impl.h"

/* The main routing objects are
 *
 * 1) Router legs, which correspond to IP interfaces. They can have multiple IPs
 *    attached and are associated with a VLAN, and are identified in hardware
 *    by their VMID.
 *
 * 2) Fib entries, which correspond to entries in the routing table.
 *    > ip route add 6.6.0.0/16 nexthop via 1.0.10.10
 *    creates a fib entry for 6.6.0.0/16. Every route in the main and
 *    local tables gets a fib entry, except IPv6 multicast, link-local
 *    and source-specific routes.
 *
 * Every fib entry owns one rule in the VCAP LPM, used for UC IPv4 and IPv6
 * routing. HW picks the match found at the highest address in the VCAP LPM.
 * To ensure the longest prefix match we make sure to order the entries
 * according to mask length, with longer masks at higher addresses.
 *
 * A rule is an ARP entry action. If the DMAC written to HW is all zero, the
 * chip will trap the frame, redirecting it to the CPU.
 *
 * IPv6 link-local traffic is explicitly trapped. Only frames that matched an
 * ingress router leg reach the LPM lookup at all, which the leg base MAC
 * together with ANA_L3_VLAN_CFG.VLAN_RLEG_ENA and
 * ANA_L3_RLEG_CTRL.RLEG_IP6_UC_ENA decide, so link-local traffic switched
 * inside a VLAN is not affected.
 */

#define SPARX5_RLEG_USE_GLOBAL_BASE_MAC	2
#define SPARX5_LINK_LOCAL_PREFIX_LEN	10

struct sparx5_rr_fib6_entry_info {
	struct fib6_info **rt_arr;
	unsigned int nrt6;
};

enum sparx5_rr_l3_version {
	SPARX5_IPV4 = 0,
	SPARX5_IPV6,
};

struct sparx5_rr_fib_info {
	union {
		struct fib_entry_notifier_info fen4_info;
		struct sparx5_rr_fib6_entry_info fe6_info;
	};
	enum sparx5_rr_l3_version version;
};

struct sparx5_fib_event_work {
	struct work_struct work;
	struct sparx5_rr_fib_info fi;
	struct sparx5 *sparx5;
	unsigned long event;
};

struct sparx5_rr_router_leg {
	struct net_device *dev;
	netdevice_tracker dev_tracker;
	struct sparx5 *sparx5;
	struct list_head leg_list_node; /* Router member */
	u16 vmid; /* Internal id */
	u16 vid; /* VLAN id */
	/* The bridge carries vid as a vlan of its own. */
	bool vlan_present;
};

struct sparx5_iaddr {
	union {
		__be32 ipv4;
		struct in6_addr ipv6;
	};
	enum sparx5_rr_l3_version version;
};

/* Order longer prefixes at high addresses. */
static u32 sparx5_rr_lpm_prio(u32 prefix_len)
{
	return 128 - prefix_len;
}

static u16 sparx5_rr_lpm_proto(const struct sparx5_iaddr *addr)
{
	return addr->version == SPARX5_IPV4 ? ETH_P_IP : ETH_P_IPV6;
}

enum sparx5_rr_fib_type {
	SPARX5_RR_FIB_TYPE_TRAP,
	SPARX5_RR_FIB_TYPE_UNICAST,
	SPARX5_RR_FIB_TYPE_PROHIBIT,
	SPARX5_RR_FIB_TYPE_UNREACHABLE,
};

struct sparx5_rr_fib_key {
	struct sparx5_iaddr addr;
	u32 prefix_len;
	u32 tb_id; /* Routing table id */
};

struct sparx5_rr_fib_entry {
	struct sparx5_rr_fib_key key;
	enum sparx5_rr_fib_type type;
	struct rhash_head ht_node; /* Router member */
	struct list_head fib_node; /* Router member, all fib entries */
	struct sparx5_rr_hw_route hw_route;
	struct sparx5_rr_fib_info fi;
	bool offload_fail;
};

static void sparx5_rr_schedule_work(struct sparx5 *sparx5,
				    struct work_struct *work)
{
	queue_work(sparx5->router->sparx5_router_owq, work);
}

void sparx5_rr_legs_reconcile_schedule(struct sparx5 *sparx5)
{
	if (sparx5->router)
		sparx5_rr_schedule_work(sparx5, &sparx5->router->legs_work);
}

static void sparx5_rr_fib_info_init(struct sparx5_rr_fib_info *fi,
				    enum sparx5_rr_l3_version version)
{
	fi->version = version;

	switch (version) {
	case SPARX5_IPV4:
		fi->fen4_info.fi = NULL;
		return;
	case SPARX5_IPV6:
		fi->fe6_info.nrt6 = 0;
		fi->fe6_info.rt_arr = NULL;
		return;
	}
}

static int sparx5_rr_fib_info_nhs(struct sparx5_rr_fib_info *fi)
{
	switch (fi->version) {
	case SPARX5_IPV4:
		return fib_info_num_path(fi->fen4_info.fi);
	case SPARX5_IPV6:
		return fi->fe6_info.nrt6;
	default:
		WARN_ON(1);
		return 0;
	}
}

static u8 sparx5_rr_fib_info_type(struct sparx5_rr_fib_info *fi)
{
	switch (fi->version) {
	case SPARX5_IPV4:
		return fi->fen4_info.type;
	case SPARX5_IPV6:
		return fi->fe6_info.rt_arr[0]->fib6_type;
	default:
		WARN_ON(1);
		return RTN_UNSPEC;
	}
}

static u32 sparx5_rr_fib_info_tb_id(struct sparx5_rr_fib_info *fi)
{
	switch (fi->version) {
	case SPARX5_IPV4:
		return fi->fen4_info.tb_id;
	case SPARX5_IPV6:
		return fi->fe6_info.rt_arr[0]->fib6_table->tb6_id;
	default:
		WARN_ON(1);
		return RT_TABLE_UNSPEC;
	}
}

static bool sparx5_rr_fib_info_should_ignore(struct sparx5_rr_fib_info *fi)
{
	struct fib6_info *rt;

	if (fi->version != SPARX5_IPV6)
		return false;

	rt = fi->fe6_info.rt_arr[0];

	return rt->fib6_src.plen ||
	       ipv6_addr_type(&rt->fib6_dst.addr) &
		       (IPV6_ADDR_MULTICAST | IPV6_ADDR_LINKLOCAL);
}

#if IS_ENABLED(CONFIG_IPV6)
static void sparx5_rr_rt6_release(struct fib6_info *rt)
{
	fib6_info_release(rt);
}
#else
static void sparx5_rr_rt6_release(struct fib6_info *rt)
{
}
#endif

static void sparx5_rr_fib6_info_put(struct sparx5_rr_fib6_entry_info *fi)
{
	for (int i = 0; i < fi->nrt6; i++)
		sparx5_rr_rt6_release(fi->rt_arr[i]);

	kfree(fi->rt_arr);
	fi->nrt6 = 0;
	fi->rt_arr = NULL;
}

static void sparx5_rr_fib_info_put(struct sparx5_rr_fib_info *fi)
{
	if (fi->version == SPARX5_IPV4) {
		if (fi->fen4_info.fi) {
			fib_info_put(fi->fen4_info.fi);
			fi->fen4_info.fi = NULL;
		}
		return;
	}

	sparx5_rr_fib6_info_put(&fi->fe6_info);
}

static void sparx5_rr_split_mac(const unsigned char *mac, u32 split,
				u32 *msb, u32 *lsb)
{
	u32 mask = GENMASK(split - 1, 0);
	u64 m = ether_addr_to_u64(mac);

	*lsb = m & mask;
	*msb = m >> split;
}

static int sparx5_vmid_alloc(struct sparx5 *sparx5)
{
	int vmid;

	vmid = find_first_zero_bit(sparx5->router->vmid_mask,
				   sparx5->data->consts->vmid_cnt);
	if (vmid >= sparx5->data->consts->vmid_cnt)
		return -ENOSPC;

	set_bit(vmid, sparx5->router->vmid_mask);

	return vmid;
}

static void sparx5_vmid_free(struct sparx5 *sparx5, u16 vmid)
{
	clear_bit(vmid, sparx5->router->vmid_mask);
}

static const struct rhashtable_params sparx5_rr_fib_entry_ht_params = {
	.key_offset = offsetof(struct sparx5_rr_fib_entry, key),
	.head_offset = offsetof(struct sparx5_rr_fib_entry, ht_node),
	.key_len = sizeof(struct sparx5_rr_fib_key),
	.automatic_shrinking = true,
};

static void sparx5_rr_to_fib4_key(u32 dst, int dst_len, u32 tb_id,
				  struct sparx5_rr_fib_key *key)
{
	memset(key, 0, sizeof(*key));
	key->addr.version = SPARX5_IPV4;
	key->addr.ipv4 = cpu_to_be32(dst);
	key->prefix_len = dst_len;
	key->tb_id = tb_id;
}

static void sparx5_rr_to_fib6_key(struct in6_addr *addr, int prefix_len,
				  u32 tb_id, struct sparx5_rr_fib_key *key)
{
	memset(key, 0, sizeof(*key));
	key->addr.version = SPARX5_IPV6;
	memcpy(&key->addr.ipv6, addr, sizeof(*addr));
	key->prefix_len = prefix_len;
	key->tb_id = tb_id;
}

static void sparx5_rr_fib_info_to_fib_key(struct sparx5_rr_fib_info *fi,
					  struct sparx5_rr_fib_key *key)
{
	struct fib_entry_notifier_info *fen_info;
	struct fib6_info *rt;

	switch (fi->version) {
	case SPARX5_IPV4:
		fen_info = &fi->fen4_info;
		sparx5_rr_to_fib4_key(fen_info->dst, fen_info->dst_len,
				      fen_info->tb_id, key);
		return;
	case SPARX5_IPV6:
		rt = fi->fe6_info.rt_arr[0];

		sparx5_rr_to_fib6_key(&rt->fib6_dst.addr, rt->fib6_dst.plen,
				      rt->fib6_table->tb6_id, key);
		return;
	}
}

/* Build the little-endian mask a VCAP u128 key expects. Caller must ensure
 * 0 <= logmask <= 128.
 */
static void sparx5_rr_inet6_make_mask_le(int logmask, u8 *mask)
{
	int byte_prefix = logmask / BITS_PER_BYTE;
	const int len = sizeof(struct in6_addr);
	int rem = logmask % BITS_PER_BYTE;

	memset(mask, 0, len);

	for (int i = 0; i < byte_prefix; i++)
		mask[len - 1 - i] = 0xff;

	if (rem)
		mask[len - 1 - byte_prefix] = GENMASK(7, 7 - rem + 1);
}

static int sparx5_rr_lpm_rule_xip_add(struct vcap_rule *rule,
				      struct sparx5_iaddr *addr, u32 prefix_len)
{
	struct vcap_u128_key addr_key;
	u32 mask, iaddr;

	switch (addr->version) {
	case SPARX5_IPV4:
		mask = ntohl(inet_make_mask(prefix_len));
		iaddr = ntohl(addr->ipv4);

		return vcap_rule_add_key_u32(rule, VCAP_KF_IP4_XIP, iaddr,
					     mask);
	case SPARX5_IPV6:
		sparx5_rr_inet6_make_mask_le(prefix_len, addr_key.mask);
		vcap_netbytes_copy(addr_key.value, addr->ipv6.s6_addr, 16);

		return vcap_rule_add_key_u128(rule, VCAP_KF_IP6_XIP, &addr_key);
	default:
		WARN_ON(1);
		return -EINVAL;
	}
}

static struct sparx5_rr_router_leg *
sparx5_rr_leg_find_by_dev(struct sparx5 *sparx5, struct net_device *dev)
{
	struct sparx5_rr_router_leg *leg;

	list_for_each_entry(leg, &sparx5->router->leg_list, leg_list_node) {
		if (leg->dev == dev)
			return leg;
	}

	return NULL;
}

static struct sparx5_rr_router_leg *
sparx5_rr_leg_find_by_vid(struct sparx5 *sparx5, u16 vid)
{
	struct sparx5_rr_router_leg *leg;

	list_for_each_entry(leg, &sparx5->router->leg_list, leg_list_node) {
		if (leg->vid == vid)
			return leg;
	}

	return NULL;
}

static bool sparx5_rr_bridge_has_legs(struct sparx5 *sparx5,
				      const struct net_device *bridge)
{
	struct sparx5_rr_router_leg *leg;

	list_for_each_entry(leg, &sparx5->router->leg_list, leg_list_node) {
		if (vlan_dev_real_dev(leg->dev) == bridge)
			return true;
	}

	return false;
}

static struct sparx5_rr_fib_entry *
sparx5_rr_fib_entry_lookup(struct sparx5 *sparx5, struct sparx5_rr_fib_key *key)
{
	return rhashtable_lookup_fast(&sparx5->router->fib_ht, key,
				      sparx5_rr_fib_entry_ht_params);
}

static int sparx5_rr_fib_entry_insert(struct sparx5 *sparx5,
				      struct sparx5_rr_fib_entry *fib_entry)
{
	return rhashtable_insert_fast(&sparx5->router->fib_ht,
				      &fib_entry->ht_node,
				      sparx5_rr_fib_entry_ht_params);
}

static void sparx5_rr_fib_entry_remove(struct sparx5 *sparx5,
				       struct sparx5_rr_fib_entry *fib_entry)
{
	rhashtable_remove_fast(&sparx5->router->fib_ht, &fib_entry->ht_node,
			       sparx5_rr_fib_entry_ht_params);
}

static enum sparx5_rr_fib_type sparx5_rr_rtm_type2fib_type(u8 type)
{
	switch (type) {
	case RTN_UNICAST:
		return SPARX5_RR_FIB_TYPE_UNICAST;
	case RTN_LOCAL:
	case RTN_BLACKHOLE:
		return SPARX5_RR_FIB_TYPE_TRAP;
	case RTN_PROHIBIT:
		return SPARX5_RR_FIB_TYPE_PROHIBIT;
	case RTN_UNREACHABLE:
		return SPARX5_RR_FIB_TYPE_UNREACHABLE;
	default:
		return SPARX5_RR_FIB_TYPE_TRAP;
	}
}

static enum sparx5_rr_fib_type
sparx5_rr_fib_info_fib_type(struct sparx5_rr_fib_info *fi)
{
	enum sparx5_rr_fib_type type;

	type = sparx5_rr_rtm_type2fib_type(sparx5_rr_fib_info_type(fi));
	if (fi->version == SPARX5_IPV4 && fi->fen4_info.dscp)
		return SPARX5_RR_FIB_TYPE_TRAP;

	return type;
}

static void
sparx5_rr_fib_entry_fib4_info_set(struct sparx5_rr_fib_entry *fib_entry,
				  struct fib_entry_notifier_info *fen4_info)
{
	fib_info_hold(fen4_info->fi);
	memcpy(&fib_entry->fi.fen4_info, fen4_info, sizeof(*fen4_info));
}

static int
sparx5_rr_fib_entry_fib6_info_add(struct sparx5_rr_fib_entry *fib_entry,
				  struct sparx5_rr_fib6_entry_info *fib6_info)
{
	struct sparx5_rr_fib6_entry_info *f6i = &fib_entry->fi.fe6_info;
	unsigned int old_nrt6, new_nrt6;
	struct fib6_info **rt_arr;

	old_nrt6 = f6i->nrt6;
	new_nrt6 = old_nrt6 + fib6_info->nrt6;

	rt_arr = kzalloc_objs(struct fib6_info *, new_nrt6);
	if (!rt_arr)
		return -ENOMEM;

	for (int i = 0; i < old_nrt6; i++)
		rt_arr[i] = f6i->rt_arr[i];

	for (int i = 0; i < fib6_info->nrt6; i++) {
		struct fib6_info *rt = fib6_info->rt_arr[i];

		rt_arr[old_nrt6 + i] = rt;
		fib6_info_hold(rt);
	}

	kfree(f6i->rt_arr);
	f6i->rt_arr = rt_arr;
	f6i->nrt6 = new_nrt6;

	return 0;
}

static int
sparx5_rr_fib_entry_fib_info_add(struct sparx5_rr_fib_entry *fib_entry,
				 struct sparx5_rr_fib_info *fi)
{
	switch (fi->version) {
	case SPARX5_IPV4:
		/* IPv4 has no appends, so this is a replace. */
		sparx5_rr_fib_entry_fib4_info_set(fib_entry, &fi->fen4_info);
		return 0;
	case SPARX5_IPV6:
		return sparx5_rr_fib_entry_fib6_info_add(fib_entry,
							 &fi->fe6_info);
	default:
		WARN_ON(1);
		return 0;
	}
}

static struct sparx5_rr_fib_entry *
sparx5_rr_fib_entry_create(struct sparx5 *sparx5, struct sparx5_rr_fib_key *key,
			   struct sparx5_rr_fib_info *fi)
{
	struct sparx5_rr_fib_entry *fib_entry;
	int err;

	fib_entry = kzalloc_obj(*fib_entry);
	if (!fib_entry)
		return ERR_PTR(-ENOMEM);

	memcpy(&fib_entry->key, key, sizeof(*key));
	sparx5_rr_fib_info_init(&fib_entry->fi, fi->version);
	fib_entry->type = sparx5_rr_fib_info_fib_type(fi);

	err = sparx5_rr_fib_entry_fib_info_add(fib_entry, fi);
	if (err)
		goto err_fib_info_set;

	err = sparx5_rr_fib_entry_insert(sparx5, fib_entry);
	if (err)
		goto err_fib_entry_insert;

	list_add(&fib_entry->fib_node, &sparx5->router->fib_list);

	return fib_entry;

err_fib_entry_insert:
	sparx5_rr_fib_info_put(&fib_entry->fi);
err_fib_info_set:
	kfree(fib_entry);

	return ERR_PTR(err);
}

#if IS_ENABLED(CONFIG_IPV6)
static void
sparx5_rr_fib6_entry_offload_mark(struct sparx5_rr_fib6_entry_info *fen6_info,
				  bool offload,
				  bool trap,
				  bool offload_failed)
{
	for (int i = 0; i < fen6_info->nrt6; i++)
		fib6_info_hw_flags_set(&init_net, fen6_info->rt_arr[i], offload,
				       trap, offload_failed);
}
#else
static void
sparx5_rr_fib6_entry_offload_mark(struct sparx5_rr_fib6_entry_info *fen6_info,
				  bool offload,
				  bool trap,
				  bool offload_failed)
{
}
#endif

static void
sparx5_rr_fib4_entry_offload_mark(struct fib_entry_notifier_info *fen4_info,
				  bool offload,
				  bool trap,
				  bool offload_failed)
{
	struct fib_rt_info fri;

	fri.fi = fen4_info->fi;
	fri.tb_id = fen4_info->tb_id;
	fri.dst = cpu_to_be32(fen4_info->dst);
	fri.dst_len = fen4_info->dst_len;
	fri.dscp = fen4_info->dscp;
	fri.type = fen4_info->type;
	fri.offload = offload;
	fri.trap = trap;
	fri.offload_failed = offload_failed;

	fib_alias_hw_flags_set(&init_net, &fri);
}

static void sparx5_rr_fib_info_offload_mark(struct sparx5_rr_fib_info *fi,
					    bool offload, bool trap,
					    bool offload_failed)
{
	switch (fi->version) {
	case SPARX5_IPV4:
		sparx5_rr_fib4_entry_offload_mark(&fi->fen4_info, offload, trap,
						  offload_failed);
		break;
	case SPARX5_IPV6:
		sparx5_rr_fib6_entry_offload_mark(&fi->fe6_info, offload, trap,
						  offload_failed);
		break;
	}
}

static void sparx5_rr_fib_info_src_mark(struct sparx5_rr_fib_info *fi)
{
	if (fi->version == SPARX5_IPV6 && fi->fe6_info.rt_arr[0]->fib6_src.plen)
		sparx5_rr_fib_info_offload_mark(fi, false, false, true);
}

static void
sparx5_rr_fib_entry_offload_mark(struct sparx5_rr_fib_entry *fib_entry)
{
	/* Every rule the driver programs traps to the CPU. */
	sparx5_rr_fib_info_offload_mark(&fib_entry->fi, false,
					fib_entry->hw_route.vrule_id_valid &&
					!fib_entry->offload_fail,
					fib_entry->offload_fail);
}

static int
sparx5_rr_lpm_arp_entry_create(struct sparx5 *sparx5,
			       struct sparx5_iaddr *addr,
			       u32 prefix_len, unsigned char mac[ETH_ALEN],
			       u16 evmid, struct sparx5_rr_hw_route *hw_route)
{
	struct net_device *pdev = sparx5->router->port_dev;
	struct vcap_control *vctrl = sparx5->vcap_ctrl;
	u32 priority = sparx5_rr_lpm_prio(prefix_len);
	struct vcap_rule *rule;
	u32 mac_msb, mac_lsb;
	int err;

	sparx5_rr_split_mac(mac, 32, &mac_msb, &mac_lsb);

	rule = vcap_alloc_rule(vctrl, pdev, VCAP_CID_PREROUTING_L0,
			       VCAP_USER_L3, priority, 0);
	if (IS_ERR(rule))
		return PTR_ERR(rule);

	err = sparx5_rr_lpm_rule_xip_add(rule, addr, prefix_len);
	if (err)
		goto out;
	err = vcap_rule_add_key_u32(rule, VCAP_KF_AFFIX, 0, 0);
	if (err)
		goto out;
	err = vcap_rule_add_key_bit(rule, VCAP_KF_DST_FLAG, VCAP_BIT_1);
	if (err)
		goto out;
	err = vcap_rule_add_action_u32(rule, VCAP_AF_MAC_MSB, mac_msb);
	if (err)
		goto out;
	err = vcap_rule_add_action_u32(rule, VCAP_AF_MAC_LSB, mac_lsb);
	if (err)
		goto out;
	err = vcap_rule_add_action_u32(rule, VCAP_AF_ARP_VMID, evmid);
	if (err)
		goto out;
	err = vcap_rule_add_action_bit(rule, VCAP_AF_ARP_ENA, VCAP_BIT_1);
	if (err)
		goto out;

	err = vcap_val_add_rule(rule, sparx5_rr_lpm_proto(addr));
	if (!err) {
		hw_route->vrule_id = rule->id;
		hw_route->vrule_id_valid = true;
	}
out:
	vcap_free_rule(rule);

	return err;
}

/* After the lookup vcap_del_rule() cannot fail, so the caller always
 * drops the rule id.
 */
static void sparx5_rr_lpm_rule_del(struct sparx5 *sparx5, u32 vrule_id,
				   const char *what)
{
	int err;

	err = vcap_del_rule(sparx5->vcap_ctrl, sparx5->router->port_dev,
			    vrule_id);
	if (err)
		dev_err(sparx5->dev, "Failed to delete %s LPM rule %u: %pe\n",
			what, vrule_id, ERR_PTR(err));
}

static int sparx5_rr_fib_entry_hw_apply(struct sparx5 *sparx5,
					struct sparx5_rr_fib_entry *fib_entry)
{
	unsigned char mac[ETH_ALEN] __aligned(2);

	switch (fib_entry->type) {
	/* Ensure kernel can respond with correct ICMP packets. */
	case SPARX5_RR_FIB_TYPE_UNREACHABLE:
	case SPARX5_RR_FIB_TYPE_PROHIBIT:
	/* Trap traffic to the device, even with a default route. */
	case SPARX5_RR_FIB_TYPE_TRAP:
	/* Forwarding through a nexthop is not offloaded, so unicast
	 * routes trap and the kernel forwards them.
	 */
	case SPARX5_RR_FIB_TYPE_UNICAST:
		eth_zero_addr(mac);
		return sparx5_rr_lpm_arp_entry_create(sparx5,
						      &fib_entry->key.addr,
						      fib_entry->key.prefix_len,
						      mac, 0,
						      &fib_entry->hw_route);
	default:
		dev_warn(sparx5->dev, "Fib entry offload, unhandled type=%d\n",
			 fib_entry->type);
		return -EINVAL;
	}
}

static void sparx5_rr_fib_entry_destroy(struct sparx5 *sparx5,
					struct sparx5_rr_fib_entry *fib_entry)
{
	list_del(&fib_entry->fib_node);
	sparx5_rr_fib_entry_remove(sparx5, fib_entry);
	if (fib_entry->hw_route.vrule_id_valid)
		sparx5_rr_lpm_rule_del(sparx5, fib_entry->hw_route.vrule_id,
				       "route");
	/* Clear the flags before dropping the references, the route may
	 * outlive the offload.
	 */
	sparx5_rr_fib_info_offload_mark(&fib_entry->fi, false, false,
					fib_entry->offload_fail);
	sparx5_rr_fib_info_put(&fib_entry->fi);
	kfree(fib_entry);
}

/* Point a tracked entry at the route replacing its existing one. */
static void
sparx5_rr_fib_entry_fi_replace(struct sparx5_rr_fib_entry *fib_entry,
			       struct sparx5_rr_fib_info *fi)
{
	struct sparx5_rr_fib_info old_fi = fib_entry->fi;

	fib_entry->fi = *fi;
	sparx5_rr_fib_info_init(fi, fi->version);

	sparx5_rr_fib_info_offload_mark(&old_fi, false, false, false);
	sparx5_rr_fib_info_put(&old_fi);

	fib_entry->type = sparx5_rr_fib_info_fib_type(&fib_entry->fi);
}

static void sparx5_rr_leg_base_mac_set(struct sparx5 *sparx5,
				       const unsigned char *mac)
{
	/* Only router teardown passes a zero MAC. The base MAC is otherwise
	 * left programmed after the last leg goes, which is harmless.
	 */
	u8 rleg_type_sel = is_zero_ether_addr(mac) ?
			   0 : SPARX5_RLEG_USE_GLOBAL_BASE_MAC;
	u32 mac_msb, mac_lsb;

	sparx5_rr_split_mac(mac, 24, &mac_msb, &mac_lsb);

	dev_dbg(sparx5->dev, "Router leg base MAC=%pM\n", mac);

	/* ANA_L3, REW and EACL must hold the same leg MAC. */
	spx5_wr(ANA_L3_RLEG_CFG_0_RLEG_MAC_LSB_SET(mac_lsb), sparx5,
		ANA_L3_RLEG_CFG_0);

	spx5_rmw(ANA_L3_RLEG_CFG_1_RLEG_MAC_MSB_SET(mac_msb) |
		 ANA_L3_RLEG_CFG_1_RLEG_MAC_TYPE_SEL_SET(rleg_type_sel),
		 ANA_L3_RLEG_CFG_1_RLEG_MAC_MSB |
		 ANA_L3_RLEG_CFG_1_RLEG_MAC_TYPE_SEL,
		 sparx5, ANA_L3_RLEG_CFG_1);

	spx5_wr(REW_RLEG_CFG_0_RLEG_MAC_LSB_SET(mac_lsb), sparx5,
		REW_RLEG_CFG_0);

	spx5_rmw(REW_RLEG_CFG_1_RLEG_MAC_MSB_SET(mac_msb) |
		 REW_RLEG_CFG_1_RLEG_MAC_TYPE_SEL_SET(rleg_type_sel),
		 REW_RLEG_CFG_1_RLEG_MAC_MSB | REW_RLEG_CFG_1_RLEG_MAC_TYPE_SEL,
		 sparx5, REW_RLEG_CFG_1);

	spx5_wr(EACL_RLEG_CFG_0_RLEG_MAC_LSB_SET(mac_lsb), sparx5,
		EACL_RLEG_CFG_0);

	spx5_rmw(EACL_RLEG_CFG_1_RLEG_MAC_MSB_SET(mac_msb) |
		 EACL_RLEG_CFG_1_RLEG_MAC_TYPE_SEL_SET(rleg_type_sel),
		 EACL_RLEG_CFG_1_RLEG_MAC_MSB |
		 EACL_RLEG_CFG_1_RLEG_MAC_TYPE_SEL,
		 sparx5, EACL_RLEG_CFG_1);
}

/* Enable or disable routing of frames received on the leg. */
static void sparx5_rr_leg_hw_uc_set(struct sparx5 *sparx5,
				    struct sparx5_rr_router_leg *leg,
				    bool enable)
{
	spx5_rmw(ANA_L3_RLEG_CTRL_RLEG_IP4_UC_ENA_SET(enable) |
		 ANA_L3_RLEG_CTRL_RLEG_IP6_UC_ENA_SET(enable),
		 ANA_L3_RLEG_CTRL_RLEG_IP4_UC_ENA |
		 ANA_L3_RLEG_CTRL_RLEG_IP6_UC_ENA, sparx5,
		 ANA_L3_RLEG_CTRL(leg->vmid));
}

/* Route ingress on the leg only while the kernel would receive on it: the
 * upper is up and the bridge carries its vid.
 */
static void sparx5_rr_leg_hw_uc_update(struct sparx5 *sparx5,
				       struct sparx5_rr_router_leg *leg)
{
	sparx5_rr_leg_hw_uc_set(sparx5, leg,
				netif_running(leg->dev) && leg->vlan_present);
}

static void sparx5_rr_leg_hw_init(struct sparx5 *sparx5,
				  struct sparx5_rr_router_leg *leg)
{
	/* Associate Router leg VMID to VLAN */
	spx5_rmw(ANA_L3_VMID_CFG_VMID_SET(leg->vmid), ANA_L3_VMID_CFG_VMID,
		 sparx5, ANA_L3_VMID_CFG(leg->vid));

	/* Enable Router leg for VLAN */
	spx5_rmw(ANA_L3_VLAN_CFG_VLAN_RLEG_ENA_SET(1),
		 ANA_L3_VLAN_CFG_VLAN_RLEG_ENA, sparx5,
		 ANA_L3_VLAN_CFG(leg->vid));

	/* Configure router leg */

	spx5_rmw(ANA_L3_RLEG_CTRL_RLEG_EVID_SET(leg->vid),
		 ANA_L3_RLEG_CTRL_RLEG_EVID, sparx5,
		 ANA_L3_RLEG_CTRL(leg->vmid));

	sparx5_rr_leg_hw_uc_update(sparx5, leg);

	/* Configure egress VLAN in rewriter */
	spx5_rmw(REW_RLEG_CTRL_RLEG_EVID_SET(leg->vid), REW_RLEG_CTRL_RLEG_EVID,
		 sparx5, REW_RLEG_CTRL(leg->vmid));
}

static void sparx5_rr_leg_hw_deinit(struct sparx5 *sparx5,
				    struct sparx5_rr_router_leg *leg)
{
	/* Disable Router leg for VLAN */
	spx5_rmw(ANA_L3_VLAN_CFG_VLAN_RLEG_ENA_SET(0),
		 ANA_L3_VLAN_CFG_VLAN_RLEG_ENA, sparx5,
		 ANA_L3_VLAN_CFG(leg->vid));

	/* Disable IP UC routing on leg */
	spx5_rmw(ANA_L3_RLEG_CTRL_RLEG_IP4_UC_ENA_SET(0) |
		 ANA_L3_RLEG_CTRL_RLEG_IP6_UC_ENA_SET(0) |
		 ANA_L3_RLEG_CTRL_RLEG_EVID_SET(0),
		 ANA_L3_RLEG_CTRL_RLEG_IP4_UC_ENA |
		 ANA_L3_RLEG_CTRL_RLEG_IP6_UC_ENA |
		 ANA_L3_RLEG_CTRL_RLEG_EVID, sparx5,
		 ANA_L3_RLEG_CTRL(leg->vmid));

	/* VMID 0 is harmless, VLAN_RLEG_ENA is already cleared. */
	spx5_rmw(ANA_L3_VMID_CFG_VMID_SET(0), ANA_L3_VMID_CFG_VMID, sparx5,
		 ANA_L3_VMID_CFG(leg->vid));

	/* Clear egress VLAN in rewriter */
	spx5_rmw(REW_RLEG_CTRL_RLEG_EVID_SET(0), REW_RLEG_CTRL_RLEG_EVID,
		 sparx5, REW_RLEG_CTRL(leg->vmid));
}

static int sparx5_rr_lpm_link_local_create(struct sparx5 *sparx5)
{
	unsigned char zero_mac[ETH_ALEN];
	struct sparx5_iaddr addr = { };

	eth_zero_addr(zero_mac);

	/* Trap traffic to fe80::/10 */
	addr.version = SPARX5_IPV6;
	addr.ipv6.in6_u.u6_addr8[0] = 0xfe;
	addr.ipv6.in6_u.u6_addr8[1] = 0x80;

	return sparx5_rr_lpm_arp_entry_create(sparx5, &addr,
					      SPARX5_LINK_LOCAL_PREFIX_LEN,
					      zero_mac, 0,
					      &sparx5->router->link_local);
}

static void sparx5_rr_lpm_link_local_destroy(struct sparx5 *sparx5)
{
	struct sparx5_rr_hw_route *llocal = &sparx5->router->link_local;

	if (!llocal->vrule_id_valid)
		return;

	sparx5_rr_lpm_rule_del(sparx5, llocal->vrule_id, "link-local trap");
	llocal->vrule_id_valid = false;
}

static struct sparx5_rr_router_leg *
__sparx5_rr_leg_alloc(struct sparx5 *sparx5, struct net_device *dev, u16 vmid,
		      u16 vid)
{
	struct sparx5_rr_router_leg *leg;

	leg = kzalloc_obj(*leg);
	if (!leg)
		return NULL;

	leg->dev = dev;
	leg->vmid = vmid;
	leg->vid = vid;
	leg->sparx5 = sparx5;

	return leg;
}

static struct sparx5_rr_router_leg *
sparx5_rr_leg_alloc(struct sparx5 *sparx5, struct net_device *dev, u16 vid)
{
	struct sparx5_rr_router_leg *leg;
	int next_vmid;

	next_vmid = sparx5_vmid_alloc(sparx5);
	if (next_vmid < 0)
		return ERR_PTR(next_vmid);

	leg = __sparx5_rr_leg_alloc(sparx5, dev, next_vmid, vid);
	if (!leg)
		goto err_kzalloc;

	return leg;

err_kzalloc:
	sparx5_vmid_free(sparx5, next_vmid);

	return ERR_PTR(-ENOMEM);
}

static void sparx5_rr_router_leg_destroy(struct sparx5_rr_router_leg *leg)
{
	struct sparx5 *sparx5 = leg->sparx5;

	dev_dbg(sparx5->dev, "Leg destroy vid=%u vmid=%u dev=%s\n", leg->vid,
		leg->vmid, netdev_name(leg->dev));

	sparx5_rr_leg_hw_deinit(sparx5, leg);
	sparx5_vmid_free(leg->sparx5, leg->vmid);
	list_del(&leg->leg_list_node);

	netdev_put(leg->dev, &leg->dev_tracker);
	kfree(leg);
}

static bool sparx5_rr_bridge_vlan_present(struct net_device *bridge, u16 vid)
{
	struct bridge_vlan_info info;

	return !br_vlan_get_info(bridge, vid, &info) &&
	       info.flags & BRIDGE_VLAN_INFO_BRENTRY &&
	       !(info.flags & BRIDGE_VLAN_INFO_UNTAGGED);
}

static struct sparx5_rr_router_leg *
sparx5_rr_router_leg_create(struct sparx5 *sparx5, struct net_device *dev,
			    u16 vid, struct netlink_ext_ack *extack)
{
	struct sparx5_rr_router_leg *leg;

	if (sparx5_rr_leg_find_by_vid(sparx5, vid)) {
		NL_SET_ERR_MSG_MOD(extack,
				   "A router leg already exists for this VLAN id");
		return ERR_PTR(-EBUSY);
	}

	leg = sparx5_rr_leg_alloc(sparx5, dev, vid);
	if (IS_ERR(leg)) {
		if (PTR_ERR(leg) == -ENOSPC)
			NL_SET_ERR_MSG_MOD(extack,
					   "No more router legs available in hardware");
		return leg;
	}

	netdev_hold(dev, &leg->dev_tracker, GFP_KERNEL);

	/* Global router leg base MAC tracks the bridge MAC. */
	sparx5_rr_leg_base_mac_set(sparx5, vlan_dev_real_dev(dev)->dev_addr);

	leg->vlan_present =
		sparx5_rr_bridge_vlan_present(vlan_dev_real_dev(dev), vid);

	list_add(&leg->leg_list_node, &sparx5->router->leg_list);
	sparx5_rr_leg_hw_init(sparx5, leg);

	dev_dbg(sparx5->dev, "Leg create dev=%s vid=%u vmid=%u\n", dev->name,
		leg->vid, leg->vmid);

	return leg;
}

static void sparx5_rr_fib4_del(struct sparx5 *sparx5,
			       struct sparx5_rr_fib_info *fi)
{
	struct sparx5_rr_fib_entry *fib_entry;
	struct sparx5_rr_fib_key key;

	sparx5_rr_fib_info_to_fib_key(fi, &key);

	fib_entry = sparx5_rr_fib_entry_lookup(sparx5, &key);
	if (!fib_entry)
		return;

	sparx5_rr_fib_entry_destroy(sparx5, fib_entry);
}

/* The immediate lower device, unlike vlan_dev_real_dev() which walks
 * past any intermediate vlan device.
 */
static struct net_device *sparx5_rr_vlan_lower_dev(struct net_device *dev)
{
#if IS_ENABLED(CONFIG_VLAN_8021Q)
	return vlan_dev_priv(dev)->real_dev;
#else
	return NULL;
#endif
}

static bool sparx5_rr_dev_real_is_vlan_aware(struct sparx5 *sparx5,
					     struct net_device *dev)
{
	struct net_device *vlan_rdev;
	u16 br_proto;

	if (!is_vlan_dev(dev))
		return false;

	if (!net_eq(dev_net(dev), &init_net))
		return false;

	/* A master owns the receive path, or for an l3mdev the table. */
	if (netdev_master_upper_dev_get(dev))
		return false;

	/* Standalone ports classify into vid 0. */
	if (vlan_dev_vlan_id(dev) == NULL_VID)
		return false;

	vlan_rdev = sparx5_rr_vlan_lower_dev(dev);
	if (sparx5_netdevice_check(vlan_rdev))
		return false;

	if (!net_eq(dev_net(vlan_rdev), &init_net))
		return false;

	/* ANA_L3 has one global leg MAC, which tracks the bridge. A
	 * NET_ADDR_SET upper matches the bytes but stops following.
	 */
	if (dev->addr_assign_type != NET_ADDR_STOLEN ||
	    !ether_addr_equal(dev->dev_addr, vlan_rdev->dev_addr))
		return false;

	/* Legs program per-VLAN state, only on the offloaded bridge. */
	if (bitmap_empty(sparx5->bridge_mask, SPX5_PORTS) ||
	    vlan_rdev != sparx5->hw_bridge_dev ||
	    !br_vlan_enabled(vlan_rdev))
		return false;

	/* The chip takes both 0x8100 and 0x88A8 into the leg vid, so
	 * only an 802.1Q bridge with a matching upper agrees with it.
	 */
	if (br_vlan_get_proto(vlan_rdev, &br_proto))
		return false;

	if (br_proto != ETH_P_8021Q)
		return false;

	return vlan_dev_vlan_proto(dev) == htons(br_proto);
}

static bool sparx5_rr_fib_info_should_track(struct sparx5_rr_fib_info *fi)
{
	u32 tb_id = sparx5_rr_fib_info_tb_id(fi);

	return tb_id == RT_TABLE_MAIN || tb_id == RT_TABLE_LOCAL;
}

static int sparx5_rr_fib_replace(struct sparx5 *sparx5,
				 struct sparx5_rr_fib_info *fi)
{
	struct sparx5_rr_fib_entry *fib_entry;
	struct sparx5_rr_fib_key key;
	int err;

	if (!sparx5_rr_fib_info_should_track(fi))
		return 0;

	if (sparx5_rr_fib_info_should_ignore(fi)) {
		sparx5_rr_fib_info_src_mark(fi);
		return 0;
	}

	sparx5_rr_fib_info_to_fib_key(fi, &key);

	fib_entry = sparx5_rr_fib_entry_lookup(sparx5, &key);
	if (fib_entry) {
		sparx5_rr_fib_entry_fi_replace(fib_entry, fi);
		sparx5_rr_fib_entry_offload_mark(fib_entry);
		return 0;
	}

	/* Holds refs to kernel fib_info */
	fib_entry = sparx5_rr_fib_entry_create(sparx5, &key, fi);
	if (IS_ERR(fib_entry)) {
		sparx5_rr_fib_info_offload_mark(fi, false, false, true);
		return PTR_ERR(fib_entry);
	}

	/* The kernel routes whatever the hardware does not hold. */
	err = sparx5_rr_fib_entry_hw_apply(sparx5, fib_entry);
	fib_entry->offload_fail = !!err;
	if (err)
		sparx5_rr_fib_entry_destroy(sparx5, fib_entry);
	else
		sparx5_rr_fib_entry_offload_mark(fib_entry);

	return err;
}

static void sparx5_rr_fib4_event_work(struct work_struct *work)
{
	struct sparx5_fib_event_work *fib_work =
		container_of(work, struct sparx5_fib_event_work, work);
	struct sparx5 *sparx5 = fib_work->sparx5;
	int err;

	mutex_lock(&sparx5->router->lock);

	switch (fib_work->event) {
	case FIB_EVENT_ENTRY_REPLACE:
		err = sparx5_rr_fib_replace(sparx5, &fib_work->fi);
		if (err)
			dev_warn_ratelimited(sparx5->dev,
					     "FIB replace failed, ip=%pI4h\n",
					     &fib_work->fi.fen4_info.dst);

		break;
	case FIB_EVENT_ENTRY_DEL:
		sparx5_rr_fib4_del(sparx5, &fib_work->fi);
		break;
	default:
		/* FIB_EVENT_ENTRY_APPEND only occurs for IPv6. */
		WARN_ON_ONCE(1); /* BUG */
		break;
	}

	/* Release fib_info hold for workqueue. */
	sparx5_rr_fib_info_put(&fib_work->fi);
	mutex_unlock(&sparx5->router->lock);
	kfree(fib_work);
}

static int sparx5_rr_fib6_append(struct sparx5 *sparx5,
				 struct sparx5_rr_fib_info *fi)
{
	struct sparx5_rr_fib_entry *fib_entry;
	struct sparx5_rr_fib_key key;
	int err;

	if (sparx5_rr_fib_info_should_ignore(fi)) {
		if (sparx5_rr_fib_info_should_track(fi))
			sparx5_rr_fib_info_src_mark(fi);
		return 0;
	}

	sparx5_rr_fib_info_to_fib_key(fi, &key);

	fib_entry = sparx5_rr_fib_entry_lookup(sparx5, &key);
	if (!fib_entry) {
		if (sparx5_rr_fib_info_should_track(fi))
			sparx5_rr_fib_info_offload_mark(fi, false, false, true);
		return 0;
	}

	err = sparx5_rr_fib_entry_fib_info_add(fib_entry, fi);
	if (err) {
		/* The appended siblings are not in fib_entry->fi, so mark
		 * them on their own.
		 */
		sparx5_rr_fib_info_offload_mark(fi, false, false, true);
		fib_entry->offload_fail = true;
		sparx5_rr_fib_entry_destroy(sparx5, fib_entry);
		return err;
	}

	/* The rule already traps the prefix, the new siblings included. */
	sparx5_rr_fib_entry_offload_mark(fib_entry);

	return 0;
}

static bool sparx5_rr_fib6_rt_exists(struct sparx5_rr_fib6_entry_info *f6i,
				     struct fib6_info *rt)
{
	for (int i = 0; i < f6i->nrt6; i++)
		if (f6i->rt_arr[i] == rt)
			return true;

	return false;
}

/* How many of the siblings this entry tracks in a fib6 event. */
static unsigned int
sparx5_rr_fib6_tracked_in_event(struct sparx5_rr_fib_entry *fib_entry,
				struct sparx5_rr_fib6_entry_info *f6i)
{
	struct sparx5_rr_fib6_entry_info *tracked = &fib_entry->fi.fe6_info;
	unsigned int count = 0;

	for (int i = 0; i < tracked->nrt6; i++)
		if (sparx5_rr_fib6_rt_exists(f6i, tracked->rt_arr[i]))
			count++;

	return count;
}

static void sparx5_rr_fib6_nexthop_prune(struct sparx5_rr_fib_entry *fib_entry,
					 struct sparx5_rr_fib6_entry_info *f6i)
{
	struct sparx5_rr_fib6_entry_info *tracked = &fib_entry->fi.fe6_info;
	unsigned int j = 0;

	for (unsigned int i = 0; i < tracked->nrt6; i++) {
		struct fib6_info *rt = tracked->rt_arr[i];

		if (sparx5_rr_fib6_rt_exists(f6i, rt)) {
			sparx5_rr_rt6_release(rt);
			continue;
		}

		tracked->rt_arr[j++] = rt;
	}

	tracked->nrt6 = j;
}

static int sparx5_rr_fib6_del(struct sparx5 *sparx5,
			      struct sparx5_rr_fib_info *fi)
{
	struct sparx5_rr_fib_entry *fib_entry;
	struct sparx5_rr_fib_key key;
	unsigned int deleted;

	sparx5_rr_fib_info_to_fib_key(fi, &key);

	fib_entry = sparx5_rr_fib_entry_lookup(sparx5, &key);
	if (!fib_entry)
		return 0;

	deleted = sparx5_rr_fib6_tracked_in_event(fib_entry, &fi->fe6_info);

	if (!deleted)
		return 0;

	/* Full delete: every sibling the entry tracks is going away. */
	if (deleted == sparx5_rr_fib_info_nhs(&fib_entry->fi)) {
		sparx5_rr_fib_entry_destroy(sparx5, fib_entry);
		return 0;
	}

	/* Partial delete. Remove fi nexthops from fib_entry. */
	sparx5_rr_fib6_nexthop_prune(fib_entry, &fi->fe6_info);

	return 0;
}

static void sparx5_rr_fib6_event_work(struct work_struct *work)
{
	struct sparx5_fib_event_work *fib_work =
		container_of(work, struct sparx5_fib_event_work, work);
	struct sparx5_rr_fib_info *fi = &fib_work->fi;
	struct sparx5 *sparx5 = fib_work->sparx5;
	int err;

	mutex_lock(&sparx5->router->lock);

	switch (fib_work->event) {
	case FIB_EVENT_ENTRY_REPLACE:
		err = sparx5_rr_fib_replace(sparx5, fi);
		if (err)
			dev_warn_ratelimited(sparx5->dev,
					     "FIB 6 replace failed.\n");

		break;

	case FIB_EVENT_ENTRY_APPEND:
		/* IPv6 appends nexthops to an existing route, so fi only
		 * holds the new ones and is merged with the entry.
		 */
		err = sparx5_rr_fib6_append(sparx5, fi);
		if (err)
			dev_warn(sparx5->dev, "FIB 6 append failed.\n");

		break;

	case FIB_EVENT_ENTRY_DEL:
		err = sparx5_rr_fib6_del(sparx5, fi);
		if (err)
			dev_warn(sparx5->dev, "FIB 6 delete failed.\n");

		break;

	default:
		WARN_ON_ONCE(1); /* BUG */
		break;
	}

	/* Release fib6_info holds for workqueue. */
	sparx5_rr_fib_info_put(fi);
	mutex_unlock(&sparx5->router->lock);
	kfree(fib_work);
}

static int sparx5_rr_fib6_work_init(struct sparx5_fib_event_work *fib_work,
				    struct fib6_entry_notifier_info *fen6_info)
{
	struct sparx5_rr_fib6_entry_info *fib6_info = &fib_work->fi.fe6_info;
	struct fib6_info *rt = fen6_info->rt;
	struct fib6_info **rt_arr;
	struct fib6_info *iter;
	unsigned int nrt6;
	int i = 0;

	nrt6 = fen6_info->nsiblings + 1;

	rt_arr = kzalloc_objs(struct fib6_info *, nrt6, GFP_ATOMIC);
	if (!rt_arr)
		return -ENOMEM;

	fib6_info->rt_arr = rt_arr;
	fib6_info->nrt6 = nrt6;

	rt_arr[0] = rt;
	fib6_info_hold(rt);

	if (!fen6_info->nsiblings)
		return 0;

	list_for_each_entry(iter, &rt->fib6_siblings, fib6_siblings) {
		if (i == fen6_info->nsiblings)
			break;

		rt_arr[i + 1] = iter;
		fib6_info_hold(iter);
		i++;
	}

	return 0;
}

static bool sparx5_rr_dev_addr_list_empty_rcu(struct net_device *dev)
{
	struct inet6_dev *inet6_dev;
	struct in_device *in_dev;

	in_dev = __in_dev_get_rcu(dev);
	if (in_dev && rcu_access_pointer(in_dev->ifa_list))
		return false;

	inet6_dev = __in6_dev_get(dev);
	if (inet6_dev && !list_empty(&inet6_dev->addr_list))
		return false;

	return true;
}

static bool sparx5_rr_dev_addr_list_empty(struct net_device *dev)
{
	bool addr_list_empty;

	rcu_read_lock();
	addr_list_empty = sparx5_rr_dev_addr_list_empty_rcu(dev);
	rcu_read_unlock();

	return addr_list_empty;
}

static int __sparx5_rr_inetaddr_event(struct sparx5 *sparx5,
				      struct net_device *dev,
				      unsigned long event,
				      struct netlink_ext_ack *extack)
{
	struct sparx5_rr_router_leg *leg;
	u16 vid;

	switch (event) {
	case NETDEV_UP:
		if (!sparx5_rr_dev_real_is_vlan_aware(sparx5, dev))
			return 0;

		leg = sparx5_rr_leg_find_by_dev(sparx5, dev);
		if (leg)
			return 0;

		vid = vlan_dev_vlan_id(dev);

		leg = sparx5_rr_router_leg_create(sparx5, dev, vid, extack);
		if (IS_ERR(leg))
			return PTR_ERR(leg);
		break;
	case NETDEV_DOWN:
		leg = sparx5_rr_leg_find_by_dev(sparx5, dev);
		if (!leg || !sparx5_rr_dev_addr_list_empty(leg->dev))
			return 0;

		sparx5_rr_router_leg_destroy(leg);
		break;
	}

	return 0;
}

static int sparx5_rr_inetaddr_event_handle(struct sparx5 *sparx5,
					   struct net_device *dev,
					   unsigned long event,
					   struct netlink_ext_ack *extack)
{
	struct sparx5_rr_router_leg *leg;
	int err;

	if (!net_eq(dev_net(dev), &init_net))
		return NOTIFY_DONE;

	mutex_lock(&sparx5->router->lock);
	leg = sparx5_rr_leg_find_by_dev(sparx5, dev);
	err = __sparx5_rr_inetaddr_event(sparx5, dev, event, extack);
	if (!leg && sparx5_rr_leg_find_by_dev(sparx5, dev))
		sparx5_rr_legs_reconcile_schedule(sparx5);
	mutex_unlock(&sparx5->router->lock);

	if (err) {
		NL_SET_ERR_MSG_WEAK_MOD(extack,
					"Failed to offload the L3 router leg");
		if (!extack && net_ratelimit())
			netdev_warn(dev, "Failed to offload L3 router leg: %pe\n",
				    ERR_PTR(err));
	}

	return NOTIFY_DONE;
}

/* Handle fib events. Called in atomic context, with rcu_read_lock(). */
static int sparx5_rr_fib_event(struct notifier_block *nb, unsigned long event,
			       void *ptr)
{
	struct fib6_entry_notifier_info *fen6_info;
	struct fib_entry_notifier_info *fen_info;
	struct sparx5_fib_event_work *fib_work;
	struct fib_notifier_info *info = ptr;
	struct sparx5_router *router;
	int err;

	if (info->family != AF_INET && info->family != AF_INET6)
		return NOTIFY_DONE;

	if (event != FIB_EVENT_ENTRY_REPLACE &&
	    event != FIB_EVENT_ENTRY_DEL &&
	    event != FIB_EVENT_ENTRY_APPEND)
		return NOTIFY_DONE;

	router = container_of(nb, struct sparx5_router, fib_nb);

	fib_work = kzalloc_obj(*fib_work, GFP_ATOMIC);
	if (!fib_work)
		return NOTIFY_BAD;

	fib_work->sparx5 = router->sparx5;
	fib_work->event = event;

	switch (info->family) {
	case AF_INET:
		INIT_WORK(&fib_work->work, sparx5_rr_fib4_event_work);

		fen_info = container_of(info, struct fib_entry_notifier_info,
					info);
		fib_work->fi.fen4_info = *fen_info;
		fib_work->fi.fen4_info.info.extack = NULL;
		fib_work->fi.version = SPARX5_IPV4;

		/* Hold fib_info while item is queued */
		fib_info_hold(fib_work->fi.fen4_info.fi);

		sparx5_rr_schedule_work(router->sparx5, &fib_work->work);
		break;
	case AF_INET6:
		INIT_WORK(&fib_work->work, sparx5_rr_fib6_event_work);

		/* Hold the route and all its siblings while queued. */
		fen6_info = container_of(info, struct fib6_entry_notifier_info,
					 info);
		err = sparx5_rr_fib6_work_init(fib_work, fen6_info);
		if (err)
			goto err_free_work;

		fib_work->fi.version = SPARX5_IPV6;

		sparx5_rr_schedule_work(router->sparx5, &fib_work->work);
		break;
	}

	return NOTIFY_DONE;

err_free_work:
	kfree(fib_work);
	return NOTIFY_BAD;
}

/* Called with RTNL. */
static int sparx5_rr_inet6addr_valid_event(struct notifier_block *nb,
					   unsigned long event, void *ptr)
{
	struct in6_validator_info *i6vi = (struct in6_validator_info *)ptr;
	struct net_device *dev = i6vi->i6vi_dev->dev;
	struct sparx5_router *router;

	ASSERT_RTNL();

	if (event != NETDEV_UP)
		return NOTIFY_DONE;

	router = container_of(nb, struct sparx5_router, inet6addr_valid_nb);

	return sparx5_rr_inetaddr_event_handle(router->sparx5, dev, event,
					       i6vi->extack);
}

/* Called in atomic context. */
static int sparx5_rr_inet6addr_event(struct notifier_block *nb,
				     unsigned long event, void *ptr)
{
	struct inet6_ifaddr *if6 = (struct inet6_ifaddr *)ptr;
	struct net_device *dev = if6->idev->dev;
	struct sparx5_router *router;

	if (event != NETDEV_UP && event != NETDEV_DOWN)
		return NOTIFY_DONE;

	if (!net_eq(dev_net(dev), &init_net))
		return NOTIFY_DONE;

	if (!is_vlan_dev(dev))
		return NOTIFY_DONE;

	router = container_of(nb, struct sparx5_router, inet6addr_nb);
	sparx5_rr_legs_reconcile_schedule(router->sparx5);

	return NOTIFY_DONE;
}

/* Handle address changes, which manage router legs. Called with RTNL. */
static int sparx5_rr_inetaddr_event(struct notifier_block *nb,
				    unsigned long event, void *ptr)
{
	struct in_ifaddr *ifa = (struct in_ifaddr *)ptr;
	struct net_device *dev = ifa->ifa_dev->dev;
	struct sparx5_router *router;

	ASSERT_RTNL();

	if (event != NETDEV_DOWN)
		return NOTIFY_DONE;

	router = container_of(nb, struct sparx5_router, inetaddr_nb);

	return sparx5_rr_inetaddr_event_handle(router->sparx5, dev, event,
					       NULL);
}

/* Called with RTNL. */
static int sparx5_rr_inetaddr_valid_event(struct notifier_block *nb,
					  unsigned long event, void *ptr)
{
	struct in_validator_info *ivi = (struct in_validator_info *)ptr;
	struct net_device *dev = ivi->ivi_dev->dev;
	struct sparx5_router *router;

	ASSERT_RTNL();

	if (event != NETDEV_UP)
		return NOTIFY_DONE;

	router = container_of(nb, struct sparx5_router, inetaddr_valid_nb);

	return sparx5_rr_inetaddr_event_handle(router->sparx5, dev, event,
					       ivi->extack);
}

static void sparx5_rr_leg_withdraw(struct sparx5 *sparx5,
				   struct net_device *dev)
{
	struct sparx5_rr_router_leg *leg;

	mutex_lock(&sparx5->router->lock);
	leg = sparx5_rr_leg_find_by_dev(sparx5, dev);
	if (leg) {
		sparx5_rr_router_leg_destroy(leg);
		sparx5_rr_legs_reconcile_schedule(sparx5);
	}
	mutex_unlock(&sparx5->router->lock);
}

/* Called with RTNL. */
static int sparx5_rr_netdevice_event(struct notifier_block *nb,
				     unsigned long event, void *ptr)
{
	struct net_device *dev = netdev_notifier_info_to_dev(ptr);
	struct sparx5_rr_router_leg *leg;
	struct sparx5_router *router;
	struct sparx5 *sparx5;

	ASSERT_RTNL();

	if (!net_eq(dev_net(dev), &init_net))
		return NOTIFY_OK;

	router = container_of(nb, struct sparx5_router, netdevice_nb);
	sparx5 = router->sparx5;

	switch (event) {
	case NETDEV_PRECHANGEUPPER: {
		struct netdev_notifier_changeupper_info *upper_info = ptr;

		if (upper_info->linking && upper_info->master)
			sparx5_rr_leg_withdraw(sparx5, dev);
		break;
	}
	case NETDEV_CHANGEUPPER:
		if (is_vlan_dev(dev))
			sparx5_rr_legs_reconcile_schedule(sparx5);
		break;
	case NETDEV_UP:
	case NETDEV_DOWN:
		mutex_lock(&router->lock);
		leg = sparx5_rr_leg_find_by_dev(sparx5, dev);
		if (leg)
			sparx5_rr_leg_hw_uc_update(sparx5, leg);
		mutex_unlock(&router->lock);
		if (event == NETDEV_UP && is_vlan_dev(dev) &&
		    vlan_dev_real_dev(dev) == sparx5->hw_bridge_dev)
			sparx5_rr_legs_reconcile_schedule(sparx5);
		break;
	case NETDEV_PRE_CHANGEADDR:
		sparx5_rr_leg_withdraw(sparx5, dev);
		break;
	case NETDEV_CHANGEADDR:
		mutex_lock(&router->lock);
		if (sparx5_rr_bridge_has_legs(sparx5, dev))
			sparx5_rr_leg_base_mac_set(sparx5, dev->dev_addr);
		mutex_unlock(&router->lock);
		if (is_vlan_dev(dev))
			sparx5_rr_legs_reconcile_schedule(sparx5);
		break;
	case NETDEV_UNREGISTER:
		mutex_lock(&router->lock);
		leg = sparx5_rr_leg_find_by_dev(sparx5, dev);
		if (leg)
			sparx5_rr_router_leg_destroy(leg);
		mutex_unlock(&router->lock);
		break;
	}

	return NOTIFY_OK;
}

static void sparx5_rr_router_legs_flush(struct sparx5 *sparx5)
{
	struct sparx5_rr_router_leg *leg, *tmp;

	list_for_each_entry_safe(leg, tmp, &sparx5->router->leg_list,
				 leg_list_node)
		sparx5_rr_router_leg_destroy(leg);
}

/* Follow a vlan of the bridge itself, the kernel only receives on a vlan
 * upper while the bridge carries its vid.
 */
void sparx5_rr_bridge_vlan_clear(struct sparx5 *sparx5,
				 const struct net_device *bridge, u16 vid)
{
	struct sparx5_rr_router_leg *leg;

	if (!sparx5->router)
		return;

	mutex_lock(&sparx5->router->lock);
	list_for_each_entry(leg, &sparx5->router->leg_list, leg_list_node) {
		if (leg->vid != vid || vlan_dev_real_dev(leg->dev) != bridge)
			continue;
		leg->vlan_present = false;
		sparx5_rr_leg_hw_uc_update(sparx5, leg);
	}
	sparx5_rr_legs_reconcile_schedule(sparx5);
	mutex_unlock(&sparx5->router->lock);
}

static void sparx5_rr_legs_reconcile(struct sparx5 *sparx5)
{
	struct sparx5_rr_router_leg *leg, *tmp;
	struct net_device *bridge, *dev;
	struct sparx5_router *router;
	struct list_head *iter;

	ASSERT_RTNL();

	router = sparx5->router;

	mutex_lock(&router->lock);
	list_for_each_entry_safe(leg, tmp, &router->leg_list, leg_list_node) {
		if (sparx5_rr_dev_addr_list_empty(leg->dev) ||
		    !sparx5_rr_dev_real_is_vlan_aware(sparx5, leg->dev)) {
			sparx5_rr_router_leg_destroy(leg);
			continue;
		}

		bridge = vlan_dev_real_dev(leg->dev);
		leg->vlan_present = sparx5_rr_bridge_vlan_present(bridge,
								  leg->vid);
		sparx5_rr_leg_hw_uc_update(sparx5, leg);
	}

	bridge = sparx5->hw_bridge_dev;
	if (!bitmap_empty(sparx5->bridge_mask, SPX5_PORTS) && bridge) {
		netdev_for_each_upper_dev_rcu(bridge, dev, iter) {
			if (!is_vlan_dev(dev) ||
			    sparx5_rr_dev_addr_list_empty(dev))
				continue;
			if (__sparx5_rr_inetaddr_event(sparx5, dev, NETDEV_UP,
						       NULL) && net_ratelimit())
				netdev_warn(dev,
					    "Failed to offload L3 router leg\n");
		}
	}
	mutex_unlock(&router->lock);
}

static void sparx5_rr_legs_work(struct work_struct *work)
{
	struct sparx5_router *router =
		container_of(work, struct sparx5_router, legs_work);

	rtnl_lock();
	sparx5_rr_legs_reconcile(router->sparx5);
	rtnl_unlock();
}

/* Tear down the router legs of a bridge the chip can no longer route on. */
void sparx5_rr_bridge_legs_flush(struct sparx5 *sparx5,
				 const struct net_device *bridge)
{
	struct sparx5_rr_router_leg *leg, *tmp;

	if (!sparx5->router)
		return;

	mutex_lock(&sparx5->router->lock);
	list_for_each_entry_safe(leg, tmp, &sparx5->router->leg_list,
				 leg_list_node) {
		if (vlan_dev_real_dev(leg->dev) == bridge)
			sparx5_rr_router_leg_destroy(leg);
	}
	mutex_unlock(&sparx5->router->lock);
}

void sparx5_rr_port_fwd_update(struct sparx5 *sparx5)
{
	u32 mask[3];

	if (!sparx5->router)
		return;

	bitmap_to_arr32(mask, sparx5->bridge_fwd_mask, SPX5_PORTS);
	spx5_wr(mask[0], sparx5, ANA_L3_L3_UC_ENA);
	if (is_sparx5(sparx5)) {
		spx5_wr(mask[1], sparx5, ANA_L3_L3_UC_ENA1);
		spx5_wr(mask[2], sparx5, ANA_L3_L3_UC_ENA2);
	}
}

static void sparx5_rr_fib_flush(struct sparx5 *sparx5)
{
	struct sparx5_rr_fib_entry *fib_entry, *tmp;

	list_for_each_entry_safe(fib_entry, tmp, &sparx5->router->fib_list,
				 fib_node) {
		/* Nothing offloads the tracked routes now, clear the flags. */
		fib_entry->offload_fail = false;
		sparx5_rr_fib_entry_destroy(sparx5, fib_entry);
	}
}

/* Called when the initial fib dump has to be retried. */
static void sparx5_rr_router_fib_dump_flush(struct notifier_block *nb)
{
	struct sparx5_router *router = container_of(nb, struct sparx5_router,
						    fib_nb);

	/* Drain queued fib work first, so it cannot race the flush. */
	flush_workqueue(router->sparx5_router_owq);

	mutex_lock(&router->lock);
	sparx5_rr_fib_flush(router->sparx5);
	mutex_unlock(&router->lock);
}

/* Restore the reset values programmed by sparx5_rr_router_init(). */
static void sparx5_rr_router_hw_deinit(struct sparx5 *sparx5)
{
	static const unsigned char zero_mac[ETH_ALEN] __aligned(2);

	sparx5_rr_leg_base_mac_set(sparx5, zero_mac);

	spx5_wr(0, sparx5, ANA_L3_L3_UC_ENA);
	if (is_sparx5(sparx5)) {
		spx5_wr(0, sparx5, ANA_L3_L3_UC_ENA1);
		spx5_wr(0, sparx5, ANA_L3_L3_UC_ENA2);
	}

	spx5_rmw(ANA_L3_ROUTING_CFG_L3_ENA_MODE_SET(0) |
		 ANA_L3_ROUTING_CFG_RT_SMAC_UPDATE_ENA_SET(0) |
		 ANA_L3_ROUTING_CFG_CPU_RLEG_IP_HDR_FAIL_REDIR_ENA_SET(0) |
		 ANA_L3_ROUTING_CFG_CPU_IP4_OPTIONS_REDIR_ENA_SET(0) |
		 ANA_L3_ROUTING_CFG_CPU_IP6_HOPBYHOP_REDIR_ENA_SET(0),
		 ANA_L3_ROUTING_CFG_L3_ENA_MODE |
		 ANA_L3_ROUTING_CFG_RT_SMAC_UPDATE_ENA |
		 ANA_L3_ROUTING_CFG_CPU_RLEG_IP_HDR_FAIL_REDIR_ENA |
		 ANA_L3_ROUTING_CFG_CPU_IP4_OPTIONS_REDIR_ENA |
		 ANA_L3_ROUTING_CFG_CPU_IP6_HOPBYHOP_REDIR_ENA,
		 sparx5, ANA_L3_ROUTING_CFG);
	/* IP4_TTL_REDIR_ENA and IP6_HC_REDIR_ENA reset to 1, as set by init. */

	spx5_rmw(ANA_ACL_VCAP_S2_MISC_CTRL_ACL_RT_SEL_SET(2),
		 ANA_ACL_VCAP_S2_MISC_CTRL_ACL_RT_SEL, sparx5,
		 ANA_ACL_VCAP_S2_MISC_CTRL);
}

int sparx5_rr_router_init(struct sparx5 *sparx5)
{
	struct sparx5_router *r;
	int err;

	/* No leg can exist without CONFIG_VLAN_8021Q. */
	if (!IS_ENABLED(CONFIG_VLAN_8021Q))
		return 0;

	if (WARN_ON(!sparx5->data->consts->vmid_cnt ||
		    sparx5->data->consts->vmid_cnt > SPARX5_ROUTER_LEG_N_VMID))
		return -EINVAL;

	r = kzalloc_obj(*r);
	if (!r)
		return -ENOMEM;

	mutex_init(&r->lock);
	r->sparx5 = sparx5;

	INIT_LIST_HEAD(&r->leg_list);
	INIT_LIST_HEAD(&r->fib_list);

	err = rhashtable_init(&r->fib_ht, &sparx5_rr_fib_entry_ht_params);
	if (err)
		goto err_free_router;

	r->sparx5_router_owq = alloc_ordered_workqueue("sparx5_router_owq", 0);
	if (!r->sparx5_router_owq) {
		err = -ENOMEM;
		goto err_fib_ht_destroy;
	}
	INIT_WORK(&r->legs_work, sparx5_rr_legs_work);

	sparx5->router = r;

	/* The VCAP API needs a port net_device, any port will do. */
	for (int i = 0; i < sparx5->data->consts->n_ports; i++) {
		if (!sparx5->ports[i])
			continue;

		r->port_dev = sparx5->ports[i]->ndev;
		if (r->port_dev)
			break;
	}
	if (!r->port_dev) {
		err = -ENXIO;
		goto err_workqueue_destroy;
	}

	sparx5_rr_port_fwd_update(sparx5);

	/* Enable routing and global router options */
	spx5_rmw(ANA_L3_ROUTING_CFG_L3_ENA_MODE_SET(1) |
		 ANA_L3_ROUTING_CFG_RT_SMAC_UPDATE_ENA_SET(1) |
		 ANA_L3_ROUTING_CFG_CPU_RLEG_IP_HDR_FAIL_REDIR_ENA_SET(1) |
		 ANA_L3_ROUTING_CFG_CPU_IP4_OPTIONS_REDIR_ENA_SET(1) |
		 ANA_L3_ROUTING_CFG_CPU_IP6_HOPBYHOP_REDIR_ENA_SET(1) |
		 ANA_L3_ROUTING_CFG_IP6_HC_REDIR_ENA_SET(1) |
		 ANA_L3_ROUTING_CFG_IP4_TTL_REDIR_ENA_SET(1),
		 ANA_L3_ROUTING_CFG_L3_ENA_MODE |
		 ANA_L3_ROUTING_CFG_RT_SMAC_UPDATE_ENA |
		 ANA_L3_ROUTING_CFG_CPU_RLEG_IP_HDR_FAIL_REDIR_ENA |
		 ANA_L3_ROUTING_CFG_CPU_IP4_OPTIONS_REDIR_ENA |
		 ANA_L3_ROUTING_CFG_CPU_IP6_HOPBYHOP_REDIR_ENA |
		 ANA_L3_ROUTING_CFG_IP6_HC_REDIR_ENA |
		 ANA_L3_ROUTING_CFG_IP4_TTL_REDIR_ENA,
		 sparx5, ANA_L3_ROUTING_CFG);

	/* Do the routing frame edits in ANA_ACL rather than REW, so routing
	 * combines with PTP.
	 */
	spx5_rmw(ANA_ACL_VCAP_S2_MISC_CTRL_ACL_RT_SEL_SET(1),
		 ANA_ACL_VCAP_S2_MISC_CTRL_ACL_RT_SEL, sparx5,
		 ANA_ACL_VCAP_S2_MISC_CTRL);

	err = sparx5_rr_lpm_link_local_create(sparx5);
	if (err)
		goto err_router_hw_deinit;

	r->fib_nb.notifier_call = sparx5_rr_fib_event;
	err = register_fib_notifier(&init_net, &r->fib_nb,
				    sparx5_rr_router_fib_dump_flush, NULL);
	if (err)
		goto err_link_local_destroy;

	r->inetaddr_nb.notifier_call = sparx5_rr_inetaddr_event;
	err = register_inetaddr_notifier(&r->inetaddr_nb);
	if (err)
		goto err_unreg_fib_notifier;

	r->inetaddr_valid_nb.notifier_call = sparx5_rr_inetaddr_valid_event;
	err = register_inetaddr_validator_notifier(&r->inetaddr_valid_nb);
	if (err)
		goto err_unreg_inet_notifier;

	r->netdevice_nb.notifier_call = sparx5_rr_netdevice_event;
	err = register_netdevice_notifier(&r->netdevice_nb);
	if (err)
		goto err_unreg_inet_addr_val_notifier;

	r->inet6addr_valid_nb.notifier_call = sparx5_rr_inet6addr_valid_event;
	err = register_inet6addr_validator_notifier(&r->inet6addr_valid_nb);
	if (err)
		goto err_unreg_netdev_notifier;

	r->inet6addr_nb.notifier_call = sparx5_rr_inet6addr_event;
	err = register_inet6addr_notifier(&r->inet6addr_nb);
	if (err)
		goto err_unreg_inet6_addr_val_notifier;

	return 0;

err_unreg_inet6_addr_val_notifier:
	unregister_inet6addr_validator_notifier(&r->inet6addr_valid_nb);
err_unreg_netdev_notifier:
	unregister_netdevice_notifier(&r->netdevice_nb);
err_unreg_inet_addr_val_notifier:
	unregister_inetaddr_validator_notifier(&r->inetaddr_valid_nb);
err_unreg_inet_notifier:
	unregister_inetaddr_notifier(&r->inetaddr_nb);
err_unreg_fib_notifier:
	unregister_fib_notifier(&init_net, &r->fib_nb);
err_link_local_destroy:
	flush_workqueue(r->sparx5_router_owq);
	sparx5_rr_fib_flush(sparx5);
	sparx5_rr_lpm_link_local_destroy(sparx5);
err_router_hw_deinit:
	sparx5_rr_router_hw_deinit(sparx5);
err_workqueue_destroy:
	destroy_workqueue(r->sparx5_router_owq);
	sparx5_rr_fib_flush(sparx5);
err_fib_ht_destroy:
	rhashtable_destroy(&r->fib_ht);
err_free_router:
	sparx5->router = NULL;
	mutex_destroy(&r->lock);
	kfree(r);

	return err;
}

void sparx5_rr_router_deinit(struct sparx5 *sparx5)
{
	struct sparx5_router *router = sparx5->router;

	if (!router)
		return;

	unregister_inet6addr_notifier(&router->inet6addr_nb);
	unregister_inet6addr_validator_notifier(&router->inet6addr_valid_nb);
	unregister_netdevice_notifier(&router->netdevice_nb);
	unregister_inetaddr_validator_notifier(&router->inetaddr_valid_nb);
	unregister_inetaddr_notifier(&router->inetaddr_nb);
	unregister_fib_notifier(&init_net, &router->fib_nb);
	disable_work_sync(&router->legs_work);
	flush_workqueue(router->sparx5_router_owq);

	rtnl_lock();
	mutex_lock(&router->lock);
	sparx5_rr_fib_flush(sparx5);
	sparx5_rr_router_legs_flush(sparx5);
	sparx5_rr_lpm_link_local_destroy(sparx5);
	sparx5_rr_router_hw_deinit(sparx5);
	sparx5->router = NULL;
	mutex_unlock(&router->lock);
	rtnl_unlock();

	destroy_workqueue(router->sparx5_router_owq);
	rhashtable_destroy(&router->fib_ht);
	mutex_destroy(&router->lock);
	kfree(router);
}
