// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * KUnit tests and benchmark for the ARC4 stream cipher.
 *
 * Copyright 2026 Google LLC
 */
#include <crypto/arc4.h>
#include <kunit/test.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/preempt.h>
#include <linux/string.h>
#include <linux/timekeeping.h>
#include "test-utils.h"

struct arc4_testvec {
	const u8 *key;
	unsigned int klen;
	const u8 *ptext;
	const u8 *ctext;
	unsigned int len;
};

static const struct arc4_testvec arc4_testvecs[] = {
	{
		/* From OpenSSL */
		.key = "\x01\x23\x45\x67\x89\xab\xcd\xef",
		.klen = 8,
		.ptext = "\x01\x23\x45\x67\x89\xab\xcd\xef",
		.ctext = "\x75\xb7\x87\x80\x99\xe0\xc5\x96",
		.len = 8,
	},
	{
		/* From OpenSSL */
		.key = "\x00\x00\x00\x00\x00\x00\x00\x00",
		.klen = 8,
		.ptext = "\x00\x00\x00\x00\x00\x00\x00\x00",
		.ctext = "\xde\x18\x89\x41\xa3\x37\x5d\x3a",
		.len = 8,
	},
	{
		/* From OpenSSL */
		.key = "\xef\x01\x23\x45",
		.klen = 4,
		.ptext = "\x00\x00\x00\x00\x00\x00\x00\x00"
			 "\x00\x00\x00\x00\x00\x00\x00\x00"
			 "\x00\x00\x00\x00",
		.ctext = "\xd6\xa1\x41\xa7\xec\x3c\x38\xdf"
			 "\xbd\x61\x5a\x11\x62\xe1\xc7\xba"
			 "\x36\xb6\x78\x58",
		.len = 20,
	},
	{
		/* From OpenSSL */
		.key = "\x01\x23\x45\x67\x89\xab\xcd\xef",
		.klen = 8,
		.ptext = "\x12\x34\x56\x78\x9a\xbc\xde\xf0"
			 "\x12\x34\x56\x78\x9a\xbc\xde\xf0"
			 "\x12\x34\x56\x78\x9a\xbc\xde\xf0"
			 "\x12\x34\x56\x78",
		.ctext = "\x66\xa0\x94\x9f\x8a\xf7\xd6\x89"
			 "\x1f\x7f\x83\x2b\xa8\x33\xc0\x0c"
			 "\x89\x2e\xbe\x30\x14\x3c\xe2\x87"
			 "\x40\x01\x1e\xcf",
		.len = 28,
	},
	{
		/* From OpenSSL */
		.key = "\x01\x23\x45\x67\x89\xab\xcd\xef"
		       "\x00\x00\x00\x00\x00\x00\x00\x00",
		.klen = 16,
		.ptext = "\x01\x23\x45\x67\x89\xab\xcd\xef",
		.ctext = "\x69\x72\x36\x59\x1b\x52\x42\xb1",
		.len = 8,
	},
	{
		/* Minimum key length (ARC4_MIN_KEY_SIZE = 1) */
		.key = "\x01",
		.klen = 1,
		.ptext = "\x00\x00\x00\x00\x00\x00\x00\x00"
			 "\x00\x00\x00\x00\x00\x00\x00\x00",
		.ctext = "\x06\x08\x0e\x0e\x18\x20\x29\x29"
			 "\x39\x33\x49\x57\x66\x76\x87\x83",
		.len = 16,
	},
	{
		/* RFC 6229 40-bit (5-byte) key */
		.key = "\x01\x02\x03\x04\x05",
		.klen = 5,
		.ptext = "\x00\x00\x00\x00\x00\x00\x00\x00"
			 "\x00\x00\x00\x00\x00\x00\x00\x00",
		.ctext = "\xb2\x39\x63\x05\xf0\x3d\xc0\x27"
			 "\xcc\xc3\x52\x4a\x0a\x11\x18\xa8",
		.len = 16,
	},
};

