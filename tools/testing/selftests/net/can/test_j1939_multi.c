// SPDX-License-Identifier: (GPL-2.0-only OR BSD-3-Clause)
/*
 * J1939 multi-frame wire selftests: TP and ETP against CAN_RAW.
 *
 * A CAN_RAW socket plays the transport peer against the kernel J1939 stack,
 * in both directions. It takes the other side of the RTS/CTS/DT/EOMA
 * exchange, for TP with a short message and for ETP with a payload that
 * spans several CTS blocks (DPO windows). The tests also cover the TP CTS
 * block limit and the TP abort and timeout paths.
 *
 * Known stack race: the stack updates a session from the loopback echo of
 * its own TP and ETP frames. A CAN_RAW peer on the same vcan can read
 * that echo first. If the peer replies quickly, the stack can cancel the
 * session. See j1939_lib.sh for where the peer runs. The fix belongs in
 * the stack; this file does not work around it.
 *
 * Run by test_j1939_multi.sh, see j1939_tests.h.
 */
#include <errno.h>

#include "j1939_tests.h"

/* arbitrary addresses */
#define SA_LOCAL		0x90	/* the J1939 socket under test */
#define SA_PEER			0x20	/* the CAN_RAW transport peer */
static_assert((SA_LOCAL != SA_PEER) &&
	      (SA_LOCAL <= J1939_MAX_UNICAST_ADDR) &&
	      (SA_PEER <= J1939_MAX_UNICAST_ADDR),
	      "SA_LOCAL and SA_PEER must be two different unicast addresses");
/*
 * transported message PGN, an arbitrary PDU2 PGN with the DP bit set so a
 * PGN cut to 16 bits fails the check
 */
#define PGN_DATA		(J1939_PGN_DP | 0x0feef)
static_assert(PGN_DATA & J1939_PGN_DP, "PGN_DATA must have the DP bit set");
static_assert(!J1939_IS_PDU1(PGN_DATA) && PGN_DATA <= J1939_PGN_MAX,
	      "PGN_DATA must be a valid PDU2 PGN");

/*
 * Priority for the TP and ETP frames this test injects as the CAN_RAW
 * peer. SAE J1939-21:2001 lists 7 as the TP.CM/TP.DT default and
 * ISO 11783-6:2004 Annex K gives 6 for ETP. The stack checks neither, so
 * one value serves both.
 */
#define PRIO			7

/*
 * PGNs, control bytes and field byte offsets (_OFF) of TP (SAE J1939-21:2001
 * sections 5.10.3 and 5.10.4) and ETP (ISO 11783-6:2004 K.2.2.1 and K.2.3).
 */

/* PGNs */
#define TP_CM			0x0ec00
#define TP_DT			0x0eb00
#define ETP_CM			0x0c800
#define ETP_DT			0x0c700

/* control bytes */
#define TP_CMD_RTS		0x10
#define TP_CMD_CTS		0x11
#define TP_CMD_EOMA		0x13
#define TP_CMD_ABORT		0xff

#define ETP_CMD_RTS		0x14
#define ETP_CMD_CTS		0x15
#define ETP_CMD_DPO		0x16
#define ETP_CMD_EOMA		0x17

/* field offsets */
#define TP_RTS_SIZE_OFF		1	/* le16 */
#define TP_RTS_PKTS_OFF		3
#define TP_RTS_MAX_PKTS_OFF	4
#define TP_CTS_PKTS_OFF		1
#define TP_CTS_NEXT_OFF		2
#define TP_EOMA_SIZE_OFF	1	/* le16 */
#define TP_EOMA_PKTS_OFF	3
#define TP_ABORT_REASON_OFF	1

/* TP.CM_RTS max packets per CTS: no limit (SAE J1939-21:2001 section 5.10.3) */
#define TP_RTS_NO_LIMIT		0xff

#define ETP_RTS_SIZE_OFF	1	/* le32 */
#define ETP_CTS_PKTS_OFF	1
#define ETP_CTS_NEXT_OFF	2	/* le24 */
#define ETP_DPO_PKTS_OFF	1
#define ETP_DPO_BASE_OFF	2	/* le24, packets before this block */
#define ETP_EOMA_SIZE_OFF	1	/* le32 */

/*
 * largest ETP.CTS packet count: the field is one byte. It is also the
 * kernel's ETP block (pkt.block, applied in j1939_session_tx_cts()).
 */
#define ETP_CTS_MAX_PKTS	UINT8_MAX
/* TP and ETP packet numbers start at 1 */
#define TP_FIRST_PKT		1
/* TP counts DT sequence numbers from the start of the message */
#define TP_BASE_PKT		0

/*
 * arbitrary message sizes, within the asserts below: TP of several
 * packets and above 255 bytes, ETP of several ETP.CTS blocks
 */
#define TP_SIZE			300
static_assert(TP_SIZE > J1939_SF_MAX_SIZE, "TP_SIZE must need TP");
static_assert(TP_SIZE <= J1939_TP_MAX_SIZE, "TP_SIZE must fit TP");
static_assert(TP_SIZE > UINT8_MAX,
	      "TP_SIZE must use the high byte of the TP.CM size field");
static_assert(TP_SIZE % J1939_DT_DATA_LEN != 0,
	      "the last TP DT frame must be partial, so its fill is checked");

