/* SPDX-License-Identifier: (GPL-2.0-only OR BSD-3-Clause) */
/*
 * Shared helpers for the J1939 selftests.
 *
 * The individual tests are standalone kselftest binaries. This header
 * declares the helpers they share, and j1939_helpers.c holds their code.
 * The parts that use the kselftest harness are in j1939_tests.h.
 *
 * Helpers named *_ok() return true on success and false on failure, with
 * errno set where a system call failed. Helpers that return a file
 * descriptor or an ifindex return -1 on failure.
 *
 * Timing modes: timer checks use relaxed bounds by default, so that slow
 * machines such as QEMU in CI pass. Set J1939_STRICT_TIMING in the
 * environment (any value) for tight bounds on a real machine:
 *
 *	J1939_STRICT_TIMING=1 ./test_j1939_multi.sh
 *
 * Where a bound differs between the modes, the check picks it with
 * j1939_timing_ms().
 */
#ifndef __SELFTESTS_NET_CAN_J1939_HELPERS_H__
#define __SELFTESTS_NET_CAN_J1939_HELPERS_H__

#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <net/if.h>
#include <sys/socket.h>

#include <linux/build_bug.h>
#include <linux/can.h>
#include <linux/can/j1939.h>
#include <linux/can/raw.h>
#include <linux/errqueue.h>
#include <linux/if.h>
#include <linux/math.h>
#include <linux/net_tstamp.h>

#include "clock-helpers.h"

/*
 * How long to wait for an expected frame or message. Not a protocol timer: a
 * guess with room for a slow VM.
 */
#define J1939_RECV_TIMEOUT_MS	2000

/*
 * Timeout for a check that expects no frame. Long enough that a real
 * local frame would have arrived, so a timeout means "nothing came".
 * Much shorter than J1939_RECV_TIMEOUT_MS, to keep the test fast. A guess.
 */
#define J1939_NEG_RECV_TIMEOUT_MS	300
static_assert(J1939_NEG_RECV_TIMEOUT_MS < J1939_RECV_TIMEOUT_MS,
	      "J1939_NEG_RECV_TIMEOUT_MS must be the shorter timeout");

/* Send priority of a new J1939 socket, see j1939_sk_init() in the kernel. */
#define J1939_PRIO_DEFAULT	6

/* Unused data bytes are sent as 0xff (SAE J1939-21:2001 Figures 14, 15). */
#define J1939_FILL_BYTE		0xff

/*
 * PGN fields: PF is the second byte, PS the low byte. A PF of at least
 * J1939_PDU2_PF_MIN selects PDU2, and PS is not an address
 * (SAE J1939-21:2001 sections 5.1.2 and 5.2.5).
 */
#define J1939_PGN_PF_SHIFT	CHAR_BIT	/* below PF: the PS byte */
#define J1939_PDU2_PF_MIN	0xf0
#define J1939_PF(pgn)		(((pgn) >> J1939_PGN_PF_SHIFT) & UINT8_MAX)
#define J1939_IS_PDU1(pgn)	(J1939_PF(pgn) < J1939_PDU2_PF_MIN)

/* Data Page bit of a PGN (SAE J1939-21:2001 sections 5.1.2 and 5.2.3) */
#define J1939_PGN_DP		0x10000

/*
 * Fields of the 29-bit CAN id (SAE J1939-21:2001 section 5.2): the priority,
 * then the PGN, whose PS byte holds the destination of a PDU1 frame, then
 * the source address in the low byte. The j1939_id_*() decoders mask their
 * field, so they take a can_id with the CAN_*_FLAG bits still set.
 */
#define J1939_ID_PRIO_BITS	3
#define J1939_ID_PRIO_SHIFT	(CAN_EFF_ID_BITS - J1939_ID_PRIO_BITS)
#define J1939_ID_PRIO_MASK	((1U << J1939_ID_PRIO_BITS) - 1)
#define J1939_ID_PGN_SHIFT	CHAR_BIT	/* below the PGN: the SA byte */
static_assert(((J1939_PGN_MAX + 1) << J1939_ID_PGN_SHIFT) ==
	      1U << J1939_ID_PRIO_SHIFT,
	      "the PGN field must end where the priority starts");

int j1939_id_prio(canid_t id);
int j1939_id_pgn(canid_t id);
int j1939_id_ps(canid_t id);
int j1939_id_sa(canid_t id);

/* Bytes in a 24-bit field of a TP or ETP control frame. */
#define J1939_LE24_LEN		3

/*
 * Byte offsets in TP and ETP frames (SAE J1939-21:2001 Figures 14 and 15,
 * ISO 11783-6:2004 K.2.2.1 and K.2.3).
 */
