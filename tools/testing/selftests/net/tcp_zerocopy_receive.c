// SPDX-License-Identifier: GPL-2.0
/*
 * Tests for TCP_ZEROCOPY_RECEIVE leftover copy and recv_skip_hint handling.
 */
#define _GNU_SOURCE

#include <arpa/inet.h>
#include <errno.h>
#include <linux/tcp.h>
#include <netinet/in.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#include "kselftest_harness.h"

#ifndef SO_ZEROCOPY
#define SO_ZEROCOPY 60
#endif

#ifndef MSG_ZEROCOPY
#define MSG_ZEROCOPY 0x4000000
#endif

#ifndef TCP_ZEROCOPY_RECEIVE
#define TCP_ZEROCOPY_RECEIVE 35
#endif

#ifndef TCP_RECEIVE_ZEROCOPY_FLAG_TLB_CLEAN_HINT
#define TCP_RECEIVE_ZEROCOPY_FLAG_TLB_CLEAN_HINT 0x1
#endif

#define NUM_PAGES 8
#define PARTIAL_OFFSET 100

static bool tcp_timestamps_enabled(void)
{
	char buf[16] = {};
	FILE *f;

	f = fopen("/proc/sys/net/ipv4/tcp_timestamps", "r");
	if (!f)
		return true;
	if (!fgets(buf, sizeof(buf), f)) {
		fclose(f);
		return true;
	}
	fclose(f);
	return atoi(buf) != 0;
}

static void drain_errqueue(int fd)
{
	char cbuf[256];
	struct msghdr msg = {
		.msg_control = cbuf,
		.msg_controllen = sizeof(cbuf),
	};

	while (recvmsg(fd, &msg, MSG_ERRQUEUE | MSG_DONTWAIT) >= 0)
		msg.msg_controllen = sizeof(cbuf);
}

static void fill_pattern(uint8_t *buf, size_t len)
{
	size_t i;

	for (i = 0; i < len; i++)
		buf[i] = (uint8_t)((i * 31 + (i >> 12) * 17 + 1) & 0xff);
}

FIXTURE(tcp_zerocopy_receive)
{
	int cfd;
	int sfd;
	size_t page_size;
	size_t total_len;
	uint8_t *send_buf;
	uint8_t *zc_buf;
	uint8_t *copy_buf;
};

FIXTURE_VARIANT(tcp_zerocopy_receive)
{
	int family;
};

FIXTURE_VARIANT_ADD(tcp_zerocopy_receive, ipv4)
{
	.family = AF_INET,
};

FIXTURE_VARIANT_ADD(tcp_zerocopy_receive, ipv6)
{
	.family = AF_INET6,
};

