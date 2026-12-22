// SPDX-License-Identifier: (GPL-2.0-only OR BSD-3-Clause)
/*
 * Add CAN gateway (CONFIG_CAN_GW) rules that route frames both ways between
 * two interfaces. j1939_lib.sh uses this because iproute2 cannot set up these
 * rules. The kernel removes a rule when its interface is deleted.
 *
 * Usage: j1939_gw IF_A IF_B
 */
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <net/if.h>
#include <sys/socket.h>

#include <linux/build_bug.h>
#include <linux/can.h>
#include <linux/can/gw.h>
#include <linux/kernel.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>

/* an RTM_NEWROUTE request for a CAN->CAN rule, see net/can/gw.c */
struct cgw_req {
	struct nlmsghdr nh;
	struct rtcanmsg rtcan;
	struct rtattr src_attr;
	__u32 src_ifindex;
	struct rtattr dst_attr;
	__u32 dst_ifindex;
};

struct cgw_ack {
	struct nlmsghdr nh;
	struct nlmsgerr err;
};

static_assert(offsetof(struct cgw_req, src_attr) ==
	      NLMSG_SPACE(sizeof(struct rtcanmsg)),
	      "the attributes must follow the aligned rtcanmsg");
static_assert(offsetof(struct cgw_req, dst_attr) ==
	      offsetof(struct cgw_req, src_attr) + RTA_SPACE(sizeof(__u32)),
	      "the attributes must be packed as netlink aligns them");

/* Add a rule from src to dst; return 0 or a negative errno. */
static int cgw_add(int nl, unsigned int src, unsigned int dst)
{
	struct cgw_req req = {
		.nh = {
			.nlmsg_len = sizeof(req),
			.nlmsg_type = RTM_NEWROUTE,
			.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK,
		},
		.rtcan = {
			.can_family = AF_CAN,
			.gwtype = CGW_TYPE_CAN_CAN,
			/*
			 * a vcan has no bus, so only the echo reaches the
			 * sockets on dst
			 */
			.flags = CGW_FLAGS_CAN_ECHO,
		},
		.src_attr = {
			.rta_len = RTA_LENGTH(sizeof(req.src_ifindex)),
			.rta_type = CGW_SRC_IF,
		},
		.src_ifindex = src,
		.dst_attr = {
			.rta_len = RTA_LENGTH(sizeof(req.dst_ifindex)),
			.rta_type = CGW_DST_IF,
		},
		.dst_ifindex = dst,
	};
	struct cgw_ack ack;

	if (send(nl, &req, sizeof(req), 0) < 0)
		return -errno;
	if (recv(nl, &ack, sizeof(ack), 0) < 0)
		return -errno;

	if (ack.nh.nlmsg_type != NLMSG_ERROR)
		return -EPROTO;
	return ack.err.error;
}

enum {
	ARG_IF_A = 1,
	ARG_IF_B,
	ARG_COUNT	/* argc, including argv[0] */
};

int main(int argc, char **argv)
{
	unsigned int if_a, if_b;
	int nl, ret;

	if (argc != ARG_COUNT) {
		fprintf(stderr, "usage: %s IF_A IF_B\n", argv[0]);
		return EXIT_FAILURE;
	}

	if_a = if_nametoindex(argv[ARG_IF_A]);
	if_b = if_nametoindex(argv[ARG_IF_B]);
	if (!if_a || !if_b) {
		fprintf(stderr, "%s: unknown interface\n", argv[0]);
		return EXIT_FAILURE;
	}

	nl = socket(PF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
	if (nl < 0) {
		fprintf(stderr, "%s: netlink socket: %s\n", argv[0],
			strerror(errno));
		return EXIT_FAILURE;
	}

	ret = cgw_add(nl, if_a, if_b);
	if (!ret)
		ret = cgw_add(nl, if_b, if_a);

	close(nl);
	if (ret) {
		fprintf(stderr, "%s: cannot add CAN gateway rule: %s\n",
			argv[0], strerror(-ret));
		return EXIT_FAILURE;
	}
	return EXIT_SUCCESS;
}
