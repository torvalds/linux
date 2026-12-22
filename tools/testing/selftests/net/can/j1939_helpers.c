// SPDX-License-Identifier: (GPL-2.0-only OR BSD-3-Clause)
/* Code of the shared J1939 selftest helpers, see j1939_helpers.h. */
#include <sched.h>
#include <sys/ioctl.h>

#include "j1939_helpers.h"

char CANIF[IFNAMSIZ];
char CANIF_RAW[IFNAMSIZ];
bool j1939_needs_raw;

int j1939_id_prio(canid_t id)
{
	return (id >> J1939_ID_PRIO_SHIFT) & J1939_ID_PRIO_MASK;
}

int j1939_id_pgn(canid_t id)
{
	return (id >> J1939_ID_PGN_SHIFT) & J1939_PGN_MAX;
}

static int j1939_id_pf(canid_t id)
{
	return J1939_PF(j1939_id_pgn(id));
}

int j1939_id_ps(canid_t id)
{
	return j1939_id_pgn(id) & UINT8_MAX;
}

int j1939_id_sa(canid_t id)
{
	return id & UINT8_MAX;
}

bool j1939_is_data_frame(canid_t can_id)
{
	return (can_id & (CAN_EFF_FLAG | CAN_RTR_FLAG | CAN_ERR_FLAG)) ==
	       CAN_EFF_FLAG;
}

/* Pin the calling thread to the CPU it runs on; any one CPU keeps the order. */
static bool j1939_pin_cpu_ok(void)
{
	cpu_set_t set;
	int cpu;

	cpu = sched_getcpu();
	if (cpu < 0)
		return false;

	CPU_ZERO(&set);
	CPU_SET(cpu, &set);
	return !sched_setaffinity(0, sizeof(set), &set);
}

int j1939_timing_ms(int relaxed_ms, int strict_ms)
{
	return getenv("J1939_STRICT_TIMING") ? strict_ms : relaxed_ms;
}

int j1939_if_index(void)
{
	return if_nametoindex(CANIF);
}

/* Fill a sockaddr_can with the J1939 address (name, addr, pgn). */
static void j1939_fill_sockaddr(struct sockaddr_can *out, int ifindex,
				name_t name, uint8_t addr, pgn_t pgn)
{
	memset(out, 0, sizeof(*out));
	out->can_family = AF_CAN;
	out->can_ifindex = ifindex;
	out->can_addr.j1939.name = name;
	out->can_addr.j1939.addr = addr;
	out->can_addr.j1939.pgn = pgn;
}

int j1939_open_flags(int ifindex, name_t name, uint8_t sa, pgn_t pgn, int flags)
{
	struct sockaddr_can addr;
	int one = 1;
	int s;

	s = socket(PF_CAN, SOCK_DGRAM, CAN_J1939);
	if (s < 0)
		return -1;

	if ((flags & J1939_OPEN_BCAST) &&
	    setsockopt(s, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one))) {
		close(s);
		return -1;
	}

	j1939_fill_sockaddr(&addr, ifindex, name, sa, pgn);
	if (bind(s, (struct sockaddr *)&addr, sizeof(addr))) {
		close(s);
		return -1;
	}
	return s;
}

int j1939_open(int ifindex, uint8_t sa, pgn_t pgn)
{
	return j1939_open_flags(ifindex, J1939_NO_NAME, sa, pgn,
				J1939_OPEN_NONE);
}

/* Connect a J1939 socket to the peer (name, da, pgn). */
static bool j1939_connect_name_ok(int s, int ifindex, name_t name, uint8_t da,
				  pgn_t pgn)
{
	struct sockaddr_can addr;

	j1939_fill_sockaddr(&addr, ifindex, name, da, pgn);
	return !connect(s, (struct sockaddr *)&addr, sizeof(addr));
}