#define ETP_SIZE		6000U
static_assert(ETP_SIZE > J1939_TP_MAX_SIZE, "ETP_SIZE must need ETP");
static_assert(J1939_NUM_PKTS(ETP_SIZE) > ETP_CTS_MAX_PKTS,
	      "ETP_SIZE must span several ETP.CTS blocks");
static_assert(ETP_SIZE % J1939_DT_DATA_LEN != 0,
	      "the last ETP DT frame must be partial, so its fill is checked");
static_assert(J1939_NUM_PKTS(ETP_SIZE) % ETP_CTS_MAX_PKTS != 0,
	      "the last ETP block must be partial");

/* an RTS per-CTS limit as large as the message: all packets in one CTS */
#define TP_CTS_ALL		J1939_NUM_PKTS(TP_SIZE)
static_assert(TP_CTS_ALL <= UINT8_MAX, "the TP.CM packet counts are one byte");

/*
 * arbitrary limit on packets per CTS, sent in the RTS, below the packet
 * count of TP_SIZE
 */
#define TP_CTS_LIMIT		3U
static_assert(J1939_NUM_PKTS(TP_SIZE) > TP_CTS_LIMIT,
	      "TP_SIZE must need more packets than TP_CTS_LIMIT");
static_assert(J1939_NUM_PKTS(TP_SIZE) % TP_CTS_LIMIT != 0,
	      "the last TP CTS window must be partial");

/*
 * Connection Abort reasons (SAE J1939-21:2001 Table 6); the kernel names them
 * J1939_XTP_ABORT_*.
 */
#define ABORT_REASON_BUSY	1
#define ABORT_REASON_TIMEOUT	3

/*
 * TP responder T2: wait for the next DT after CTS (SAE J1939-21:2001
 * section 5.10.2.4 and Figure C1).
 */
#define TP_T2_MS		1250
/*
 * TP originator T3: wait for a CTS after RTS (SAE J1939-21:2001 section
 * 5.10.2.4 and Figure C1).
 */
#define TP_T3_MS		1250

/*
 * Bounds for the time from before the test opens its socket to the kernel's
 * abort.
 * The values below are guesses, not spec values.
 */

/* relaxed (default, for slow VMs): catches a timer that fires early or never */
#define TP_RELAXED_EARLY_MS	450
#define TP_RELAXED_LATE_MS	1250
#define TP_RELAXED_MIN_MS(t)	((t) - TP_RELAXED_EARLY_MS)
#define TP_RELAXED_MAX_MS(t)	((t) + TP_RELAXED_LATE_MS)

/* strict: also catches a doubled timer */
#define TP_STRICT_EARLY_MS	100
#define TP_STRICT_LATE_MS	200
#define TP_STRICT_MIN_MS(t)	((t) - TP_STRICT_EARLY_MS)
#define TP_STRICT_MAX_MS(t)	((t) + TP_STRICT_LATE_MS)

/* for any timer: the relaxed bounds must contain the strict bounds */
static_assert(TP_RELAXED_EARLY_MS >= TP_STRICT_EARLY_MS,
	      "the relaxed minimum must not be above the strict one");
static_assert(TP_RELAXED_LATE_MS >= TP_STRICT_LATE_MS,
	      "the relaxed maximum must not be below the strict one");
static_assert(TP_T2_MS > TP_RELAXED_EARLY_MS,
	      "TP_T2_MS must exceed TP_RELAXED_EARLY_MS");
static_assert(TP_T3_MS > TP_RELAXED_EARLY_MS,
	      "TP_T3_MS must exceed TP_RELAXED_EARLY_MS");
/* so that strict mode catches a doubled T2 or T3 */
static_assert(TP_STRICT_LATE_MS < TP_T2_MS,
	      "TP_STRICT_LATE_MS must stay below TP_T2_MS");
static_assert(TP_STRICT_LATE_MS < TP_T3_MS,
	      "TP_STRICT_LATE_MS must stay below TP_T3_MS");

FIXTURE(j1939_multi)
{
	int ifindex;
	int j1939;
	int raw;
};

FIXTURE_SETUP(j1939_multi)
{
	self->j1939 = -1;
	self->raw = -1;

	J1939_SETUP_IFINDEX(self);

	J1939_SETUP_RAW(self, J1939_RAW_BIG_RCVBUF);
}

FIXTURE_TEARDOWN(j1939_multi)
{
	if (self->j1939 >= 0)
		close(self->j1939);
	if (self->raw >= 0)
		close(self->raw);
}

/*
 * Finish a TP/ETP control frame by embedding its data PGN and sending it on the
 * control PGN. dat must already hold the command and its command-specific
 * bytes.
 */
static bool send_cm_frame_ok(int raw, uint8_t prio, pgn_t cm_pgn, uint8_t da,
			     uint8_t sa, uint8_t *dat, pgn_t data_pgn)
{
	put_pgn(dat, data_pgn);
	return send_raw8_ok(raw, prio, cm_pgn, da, sa, dat);
}

/* send_cm_frame_ok() from the peer to the kernel, for PGN_DATA. */
static bool peer_send_cm_ok(int raw, pgn_t cm_pgn, uint8_t *dat)
{
	return send_cm_frame_ok(raw, PRIO, cm_pgn, SA_LOCAL, SA_PEER, dat,
				PGN_DATA);
}