FIXTURE_SETUP(tcp_zerocopy_receive)
{
	struct sockaddr_storage ss = {};
	struct tcp_info info = {};
	socklen_t slen, info_len;
	int lfd, mss, buf_sz;
	int one = 1;
	int ret;

	self->cfd = -1;
	self->sfd = -1;
	self->send_buf = MAP_FAILED;
	self->zc_buf = MAP_FAILED;
	self->copy_buf = NULL;

	self->page_size = sysconf(_SC_PAGESIZE);
	self->total_len = NUM_PAGES * self->page_size;

	lfd = socket(variant->family, SOCK_STREAM, 0);
	if (lfd < 0 && errno == EAFNOSUPPORT)
		SKIP(return, "address family %d not supported",
		     variant->family);
	ASSERT_GE(lfd, 0);

	ASSERT_EQ(setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR,
			     &one, sizeof(one)), 0);

	mss = self->page_size + (tcp_timestamps_enabled() ? 12 : 0);
	ret = setsockopt(lfd, IPPROTO_TCP, TCP_MAXSEG, &mss, sizeof(mss));
	if (ret < 0 && errno == EINVAL) {
		close(lfd);
		SKIP(return, "TCP_MAXSEG %d not supported for page_size %zu",
		     mss, self->page_size);
	}
	ASSERT_EQ(ret, 0);

	buf_sz = 4 * 1024 * 1024;
	ASSERT_EQ(setsockopt(lfd, SOL_SOCKET, SO_RCVBUF,
			     &buf_sz, sizeof(buf_sz)), 0);

	if (variant->family == AF_INET) {
		struct sockaddr_in *sin = (struct sockaddr_in *)&ss;

		sin->sin_family = AF_INET;
		sin->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		slen = sizeof(*sin);
	} else {
		struct sockaddr_in6 *sin6 = (struct sockaddr_in6 *)&ss;

		sin6->sin6_family = AF_INET6;
		sin6->sin6_addr = in6addr_loopback;
		slen = sizeof(*sin6);
	}

	ret = bind(lfd, (struct sockaddr *)&ss, slen);
	if (ret < 0 && errno == EADDRNOTAVAIL) {
		close(lfd);
		SKIP(return, "loopback address unavailable for family %d",
		     variant->family);
	}
	ASSERT_EQ(ret, 0);
	ASSERT_EQ(getsockname(lfd, (struct sockaddr *)&ss, &slen), 0);
	ASSERT_EQ(listen(lfd, 1), 0);

	self->cfd = socket(variant->family, SOCK_STREAM, 0);
	ASSERT_GE(self->cfd, 0);

	ASSERT_EQ(setsockopt(self->cfd, SOL_SOCKET, SO_ZEROCOPY,
			     &one, sizeof(one)), 0);
	ASSERT_EQ(setsockopt(self->cfd, IPPROTO_TCP, TCP_NODELAY,
			     &one, sizeof(one)), 0);
	ASSERT_EQ(setsockopt(self->cfd, IPPROTO_TCP, TCP_MAXSEG,
			     &mss, sizeof(mss)), 0);
	ASSERT_EQ(setsockopt(self->cfd, SOL_SOCKET, SO_SNDBUF,
			     &buf_sz, sizeof(buf_sz)), 0);

	ASSERT_EQ(connect(self->cfd, (struct sockaddr *)&ss, slen), 0);

	self->sfd = accept(lfd, NULL, NULL);
	close(lfd);
	ASSERT_GE(self->sfd, 0);

	info_len = sizeof(info);
	ASSERT_EQ(getsockopt(self->cfd, IPPROTO_TCP, TCP_INFO,
			     &info, &info_len), 0);
	if (info.tcpi_snd_mss != self->page_size)
		SKIP(return, "tcpi_snd_mss %u != page_size %zu",
		     info.tcpi_snd_mss, self->page_size);

	self->send_buf = mmap(NULL, self->total_len,
			      PROT_READ | PROT_WRITE,
			      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	ASSERT_NE(self->send_buf, MAP_FAILED);
	fill_pattern(self->send_buf, self->total_len);

	self->zc_buf = mmap(NULL, self->total_len, PROT_READ, MAP_SHARED,
			    self->sfd, 0);
	ASSERT_NE(self->zc_buf, MAP_FAILED);

	self->copy_buf = malloc(self->total_len);
	ASSERT_NE(self->copy_buf, NULL);
}

FIXTURE_TEARDOWN(tcp_zerocopy_receive)
{
	if (self->cfd >= 0) {
		drain_errqueue(self->cfd);
		close(self->cfd);
	}
	if (self->zc_buf != MAP_FAILED)
		munmap(self->zc_buf, self->total_len);
	if (self->send_buf != MAP_FAILED)
		munmap(self->send_buf, self->total_len);
	free(self->copy_buf);
	if (self->sfd >= 0)
		close(self->sfd);
}

/*
 * MSG_ZEROCOPY over loopback triggers skb_copy_ubufs() on receive, producing
 * order-0, offset-0 PAGE_SIZE frags that satisfy TCP_ZEROCOPY_RECEIVE mapping
 * requirements (same setup as tcp_mmap.c).
 */
static void send_and_wait(struct __test_metadata *_metadata,
			  FIXTURE_DATA(tcp_zerocopy_receive) *self,
			  size_t len)
{
	size_t sent = 0;
	int inq = 0;
	int tries;

	while (sent < len) {
		ssize_t n = send(self->cfd, self->send_buf + sent,
				 len - sent, MSG_ZEROCOPY);

		ASSERT_GT(n, 0);
		sent += n;
	}

	for (tries = 0; tries < 200; tries++) {
		ASSERT_EQ(ioctl(self->sfd, FIONREAD, &inq), 0);
		if ((size_t)inq >= len)
			break;
		usleep(10000);
	}
	ASSERT_EQ((size_t)inq, len);
}

static int do_zc_recv(int fd, void *addr, uint32_t len, void *copybuf,
		      int32_t copybuf_len, struct tcp_zerocopy_receive *zc)
{
	socklen_t zc_len = sizeof(*zc);

	memset(zc, 0, sizeof(*zc));
	zc->address = (uint64_t)(uintptr_t)addr;
	zc->length = len;
	zc->copybuf_address = (uint64_t)(uintptr_t)copybuf;
	zc->copybuf_len = copybuf_len;
	zc->flags = TCP_RECEIVE_ZEROCOPY_FLAG_TLB_CLEAN_HINT;

	return getsockopt(fd, IPPROTO_TCP, TCP_ZEROCOPY_RECEIVE, zc, &zc_len);
}