bool j1939_connect_ok(int s, int ifindex, uint8_t da, pgn_t pgn)
{
	return j1939_connect_name_ok(s, ifindex, J1939_NO_NAME, da, pgn);
}

/* sendto() len bytes from buf to the J1939 destination dst. */
static ssize_t j1939_sendto_addr(int s, const void *buf, size_t len,
				 const struct sockaddr_can *dst)
{
	return sendto(s, buf, len, 0, (const struct sockaddr *)dst,
		      sizeof(*dst));
}

/* sendto() len bytes from buf to the J1939 (name, da, pgn) destination. */
static ssize_t j1939_sendto(int s, const void *buf, size_t len, int ifindex,
			    name_t name, uint8_t da, pgn_t pgn)
{
	struct sockaddr_can dst;

	j1939_fill_sockaddr(&dst, ifindex, name, da, pgn);
	return j1939_sendto_addr(s, buf, len, &dst);
}

bool j1939_sendto_ok(int s, const void *buf, size_t len, int ifindex,
		     name_t name, uint8_t da, pgn_t pgn)
{
	ssize_t want_len = len;

	return j1939_sendto(s, buf, len, ifindex, name, da, pgn) == want_len;
}

bool send_all_ok(int s, const void *buf, size_t len)
{
	ssize_t want_len = len;

	return send(s, buf, len, 0) == want_len;
}

bool write_all_ok(int fd, const void *buf, size_t len)
{
	ssize_t want_len = len;

	return write(fd, buf, len) == want_len;
}

bool read_all_ok(int fd, void *buf, size_t len)
{
	ssize_t want_len = len;

	return read(fd, buf, len) == want_len;
}

int open_raw_rcvbuf(int rcvbuf)
{
	struct sockaddr_can addr = {
		.can_family = AF_CAN,
	};
	unsigned int if_raw;
	int s;

	if (!j1939_needs_raw) {
		fprintf(stderr, "# %s: the test did not pass J1939_NEEDS_RAW\n",
			__func__);
		errno = EINVAL;
		return -1;
	}

	/*
	 * netif_rx() keeps the peer's frames in order only per CPU, so keep
	 * the scheduler from moving this thread.
	 */
	if (!j1939_pin_cpu_ok()) {
		fprintf(stderr, "# %s: cannot pin to one CPU: %d\n", __func__,
			errno);
	}

	if_raw = if_nametoindex(CANIF_RAW);
	if (!if_raw) {
		fprintf(stderr, "%s: unknown interface\n", CANIF_RAW);
		return -1;
	}
	addr.can_ifindex = if_raw;

	s = socket(PF_CAN, SOCK_RAW, CAN_RAW);
	if (s < 0)
		return -1;

	if (rcvbuf != J1939_RAW_RCVBUF_DEFAULT &&
	    setsockopt(s, SOL_SOCKET, SO_RCVBUFFORCE, &rcvbuf,
		       sizeof(rcvbuf))) {
		fprintf(stderr, "# %s: SO_RCVBUFFORCE(%d) failed: %d\n",
			__func__, rcvbuf, errno);
	}

	if (bind(s, (struct sockaddr *)&addr, sizeof(addr))) {
		close(s);
		return -1;
	}
	return s;
}

int open_raw(void)
{
	return open_raw_rcvbuf(J1939_RAW_RCVBUF_DEFAULT);
}

/* poll() + recv(): returns the recv() result, or -1 on timeout/error. */
static ssize_t recv_timeout(int s, void *buf, size_t len, int timeout_ms)
{
	struct pollfd pfd = { .fd = s, .events = POLLIN };

	if (poll(&pfd, 1, timeout_ms) <= 0)
		return -1;
	return recv(s, buf, len, 0);
}

bool recv_none_ok(int s)
{
	struct pollfd pfd = { .fd = s, .events = POLLIN };
	uint8_t drop;

	if (poll(&pfd, 1, J1939_NEG_RECV_TIMEOUT_MS) == 0)
		return true;
	recv(s, &drop, sizeof(drop), MSG_DONTWAIT);
	return false;
}

