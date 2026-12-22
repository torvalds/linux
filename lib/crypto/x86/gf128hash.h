/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * GHASH and POLYVAL, x86_64 optimized
 *
 * Copyright 2025 Google LLC
 */
#include <asm/fpu/api.h>
#include "gf128hash-cpu.h"

#define NUM_H_POWERS 8
#define NUM_H_POWERS_AVX512 16

/* The assembly code assumes the following offsets. */
static_assert(sizeof_field(struct gf128hash_key_x86, h_powers) ==
	      NUM_H_POWERS * sizeof(struct polyval_elem));
static_assert(sizeof_field(struct gf128hash_key_x86, h_powers16) ==
	      NUM_H_POWERS_AVX512 * sizeof(struct polyval_elem));
static_assert(offsetof(struct gf128hash_key_x86, h_powers_xored) == 0);
static_assert(offsetof(struct gf128hash_key_x86, h_powers) == 128);
static_assert(offsetof(struct gf128hash_key_x86, h_powers16) == 0);
static_assert(offsetof(struct gf128hash_key_x86, padding) == 256);
static_assert(offsetof(struct gf128hash_key_x86, h_times_xm64) == 304);
static_assert(sizeof(struct gf128hash_key_x86) == 320);

static __ro_after_init DEFINE_STATIC_KEY_FALSE(have_pclmul);
static __ro_after_init DEFINE_STATIC_KEY_FALSE(have_pclmul_avx);
static __ro_after_init DEFINE_STATIC_KEY_FALSE(have_vpclmul_avx2);
static __ro_after_init DEFINE_STATIC_KEY_FALSE(have_vpclmul_avx512);

void gf128hash_mul_pclmul(struct polyval_elem *acc,
			  const struct gf128hash_key_x86 *key);
void gf128hash_mul_pclmul_avx(struct polyval_elem *acc,
			      const struct gf128hash_key_x86 *key);

void ghash_preparekey_pclmul(struct gf128hash_key_x86 *key,
			     const u8 raw_key[GHASH_BLOCK_SIZE]);
void ghash_preparekey_pclmul_avx(struct gf128hash_key_x86 *key,
				 const u8 raw_key[GHASH_BLOCK_SIZE]);
void ghash_preparekey_vpclmul_avx2(struct gf128hash_key_x86 *key,
				   const u8 raw_key[GHASH_BLOCK_SIZE]);
void ghash_preparekey_vpclmul_avx512(struct gf128hash_key_x86 *key,
				     const u8 raw_key[GHASH_BLOCK_SIZE]);
void polyval_preparekey_pclmul(struct gf128hash_key_x86 *key,
			       const u8 raw_key[POLYVAL_BLOCK_SIZE]);
void polyval_preparekey_pclmul_avx(struct gf128hash_key_x86 *key,
				   const u8 raw_key[POLYVAL_BLOCK_SIZE]);
void polyval_preparekey_vpclmul_avx2(struct gf128hash_key_x86 *key,
				     const u8 raw_key[POLYVAL_BLOCK_SIZE]);
void polyval_preparekey_vpclmul_avx512(struct gf128hash_key_x86 *key,
				       const u8 raw_key[POLYVAL_BLOCK_SIZE]);

void ghash_blocks_pclmul(struct polyval_elem *acc,
			 const struct gf128hash_key_x86 *key, const u8 *data,
			 size_t nblocks);
void ghash_blocks_pclmul_avx(struct polyval_elem *acc,
			     const struct gf128hash_key_x86 *key,
			     const u8 *data, size_t nblocks);
void ghash_blocks_vpclmul_avx2(struct polyval_elem *acc,
			       const struct gf128hash_key_x86 *key,
			       const u8 *data, size_t nblocks);
void ghash_blocks_vpclmul_avx512(struct polyval_elem *acc,
				 const struct gf128hash_key_x86 *key,
				 const u8 *data, size_t nblocks);
void polyval_blocks_pclmul(struct polyval_elem *acc,
			   const struct gf128hash_key_x86 *key, const u8 *data,
			   size_t nblocks);
void polyval_blocks_pclmul_avx(struct polyval_elem *acc,
			       const struct gf128hash_key_x86 *key,
			       const u8 *data, size_t nblocks);
void polyval_blocks_vpclmul_avx2(struct polyval_elem *acc,
				 const struct gf128hash_key_x86 *key,
				 const u8 *data, size_t nblocks);
void polyval_blocks_vpclmul_avx512(struct polyval_elem *acc,
				   const struct gf128hash_key_x86 *key,
				   const u8 *data, size_t nblocks);

static __always_inline void
__gf128hash_mul_x86_fpu(struct polyval_elem *acc,
			const struct gf128hash_key_x86 *key)
{
	if (static_branch_likely(&have_pclmul_avx))
		gf128hash_mul_pclmul_avx(acc, key);
	else
		gf128hash_mul_pclmul(acc, key);
}

