/* SPDX-License-Identifier: (GPL-2.0-only OR BSD-3-Clause) */
/*
 * The parts of the J1939 selftest helpers that use the kselftest harness:
 * the fixture setup macros and j1939_test_main(). The other helpers are in
 * j1939_helpers.h, which this header includes.
 *
 * Each test binary is run by its .sh wrapper (see j1939_lib.sh), which sets up
 * the vcan interfaces and passes their names in the CANIF and CANIF_RAW
 * environment variables; with J1939_NO_PEER=1 it passes no CANIF_RAW.
 */
#ifndef __SELFTESTS_NET_CAN_J1939_TESTS_H__
#define __SELFTESTS_NET_CAN_J1939_TESTS_H__

#include "kselftest_harness.h"
#include "j1939_helpers.h"

/*
 * FIXTURE_SETUP helper: resolve CANIF's ifindex into self->ifindex and abort
 * the test if it cannot be found. Used as a statement:
 * J1939_SETUP_IFINDEX(self);
 */
#define J1939_SETUP_IFINDEX(self)					       \
	do {								       \
		(self)->ifindex = j1939_if_index();			       \
		ASSERT_GT((self)->ifindex, 0)				       \
			TH_LOG("failed to resolve ifindex for '%s': %d",       \
			       CANIF, errno);				       \
	} while (0)

/*
 * FIXTURE_SETUP helper: open a CAN_RAW socket on CANIF_RAW into self->raw
 * with the given SO_RCVBUFFORCE size (or J1939_RAW_RCVBUF_DEFAULT) and abort
 * the test if it cannot be opened. This also pins the test to one CPU, see
 * open_raw_rcvbuf(). Used as a statement: J1939_SETUP_RAW(self, rcvbuf);
 */
#define J1939_SETUP_RAW(self, rcvbuf)					       \
	do {								       \
		(self)->raw = open_raw_rcvbuf(rcvbuf);			       \
		ASSERT_GE((self)->raw, 0)				       \
			TH_LOG("failed to open raw socket: %d", errno);	       \
	} while (0)

/*
 * Flags for j1939_test_main(): what the test binary needs besides CAN_J1939.
 */
#define J1939_NEEDS_NONE	0
#define J1939_NEEDS_RAW		0x1	/* opens CAN_RAW sockets */

/*
 * Body of each test's main(): require CANIF in the environment and a kernel
 * with CAN_J1939, then run the harness. J1939_NEEDS_RAW marks a test that
 * opens CAN_RAW sockets; only such a test may open them. It needs CAN_RAW
 * support and fails at start if the wrapper set J1939_NO_PEER=1. A missing
 * protocol skips the test. Warn when the CAN_RAW peer shares CANIF (see
 * j1939_lib.sh).
 */
static inline int j1939_test_main(int argc, char **argv, unsigned int flags)
{
	const char *raw_ifname;
	const char *no_peer;
	const char *ifname;

	ifname = getenv("CANIF");
	if (!ifname) {
		fprintf(stderr, "# CANIF must name the test interface\n");
		return KSFT_SKIP;
	}
	strncpy(CANIF, ifname, sizeof(CANIF) - 1);

	raw_ifname = getenv("CANIF_RAW");
	if (!raw_ifname || !*raw_ifname)
		raw_ifname = ifname;
	strncpy(CANIF_RAW, raw_ifname, sizeof(CANIF_RAW) - 1);

	j1939_needs_raw = flags & J1939_NEEDS_RAW;
	no_peer = getenv("J1939_NO_PEER");
	if (j1939_needs_raw && no_peer && !strcmp(no_peer, "1")) {
		fprintf(stderr, "# J1939_NO_PEER=1, but CAN_RAW peer needed\n");
		return KSFT_FAIL;
	}

	if (can_proto_missing(SOCK_DGRAM, CAN_J1939)) {
		fprintf(stderr, "# kernel lacks CAN_J1939\n");
		return KSFT_SKIP;
	}
	if (j1939_needs_raw && can_proto_missing(SOCK_RAW, CAN_RAW)) {
		fprintf(stderr, "# kernel lacks CAN_RAW\n");
		return KSFT_SKIP;
	}

	if (j1939_needs_raw && !strcmp(CANIF_RAW, CANIF)) {
		fprintf(stderr, "# WARNING: peer shares %s; TP/ETP may fail\n",
			CANIF);
	}

	return test_harness_run(argc, argv);
}

#endif /* __SELFTESTS_NET_CAN_J1939_TESTS_H__ */
