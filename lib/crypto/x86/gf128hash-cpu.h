/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * This header contains the x86_64 gf128hash CPU feature predicates and some
 * internal functions, so that the x86_64 AES-GCM code can reuse them.
 *
 * Copyright 2026 Google LLC
 */
#ifndef _LIB_CRYPTO_X86_GF128HASH_CPU_H
#define _LIB_CRYPTO_X86_GF128HASH_CPU_H

#include <crypto/gf128hash.h>
#include <linux/cpufeature.h>

static inline bool gf128hash_use_pclmul(void)
{
	return IS_ENABLED(CONFIG_X86_64) &&
	       cpu_feature_enabled(X86_FEATURE_PCLMULQDQ) &&
	       cpu_feature_enabled(X86_FEATURE_SSSE3);
}

static inline bool gf128hash_use_pclmul_avx(void)
{
	return gf128hash_use_pclmul() && cpu_feature_enabled(X86_FEATURE_AVX);
}

/*
 * Check VAES too, even though GHASH and POLYVAL don't use VAES instructions, so
 * that struct ghash_key matches the layout expected by libaes's AES-GCM code
 * (which falls back to its non-VAES code if VAES is disabled).
 */
static inline bool gf128hash_use_vpclmul_avx2(void)
{
	return gf128hash_use_pclmul_avx() &&
	       cpu_feature_enabled(X86_FEATURE_VAES) &&
	       cpu_feature_enabled(X86_FEATURE_AVX2) &&
	       cpu_feature_enabled(X86_FEATURE_VPCLMULQDQ);
}

static inline bool gf128hash_use_vpclmul_avx512(void)
{
	return gf128hash_use_vpclmul_avx2() &&
	       cpu_feature_enabled(X86_FEATURE_AVX512BW) &&
	       cpu_feature_enabled(X86_FEATURE_AVX512VL) &&
	       cpu_feature_enabled(X86_FEATURE_BMI2) &&
	       !cpu_feature_enabled(X86_FEATURE_PREFER_YMM);
}

void ghash_blocks_x86_fpu(struct polyval_elem *acc,
			  const struct gf128hash_key_x86 *key, const u8 *data,
			  size_t nblocks);
void gf128hash_mul_x86_fpu(struct polyval_elem *acc,
			   const struct gf128hash_key_x86 *key);

#endif /* _LIB_CRYPTO_X86_GF128HASH_CPU_H */