/*
 * Receive the next control frame on cm_pgn from the kernel to the peer and
 * check that it is a full frame with the control byte cmd and PGN_DATA.
 */
static bool recv_kernel_cm_ok(int raw, pgn_t cm_pgn, uint8_t cmd,
			      struct can_frame *frame, int timeout_ms)
{
	if (!recv_cm_cmd_ok(raw, J1939_PF(cm_pgn), SA_PEER, SA_LOCAL, frame,
			    timeout_ms, cmd))
		return false;

	return frame->len == CAN_MAX_DLEN &&
	       get_le24(&frame->data[J1939_CM_PGN_OFF]) == PGN_DATA;
}

/*
 * Build and send a TP.CM_RTS: message size, total packets and max packets/CTS.
 */
static bool send_tp_rts_ok(int raw, uint8_t prio, pgn_t pgn, uint8_t da,
			   uint8_t sa, uint16_t size, uint8_t total_pkts,
			   uint8_t max_cts_pkts)
{
	uint8_t dat[CAN_MAX_DLEN];

	cm_dat_init(dat, TP_CMD_RTS);
	put_le16(&dat[TP_RTS_SIZE_OFF], size);
	dat[TP_RTS_PKTS_OFF] = total_pkts;
	dat[TP_RTS_MAX_PKTS_OFF] = max_cts_pkts;
	return send_cm_frame_ok(raw, prio, TP_CM, da, sa, dat, pgn);
}

/*
 * Send a burst of count DT frames for the block starting at the 1-based packet
 * next, each carrying up to J1939_DT_DATA_LEN payload bytes from the matching
 * absolute offset. The first frame has sequence number first_seq: TP numbers
 * packets across the whole message (next), ETP starts again at TP_FIRST_PKT
 * in each DPO block.
 */
static bool send_dt_burst_ok(int raw, uint8_t prio, pgn_t dt_pgn, uint8_t da,
			     uint8_t sa, unsigned int next, unsigned int count,
			     const uint8_t *payload, size_t size,
			     unsigned int first_seq)
{
	unsigned int i;

	for (i = 0; i < count; i++) {
		size_t abs_pkt;
		uint8_t seq;

		abs_pkt = next - 1 + i;
		seq = first_seq + i;
		if (!send_dt_ok(raw, prio, dt_pgn, da, sa, seq, payload,
				abs_pkt * J1939_DT_DATA_LEN, size))
			return false;
	}
	return true;
}

/* send_dt_burst_ok() for TP, which numbers packets across the message */
static bool send_tp_dt_burst_ok(int raw, uint8_t da, uint8_t sa,
				unsigned int next, unsigned int count,
				const uint8_t *payload, size_t size)
{
	return send_dt_burst_ok(raw, PRIO, TP_DT, da, sa, next, count, payload,
				size, next);
}

/*
 * Check a CTS or ETP.CTS from the kernel that asks for cts_pkts packets from
 * the 1-based packet next. The peer has sent `sent` of num_pkts packets, so
 * the kernel must ask for packet sent + 1 and for
 * min(cts_limit, num_pkts - sent) packets, see j1939_session_tx_cts(). No
 * frame is lost here, so no resend is expected
 * (SAE J1939-21:2001 section 5.10.3.2 allows one for TP).
 */
static bool cts_accept_ok(unsigned int cts_pkts, unsigned int next,
			  unsigned int sent, unsigned int num_pkts,
			  unsigned int cts_limit)
{
	unsigned int want;

	want = num_pkts - sent;
	if (want > cts_limit)
		want = cts_limit;
	if (cts_pkts == want && next == sent + 1)
		return true;

	fprintf(stderr, "# CTS for %u packets from %u, want %u from %u\n",
		cts_pkts, next, want, sent + 1);
	return false;
}

/*
 * Answer each CTS from the kernel with a DT burst from the peer, until
 * num_pkts are delivered. Each CTS must ask for cts_limit packets, or for the
 * rest, see cts_accept_ok().
 */
static bool tp_serve_cts_ok(int raw, const uint8_t *payload, size_t size,
			    unsigned int num_pkts, unsigned int cts_limit)
{
	struct can_frame frame;
	unsigned int sent = 0;

	while (sent < num_pkts) {
		unsigned int cts_pkts, next;

		if (!recv_kernel_cm_ok(raw, TP_CM, TP_CMD_CTS, &frame,
				       J1939_RECV_TIMEOUT_MS)) {
			fprintf(stderr, "# no well-formed TP CTS at %u/%u\n",
				sent, num_pkts);
			return false;
		}

		cts_pkts = frame.data[TP_CTS_PKTS_OFF];
		next = frame.data[TP_CTS_NEXT_OFF];	/* 1-based */
		if (!cts_accept_ok(cts_pkts, next, sent, num_pkts, cts_limit))
			return false;

		if (!send_tp_dt_burst_ok(raw, SA_LOCAL, SA_PEER, next, cts_pkts,
					 payload, size))
			return false;

		sent += cts_pkts;
	}
	return true;
}

/*
 * Answer each ETP.CTS from the kernel with a DPO and the block's DT frames,
 * until all size bytes of payload are delivered. Each ETP.CTS must ask
 * for a full block of ETP_CTS_MAX_PKTS packets, or for the rest.
 */