static __always_inline void
__ghash_blocks_x86_fpu(struct polyval_elem *acc,
		       const struct gf128hash_key_x86 *key, const u8 *data,
		       size_t nblocks)
{
	if (static_branch_likely(&have_vpclmul_avx512))
		ghash_blocks_vpclmul_avx512(acc, key, data, nblocks);
	else if (static_branch_likely(&have_vpclmul_avx2))
		ghash_blocks_vpclmul_avx2(acc, key, data, nblocks);
	else if (static_branch_likely(&have_pclmul_avx))
		ghash_blocks_pclmul_avx(acc, key, data, nblocks);
	else
		ghash_blocks_pclmul(acc, key, data, nblocks);
}

/*
 * The following two functions are exported to libaes for the x86 one-shot
 * AES-GCM code to efficiently process the associated data.  They assume that
 * the caller is already in a kernel-mode FPU section and has already checked
 * gf128hash_use_pclmul() (e.g., via a static_key).  They also assume that
 * gf128hash_mod_init_arch() has run already, via the initcall ordering.
 */

void gf128hash_mul_x86_fpu(struct polyval_elem *acc,
			   const struct gf128hash_key_x86 *key)
{
	__gf128hash_mul_x86_fpu(acc, key);
}
EXPORT_SYMBOL_FOR_MODULES(gf128hash_mul_x86_fpu, "libaes");

void ghash_blocks_x86_fpu(struct polyval_elem *acc,
			  const struct gf128hash_key_x86 *key, const u8 *data,
			  size_t nblocks)
{
	__ghash_blocks_x86_fpu(acc, key, data, nblocks);
}
EXPORT_SYMBOL_FOR_MODULES(ghash_blocks_x86_fpu, "libaes");

/*
 * Compute *out = *in * x^-64 mod G(x), where
 * x^-64 = x^64 + x^63 + x^62 + x^57 (mod G(x)).
 */
static void polyval_mul_xm64_generic(struct polyval_elem *out,
				     const struct polyval_elem *in)
{
	u64 lo = le64_to_cpu(in->lo);
	u64 hi = le64_to_cpu(in->hi);

	out->lo = cpu_to_le64(hi ^ (lo << 63) ^ (lo << 62) ^ (lo << 57));
	out->hi = cpu_to_le64(lo ^ (lo >> 1) ^ (lo >> 2) ^ (lo >> 7));
}

static __always_inline void
gf128hash_preparekey_x86(struct gf128hash_key_x86 *key, const u8 raw_key[16],
			 bool is_ghash)
{
	if (static_branch_likely(&have_pclmul) && likely(irq_fpu_usable())) {
		kernel_fpu_begin_mask(0);
		if (static_branch_likely(&have_vpclmul_avx512)) {
			if (is_ghash)
				ghash_preparekey_vpclmul_avx512(key, raw_key);
			else
				polyval_preparekey_vpclmul_avx512(key, raw_key);
			kernel_fpu_end();
			return;
		}
		if (static_branch_likely(&have_vpclmul_avx2)) {
			if (is_ghash)
				ghash_preparekey_vpclmul_avx2(key, raw_key);
			else
				polyval_preparekey_vpclmul_avx2(key, raw_key);
		} else if (static_branch_likely(&have_pclmul_avx)) {
			if (is_ghash)
				ghash_preparekey_pclmul_avx(key, raw_key);
			else
				polyval_preparekey_pclmul_avx(key, raw_key);
		} else {
			if (is_ghash)
				ghash_preparekey_pclmul(key, raw_key);
			else
				polyval_preparekey_pclmul(key, raw_key);
		}
		kernel_fpu_end();
		memset(key->unused, 0, sizeof(key->unused));
		memset(key->padding, 0, sizeof(key->padding));
		return;
	}
	if (is_ghash)
		ghash_key_to_polyval(raw_key, &key->h_powers[NUM_H_POWERS - 1]);
	else
		memcpy(&key->h_powers[NUM_H_POWERS - 1], raw_key,
		       POLYVAL_BLOCK_SIZE);
	static_assert(offsetof(struct gf128hash_key_x86,
			       h_powers[NUM_H_POWERS - 1]) ==
		      offsetof(struct gf128hash_key_x86,
			       h_powers16[NUM_H_POWERS_AVX512 - 1]));
	/*
	 * Decide which key layout to use.  This fallback code is reached when
	 * the static keys aren't set, which might be because
	 * gf128hash_mod_init() hasn't run yet.  Check the CPU features directly
	 * here so that keys prepared before gf128hash_mod_init() have the same
	 * layout as keys prepared afterwards.
	 */
	if (gf128hash_use_vpclmul_avx512()) {
		for (int i = NUM_H_POWERS_AVX512 - 2; i >= 0; i--) {
			key->h_powers16[i] = key->h_powers16[i + 1];
			polyval_mul_generic(
				&key->h_powers16[i],
				&key->h_powers16[NUM_H_POWERS_AVX512 - 1]);
		}
	} else {
		for (int i = NUM_H_POWERS - 2; i >= 0; i--) {
			key->h_powers[i] = key->h_powers[i + 1];
			polyval_mul_generic(&key->h_powers[i],
					    &key->h_powers[NUM_H_POWERS - 1]);
		}
		if (gf128hash_use_vpclmul_avx2()) {
			static const u8 indices[8] = { 0, 2, 1, 3, 4, 6, 5, 7 };

			for (int i = 0; i < NUM_H_POWERS; i++)
				key->h_powers_xored[i] =
					key->h_powers[indices[i]].lo ^
					key->h_powers[indices[i]].hi;
		} else {
			for (int i = 0; i < NUM_H_POWERS; i++)
				key->h_powers_xored[i] = key->h_powers[i].lo ^
							 key->h_powers[i].hi;
		}
		memset(key->unused, 0, sizeof(key->unused));
	}
	memset(key->padding, 0, sizeof(key->padding));
	polyval_mul_xm64_generic(&key->h_times_xm64,
				 &key->h_powers[NUM_H_POWERS - 1]);
}

