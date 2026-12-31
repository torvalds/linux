// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
#include <linux/if_vlan.h>
#include <net/netlink.h>
#include <net/sch_generic.h>
#include <net/pkt_sched.h>
#include <net/dst.h>
#include <net/ip.h>
#include <net/ip6_fib.h>
#include <net/ip6_route.h>

/* The state is embedded with the fake dst installed on the skb, so
 * sch_frag_xmit() can recover it from skb_dst().  The dst sits in a full
 * rtable or rt6_info because the fragment code casts it to one; dst_entry is
 * first in both, and the union is the first member.
 */
struct sch_frag_state {
	union {
		struct rt6_info rt6;
		struct rtable rt;
	} u;
	int (*xmit)(struct sk_buff *skb);
	u8 l2_data[VLAN_ETH_HLEN];
	struct qdisc_skb_cb cb;
	unsigned long orig_dst;
	__be16 inner_protocol;
	unsigned int l2_len;
	__be16 vlan_proto;
	u16 vlan_tci;
};

/* sch_frag_xmit() recovers the state from skb_dst(), so the dst must be the
 * first byte of either embedded route.
 */
static_assert(offsetof(struct rt6_info, dst) == 0);
static_assert(offsetof(struct rtable, dst) == 0);

static int sch_frag_xmit(struct net *net, struct sock *sk, struct sk_buff *skb)
{
	struct sch_frag_state *st = container_of((void *)skb_dst(skb),
						 struct sch_frag_state, u);

	if (skb_cow_head(skb, st->l2_len) < 0) {
		kfree_skb(skb);
		return -ENOMEM;
	}

	__skb_dst_copy(skb, st->orig_dst);
	*qdisc_skb_cb(skb) = st->cb;
	skb->inner_protocol = st->inner_protocol;
	if (st->vlan_tci & VLAN_CFI_MASK)
		__vlan_hwaccel_put_tag(skb, st->vlan_proto,
				       st->vlan_tci & ~VLAN_CFI_MASK);
	else
		__vlan_hwaccel_clear_tag(skb);

	/* Reconstruct the MAC header.  */
	skb_push(skb, st->l2_len);
	memcpy(skb->data, &st->l2_data, st->l2_len);
	skb_postpush_rcsum(skb, skb->data, st->l2_len);
	skb_reset_mac_header(skb);

	return st->xmit(skb);
}

static void sch_frag_prepare_frag(struct sk_buff *skb,
				  struct sch_frag_state *st,
				  int (*xmit)(struct sk_buff *skb))
{
	unsigned int hlen = skb_network_offset(skb);

	st->orig_dst = skb->_skb_refdst;
	st->cb = *qdisc_skb_cb(skb);
	st->xmit = xmit;
	st->inner_protocol = skb->inner_protocol;
	if (skb_vlan_tag_present(skb))
		st->vlan_tci = skb_vlan_tag_get(skb) | VLAN_CFI_MASK;
	else
		st->vlan_tci = 0;
	st->vlan_proto = skb->vlan_proto;
	st->l2_len = hlen;
	memcpy(&st->l2_data, skb->data, hlen);

	memset(IPCB(skb), 0, sizeof(struct inet_skb_parm));
	skb_pull(skb, hlen);
}

static unsigned int
sch_frag_dst_get_mtu(const struct dst_entry *dst)
{
	return dst->dev->mtu;
}

static struct dst_ops sch_frag_dst_ops = {
	.family = AF_UNSPEC,
	.mtu = sch_frag_dst_get_mtu,
};

static int sch_fragment(struct net *net, struct sk_buff *skb,
			u16 mru, int (*xmit)(struct sk_buff *skb))
{
	int ret = -1;

	if (skb_network_offset(skb) > VLAN_ETH_HLEN) {
		net_warn_ratelimited("L2 header too long to fragment\n");
		goto err;
	}

	if (skb_protocol(skb, true) == htons(ETH_P_IP)) {
		struct sch_frag_state st = { };
		struct dst_entry *dst = &st.u.rt.dst;

		sch_frag_prepare_frag(skb, &st, xmit);
		dst_init(dst, &sch_frag_dst_ops, NULL,
			 DST_OBSOLETE_NONE, DST_NOCOUNT);
		dst->dev = skb->dev;

		skb_dst_set_noref(skb, dst);
		IPCB(skb)->frag_max_size = mru;

		ret = ip_do_fragment(net, skb->sk, skb, sch_frag_xmit);
		refdst_drop(st.orig_dst);
	} else if (skb_protocol(skb, true) == htons(ETH_P_IPV6)) {
		struct sch_frag_state st = { };
		struct dst_entry *dst = &st.u.rt6.dst;

		sch_frag_prepare_frag(skb, &st, xmit);
		dst_init(dst, &sch_frag_dst_ops, NULL,
			 DST_OBSOLETE_NONE, DST_NOCOUNT);
		dst->dev = skb->dev;

		skb_dst_set_noref(skb, dst);
		IP6CB(skb)->frag_max_size = mru;

		ret = ip6_fragment(net, skb->sk, skb, sch_frag_xmit);
		refdst_drop(st.orig_dst);
	} else {
		net_warn_ratelimited("Fail frag %s: eth=%x, MRU=%d, MTU=%d\n",
				     netdev_name(skb->dev),
				     ntohs(skb_protocol(skb, true)), mru,
				     skb->dev->mtu);
		goto err;
	}

	return ret;
err:
	kfree_skb(skb);
	return ret;
}

int sch_frag_xmit_hook(struct sk_buff *skb, int (*xmit)(struct sk_buff *skb))
{
	u16 mru = tc_skb_cb(skb)->mru;
	int err;

	if (mru && skb->len > mru + skb->dev->hard_header_len)
		err = sch_fragment(dev_net(skb->dev), skb, mru, xmit);
	else
		err = xmit(skb);

	return err;
}
EXPORT_SYMBOL_GPL(sch_frag_xmit_hook);