static bool etp_rx_serve_cts_ok(int raw, const uint8_t *payload, size_t size)
{
	uint8_t dat[CAN_MAX_DLEN];
	struct can_frame frame;
	unsigned int num_pkts;
	unsigned int sent = 0;

	num_pkts = J1939_NUM_PKTS(size);
	while (sent < num_pkts) {
		unsigned int cts_pkts, next;

		if (!recv_kernel_cm_ok(raw, ETP_CM, ETP_CMD_CTS, &frame,
				       J1939_RECV_TIMEOUT_MS)) {
			fprintf(stderr, "# no well-formed ETP CTS at %u/%u\n",
				sent, num_pkts);
			return false;
		}

		cts_pkts = frame.data[ETP_CTS_PKTS_OFF];
		next = get_le24(&frame.data[ETP_CTS_NEXT_OFF]);	/* 1-based */
		if (!cts_accept_ok(cts_pkts, next, sent, num_pkts,
				   ETP_CTS_MAX_PKTS))
			return false;

		cm_dat_init(dat, ETP_CMD_DPO);
		dat[ETP_DPO_PKTS_OFF] = cts_pkts;
		put_le24(&dat[ETP_DPO_BASE_OFF], next - 1);
		if (!peer_send_cm_ok(raw, ETP_CM, dat))
			return false;

		if (!send_dt_burst_ok(raw, PRIO, ETP_DT, SA_LOCAL, SA_PEER,
				      next, cts_pkts, payload, size,
				      TP_FIRST_PKT))
			return false;

		sent += cts_pkts;
	}
	return true;
}

/* Message offset of a DT frame's payload; base_pkt as for unpack_dt_into() */
static size_t dt_off(const struct can_frame *frame, unsigned int base_pkt)
{
	return (base_pkt + (frame->data[J1939_DT_SEQ_OFF] - 1)) *
	       J1939_DT_DATA_LEN;
}

/*
 * Scatter a received DT frame's payload into buf, a message of size bytes,
 * at the offset implied by its sequence number. base_pkt is the number of
 * packets before this block (TP_BASE_PKT for TP, the DPO offset for ETP);
 * seq counts from 1 inside the block.
 */
static void unpack_dt_into(uint8_t *buf, size_t size, unsigned int base_pkt,
			   const struct can_frame *frame)
{
	size_t off;

	off = dt_off(frame, base_pkt);
	/* drop a frame with a bad sequence number instead of overrunning buf */
	if (off >= size)
		return;

	memcpy(buf + off, &frame->data[J1939_DT_DATA_OFF],
	       j1939_dt_chunk_len(size, off));
}

/* Are the bytes after the payload in a DT frame all J1939_FILL_BYTE? */
static bool dt_fill_ok(const struct can_frame *frame, size_t size,
		       unsigned int base_pkt)
{
	size_t off;
	size_t i;

	off = dt_off(frame, base_pkt);
	if (off >= size)
		return true;	/* a bad sequence number fails elsewhere */
	for (i = J1939_DT_DATA_OFF + j1939_dt_chunk_len(size, off);
	     i < CAN_MAX_DLEN; i++) {
		if (frame->data[i] != J1939_FILL_BYTE)
			return false;
	}
	return true;
}

/*
 * Receive count DT frames on dt_pgn from the kernel and scatter them into
 * buf, a message of size bytes; base_pkt as for unpack_dt_into(). Each frame
 * must have CAN_MAX_DLEN bytes (the kernel pads the last one with
 * J1939_FILL_BYTE, see j1939_tp_tx_dat(), and dt_fill_ok() checks it) and the
 * sequence number TP_FIRST_PKT + i. That holds for an ETP block and for a TP
 * CTS window that starts at the first packet.
 */
static bool recv_dt_block_ok(int raw, pgn_t dt_pgn, uint8_t *buf, size_t size,
			     unsigned int base_pkt, unsigned int count)
{
	struct can_frame frame;
	unsigned int i;

	for (i = 0; i < count; i++) {
		if (!recv_for_peer_ok(raw, J1939_PF(dt_pgn), SA_PEER, SA_LOCAL,
				      &frame, J1939_RECV_TIMEOUT_MS)) {
			fprintf(stderr, "# missing DT %u of %u\n",
				i + TP_FIRST_PKT, count);
			return false;
		}
		if (frame.len != CAN_MAX_DLEN ||
		    frame.data[J1939_DT_SEQ_OFF] != TP_FIRST_PKT + i) {
			fprintf(stderr, "# DT %u of %u: len %u, seq %u\n",
				i + TP_FIRST_PKT, count, frame.len,
				frame.data[J1939_DT_SEQ_OFF]);
			return false;
		}
		if (!dt_fill_ok(&frame, size, base_pkt)) {
			fprintf(stderr, "# DT %u of %u: bad fill bytes\n",
				i + TP_FIRST_PKT, count);
			return false;
		}
		unpack_dt_into(buf, size, base_pkt, &frame);
	}
	return true;
}

/*
 * Open a TP RX j1939 socket and send the RTS for a TP_SIZE message that
 * starts a receive session.
 */