#define ghash_preparekey_arch ghash_preparekey_arch
static void ghash_preparekey_arch(struct ghash_key *key,
				  const u8 raw_key[GHASH_BLOCK_SIZE])
{
	gf128hash_preparekey_x86(&key->k, raw_key, true);
}

#define polyval_preparekey_arch polyval_preparekey_arch
static void polyval_preparekey_arch(struct polyval_key *key,
				    const u8 raw_key[POLYVAL_BLOCK_SIZE])
{
	gf128hash_preparekey_x86(&key->k, raw_key, false);
}

static void gf128hash_mul_x86(struct polyval_elem *acc,
			      const struct gf128hash_key_x86 *key)
{
	if (static_branch_likely(&have_pclmul) && likely(irq_fpu_usable())) {
		kernel_fpu_begin_mask(0);
		__gf128hash_mul_x86_fpu(acc, key);
		kernel_fpu_end();
	} else {
		polyval_mul_generic(acc, &key->h_powers[NUM_H_POWERS - 1]);
	}
}

#define ghash_mul_arch ghash_mul_arch
static void ghash_mul_arch(struct polyval_elem *acc,
			   const struct ghash_key *key)
{
	gf128hash_mul_x86(acc, &key->k);
}

#define polyval_mul_arch polyval_mul_arch
static void polyval_mul_arch(struct polyval_elem *acc,
			     const struct polyval_key *key)
{
	gf128hash_mul_x86(acc, &key->k);
}

static __always_inline void
gf128hash_blocks_x86(struct polyval_elem *acc,
		     const struct gf128hash_key_x86 *key, const u8 *data,
		     size_t nblocks, bool is_ghash)
{
	if (static_branch_likely(&have_pclmul) && likely(irq_fpu_usable())) {
		static_assert(GHASH_BLOCK_SIZE == POLYVAL_BLOCK_SIZE);
		do {
			/* Allow rescheduling every 32 KiB. */
			size_t n = min_t(size_t, nblocks,
					 32768 / GHASH_BLOCK_SIZE);

			kernel_fpu_begin_mask(0);
			if (is_ghash)
				__ghash_blocks_x86_fpu(acc, key, data, n);
			else if (static_branch_likely(&have_vpclmul_avx512))
				polyval_blocks_vpclmul_avx512(acc, key, data,
							      n);
			else if (static_branch_likely(&have_vpclmul_avx2))
				polyval_blocks_vpclmul_avx2(acc, key, data, n);
			else if (static_branch_likely(&have_pclmul_avx))
				polyval_blocks_pclmul_avx(acc, key, data, n);
			else
				polyval_blocks_pclmul(acc, key, data, n);
			kernel_fpu_end();
			data += n * GHASH_BLOCK_SIZE;
			nblocks -= n;
		} while (nblocks);
	} else {
		if (is_ghash)
			ghash_blocks_generic(acc,
					     &key->h_powers[NUM_H_POWERS - 1],
					     data, nblocks);
		else
			polyval_blocks_generic(acc,
					       &key->h_powers[NUM_H_POWERS - 1],
					       data, nblocks);
	}
}

#define ghash_blocks_arch ghash_blocks_arch
static void ghash_blocks_arch(struct polyval_elem *acc,
			      const struct ghash_key *key, const u8 *data,
			      size_t nblocks)
{
	gf128hash_blocks_x86(acc, &key->k, data, nblocks, true);
}

#define polyval_blocks_arch polyval_blocks_arch
static void polyval_blocks_arch(struct polyval_elem *acc,
				const struct polyval_key *key,
				const u8 *data, size_t nblocks)
{
	gf128hash_blocks_x86(acc, &key->k, data, nblocks, false);
}

#define gf128hash_mod_init_arch gf128hash_mod_init_arch
static void gf128hash_mod_init_arch(void)
{
	if (!gf128hash_use_pclmul())
		return;

	if (gf128hash_use_pclmul_avx()) {
		static_branch_enable(&have_pclmul_avx);
		if (gf128hash_use_vpclmul_avx2()) {
			static_branch_enable(&have_vpclmul_avx2);
			if (gf128hash_use_vpclmul_avx512())
				static_branch_enable(&have_vpclmul_avx512);
		}
	}
	static_branch_enable(&have_pclmul);
}