static void test_arc4_test_vectors(struct kunit *test)
{
	/* RFC 6229 128-bit key vector at keystream offsets 0 and 4096 */
	static const u8 rfc6229_key[16] = {
		0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
		0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x10,
	};
	static const u8 rfc6229_ks_0[16] = {
		0x9a, 0xc7, 0xcc, 0x9a, 0x60, 0x9d, 0x1e, 0xf7,
		0xb2, 0x93, 0x28, 0x99, 0xcd, 0xe4, 0x1b, 0x97,
	};
	static const u8 rfc6229_ks_4096[16] = {
		0xa3, 0x6a, 0x4c, 0x30, 0x1a, 0xe8, 0xac, 0x13,
		0x61, 0x0c, 0xcb, 0xc1, 0x22, 0x56, 0xca, 0xcc,
	};
	/* Keystream offset 0 for 256-byte key { 0x00, 0x01, ..., 0xff } */
	static const u8 max_key_ks[16] = {
		0x5e, 0x2e, 0xb7, 0xb2, 0x0d, 0x86, 0x86, 0x4f,
		0x73, 0xd3, 0x9d, 0xd9, 0x5c, 0x5a, 0x15, 0x25,
	};
	const size_t long_len = 4096 + sizeof(rfc6229_ks_4096);
	struct arc4_ctx *ctx = alloc_buf(test, sizeof(*ctx));
	u8 *buf = alloc_buf(test, long_len);
	u8 out[32];

	for (size_t i = 0; i < ARRAY_SIZE(arc4_testvecs); i++) {
		const struct arc4_testvec *tv = &arc4_testvecs[i];

		KUNIT_ASSERT_LE(test, tv->len, sizeof(out));

		/* Out-of-place encrypt */
		KUNIT_ASSERT_EQ(test, 0, arc4_setkey(ctx, tv->key, tv->klen));
		arc4_crypt(ctx, out, tv->ptext, tv->len);
		KUNIT_ASSERT_MEMEQ(test, out, tv->ctext, tv->len);

		/* Out-of-place decrypt (also tests re-keying the same ctx) */
		KUNIT_ASSERT_EQ(test, 0, arc4_setkey(ctx, tv->key, tv->klen));
		arc4_crypt(ctx, out, tv->ctext, tv->len);
		KUNIT_ASSERT_MEMEQ(test, out, tv->ptext, tv->len);

		/* In-place encrypt and decrypt */
		memcpy(out, tv->ptext, tv->len);
		KUNIT_ASSERT_EQ(test, 0, arc4_setkey(ctx, tv->key, tv->klen));
		arc4_crypt(ctx, out, out, tv->len);
		KUNIT_ASSERT_MEMEQ(test, out, tv->ctext, tv->len);
		KUNIT_ASSERT_EQ(test, 0, arc4_setkey(ctx, tv->key, tv->klen));
		arc4_crypt(ctx, out, out, tv->len);
		KUNIT_ASSERT_MEMEQ(test, out, tv->ptext, tv->len);
	}

	/* Long keystream across multiple 256-byte state wraparounds */
	memset(buf, 0, long_len);
	KUNIT_ASSERT_EQ(test, 0,
			arc4_setkey(ctx, rfc6229_key, sizeof(rfc6229_key)));
	arc4_crypt(ctx, buf, buf, long_len);
	KUNIT_ASSERT_MEMEQ(test, buf, rfc6229_ks_0, sizeof(rfc6229_ks_0));
	KUNIT_ASSERT_MEMEQ(test, buf + 4096, rfc6229_ks_4096,
			   sizeof(rfc6229_ks_4096));

	/* Maximum key length (ARC4_MAX_KEY_SIZE = 256) */
	for (size_t i = 0; i < ARC4_MAX_KEY_SIZE; i++)
		buf[i] = i;
	KUNIT_ASSERT_EQ(test, 0, arc4_setkey(ctx, buf, ARC4_MAX_KEY_SIZE));
	memset(out, 0, sizeof(max_key_ks));
	arc4_crypt(ctx, out, out, sizeof(max_key_ks));
	KUNIT_ASSERT_MEMEQ(test, out, max_key_ks, sizeof(max_key_ks));
}