static bool tp_rx_open_and_send_rts_ok(int *j1939, int raw, int ifindex,
				       uint8_t cts_limit)
{
	*j1939 = j1939_open(ifindex, SA_LOCAL, PGN_DATA);
	if (*j1939 < 0)
		return false;

	return send_tp_rts_ok(raw, PRIO, PGN_DATA, SA_LOCAL, SA_PEER, TP_SIZE,
			      J1939_NUM_PKTS(TP_SIZE), cts_limit);
}

/*
 * TP-RX round-trip: open the j1939 socket, drive a full TP receive from the
 * raw peer advertising cts_limit packets per CTS, and verify the reassembled
 * payload against the sent pattern. Each CTS must ask for cts_limit packets,
 * or for the rest, see cts_accept_ok(). The kernel's EOMA frame is returned
 * via *eoma_out.
 */
static bool tp_rx_roundtrip_ok(FIXTURE_DATA(j1939_multi) *self,
			       uint8_t cts_limit, struct can_frame *eoma_out)
{
	uint8_t payload[TP_SIZE];

	fill_pattern(payload, sizeof(payload));

	if (!tp_rx_open_and_send_rts_ok(&self->j1939, self->raw, self->ifindex,
					cts_limit))
		return false;

	if (!tp_serve_cts_ok(self->raw, payload, sizeof(payload),
			     J1939_NUM_PKTS(TP_SIZE), cts_limit))
		return false;

	if (!recv_kernel_cm_ok(self->raw, TP_CM, TP_CMD_EOMA, eoma_out,
			       J1939_RECV_TIMEOUT_MS))
		return false;

	return recv_verify_ok(self->j1939, payload, sizeof(payload),
			      J1939_RECV_TIMEOUT_MS);
}

/*
 * TP RX: the CAN_RAW peer transmits a TP message to the J1939 socket.
 * raw sends RTS, then answers each CTS from the kernel with DT frames.
 */
TEST_F(j1939_multi, tp_rx_from_raw)
{
	struct can_frame frame;

	/* the RTS allows all packets in one CTS */
	ASSERT_TRUE(tp_rx_roundtrip_ok(self, TP_CTS_ALL, &frame))
		TH_LOG("TP RX round-trip against the raw peer failed");

	/* frame is the kernel's EOMA */
	EXPECT_EQ(get_le16(&frame.data[TP_EOMA_SIZE_OFF]), TP_SIZE);
	EXPECT_EQ(frame.data[TP_EOMA_PKTS_OFF], J1939_NUM_PKTS(TP_SIZE));
}

/*
 * Start a TP/ETP transmit session from the J1939 socket: open a socket bound
 * to SA_LOCAL with no PGN, connect to the peer, send the size bytes of
 * payload and collect the kernel's RTS from the raw peer (cm_pgn/rts_cmd
 * select TP or ETP). *j1939 holds the fd before connect() or send() can
 * fail, so the fixture teardown closes it.
 */
static bool tx_start_session_ok(int *j1939, int raw, int ifindex,
				const void *payload, size_t size, pgn_t cm_pgn,
				uint8_t rts_cmd, struct can_frame *rts)
{
	*j1939 = j1939_open(ifindex, SA_LOCAL, J1939_NO_PGN);
	if (*j1939 < 0)
		return false;

	if (!j1939_connect_ok(*j1939, ifindex, SA_PEER, PGN_DATA))
		return false;

	if (!send_all_ok(*j1939, payload, size))
		return false;

	return recv_kernel_cm_ok(raw, cm_pgn, rts_cmd, rts,
				 J1939_RECV_TIMEOUT_MS);
}

static bool tp_tx_start_session_ok(FIXTURE_DATA(j1939_multi) *self,
				   const void *payload, size_t size,
				   struct can_frame *rts)
{
	return tx_start_session_ok(&self->j1939, self->raw, self->ifindex,
				   payload, size, TP_CM, TP_CMD_RTS, rts);
}

static bool etp_tx_start_session_ok(FIXTURE_DATA(j1939_multi) *self,
				    const void *payload, size_t size,
				    struct can_frame *rts)
{
	return tx_start_session_ok(&self->j1939, self->raw, self->ifindex,
				   payload, size, ETP_CM, ETP_CMD_RTS, rts);
}

/*
 * TP TX: the J1939 socket transmits a TP message to the CAN_RAW peer.
 * raw answers the kernel's RTS with a CTS, collects the DT frames and
 * acknowledges with EOMA, which completes the session. The socket then
 * gets the TX-completion ACK.
 */