/*
 * Filling the requested VMA mapping mid-skb must not trigger a leftover copy
 * into copybuf, which would misalign copied_seq for subsequent zerocopy calls.
 */
TEST_F(tcp_zerocopy_receive, full_mapping_with_copybuf)
{
	size_t half = self->total_len / 2;
	struct tcp_zerocopy_receive zc;

	send_and_wait(_metadata, self, self->total_len);

	ASSERT_EQ(do_zc_recv(self->sfd, self->zc_buf, half,
			     self->copy_buf, self->page_size - 1, &zc), 0);
	ASSERT_EQ(zc.length, half);
	EXPECT_EQ(zc.copybuf_len, 0);
	EXPECT_EQ(zc.recv_skip_hint, 0);
	EXPECT_EQ(memcmp(self->zc_buf, self->send_buf, half), 0);
	ASSERT_EQ(madvise(self->zc_buf, zc.length, MADV_DONTNEED), 0);

	ASSERT_EQ(do_zc_recv(self->sfd, self->zc_buf, half,
			     self->copy_buf, self->page_size - 1, &zc), 0);
	ASSERT_EQ(zc.length, half);
	EXPECT_EQ(zc.copybuf_len, 0);
	EXPECT_EQ(zc.recv_skip_hint, 0);
	EXPECT_EQ(memcmp(self->zc_buf, self->send_buf + half, half), 0);
	ASSERT_EQ(madvise(self->zc_buf, zc.length, MADV_DONTNEED), 0);
}

/*
 * Passing an unaligned zc.length maps floor(len / PAGE_SIZE) pages and must
 * likewise avoid an unaligned copybuf read mid-skb.
 */
TEST_F(tcp_zerocopy_receive, unaligned_vma_len_with_copybuf)
{
	size_t req_len = 4 * self->page_size - 1;
	size_t aligned = 3 * self->page_size;
	size_t total = 7 * self->page_size;
	struct tcp_zerocopy_receive zc;

	send_and_wait(_metadata, self, total);

	ASSERT_EQ(do_zc_recv(self->sfd, self->zc_buf, req_len,
			     self->copy_buf, self->page_size - 1, &zc), 0);
	ASSERT_EQ(zc.length, aligned);
	EXPECT_EQ(zc.copybuf_len, 0);
	EXPECT_EQ(zc.recv_skip_hint, 0);
	EXPECT_EQ(memcmp(self->zc_buf, self->send_buf, aligned), 0);
	ASSERT_EQ(madvise(self->zc_buf, zc.length, MADV_DONTNEED), 0);

	ASSERT_EQ(do_zc_recv(self->sfd, self->zc_buf, req_len,
			     self->copy_buf, self->page_size - 1, &zc), 0);
	ASSERT_EQ(zc.length, aligned);
	EXPECT_EQ(zc.copybuf_len, 0);
	EXPECT_EQ(zc.recv_skip_hint, 0);
	EXPECT_EQ(memcmp(self->zc_buf, self->send_buf + aligned, aligned), 0);
	ASSERT_EQ(madvise(self->zc_buf, zc.length, MADV_DONTNEED), 0);

	ASSERT_EQ(do_zc_recv(self->sfd, self->zc_buf, req_len,
			     self->copy_buf, self->page_size - 1, &zc), 0);
	ASSERT_EQ(zc.length, self->page_size);
	EXPECT_EQ(zc.copybuf_len, 0);
	EXPECT_EQ(zc.recv_skip_hint, 0);
	EXPECT_EQ(memcmp(self->zc_buf, self->send_buf + 2 * aligned,
			 self->page_size), 0);
	ASSERT_EQ(madvise(self->zc_buf, zc.length, MADV_DONTNEED), 0);
}

/*
 * When copied_seq lands mid-frag inside a multi-frag skb, recv_skip_hint
 * should cover only the remainder of the partial frag, not the entire skb.
 */