bool recvfrom_verify_ok(int s, const void *want, size_t len, int timeout_ms,
			struct sockaddr_can *src)
{
	struct pollfd pfd = { .fd = s, .events = POLLIN };
	socklen_t src_len = sizeof(*src);
	ssize_t want_len = len;
	uint8_t *rx_buf;
	ssize_t n = -1;
	size_t rx_len;
	bool ok;

	rx_len = len + 1;
	rx_buf = malloc(rx_len);
	if (!rx_buf)
		return false;

	if (poll(&pfd, 1, timeout_ms) > 0) {
		n = recvfrom(s, rx_buf, rx_len, 0, (struct sockaddr *)src,
			     &src_len);
	}
	ok = n == want_len && !memcmp(want, rx_buf, len);

	free(rx_buf);
	return ok;
}

bool recv_verify_ok(int s, const void *want, size_t len, int timeout_ms)
{
	return recvfrom_verify_ok(s, want, len, timeout_ms, NULL);
}

bool send_recv_verify_ok(int tx, int rx, const void *buf, size_t len,
			 int timeout_ms)
{
	if (!send_all_ok(tx, buf, len))
		return false;
	return recv_verify_ok(rx, buf, len, timeout_ms);
}

bool recv_frame_ok(int raw, struct can_frame *frame, int timeout_ms)
{
	ssize_t want_len = sizeof(*frame);

	return recv_timeout(raw, frame, sizeof(*frame), timeout_ms) == want_len;
}

/*
 * Build the 29-bit CAN id of a J1939 frame. prio must fit in
 * J1939_ID_PRIO_BITS, and the PS byte of a PDU1 pgn must be 0.
 */
static canid_t j1939_canid(uint8_t prio, pgn_t pgn, uint8_t da, uint8_t sa)
{
	canid_t id;

	id = CAN_EFF_FLAG | (prio << J1939_ID_PRIO_SHIFT) |
	     (pgn << J1939_ID_PGN_SHIFT) | sa;

	/* PDU1: the destination goes into the PS byte; PDU2 ignores da */
	if (J1939_IS_PDU1(pgn))
		id |= da << J1939_ID_PGN_SHIFT;
	return id;
}

void cm_dat_init(uint8_t *dat, uint8_t cmd)
{
	memset(dat, J1939_FILL_BYTE, CAN_MAX_DLEN);
	dat[J1939_CM_CMD_OFF] = cmd;
}

static void put_le(uint8_t *p, uint32_t v, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++)
		p[i] = v >> (CHAR_BIT * i);
}

static uint32_t get_le(const uint8_t *p, size_t n)
{
	uint32_t v = 0;
	size_t i;

	for (i = 0; i < n; i++) {
		uint32_t byte = p[i];

		v |= byte << (CHAR_BIT * i);
	}
	return v;
}

void put_le16(uint8_t *p, uint16_t v)
{
	put_le(p, v, sizeof(v));
}

void put_le24(uint8_t *p, uint32_t v)
{
	put_le(p, v, J1939_LE24_LEN);
}

void put_le32(uint8_t *p, uint32_t v)
{
	put_le(p, v, sizeof(v));
}

uint16_t get_le16(const uint8_t *p)
{
	return get_le(p, sizeof(uint16_t));
}

uint32_t get_le24(const uint8_t *p)
{
	return get_le(p, J1939_LE24_LEN);
}

uint32_t get_le32(const uint8_t *p)
{
	return get_le(p, sizeof(uint32_t));
}

void put_pgn(uint8_t *dat, pgn_t pgn)
{
	put_le24(&dat[J1939_CM_PGN_OFF], pgn);
}