TEST_F(j1939_multi, tp_tx_to_raw)
{
	unsigned int num_pkts = J1939_NUM_PKTS(TP_SIZE);
	uint8_t dat[CAN_MAX_DLEN];
	uint8_t payload[TP_SIZE];
	uint8_t rx_buf[TP_SIZE];
	struct can_frame frame;

	fill_pattern(payload, sizeof(payload));
	memset(rx_buf, 0, sizeof(rx_buf));

	ASSERT_TRUE(tp_tx_start_session_ok(self, payload, sizeof(payload),
					   &frame));
	ASSERT_TRUE(errqueue_enable_ack_ok(self->j1939));

	EXPECT_EQ(get_le16(&frame.data[TP_RTS_SIZE_OFF]), TP_SIZE);
	EXPECT_EQ(frame.data[TP_RTS_PKTS_OFF], num_pkts);
	EXPECT_TRUE(frame.data[TP_RTS_MAX_PKTS_OFF] == num_pkts ||
		    frame.data[TP_RTS_MAX_PKTS_OFF] == TP_RTS_NO_LIMIT);

	/* request all packets in one CTS, starting at the first */
	cm_dat_init(dat, TP_CMD_CTS);
	dat[TP_CTS_PKTS_OFF] = num_pkts;
	dat[TP_CTS_NEXT_OFF] = TP_FIRST_PKT;
	ASSERT_TRUE(peer_send_cm_ok(self->raw, TP_CM, dat));

	ASSERT_TRUE(recv_dt_block_ok(self->raw, TP_DT, rx_buf, sizeof(rx_buf),
				     TP_BASE_PKT, num_pkts));
	EXPECT_TRUE(errqueue_empty_ok(self->j1939))
		TH_LOG("error-queue entry or socket error before the EOMA");

	cm_dat_init(dat, TP_CMD_EOMA);
	put_le16(&dat[TP_EOMA_SIZE_OFF], TP_SIZE);
	dat[TP_EOMA_PKTS_OFF] = num_pkts;
	ASSERT_TRUE(peer_send_cm_ok(self->raw, TP_CM, dat));

	EXPECT_EQ(memcmp(payload, rx_buf, sizeof(payload)), 0);
	EXPECT_TRUE(errqueue_read_ack_ok(self->j1939))
		TH_LOG("no TX-completion ACK after the EOMA");
}

/*
 * TP RX, per-CTS block limit: the RTS asks for at most TP_CTS_LIMIT packets
 * per CTS, fewer than the message has. Each CTS from the kernel must ask
 * for TP_CTS_LIMIT packets, or for the rest.
 */
TEST_F(j1939_multi, tp_rx_cts_block_limit)
{
	struct can_frame frame;

	ASSERT_TRUE(tp_rx_roundtrip_ok(self, TP_CTS_LIMIT, &frame))
		TH_LOG("TP RX round-trip against the raw peer failed");

	/* frame is the kernel's EOMA */
	EXPECT_EQ(get_le16(&frame.data[TP_EOMA_SIZE_OFF]), TP_SIZE);
	EXPECT_EQ(frame.data[TP_EOMA_PKTS_OFF], J1939_NUM_PKTS(TP_SIZE));
}

/* Set *min_ms and *max_ms to the abort bounds of a TP timer of timer_ms. */
static void tp_abort_window(int timer_ms, int *min_ms, int *max_ms)
{
	*min_ms = j1939_timing_ms(TP_RELAXED_MIN_MS(timer_ms),
				  TP_STRICT_MIN_MS(timer_ms));
	*max_ms = j1939_timing_ms(TP_RELAXED_MAX_MS(timer_ms),
				  TP_STRICT_MAX_MS(timer_ms));
}

/*
 * Wait until max_ms after t0 for the kernel's Connection Abort to the peer
 * and store it in *frame; *elapsed_ms gets the time from t0 to its arrival.
 */
static bool recv_abort_timed_ok(int raw, const struct timespec *t0, int max_ms,
				struct can_frame *frame, long *elapsed_ms)
{
	struct timespec now;
	bool ok;

	clock_gettime(CLOCK_MONOTONIC, &now);
	*elapsed_ms = timespec_diff_ms(t0, &now);
	if (*elapsed_ms > max_ms)
		return false;

	ok = recv_kernel_cm_ok(raw, TP_CM, TP_CMD_ABORT, frame,
			       max_ms - *elapsed_ms);
	clock_gettime(CLOCK_MONOTONIC, &now);
	*elapsed_ms = timespec_diff_ms(t0, &now);
	return ok;
}

/*
 * Wait for an error on s and return it (SO_ERROR), or 0 if none came within
 * J1939_RECV_TIMEOUT_MS.
 */
static int sock_wait_error(int s)
{
	struct pollfd pfd = { .fd = s };
	socklen_t len;
	int err;

	if (poll(&pfd, 1, J1939_RECV_TIMEOUT_MS) <= 0)
		return 0;
	if (!(pfd.revents & POLLERR))
		return 0;

	len = sizeof(err);
	if (getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &len))
		return 0;
	return err;
}

/*
 * TP TX, RTS->CTS timeout: the J1939 socket starts a TP transmit; the raw peer
 * receives the RTS but never answers with a CTS. The kernel must give up after
 * T3 (TP_T3_MS), send a Connection Abort and report the error to the sender.
 *
 * The kernel starts T3 when it sends the RTS, and starts it again when it
 * receives its own RTS back from the CAN echo (j1939_xtp_rx_rts() in
 * net/can/j1939/transport.c). The wait is timed from before the socket is
 * opened, so a delay in this test cannot make the abort look early.
 */