TEST_F(tcp_zerocopy_receive, mid_frag_skip_hint_no_copybuf)
{
	size_t expected_hint = self->page_size - PARTIAL_OFFSET;
	size_t rem = self->total_len - self->page_size;
	struct tcp_zerocopy_receive zc;
	ssize_t n;

	send_and_wait(_metadata, self, self->total_len);

	n = read(self->sfd, self->copy_buf, PARTIAL_OFFSET);
	ASSERT_EQ(n, PARTIAL_OFFSET);
	EXPECT_EQ(memcmp(self->copy_buf, self->send_buf, PARTIAL_OFFSET), 0);

	ASSERT_EQ(do_zc_recv(self->sfd, self->zc_buf, self->total_len,
			     NULL, 0, &zc), 0);
	EXPECT_EQ(zc.length, 0);
	ASSERT_EQ(zc.recv_skip_hint, expected_hint);

	n = read(self->sfd, self->copy_buf, zc.recv_skip_hint);
	ASSERT_EQ(n, (ssize_t)expected_hint);
	EXPECT_EQ(memcmp(self->copy_buf, self->send_buf + PARTIAL_OFFSET,
			 expected_hint), 0);

	ASSERT_EQ(do_zc_recv(self->sfd, self->zc_buf, self->total_len,
			     NULL, 0, &zc), 0);
	ASSERT_EQ(zc.length, rem);
	EXPECT_EQ(zc.recv_skip_hint, 0);
	EXPECT_EQ(memcmp(self->zc_buf, self->send_buf + self->page_size,
			 rem), 0);
	ASSERT_EQ(madvise(self->zc_buf, zc.length, MADV_DONTNEED), 0);
}

/*
 * With copybuf provided (even larger than a page), mid-frag leftover copy
 * should stop at the page boundary so the next call maps the remaining pages.
 */
TEST_F(tcp_zerocopy_receive, mid_frag_skip_hint_with_copybuf)
{
	size_t expected_copy = self->page_size - PARTIAL_OFFSET;
	size_t rem = self->total_len - self->page_size;
	struct tcp_zerocopy_receive zc;
	ssize_t n;

	send_and_wait(_metadata, self, self->total_len);

	n = read(self->sfd, self->copy_buf, PARTIAL_OFFSET);
	ASSERT_EQ(n, PARTIAL_OFFSET);
	EXPECT_EQ(memcmp(self->copy_buf, self->send_buf, PARTIAL_OFFSET), 0);

	ASSERT_EQ(do_zc_recv(self->sfd, self->zc_buf, self->total_len,
			     self->copy_buf, 2 * self->page_size, &zc), 0);
	EXPECT_EQ(zc.length, 0);
	ASSERT_EQ(zc.copybuf_len, (int32_t)expected_copy);
	EXPECT_EQ(zc.recv_skip_hint, 0);
	EXPECT_EQ(memcmp(self->copy_buf, self->send_buf + PARTIAL_OFFSET,
			 expected_copy), 0);

	ASSERT_EQ(do_zc_recv(self->sfd, self->zc_buf, self->total_len,
			     self->copy_buf, self->page_size - 1, &zc), 0);
	ASSERT_EQ(zc.length, rem);
	EXPECT_EQ(zc.copybuf_len, 0);
	EXPECT_EQ(zc.recv_skip_hint, 0);
	EXPECT_EQ(memcmp(self->zc_buf, self->send_buf + self->page_size,
			 rem), 0);
	ASSERT_EQ(madvise(self->zc_buf, zc.length, MADV_DONTNEED), 0);
}

/*
 * Legitimate sub-page tail straggler copying must continue to work when the
 * mapping did not fill zc.length.
 */
TEST_F(tcp_zerocopy_receive, tail_straggler_copybuf)
{
	size_t total = 4 * self->page_size + PARTIAL_OFFSET;
	size_t aligned = 4 * self->page_size;
	struct tcp_zerocopy_receive zc;

	send_and_wait(_metadata, self, total);

	ASSERT_EQ(do_zc_recv(self->sfd, self->zc_buf, self->total_len,
			     self->copy_buf, self->page_size - 1, &zc), 0);
	ASSERT_EQ(zc.length, aligned);
	ASSERT_EQ(zc.copybuf_len, PARTIAL_OFFSET);
	EXPECT_EQ(zc.recv_skip_hint, 0);
	EXPECT_EQ(memcmp(self->zc_buf, self->send_buf, aligned), 0);
	EXPECT_EQ(memcmp(self->copy_buf, self->send_buf + aligned,
			 PARTIAL_OFFSET), 0);
	ASSERT_EQ(madvise(self->zc_buf, zc.length, MADV_DONTNEED), 0);
}

TEST_HARNESS_MAIN