/* Verify incremental and zero-length arc4_crypt() calls match single-shot. */
static void test_arc4_streaming(struct kunit *test)
{
	const size_t max_len = 512;
	u8 *src = alloc_rand_buf(test, max_len);
	u8 *expected = alloc_buf(test, max_len);
	u8 *out = alloc_buf(test, max_len);
	u8 *key = alloc_buf(test, ARC4_MAX_KEY_SIZE);
	struct arc4_ctx *ctx_full = alloc_buf(test, sizeof(*ctx_full));
	struct arc4_ctx *ctx_stream = alloc_buf(test, sizeof(*ctx_stream));

	rand_bytes(key, 16);

	KUNIT_ASSERT_EQ(test, 0, arc4_setkey(ctx_full, key, 16));
	*ctx_stream = *ctx_full;
	arc4_crypt(ctx_full, expected, src, max_len);

	/* Zero-length call (including NULL pointers) must be a no-op */
	arc4_crypt(ctx_stream, NULL, NULL, 0);
	/* 1 byte at a time across 256-byte state wraparounds */
	for (size_t i = 0; i < max_len; i++)
		arc4_crypt(ctx_stream, out + i, src + i, 1);
	arc4_crypt(ctx_stream, NULL, NULL, 0);
	KUNIT_ASSERT_MEMEQ(test, out, expected, max_len);
	KUNIT_ASSERT_MEMEQ(test, ctx_stream, ctx_full, sizeof(*ctx_full));

	/* Random chunk splits, both in-place and out-of-place */
	for (int iter = 0; iter < 50; iter++) {
		unsigned int klen =
			ARC4_MIN_KEY_SIZE +
			rand32() % (ARC4_MAX_KEY_SIZE - ARC4_MIN_KEY_SIZE + 1);
		size_t len = rand_length(max_len);
		bool inplace = rand_bool();
		size_t done = 0;

		rand_bytes(key, klen);
		rand_bytes(src, len);

		KUNIT_ASSERT_EQ(test, 0, arc4_setkey(ctx_full, key, klen));
		arc4_crypt(ctx_full, expected, src, len);

		if (inplace)
			memcpy(out, src, len);

		KUNIT_ASSERT_EQ(test, 0, arc4_setkey(ctx_stream, key, klen));
		while (done < len) {
			size_t n = rand_bool() ? rand_length(len - done) :
						 (len - done);

			arc4_crypt(ctx_stream, out + done,
				   (inplace ? out : src) + done, n);
			done += n;
		}
		KUNIT_ASSERT_MEMEQ(test, out, expected, len);
		KUNIT_ASSERT_MEMEQ(test, ctx_stream, ctx_full,
				   sizeof(*ctx_full));
	}
}

static void benchmark_arc4(struct kunit *test)
{
	const size_t len = 500;
	const size_t num_iters = 20000;
	struct arc4_ctx *ctx;
	u8 key[16] = {};
	u8 *data;
	u64 t;

	if (!IS_ENABLED(CONFIG_CRYPTO_LIB_BENCHMARK))
		kunit_skip(test, "not enabled");

	ctx = alloc_buf(test, sizeof(*ctx));
	data = alloc_buf(test, len);
	KUNIT_ASSERT_EQ(test, 0, arc4_setkey(ctx, key, sizeof(key)));
	memset(data, 0, len);

	/* Warm-up */
	for (size_t i = 0; i < num_iters; i++)
		arc4_crypt(ctx, data, data, len);

	preempt_disable();
	t = ktime_get_ns();
	for (size_t i = 0; i < num_iters; i++)
		arc4_crypt(ctx, data, data, len);
	t = ktime_get_ns() - t;
	preempt_enable();

	kunit_info(test, "len=%zu: %llu MB/s", len,
		   div64_u64((u64)len * num_iters * 1000, t ?: 1));
}

static struct kunit_case arc4_test_cases[] = {
	KUNIT_CASE(test_arc4_test_vectors),
	KUNIT_CASE(test_arc4_streaming),
	KUNIT_CASE(benchmark_arc4),
	{},
};

static struct kunit_suite arc4_test_suite = {
	.name = "arc4",
	.test_cases = arc4_test_cases,
};
kunit_test_suite(arc4_test_suite);

MODULE_DESCRIPTION("KUnit tests and benchmark for ARC4");
MODULE_LICENSE("GPL");