TEST_F(j1939_multi, tp_tx_rts_cts_timeout)
{
	uint8_t payload[TP_SIZE];
	struct can_frame frame;
	struct timespec t0;
	int min_ms, max_ms;
	long elapsed_ms;

	fill_pattern(payload, sizeof(payload));
	tp_abort_window(TP_T3_MS, &min_ms, &max_ms);

	clock_gettime(CLOCK_MONOTONIC, &t0);
	ASSERT_TRUE(tp_tx_start_session_ok(self, payload, sizeof(payload),
					   &frame));

	ASSERT_TRUE(recv_abort_timed_ok(self->raw, &t0, max_ms, &frame,
					&elapsed_ms))
		TH_LOG("kernel did not send a Connection Abort within %d ms",
		       max_ms);

	/* the T3 timer has to run before the abort */
	ASSERT_GE(elapsed_ms, min_ms)
		TH_LOG("abort after only %ld ms, expected at least %d ms",
		       elapsed_ms, min_ms);
	EXPECT_EQ(frame.data[TP_ABORT_REASON_OFF], ABORT_REASON_TIMEOUT);

	/* j1939_xtp_abort_to_errno() reports a timeout as EHOSTUNREACH */
	EXPECT_EQ(sock_wait_error(self->j1939), EHOSTUNREACH)
		TH_LOG("the sender did not see the aborted session");
}

/*
 * ETP RX: the CAN_RAW peer transmits an ETP message to the J1939 socket.
 * The kernel requests blocks with ETP.CTS; raw answers each with a DPO and
 * the block's DT frames. The payload spans several ETP.CTS blocks.
 */
TEST_F(j1939_multi, etp_rx_from_raw)
{
	static uint8_t payload[ETP_SIZE];
	uint8_t dat[CAN_MAX_DLEN];
	struct can_frame frame;

	fill_pattern(payload, sizeof(payload));

	self->j1939 = j1939_open(self->ifindex, SA_LOCAL, PGN_DATA);
	ASSERT_GE(self->j1939, 0);

	cm_dat_init(dat, ETP_CMD_RTS);
	put_le32(&dat[ETP_RTS_SIZE_OFF], ETP_SIZE);
	ASSERT_TRUE(peer_send_cm_ok(self->raw, ETP_CM, dat));

	ASSERT_TRUE(etp_rx_serve_cts_ok(self->raw, payload, sizeof(payload)));

	ASSERT_TRUE(recv_kernel_cm_ok(self->raw, ETP_CM, ETP_CMD_EOMA, &frame,
				      J1939_RECV_TIMEOUT_MS))
		TH_LOG("no well-formed ETP EOMA from kernel after last DT");
	EXPECT_EQ(get_le32(&frame.data[ETP_EOMA_SIZE_OFF]), ETP_SIZE);

	EXPECT_TRUE(recv_verify_ok(self->j1939, payload, sizeof(payload),
				   J1939_RECV_TIMEOUT_MS))
		TH_LOG("J1939 socket did not get the exact ETP message");
}

/*
 * Ask the kernel for the next ETP block of cts_pkts packets, after got
 * packets are already received. Check its DPO and receive the block into
 * rx_buf, a message of size bytes.
 */
static bool etp_tx_serve_block_ok(FIXTURE_DATA(j1939_multi) *self,
				  uint8_t *rx_buf, size_t size,
				  unsigned int got, unsigned int cts_pkts)
{
	unsigned int dpo_num, dpo_base_pkt;
	uint8_t dat[CAN_MAX_DLEN];
	struct can_frame frame;
	unsigned int next;

	next = got + 1;		/* 1-based */
	cm_dat_init(dat, ETP_CMD_CTS);
	dat[ETP_CTS_PKTS_OFF] = cts_pkts;
	put_le24(&dat[ETP_CTS_NEXT_OFF], next);
	if (!peer_send_cm_ok(self->raw, ETP_CM, dat))
		return false;

	if (!recv_kernel_cm_ok(self->raw, ETP_CM, ETP_CMD_DPO, &frame,
			       J1939_RECV_TIMEOUT_MS)) {
		fprintf(stderr, "# no well-formed DPO after %u packets\n", got);
		return false;
	}

	dpo_num = frame.data[ETP_DPO_PKTS_OFF];
	dpo_base_pkt = get_le24(&frame.data[ETP_DPO_BASE_OFF]);
	if (dpo_num != cts_pkts || dpo_base_pkt != got) {
		fprintf(stderr, "# DPO for %u after %u, want %u after %u\n",
			dpo_num, dpo_base_pkt, cts_pkts, got);
		return false;
	}

	return recv_dt_block_ok(self->raw, ETP_DT, rx_buf, size, dpo_base_pkt,
				dpo_num);
}

/*
 * ETP TX: the J1939 socket transmits an ETP message to the CAN_RAW peer.
 * raw requests the data in blocks of up to ETP_CTS_MAX_PKTS packets
 * (ETP.CTS). For each block the kernel sends a DPO and the DT frames. The
 * EOMA from raw completes the session, and the socket then gets the
 * TX-completion ACK.
 */