#define J1939_CM_CMD_OFF	0	/* control byte */
#define J1939_CM_PGN_OFF	5	/* message PGN, J1939_LE24_LEN bytes */
#define J1939_DT_SEQ_OFF	0	/* sequence number */
#define J1939_DT_DATA_OFF	1	/* first payload byte */
static_assert(J1939_CM_PGN_OFF + J1939_LE24_LEN == CAN_MAX_DLEN,
	      "the message PGN is the last field of a control frame");

/* Sizes and limits. */
#define J1939_SF_MAX_SIZE	CAN_MAX_DLEN	/* largest single frame */

/* payload bytes in one TP/ETP data (DT) frame */
#define J1939_DT_DATA_LEN	(CAN_MAX_DLEN - J1939_DT_DATA_OFF)

/* highest TP sequence number: the field is one byte */
#define J1939_DT_SEQ_MAX	UINT8_MAX

/* largest TP message; anything larger needs ETP */
#define J1939_TP_MAX_SIZE	(J1939_DT_SEQ_MAX * J1939_DT_DATA_LEN)
static_assert(J1939_TP_MAX_SIZE == 1785,
	      "SAE J1939-21:2001 section 5.10.1.1 gives 1785 bytes");

/* number of TP/ETP DT packets needed for len bytes, rounded up */
#define J1939_NUM_PKTS(len)	DIV_ROUND_UP((len), J1939_DT_DATA_LEN)

/*
 * J1939 uses 29-bit data frames only. Its CAN filter in net/can/j1939/main.c
 * drops RTR frames, and error frames never reach it.
 */
bool j1939_is_data_frame(canid_t can_id);

/*
 * Size of a CAN_RAW receive buffer for every frame of the largest ETP test
 * message. A guess with plenty of headroom, not computed. Set best-effort
 * via SO_RCVBUFFORCE.
 */
#define J1939_RAW_BIG_RCVBUF	(8 * 1024 * 1024)

/* Flags for j1939_open_flags(). */
#define J1939_OPEN_NONE		0
#define J1939_OPEN_BCAST	0x1

/* rcvbuf value for open_raw_rcvbuf(): keep the default receive buffer. */
#define J1939_RAW_RCVBUF_DEFAULT	0

/*
 * Set by j1939_test_main() from the environment: CANIF is the interface of
 * the J1939 sockets, CANIF_RAW is the interface of the CAN_RAW peer and
 * defaults to CANIF.
 */
extern char CANIF[IFNAMSIZ];
extern char CANIF_RAW[IFNAMSIZ];

/* Set by j1939_test_main(): the test passed J1939_NEEDS_RAW. */
extern bool j1939_needs_raw;

/*
 * Return relaxed_ms by default, or strict_ms if J1939_STRICT_TIMING is set in
 * the environment. See "Timing modes" at the top of this file.
 */
int j1939_timing_ms(int relaxed_ms, int strict_ms);

/* Resolve the ifindex of the interface named by CANIF. */
int j1939_if_index(void);

/*
 * Open a J1939 socket bound to (name, sa, pgn); flags may set
 * J1939_OPEN_BCAST.
 */
int j1939_open_flags(int ifindex, name_t name, uint8_t sa, pgn_t pgn,
		     int flags);

/* Open a J1939 socket bound to (sa, pgn) with no NAME and no broadcast. */
int j1939_open(int ifindex, uint8_t sa, pgn_t pgn);

/* Connect a J1939 socket to the peer (da, pgn), with no NAME. */
bool j1939_connect_ok(int s, int ifindex, uint8_t da, pgn_t pgn);

/* One sendto() that sent all len bytes; no retry. */
bool j1939_sendto_ok(int s, const void *buf, size_t len, int ifindex,
		     name_t name, uint8_t da, pgn_t pgn);

/* One send(), write() or read() that moved all len bytes; no retry. */
bool send_all_ok(int s, const void *buf, size_t len);
bool write_all_ok(int fd, const void *buf, size_t len);
bool read_all_ok(int fd, void *buf, size_t len);

/*
 * Open a CAN_RAW socket on CANIF_RAW. This also pins the calling thread to
 * the CPU it runs on, or warns if that fails. Unless rcvbuf is
 * J1939_RAW_RCVBUF_DEFAULT, request that SO_RCVBUFFORCE size (best-effort: a
 * failure is logged, not fatal). Fail with EINVAL if the test did not pass
 * J1939_NEEDS_RAW to j1939_test_main().
 */
int open_raw_rcvbuf(int rcvbuf);

/* open_raw_rcvbuf() with the default receive buffer. */
int open_raw(void);

/*
 * Return true if poll() on s times out after J1939_NEG_RECV_TIMEOUT_MS.
 * Otherwise (a message, a socket error or a poll() failure) do one recv()
 * with MSG_DONTWAIT and return false. That recv() drops a waiting message
 * or clears a pending socket error.
 */
bool recv_none_ok(int s);