bool send_raw8_ok(int raw, uint8_t prio, pgn_t pgn, uint8_t da, uint8_t sa,
		  const uint8_t dat[CAN_MAX_DLEN])
{
	struct can_frame f = {};

	f.can_id = j1939_canid(prio, pgn, da, sa);
	f.can_dlc = CAN_MAX_DLEN;
	memcpy(f.data, dat, CAN_MAX_DLEN);
	return write_all_ok(raw, &f, sizeof(f));
}

size_t j1939_dt_chunk_len(size_t size, size_t off)
{
	size_t n;

	n = size - off;
	return n < J1939_DT_DATA_LEN ? n : J1939_DT_DATA_LEN;
}

bool send_dt_ok(int raw, uint8_t prio, pgn_t dt_pgn, uint8_t da, uint8_t sa,
		uint8_t seq, const uint8_t *payload, size_t off, size_t size)
{
	uint8_t dat[CAN_MAX_DLEN];

	/* a DT frame carries at least one payload byte from off */
	if (off >= size)
		return false;

	memset(dat, J1939_FILL_BYTE, sizeof(dat));
	dat[J1939_DT_SEQ_OFF] = seq;
	memcpy(&dat[J1939_DT_DATA_OFF], payload + off,
	       j1939_dt_chunk_len(size, off));
	return send_raw8_ok(raw, prio, dt_pgn, da, sa, dat);
}

static_assert(__builtin_types_compatible_p(__typeof__(NSEC_PER_SEC),
					   long long) &&
	      __builtin_types_compatible_p(__typeof__(NSEC_PER_MSEC),
					   long long),
	      "timespec_diff_ms() needs signed long long arithmetic");

long timespec_diff_ms(const struct timespec *a, const struct timespec *b)
{
	return ((b->tv_sec - a->tv_sec) * NSEC_PER_SEC +
		(b->tv_nsec - a->tv_nsec)) / NSEC_PER_MSEC;
}

/* Set *deadline to timeout_ms from now on CLOCK_MONOTONIC. */
static void deadline_after_ms(struct timespec *deadline, int timeout_ms)
{
	clock_gettime(CLOCK_MONOTONIC, deadline);
	deadline->tv_sec += timeout_ms / MSEC_PER_SEC;
	deadline->tv_nsec += (timeout_ms % MSEC_PER_SEC) * NSEC_PER_MSEC;
	if (deadline->tv_nsec >= NSEC_PER_SEC) {
		deadline->tv_sec++;
		deadline->tv_nsec -= NSEC_PER_SEC;
	}
}

/*
 * Poll and recv on raw until match() accepts a frame, or time out. match()
 * gets the raw can_id; the j1939_id_*() decoders mask the flag bits. Other
 * traffic must not extend the wait, so poll against a fixed deadline.
 */
static bool recv_match_ok(int raw, int timeout_ms, struct can_frame *frame,
			  bool (*match)(canid_t id, const void *ctx),
			  const void *ctx)
{
	struct pollfd pfd = { .fd = raw, .events = POLLIN };
	struct timespec now, deadline;
	int remaining = timeout_ms;

	deadline_after_ms(&deadline, timeout_ms);

	while (remaining > 0) {
		if (poll(&pfd, 1, remaining) <= 0)
			return false;
		if (recv(raw, frame, sizeof(*frame), 0) < 0)
			return false;
		if (j1939_is_data_frame(frame->can_id) &&
		    match(frame->can_id, ctx))
			return true;
		clock_gettime(CLOCK_MONOTONIC, &now);
		remaining = timespec_diff_ms(&now, &deadline);
	}
	return false;
}

struct j1939_peer_match {
	uint8_t want_pf;
	uint8_t want_da;
	uint8_t want_sa;
};

static bool match_peer_dest(canid_t id, const void *ctx)
{
	const struct j1939_peer_match *m = ctx;

	return j1939_id_pf(id) == m->want_pf &&
	       j1939_id_ps(id) == m->want_da &&
	       j1939_id_sa(id) == m->want_sa;
}

