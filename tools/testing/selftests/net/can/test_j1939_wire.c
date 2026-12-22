// SPDX-License-Identifier: (GPL-2.0-only OR BSD-3-Clause)
/*
 * J1939 wire-format selftests: a J1939 socket against CAN_RAW.
 *
 * Run by test_j1939_wire.sh, see j1939_tests.h.
 */
#include <errno.h>

#include "j1939_tests.h"

/* arbitrary addresses and PGNs, within the asserts below */
#define SA_LOCAL		0x90	/* the J1939 socket under test */
#define SA_PEER			0x20	/* the CAN_RAW peer */
/* a destination-specific and a broadcast PGN, both with DP set */
#define PGN_PDU1		(J1939_PGN_DP | 0x0ab00)
#define PGN_PDU2		(J1939_PGN_DP | 0x0feee)
static_assert(J1939_IS_PDU1(PGN_PDU1) && !J1939_IS_PDU1(PGN_PDU2),
	      "PGN_PDU1 must be PDU1 and PGN_PDU2 must be PDU2");
static_assert((PGN_PDU1 & J1939_PGN_DP) && (PGN_PDU2 & J1939_PGN_DP),
	      "both PGNs must have the DP bit set");
static_assert((PGN_PDU1 & UINT8_MAX) == 0,
	      "the kernel rejects a PDU1 PGN whose PS byte is not 0");
static_assert(PGN_PDU1 <= J1939_PGN_MAX && PGN_PDU2 <= J1939_PGN_MAX,
	      "PGN_PDU1 and PGN_PDU2 must be valid PGNs");
static_assert((SA_LOCAL != SA_PEER) &&
	      (SA_LOCAL <= J1939_MAX_UNICAST_ADDR) &&
	      (SA_PEER <= J1939_MAX_UNICAST_ADDR),
	      "SA_LOCAL and SA_PEER must be two different unicast addresses");

#define PRIO			J1939_PRIO_DEFAULT

FIXTURE(j1939_wire)
{
	int ifindex;
	int j1939;
	int raw;
};

FIXTURE_SETUP(j1939_wire)
{
	self->j1939 = -1;
	self->raw = -1;

	J1939_SETUP_IFINDEX(self);

	J1939_SETUP_RAW(self, J1939_RAW_RCVBUF_DEFAULT);
}

FIXTURE_TEARDOWN(j1939_wire)
{
	if (self->j1939 >= 0)
		close(self->j1939);
	if (self->raw >= 0)
		close(self->raw);
}

/*
 * Inject one CAN frame from the raw peer and check that the J1939 socket
 * receives the same CAN_MAX_DLEN-byte payload, from SA_PEER and with PGN pgn.
 * Opens the J1939 RX socket into self->j1939 (the fixture teardown closes it).
 * open_flags are the J1939_OPEN_* flags of the socket. pgn is the PGN of the
 * injected frame and the one the socket binds to; da is the frame's
 * destination.
 */
static bool rx_single_frame_ok(FIXTURE_DATA(j1939_wire) *self, int open_flags,
			       pgn_t pgn, uint8_t da,
			       const uint8_t payload[CAN_MAX_DLEN])
{
	struct sockaddr_can src = {};

	self->j1939 = j1939_open_flags(self->ifindex, J1939_NO_NAME, SA_LOCAL,
				       pgn, open_flags);
	if (self->j1939 < 0) {
		fprintf(stderr, "# open failed: %d\n", errno);
		return false;
	}

	if (!send_raw8_ok(self->raw, PRIO, pgn, da, SA_PEER, payload)) {
		fprintf(stderr, "# raw send failed: %d\n", errno);
		return false;
	}

	if (!recvfrom_verify_ok(self->j1939, payload, CAN_MAX_DLEN,
				J1939_RECV_TIMEOUT_MS, &src)) {
		fprintf(stderr, "# payload missing or not the one sent\n");
		return false;
	}

	if (src.can_addr.j1939.addr != SA_PEER ||
	    src.can_addr.j1939.pgn != pgn) {
		fprintf(stderr, "# SA/PGN 0x%02x/0x%05x, want 0x%02x/0x%05x\n",
			src.can_addr.j1939.addr, src.can_addr.j1939.pgn,
			SA_PEER, pgn);
		return false;
	}
	return true;
}

/*
 * Send one CAN_MAX_DLEN-byte payload from the J1939 socket to the raw peer and
 * return the CAN frame seen on the wire via *frame, so each caller can assert
 * the id fields it cares about. Opens the J1939 TX socket into self->j1939
 * (the fixture teardown closes it) and connects it to (da, pgn);
 * open_flags are its J1939_OPEN_* flags.
 */