/*
 * recvfrom() one message on s within timeout_ms, check that it is the len
 * bytes in want, and return the sender in *src unless src is NULL. The buffer
 * has one spare byte, so a longer message fails the check.
 */
bool recvfrom_verify_ok(int s, const void *want, size_t len, int timeout_ms,
			struct sockaddr_can *src);

/* recvfrom_verify_ok() without the sender. */
bool recv_verify_ok(int s, const void *want, size_t len, int timeout_ms);

/* Send len bytes on tx and verify they arrive byte-for-byte on rx. */
bool send_recv_verify_ok(int tx, int rx, const void *buf, size_t len,
			 int timeout_ms);

/* Receive one whole CAN frame from a raw socket within timeout_ms. */
bool recv_frame_ok(int raw, struct can_frame *frame, int timeout_ms);

/*
 * Start a TP/ETP control frame: every byte J1939_FILL_BYTE, then the control
 * byte cmd.
 */
void cm_dat_init(uint8_t *dat, uint8_t cmd);

/*
 * Little-endian codecs for the multi-byte fields of TP/ETP connection
 * management (CM) frames (host-agnostic).
 */
void put_le16(uint8_t *p, uint16_t v);
void put_le24(uint8_t *p, uint32_t v);
void put_le32(uint8_t *p, uint32_t v);
uint16_t get_le16(const uint8_t *p);
uint32_t get_le24(const uint8_t *p);
uint32_t get_le32(const uint8_t *p);

/* Embed the PGN of the transported message into a TP/ETP control frame. */
void put_pgn(uint8_t *dat, pgn_t pgn);

/*
 * Send one J1939-encoded frame of CAN_MAX_DLEN bytes. prio is the J1939
 * priority, 0 (highest) to 7; the PS byte of a PDU1 pgn must be 0.
 */
bool send_raw8_ok(int raw, uint8_t prio, pgn_t pgn, uint8_t da, uint8_t sa,
		  const uint8_t dat[CAN_MAX_DLEN]);

/*
 * Payload bytes of the DT frame that starts at offset off of a message of
 * size bytes; off must be below size.
 */
size_t j1939_dt_chunk_len(size_t size, size_t off);

/*
 * Send a TP/ETP data (DT) frame: sequence number seq and up to
 * J1939_DT_DATA_LEN bytes from offset off of payload, a message of size
 * bytes.
 */
bool send_dt_ok(int raw, uint8_t prio, pgn_t dt_pgn, uint8_t da, uint8_t sa,
		uint8_t seq, const uint8_t *payload, size_t off, size_t size);

/* Milliseconds from a to b (negative if b is earlier), CLOCK_MONOTONIC. */
long timespec_diff_ms(const struct timespec *a, const struct timespec *b);

/*
 * Receive the next frame whose CAN-id PF == want_pf, sent from want_sa to
 * want_da (PS).
 */
bool recv_for_peer_ok(int raw, uint8_t want_pf, uint8_t want_da,
		      uint8_t want_sa, struct can_frame *frame, int timeout_ms);

/* recv_for_peer_ok() and check that the control byte is want_cmd. */
bool recv_cm_cmd_ok(int raw, uint8_t want_pf, uint8_t want_da, uint8_t want_sa,
		    struct can_frame *frame, int timeout_ms, uint8_t want_cmd);

/*
 * Set the J1939 flag option optname (SO_J1939_PROMISC or SO_J1939_ERRQUEUE)
 * to val.
 */
bool j1939_set_flag_ok(int s, int optname, int val);

/*
 * Enable the error queue of s with SOF_TIMESTAMPING_TX_ACK only: a finished
 * send then queues one TX-completion ACK, or an abort entry if the session
 * fails (__j1939_sk_errqueue() in net/can/j1939/socket.c). The kernel reads
 * the timestamping flags when the session ends, so the caller may call this
 * function after the send, as long as the session has not ended.
 */
bool errqueue_enable_ack_ok(int s);

/*
 * Read one message from the error queue of s, set up by
 * errqueue_enable_ack_ok(), and check that it is the TX-completion ACK. With
 * those flags the kernel returns each entry with one cmsg, SCM_J1939_ERRQUEUE.
 * No iovec is passed, so no message data is read.
 */
bool errqueue_read_ack_ok(int s);

/*
 * Does POLLERR stay clear on s for J1939_NEG_RECV_TIMEOUT_MS? An error-queue
 * entry or a pending socket error sets it. Also false if poll() fails.
 */
bool errqueue_empty_ok(int s);

/*
 * Fill buf with a deterministic, position-dependent byte pattern. The
 * i >> CHAR_BIT term makes each 256-byte block of the first 64 KiB differ.
 */
void fill_pattern(uint8_t *buf, size_t len);

/* Is the CAN protocol proto missing from this kernel? */
bool can_proto_missing(int type, int proto);

#endif /* __SELFTESTS_NET_CAN_J1939_HELPERS_H__ */
