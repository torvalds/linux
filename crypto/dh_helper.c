// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (c) 2016, Intel Corporation
 * Authors: Salvatore Benedetto <salvatore.benedetto@intel.com>
 */
#include <linux/kernel.h>
#include <linux/export.h>
#include <linux/err.h>
#include <linux/string.h>
#include <crypto/dh.h>
#include <crypto/kpp.h>

#define DH_KPP_SECRET_MIN_SIZE (sizeof(struct kpp_secret) + 3 * sizeof(int))

static inline u8 *dh_pack_data(u8 *dst, u8 *end, const void *src, size_t size)
{
	if (!dst || size > end - dst)
		return NULL;
	memcpy(dst, src, size);
	return dst + size;
}

static inline const u8 *dh_unpack_data(void *dst, const void *src, size_t size)
{
	memcpy(dst, src, size);
	return src + size;
}

static inline unsigned int dh_data_size(const struct dh *p)
{
	return p->key_size + p->p_size + p->g_size;
}

unsigned int crypto_dh_key_len(const struct dh *p)
{
	return DH_KPP_SECRET_MIN_SIZE + dh_data_size(p);
}
EXPORT_SYMBOL_GPL(crypto_dh_key_len);

int crypto_dh_encode_key(char *buf, unsigned int len, const struct dh *params)
{
	u8 *ptr = buf;
	u8 * const end = ptr + len;
	struct kpp_secret secret = {
		.type = CRYPTO_KPP_SECRET_TYPE_DH,
		.len = len
	};

	if (unlikely(!len))
		return -EINVAL;

	ptr = dh_pack_data(ptr, end, &secret, sizeof(secret));
	ptr = dh_pack_data(ptr, end, &params->key_size,
			   sizeof(params->key_size));
	ptr = dh_pack_data(ptr, end, &params->p_size, sizeof(params->p_size));
	ptr = dh_pack_data(ptr, end, &params->g_size, sizeof(params->g_size));
	ptr = dh_pack_data(ptr, end, params->key, params->key_size);
	ptr = dh_pack_data(ptr, end, params->p, params->p_size);
	ptr = dh_pack_data(ptr, end, params->g, params->g_size);
	if (ptr != end)
		return -EINVAL;
	return 0;
}
EXPORT_SYMBOL_GPL(crypto_dh_encode_key);

int __crypto_dh_decode_key(const char *buf, unsigned int len, struct dh *params)
{
	const u8 *ptr = buf;
	struct kpp_secret secret;

	if (unlikely(!buf || len < DH_KPP_SECRET_MIN_SIZE))
		return -EINVAL;

	ptr = dh_unpack_data(&secret, ptr, sizeof(secret));
	if (secret.type != CRYPTO_KPP_SECRET_TYPE_DH)
		return -EINVAL;

	ptr = dh_unpack_data(&params->key_size, ptr, sizeof(params->key_size));
	ptr = dh_unpack_data(&params->p_size, ptr, sizeof(params->p_size));
	ptr = dh_unpack_data(&params->g_size, ptr, sizeof(params->g_size));
	if (secret.len != crypto_dh_key_len(params))
		return -EINVAL;

	/* Don't allocate memory. Set pointers to data within
	 * the given buffer
	 */
	params->key = (void *)ptr;
	params->p = (void *)(ptr + params->key_size);
	params->g = (void *)(ptr + params->key_size + params->p_size);

	return 0;
}

/*
 * Partial public key validation check from SP800-56A rev3 section
 * 5.6.2.3.2: a DH public value is invalid unless 2 <= y <= p - 2.
 * Does not depend on FIPS mode.
 *
 * @y and @p must both already be exactly @p_size bytes, big-endian;
 * callers are responsible for zero-extending a shorter public value
 * before calling this function.
 *
 * The upper bound is checked without ever materializing p - 1 or
 * y + 1: compute p - y one byte at a time, least significant byte
 * first, the way long subtraction works, but only track whether the
 * (never stored) result is exactly 0, exactly 1, or neither, which
 * is enough to know whether y <= p - 2, without needing a scratch
 * buffer, mutating either input, or any extra allocation.
 */
bool crypto_dh_pubkey_in_range(const u8 *y, const u8 *p, unsigned int p_size)
{
	bool is_zero_or_one = true;
	bool diff_is_zero = true, diff_is_one = true;
	unsigned int borrow = 0;
	unsigned int i;

	if (!p_size)
		return false;

	for (i = 0; i < p_size - 1; i++) {
		if (y[i]) {
			is_zero_or_one = false;
			break;
		}
	}

	if (is_zero_or_one && y[p_size - 1] <= 1)
		return false;

	for (i = p_size; i-- > 0;) {
		int diff = (int)p[i] - (int)y[i] - (int)borrow;

		if (diff < 0) {
			diff += 256;
			borrow = 1;
		} else {
			borrow = 0;
		}

		if (diff != 0)
			diff_is_zero = false;

		if (i == p_size - 1) {
			if (diff != 1)
				diff_is_one = false;
		} else if (diff != 0) {
			diff_is_one = false;
		}
	}

	/* borrow set here means y > p. */
	return !borrow && !diff_is_zero && !diff_is_one;
}
EXPORT_SYMBOL_GPL(crypto_dh_pubkey_in_range);

int crypto_dh_decode_key(const char *buf, unsigned int len, struct dh *params)
{
	int err;

	err = __crypto_dh_decode_key(buf, len, params);
	if (err)
		return err;

	/*
	 * Don't permit the buffer for 'key' or 'g' to be larger than 'p', since
	 * some drivers assume otherwise.
	 */
	if (params->key_size > params->p_size ||
	    params->g_size > params->p_size)
		return -EINVAL;

	/*
	 * Don't permit 'p' to be 0.  It's not a prime number, and it's subject
	 * to corner cases such as 'mod 0' being undefined or
	 * crypto_kpp_maxsize() returning 0.
	 */
	if (memchr_inv(params->p, 0, params->p_size) == NULL)
		return -EINVAL;

	return 0;
}
EXPORT_SYMBOL_GPL(crypto_dh_decode_key);