static bool tx_to_raw_send_recv_ok(FIXTURE_DATA(j1939_wire) *self,
				   int open_flags, pgn_t pgn, uint8_t da,
				   const uint8_t payload[CAN_MAX_DLEN],
				   struct can_frame *frame)
{
	self->j1939 = j1939_open_flags(self->ifindex, J1939_NO_NAME, SA_LOCAL,
				       J1939_NO_PGN, open_flags);
	if (self->j1939 < 0) {
		fprintf(stderr, "# open failed: %d\n", errno);
		return false;
	}

	if (!j1939_connect_ok(self->j1939, self->ifindex, da, pgn)) {
		fprintf(stderr, "# connect failed: %d\n", errno);
		return false;
	}

	if (!send_all_ok(self->j1939, payload, CAN_MAX_DLEN)) {
		fprintf(stderr, "# send failed: %d\n", errno);
		return false;
	}

	if (!recv_frame_ok(self->raw, frame, J1939_RECV_TIMEOUT_MS)) {
		fprintf(stderr, "# no frame on the raw socket\n");
		return false;
	}
	return true;
}

/* J1939 TX -> CAN_RAW: destination-specific (PDU1) single frame. */
TEST_F(j1939_wire, tx_pdu1_to_raw)
{
	uint8_t payload[CAN_MAX_DLEN];
	struct can_frame frame;

	fill_pattern(payload, sizeof(payload));
	ASSERT_TRUE(tx_to_raw_send_recv_ok(self, J1939_OPEN_NONE, PGN_PDU1,
					   SA_PEER, payload, &frame));
	ASSERT_TRUE(j1939_is_data_frame(frame.can_id))
		TH_LOG("CAN id 0x%08x is not a 29-bit data frame",
		       frame.can_id);

	EXPECT_EQ(j1939_id_prio(frame.can_id), PRIO);
	EXPECT_EQ(j1939_id_sa(frame.can_id), SA_LOCAL);
	EXPECT_EQ(j1939_id_ps(frame.can_id), SA_PEER);
	/* PGN, with the PS (the destination) masked off */
	EXPECT_EQ(j1939_id_pgn(frame.can_id) & J1939_PGN_PDU1_MAX, PGN_PDU1);

	ASSERT_EQ(frame.can_dlc, sizeof(payload));
	EXPECT_EQ(memcmp(frame.data, payload, sizeof(payload)), 0);
}

/* CAN_RAW -> J1939 RX: destination-specific (PDU1) single frame. */
TEST_F(j1939_wire, rx_pdu1_from_raw)
{
	uint8_t payload[CAN_MAX_DLEN];

	fill_pattern(payload, sizeof(payload));
	ASSERT_TRUE(rx_single_frame_ok(self, J1939_OPEN_NONE, PGN_PDU1,
				       SA_LOCAL, payload));
}

/* J1939 TX -> CAN_RAW: broadcast (PDU2) single frame. */
TEST_F(j1939_wire, tx_pdu2_to_raw)
{
	uint8_t payload[CAN_MAX_DLEN];
	struct can_frame frame;

	fill_pattern(payload, sizeof(payload));
	ASSERT_TRUE(tx_to_raw_send_recv_ok(self, J1939_OPEN_BCAST, PGN_PDU2,
					   J1939_NO_ADDR, payload, &frame));
	ASSERT_TRUE(j1939_is_data_frame(frame.can_id))
		TH_LOG("CAN id 0x%08x is not a 29-bit data frame",
		       frame.can_id);

	EXPECT_EQ(j1939_id_prio(frame.can_id), PRIO);
	EXPECT_EQ(j1939_id_sa(frame.can_id), SA_LOCAL);
	EXPECT_EQ(j1939_id_pgn(frame.can_id), PGN_PDU2);

	ASSERT_EQ(frame.can_dlc, sizeof(payload));
	EXPECT_EQ(memcmp(frame.data, payload, sizeof(payload)), 0);
}

/* CAN_RAW -> J1939 RX: broadcast (PDU2) single frame. */
TEST_F(j1939_wire, rx_pdu2_from_raw)
{
	uint8_t payload[CAN_MAX_DLEN];

	fill_pattern(payload, sizeof(payload));
	ASSERT_TRUE(rx_single_frame_ok(self, J1939_OPEN_BCAST, PGN_PDU2,
				       J1939_NO_ADDR, payload));
}

int main(int argc, char **argv)
{
	return j1939_test_main(argc, argv, J1939_NEEDS_RAW);
}