TEST_F(j1939_multi, etp_tx_to_raw)
{
	unsigned int num_pkts = J1939_NUM_PKTS(ETP_SIZE);
	static uint8_t payload[ETP_SIZE];
	static uint8_t rx_buf[ETP_SIZE];
	uint8_t dat[CAN_MAX_DLEN];
	struct can_frame frame;
	unsigned int got = 0;

	fill_pattern(payload, sizeof(payload));
	memset(rx_buf, 0, sizeof(rx_buf));

	ASSERT_TRUE(etp_tx_start_session_ok(self, payload, sizeof(payload),
					    &frame));
	ASSERT_TRUE(errqueue_enable_ack_ok(self->j1939));

	EXPECT_EQ(get_le32(&frame.data[ETP_RTS_SIZE_OFF]), ETP_SIZE);

	while (got < num_pkts) {
		unsigned int cts_pkts;

		cts_pkts = num_pkts - got;
		if (cts_pkts > ETP_CTS_MAX_PKTS)
			cts_pkts = ETP_CTS_MAX_PKTS;

		ASSERT_TRUE(etp_tx_serve_block_ok(self, rx_buf, sizeof(rx_buf),
						  got, cts_pkts))
			TH_LOG("ETP block after %u/%u packets failed", got,
			       num_pkts);
		got += cts_pkts;
	}

	EXPECT_TRUE(errqueue_empty_ok(self->j1939))
		TH_LOG("error-queue entry or socket error before the EOMA");

	cm_dat_init(dat, ETP_CMD_EOMA);
	put_le32(&dat[ETP_EOMA_SIZE_OFF], ETP_SIZE);
	ASSERT_TRUE(peer_send_cm_ok(self->raw, ETP_CM, dat));

	EXPECT_EQ(memcmp(payload, rx_buf, sizeof(payload)), 0);
	EXPECT_TRUE(errqueue_read_ack_ok(self->j1939))
		TH_LOG("no TX-completion ACK after the EOMA");
}

/* Send a TP.CM_Abort control frame from the peer to the kernel. */
static bool send_abort_ok(int raw, uint8_t reason)
{
	uint8_t dat[CAN_MAX_DLEN];

	cm_dat_init(dat, TP_CMD_ABORT);
	dat[TP_ABORT_REASON_OFF] = reason;
	return peer_send_cm_ok(raw, TP_CM, dat);
}

/*
 * Open a TP RX j1939 socket, send an RTS that allows all packets in one CTS
 * and check that the first CTS asks for all of them.
 */
static bool tp_rx_start_session_ok(int *j1939, int raw, int ifindex,
				   struct can_frame *cts)
{
	unsigned int sent = 0;

	if (!tp_rx_open_and_send_rts_ok(j1939, raw, ifindex, TP_CTS_ALL))
		return false;

	if (!recv_kernel_cm_ok(raw, TP_CM, TP_CMD_CTS, cts,
			       J1939_RECV_TIMEOUT_MS))
		return false;

	return cts_accept_ok(cts->data[TP_CTS_PKTS_OFF],
			     cts->data[TP_CTS_NEXT_OFF], sent,
			     J1939_NUM_PKTS(TP_SIZE), TP_CTS_ALL);
}

/*
 * TP RX timeout: the CAN_RAW peer opens a session with RTS but never sends the
 * data; the kernel's T2 timer must abort the session and emit a TP.CM_Abort.
 * The kernel starts its receive timer when it gets the RTS
 * (j1939_xtp_rx_rts()). It starts it again as T2 when it sends the CTS
 * (j1939_session_tx_cts()) and on the CAN echo of that CTS
 * (j1939_xtp_rx_cts_one()). The wait is timed from before the socket is
 * opened.
 */
TEST_F(j1939_multi, tp_rx_timeout)
{
	struct can_frame frame;
	struct timespec t0;
	int min_ms, max_ms;
	long elapsed_ms;

	tp_abort_window(TP_T2_MS, &min_ms, &max_ms);

	clock_gettime(CLOCK_MONOTONIC, &t0);
	ASSERT_TRUE(tp_rx_start_session_ok(&self->j1939, self->raw,
					   self->ifindex, &frame))
		TH_LOG("failed to open and start the TP rx session");

	ASSERT_TRUE(recv_abort_timed_ok(self->raw, &t0, max_ms, &frame,
					&elapsed_ms))
		TH_LOG("kernel did not abort the stalled rx session");

	/* the T2 timer has to run before the abort */
	ASSERT_GE(elapsed_ms, min_ms)
		TH_LOG("abort after only %ld ms, expected at least %d ms",
		       elapsed_ms, min_ms);
	EXPECT_EQ(frame.data[TP_ABORT_REASON_OFF], ABORT_REASON_TIMEOUT);
}

/*
 * TP RX abort: the CAN_RAW peer aborts an open session; the kernel must cancel
 * it and deliver nothing to the J1939 socket.
 */
TEST_F(j1939_multi, tp_rx_abort_from_raw)
{
	unsigned int num_pkts = J1939_NUM_PKTS(TP_SIZE);
	uint8_t payload[TP_SIZE];
	struct can_frame frame;

	fill_pattern(payload, sizeof(payload));

	ASSERT_TRUE(tp_rx_start_session_ok(&self->j1939, self->raw,
					   self->ifindex, &frame))
		TH_LOG("failed to open and start the TP rx session");

	ASSERT_TRUE(send_abort_ok(self->raw, ABORT_REASON_BUSY));

	/*
	 * Send all DT frames anyway. A kernel that ignored the abort would
	 * deliver the message.
	 */
	ASSERT_TRUE(send_tp_dt_burst_ok(self->raw, SA_LOCAL, SA_PEER,
					TP_FIRST_PKT, num_pkts, payload,
					sizeof(payload)));

	EXPECT_TRUE(recv_none_ok(self->j1939))
		TH_LOG("socket delivered data despite the abort");
}

int main(int argc, char **argv)
{
	return j1939_test_main(argc, argv, J1939_NEEDS_RAW);
}