bool recv_for_peer_ok(int raw, uint8_t want_pf, uint8_t want_da,
		      uint8_t want_sa, struct can_frame *frame, int timeout_ms)
{
	struct j1939_peer_match m = {
		.want_pf = want_pf,
		.want_da = want_da,
		.want_sa = want_sa,
	};

	return recv_match_ok(raw, timeout_ms, frame, match_peer_dest, &m);
}

bool recv_cm_cmd_ok(int raw, uint8_t want_pf, uint8_t want_da, uint8_t want_sa,
		    struct can_frame *frame, int timeout_ms, uint8_t want_cmd)
{
	if (!recv_for_peer_ok(raw, want_pf, want_da, want_sa, frame,
			      timeout_ms))
		return false;
	return frame->data[J1939_CM_CMD_OFF] == want_cmd;
}

bool j1939_set_flag_ok(int s, int optname, int val)
{
	return setsockopt(s, SOL_CAN_J1939, optname, &val, sizeof(val)) == 0;
}

bool errqueue_enable_ack_ok(int s)
{
	int tstamp_flags = SOF_TIMESTAMPING_TX_ACK;

	if (!j1939_set_flag_ok(s, SO_J1939_ERRQUEUE, 1))
		return false;

	return !setsockopt(s, SOL_SOCKET, SO_TIMESTAMPING, &tstamp_flags,
			   sizeof(tstamp_flags));
}

/* Does the error-queue message msg carry the TX-completion ACK? */
static bool msg_has_tstamp_ack(struct msghdr *msg)
{
	struct cmsghdr *cmsg;

	for (cmsg = CMSG_FIRSTHDR(msg); cmsg; cmsg = CMSG_NXTHDR(msg, cmsg)) {
		struct sock_extended_err *serr;

		if (cmsg->cmsg_level != SOL_CAN_J1939 ||
		    cmsg->cmsg_type != SCM_J1939_ERRQUEUE)
			continue;

		serr = (struct sock_extended_err *)CMSG_DATA(cmsg);
		if (serr->ee_errno == ENOMSG &&
		    serr->ee_origin == SO_EE_ORIGIN_TIMESTAMPING &&
		    serr->ee_info == SCM_TSTAMP_ACK)
			return true;
	}
	return false;
}

bool errqueue_read_ack_ok(int s)
{
	struct pollfd pfd = { .fd = s, .events = POLLERR };
	union {
		char buf[CMSG_SPACE(sizeof(struct sock_extended_err))];
		struct cmsghdr align;	/* portable cmsg alignment */
	} ctrl;
	struct msghdr msg = {
		.msg_control = ctrl.buf,
		.msg_controllen = sizeof(ctrl.buf),
	};

	if (poll(&pfd, 1, J1939_RECV_TIMEOUT_MS) <= 0)
		return false;
	if (recvmsg(s, &msg, MSG_ERRQUEUE) < 0)
		return false;
	if (msg.msg_flags & MSG_CTRUNC)
		return false;

	return msg_has_tstamp_ack(&msg);
}

bool errqueue_empty_ok(int s)
{
	struct pollfd pfd = { .fd = s, .events = POLLERR };

	return poll(&pfd, 1, J1939_NEG_RECV_TIMEOUT_MS) == 0;
}

/* Arbitrary; keeps fill_pattern() from being the plain byte offset. */
#define J1939_PATTERN_SEED	0x3c

void fill_pattern(uint8_t *buf, size_t len)
{
	size_t i;

	for (i = 0; i < len; i++)
		buf[i] = i ^ (i >> CHAR_BIT) ^ J1939_PATTERN_SEED;
}

bool can_proto_missing(int type, int proto)
{
	int probe;

	probe = socket(PF_CAN, type, proto);
	if (probe < 0)
		return errno == EAFNOSUPPORT || errno == EPROTONOSUPPORT;

	close(probe);
	return false;
}
