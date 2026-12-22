/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * AES block cipher using AES-NI instructions
 *
 * Copyright 2026 Google LLC
 */

#include <asm/fpu/api.h>
#include "gf128hash-cpu.h"

static __ro_after_init DEFINE_STATIC_KEY_FALSE(have_aesni);
static __ro_after_init DEFINE_STATIC_KEY_FALSE(have_aesni_pclmul);
static __ro_after_init DEFINE_STATIC_KEY_FALSE(have_aesni_avx);
static __ro_after_init DEFINE_STATIC_KEY_FALSE(have_vaes_avx2);
static __ro_after_init DEFINE_STATIC_KEY_FALSE(have_vaes_avx512);

/* The assembly code assumes the following offsets. */
static_assert(offsetof(struct aes_enckey, len) == 0);
static_assert(offsetof(struct aes_enckey, nrounds) == 4);
static_assert(offsetof(struct aes_enckey, k.rndkeys) == 16);
static_assert(offsetof(struct aes_key, len) == 0);
static_assert(offsetof(struct aes_key, nrounds) == 4);
static_assert(offsetof(struct aes_key, k.rndkeys) == 16);
static_assert(offsetof(struct aes_key, inv_k.inv_rndkeys) == 256);

void aes128_expandkey_aesni(u32 rndkeys[], u32 *inv_rndkeys,
			    const u8 in_key[AES_KEYSIZE_128]);
void aes256_expandkey_aesni(u32 rndkeys[], u32 *inv_rndkeys,
			    const u8 in_key[AES_KEYSIZE_256]);
void aes_encrypt_aesni(u8 dst[AES_BLOCK_SIZE], const u8 src[AES_BLOCK_SIZE],
		       const struct aes_enckey *key);
void aes_decrypt_aesni(u8 dst[AES_BLOCK_SIZE], const u8 src[AES_BLOCK_SIZE],
		       const struct aes_key *key);

/*
 * Expand an AES key using AES-NI if supported and usable or generic code
 * otherwise.  The expanded key format is compatible between the two cases.  The
 * outputs are @k->rndkeys (required) and @inv_k->inv_rndkeys (optional).
 *
 * We could just always use the generic key expansion code.  AES key expansion
 * is usually less performance-critical than AES en/decryption.  However,
 * there's still *some* value in speed here, as well as in non-key-dependent
 * execution time which AES-NI provides.  So, do use AES-NI to expand AES-128
 * and AES-256 keys.  (Don't bother with AES-192, as it's almost never used.)
 */
static void aes_preparekey_arch(union aes_enckey_arch *k,
				union aes_invkey_arch *inv_k,
				const u8 *in_key, int key_len, int nrounds)
{
	u32 *rndkeys = k->rndkeys;
	u32 *inv_rndkeys = inv_k ? inv_k->inv_rndkeys : NULL;

	if (static_branch_likely(&have_aesni) && key_len != AES_KEYSIZE_192 &&
	    irq_fpu_usable()) {
		kernel_fpu_begin_mask(0);
		if (key_len == AES_KEYSIZE_128)
			aes128_expandkey_aesni(rndkeys, inv_rndkeys, in_key);
		else
			aes256_expandkey_aesni(rndkeys, inv_rndkeys, in_key);
		kernel_fpu_end();
	} else {
		aes_expandkey_generic(rndkeys, inv_rndkeys, in_key, key_len);
	}
}

static void aes_encrypt_arch(const struct aes_enckey *key,
			     u8 out[AES_BLOCK_SIZE],
			     const u8 in[AES_BLOCK_SIZE])
{
	if (static_branch_likely(&have_aesni) && irq_fpu_usable()) {
		kernel_fpu_begin_mask(0);
		aes_encrypt_aesni(out, in, key);
		kernel_fpu_end();
	} else {
		aes_encrypt_generic(key->k.rndkeys, key->nrounds, out, in);
	}
}

static void aes_decrypt_arch(const struct aes_key *key,
			     u8 out[AES_BLOCK_SIZE],
			     const u8 in[AES_BLOCK_SIZE])
{
	if (static_branch_likely(&have_aesni) && irq_fpu_usable()) {
		kernel_fpu_begin_mask(0);
		aes_decrypt_aesni(out, in, key);
		kernel_fpu_end();
	} else {
		aes_decrypt_generic(key->inv_k.inv_rndkeys, key->nrounds,
				    out, in);
	}
}

#if IS_ENABLED(CONFIG_CRYPTO_LIB_AES_ECB)
void aes_ecb_encrypt_aesni(u8 *dst, const u8 *src, long nblocks,
			   const struct aes_enckey *key);
void aes_ecb_decrypt_aesni(u8 *dst, const u8 *src, long nblocks,
			   const struct aes_key *key);

/* len is always a positive multiple of AES_BLOCK_SIZE here. */
#define aes_ecb_encrypt_arch aes_ecb_encrypt_arch
static bool aes_ecb_encrypt_arch(u8 *dst, const u8 *src, size_t len,
				 const struct aes_enckey *key)
{
	if (!static_branch_likely(&have_aesni) || unlikely(!irq_fpu_usable()))
		return false;
	kernel_fpu_begin_mask(0);
	aes_ecb_encrypt_aesni(dst, src, len / AES_BLOCK_SIZE, key);
	kernel_fpu_end();
	return true;
}

/* len is always a positive multiple of AES_BLOCK_SIZE here. */
#define aes_ecb_decrypt_arch aes_ecb_decrypt_arch
static bool aes_ecb_decrypt_arch(u8 *dst, const u8 *src, size_t len,
				 const struct aes_key *key)
{
	if (!static_branch_likely(&have_aesni) || unlikely(!irq_fpu_usable()))
		return false;
	kernel_fpu_begin_mask(0);
	aes_ecb_decrypt_aesni(dst, src, len / AES_BLOCK_SIZE, key);
	kernel_fpu_end();
	return true;
}
#endif /* CONFIG_CRYPTO_LIB_AES_ECB */

#if IS_ENABLED(CONFIG_CRYPTO_LIB_AES_CBC)
void aes_cbc_encrypt_aesni(u8 *dst, const u8 *src, long nblocks,
			   u8 iv[AES_BLOCK_SIZE], const struct aes_enckey *key);
void aes_cbc_decrypt_aesni(u8 *dst, const u8 *src, long nblocks,
			   u8 iv[AES_BLOCK_SIZE], const struct aes_key *key);
void aes_cbc_cts_encrypt_aesni(u8 *dst, const u8 *src, long pn_len,
			       const u8 iv[AES_BLOCK_SIZE],
			       const struct aes_enckey *key);
void aes_cbc_cts_decrypt_aesni(u8 *dst, const u8 *src, long pn_len,
			       const u8 iv[AES_BLOCK_SIZE],
			       const struct aes_key *key);

/* len is always a positive multiple of AES_BLOCK_SIZE here. */
#define aes_cbc_encrypt_arch aes_cbc_encrypt_arch
static bool aes_cbc_encrypt_arch(u8 *dst, const u8 *src, size_t len,
				 u8 iv[AES_BLOCK_SIZE],
				 const struct aes_enckey *key)
{
	if (!static_branch_likely(&have_aesni) || unlikely(!irq_fpu_usable()))
		return false;
	kernel_fpu_begin_mask(0);
	aes_cbc_encrypt_aesni(dst, src, len / AES_BLOCK_SIZE, iv, key);
	kernel_fpu_end();
	return true;
}

/* len is always a positive multiple of AES_BLOCK_SIZE here. */
#define aes_cbc_decrypt_arch aes_cbc_decrypt_arch
static bool aes_cbc_decrypt_arch(u8 *dst, const u8 *src, size_t len,
				 u8 iv[AES_BLOCK_SIZE],
				 const struct aes_key *key)
{
	if (!static_branch_likely(&have_aesni) || unlikely(!irq_fpu_usable()))
		return false;
	kernel_fpu_begin_mask(0);
	aes_cbc_decrypt_aesni(dst, src, len / AES_BLOCK_SIZE, iv, key);
	kernel_fpu_end();
	return true;
}

/* len can be any value greater than AES_BLOCK_SIZE here. */
#define aes_cbc_cts_encrypt_arch aes_cbc_cts_encrypt_arch
static bool aes_cbc_cts_encrypt_arch(u8 *dst, const u8 *src, size_t len,
				     u8 iv[AES_BLOCK_SIZE],
				     const struct aes_enckey *key)
{
	const size_t cbc_blocks = (len - AES_BLOCK_SIZE - 1) / AES_BLOCK_SIZE;
	const size_t pn_len = ((len - 1) % AES_BLOCK_SIZE) + 1;

	if (!static_branch_likely(&have_aesni) || unlikely(!irq_fpu_usable()))
		return false;

	kernel_fpu_begin_mask(0);
	if (cbc_blocks) {
		aes_cbc_encrypt_aesni(dst, src, cbc_blocks, iv, key);
		dst += cbc_blocks * AES_BLOCK_SIZE;
		src += cbc_blocks * AES_BLOCK_SIZE;
	}
	/* Encrypt the last 17 to 32 bytes. */
	aes_cbc_cts_encrypt_aesni(dst, src, pn_len, iv, key);
	kernel_fpu_end();
	return true;
}

/* len can be any value greater than AES_BLOCK_SIZE here. */
#define aes_cbc_cts_decrypt_arch aes_cbc_cts_decrypt_arch
static bool aes_cbc_cts_decrypt_arch(u8 *dst, const u8 *src, size_t len,
				     u8 iv[AES_BLOCK_SIZE],
				     const struct aes_key *key)
{
	const size_t cbc_blocks = (len - AES_BLOCK_SIZE - 1) / AES_BLOCK_SIZE;
	const size_t pn_len = ((len - 1) % AES_BLOCK_SIZE) + 1;

	if (!static_branch_likely(&have_aesni) || unlikely(!irq_fpu_usable()))
		return false;

	kernel_fpu_begin_mask(0);
	if (cbc_blocks) {
		aes_cbc_decrypt_aesni(dst, src, cbc_blocks, iv, key);
		dst += cbc_blocks * AES_BLOCK_SIZE;
		src += cbc_blocks * AES_BLOCK_SIZE;
	}
	/* Decrypt the last 17 to 32 bytes. */
	aes_cbc_cts_decrypt_aesni(dst, src, pn_len, iv, key);
	kernel_fpu_end();
	return true;
}
#endif /* CONFIG_CRYPTO_LIB_AES_CBC */

#if IS_ENABLED(CONFIG_CRYPTO_LIB_AES_CTR) && IS_ENABLED(CONFIG_X86_64)
void aes_ctr64_crypt_aesni(u8 *dst, const u8 *src, s64 len, const u64 le_ctr[2],
			   const struct aes_enckey *key);
void aes_ctr64_crypt_aesni_avx(u8 *dst, const u8 *src, s64 len,
			       const u64 le_ctr[2],
			       const struct aes_enckey *key);
void aes_ctr64_crypt_vaes_avx2(u8 *dst, const u8 *src, s64 len,
			       const u64 le_ctr[2],
			       const struct aes_enckey *key);
void aes_ctr64_crypt_vaes_avx512(u8 *dst, const u8 *src, s64 len,
				 const u64 le_ctr[2],
				 const struct aes_enckey *key);
void aes_xctr_crypt_aesni_avx(u8 *dst, const u8 *src, s64 len, u64 ctr,
			      const u8 iv[AES_BLOCK_SIZE],
			      const struct aes_enckey *key);
void aes_xctr_crypt_vaes_avx2(u8 *dst, const u8 *src, s64 len, u64 ctr,
			      const u8 iv[AES_BLOCK_SIZE],
			      const struct aes_enckey *key);
void aes_xctr_crypt_vaes_avx512(u8 *dst, const u8 *src, s64 len, u64 ctr,
				const u8 iv[AES_BLOCK_SIZE],
				const struct aes_enckey *key);

static void aes_ctr64_x86(u8 *dst, const u8 *src, size_t len,
			  const u64 le_ctr[2], const struct aes_enckey *key)
{
	if (static_branch_likely(&have_vaes_avx512))
		aes_ctr64_crypt_vaes_avx512(dst, src, len, le_ctr, key);
	else if (static_branch_likely(&have_vaes_avx2))
		aes_ctr64_crypt_vaes_avx2(dst, src, len, le_ctr, key);
	else if (static_branch_likely(&have_aesni_avx))
		aes_ctr64_crypt_aesni_avx(dst, src, len, le_ctr, key);
	else
		aes_ctr64_crypt_aesni(dst, src, len, le_ctr, key);
}

#define aes_ctr_arch aes_ctr_arch
static bool aes_ctr_arch(u8 *dst, const u8 *src, size_t len,
			 u8 ctr[AES_BLOCK_SIZE], const struct aes_enckey *key)
{
	u64 le_ctr[2];
	u64 ctr64;
	size_t nblocks;
	size_t part1_len;

	if (!static_branch_likely(&have_aesni) || unlikely(!irq_fpu_usable()))
		return false;

	ctr64 = le_ctr[0] = get_unaligned_be64(&ctr[8]);
	le_ctr[1] = get_unaligned_be64(&ctr[0]);

	kernel_fpu_begin_mask(0);

	nblocks = DIV_ROUND_UP(len, AES_BLOCK_SIZE);
	ctr64 += nblocks;

	if (likely(ctr64 >= nblocks)) {
		/* The low 64 bits of the counter won't overflow. */
		aes_ctr64_x86(dst, src, len, le_ctr, key);
	} else {
		/*
		 * The low 64 bits of the counter will overflow.  The
		 * assembly doesn't handle this case, so split the
		 * operation into two at the point where the overflow
		 * will occur.  After the first part, add the carry bit.
		 */
		part1_len = min(len, (nblocks - ctr64) * AES_BLOCK_SIZE);
		aes_ctr64_x86(dst, src, part1_len, le_ctr, key);
		le_ctr[0] = 0;
		le_ctr[1]++;
		aes_ctr64_x86(dst + part1_len, src + part1_len, len - part1_len,
			      le_ctr, key);
	}
	kernel_fpu_end();
	put_unaligned_be64(ctr64, &ctr[8]);
	put_unaligned_be64(le_ctr[1], &ctr[0]);
	return true;
}

#define aes_xctr_arch aes_xctr_arch
static bool aes_xctr_arch(u8 *dst, const u8 *src, size_t len, u64 ctr,
			  const u8 iv[AES_BLOCK_SIZE],
			  const struct aes_enckey *key)
{
	if (!static_branch_likely(&have_aesni_avx) ||
	    unlikely(!irq_fpu_usable()))
		return false;
	kernel_fpu_begin_mask(0);
	if (static_branch_likely(&have_vaes_avx512))
		aes_xctr_crypt_vaes_avx512(dst, src, len, ctr, iv, key);
	else if (static_branch_likely(&have_vaes_avx2))
		aes_xctr_crypt_vaes_avx2(dst, src, len, ctr, iv, key);
	else
		aes_xctr_crypt_aesni_avx(dst, src, len, ctr, iv, key);
	kernel_fpu_end();
	return true;
}
#endif /* CONFIG_CRYPTO_LIB_AES_CTR && CONFIG_X86_64 */

#if IS_ENABLED(CONFIG_CRYPTO_LIB_AES_XTS)
void aes_xts_encrypt_aesni(u8 *dst, const u8 *src, long nblocks,
			   u8 tweak[AES_BLOCK_SIZE], const struct aes_key *key);
void aes_xts_decrypt_aesni(u8 *dst, const u8 *src, long nblocks,
			   u8 tweak[AES_BLOCK_SIZE], const struct aes_key *key);
void aes_xts_encrypt_iv(const struct aes_enckey *tweak_key,
			u8 iv[AES_BLOCK_SIZE]);
void aes_xts_encrypt_aesni_avx(u8 *dst, const u8 *src, long nblocks,
			       u8 tweak[AES_BLOCK_SIZE],
			       const struct aes_key *key);
void aes_xts_decrypt_aesni_avx(u8 *dst, const u8 *src, long nblocks,
			       u8 tweak[AES_BLOCK_SIZE],
			       const struct aes_key *key);
void aes_xts_encrypt_vaes_avx2(u8 *dst, const u8 *src, long nblocks,
			       u8 tweak[AES_BLOCK_SIZE],
			       const struct aes_key *key);
void aes_xts_decrypt_vaes_avx2(u8 *dst, const u8 *src, long nblocks,
			       u8 tweak[AES_BLOCK_SIZE],
			       const struct aes_key *key);
void aes_xts_encrypt_vaes_avx512(u8 *dst, const u8 *src, long nblocks,
				 u8 tweak[AES_BLOCK_SIZE],
				 const struct aes_key *key);
void aes_xts_decrypt_vaes_avx512(u8 *dst, const u8 *src, long nblocks,
				 u8 tweak[AES_BLOCK_SIZE],
				 const struct aes_key *key);

/* len is always a positive multiple of AES_BLOCK_SIZE here. */
static __always_inline bool
aes_xts_crypt_x86(u8 *dst, const u8 *src, size_t len, u8 tweak[AES_BLOCK_SIZE],
		  const struct aes_xts_key *key, bool cont, bool enc)
{
	const long nblocks = len / AES_BLOCK_SIZE;

	if (!static_branch_likely(&have_aesni) || unlikely(!irq_fpu_usable()))
		return false;

	kernel_fpu_begin_mask(0);
	if (IS_ENABLED(CONFIG_X86_64) &&
	    static_branch_likely(&have_vaes_avx512)) {
		if (!cont)
			aes_xts_encrypt_iv(&key->tweak_key, tweak);
		if (enc)
			aes_xts_encrypt_vaes_avx512(dst, src, nblocks, tweak,
						    &key->main_key);
		else
			aes_xts_decrypt_vaes_avx512(dst, src, nblocks, tweak,
						    &key->main_key);
	} else if (IS_ENABLED(CONFIG_X86_64) &&
		   static_branch_likely(&have_vaes_avx2)) {
		if (!cont)
			aes_xts_encrypt_iv(&key->tweak_key, tweak);
		if (enc)
			aes_xts_encrypt_vaes_avx2(dst, src, nblocks, tweak,
						  &key->main_key);
		else
			aes_xts_decrypt_vaes_avx2(dst, src, nblocks, tweak,
						  &key->main_key);
	} else if (IS_ENABLED(CONFIG_X86_64) &&
		   static_branch_likely(&have_aesni_avx)) {
		if (!cont)
			aes_xts_encrypt_iv(&key->tweak_key, tweak);
		if (enc)
			aes_xts_encrypt_aesni_avx(dst, src, nblocks, tweak,
						  &key->main_key);
		else
			aes_xts_decrypt_aesni_avx(dst, src, nblocks, tweak,
						  &key->main_key);
	} else {
		if (!cont)
			aes_encrypt_aesni(tweak, tweak, &key->tweak_key);
		if (enc)
			aes_xts_encrypt_aesni(dst, src, nblocks, tweak,
					      &key->main_key);
		else
			aes_xts_decrypt_aesni(dst, src, nblocks, tweak,
					      &key->main_key);
	}
	kernel_fpu_end();
	return true;
}

#define aes_xts_encrypt_arch aes_xts_encrypt_arch
static bool aes_xts_encrypt_arch(u8 *dst, const u8 *src, size_t len,
				 u8 tweak[AES_BLOCK_SIZE],
				 const struct aes_xts_key *key, bool cont)
{
	return aes_xts_crypt_x86(dst, src, len, tweak, key, cont, true);
}

#define aes_xts_decrypt_arch aes_xts_decrypt_arch
static bool aes_xts_decrypt_arch(u8 *dst, const u8 *src, size_t len,
				 u8 tweak[AES_BLOCK_SIZE],
				 const struct aes_xts_key *key, bool cont)
{
	return aes_xts_crypt_x86(dst, src, len, tweak, key, cont, false);
}
#endif /* CONFIG_CRYPTO_LIB_AES_XTS */

#if IS_ENABLED(CONFIG_CRYPTO_LIB_AES_GCM) && IS_ENABLED(CONFIG_X86_64)
/* The assembly code assumes the following offsets. */
static_assert(IS_ENABLED(CONFIG_CRYPTO_LIB_GF128HASH_ARCH));
static_assert(offsetof(struct gf128hash_key_x86, h_powers_xored) == 0);
static_assert(offsetof(struct gf128hash_key_x86, h_powers) == 128);
static_assert(offsetof(struct gf128hash_key_x86, h_powers16) == 0);
static_assert(offsetof(struct gf128hash_key_x86, padding) == 256);
static_assert(offsetof(struct gf128hash_key_x86, h_times_xm64) == 304);
static_assert(offsetof(struct gf128hash_key_x86, h_powers[7]) == 240);
static_assert(offsetof(struct aes_gcm_key, aes) == 0);
static_assert(offsetof(struct aes_gcm_key, ghash) == 256);
static_assert(offsetof(struct aes_gcm_key, authtag_len) == 576);

/*
 * Limit the length of non-preemptible contexts.  AES-GCM is fast, so use 32 KiB
 * as the limit rather than 4 KiB.  It must be a multiple of AES_BLOCK_SIZE.
 */
#define GCM_CHUNK_SIZE 32768

void aes_gcm_enc_update_aesni(u8 *dst, const u8 *src, size_t len,
			      struct polyval_elem *ghash_acc,
			      const __be32 ctr32[4],
			      const struct aes_gcm_key *key);
void aes_gcm_dec_update_aesni(u8 *dst, const u8 *src, size_t len,
			      struct polyval_elem *ghash_acc,
			      const __be32 ctr32[4],
			      const struct aes_gcm_key *key);
void aes_gcm_enc_update_aesni_avx(u8 *dst, const u8 *src, size_t len,
				  struct polyval_elem *ghash_acc,
				  const __be32 ctr32[4],
				  const struct aes_gcm_key *key);
void aes_gcm_dec_update_aesni_avx(u8 *dst, const u8 *src, size_t len,
				  struct polyval_elem *ghash_acc,
				  const __be32 ctr32[4],
				  const struct aes_gcm_key *key);
void aes_gcm_enc_update_vaes_avx2(u8 *dst, const u8 *src, size_t len,
				  struct polyval_elem *ghash_acc,
				  const __be32 ctr32[4],
				  const struct aes_gcm_key *key);
void aes_gcm_dec_update_vaes_avx2(u8 *dst, const u8 *src, size_t len,
				  struct polyval_elem *ghash_acc,
				  const __be32 ctr32[4],
				  const struct aes_gcm_key *key);
void aes_gcm_enc_update_vaes_avx512(u8 *dst, const u8 *src, size_t len,
				    struct polyval_elem *ghash_acc,
				    const __be32 ctr32[4],
				    const struct aes_gcm_key *key);
void aes_gcm_dec_update_vaes_avx512(u8 *dst, const u8 *src, size_t len,
				    struct polyval_elem *ghash_acc,
				    const __be32 ctr32[4],
				    const struct aes_gcm_key *key);

void aes_gcm_enc_final_aesni(const struct aes_gcm_key *key, const u8 nonce[12],
			     const struct polyval_elem *ghash_acc,
			     u64 total_aadlen, u64 total_datalen, u8 *authtag);
bool aes_gcm_dec_final_aesni(const struct aes_gcm_key *key, const u8 nonce[12],
			     const struct polyval_elem *ghash_acc,
			     u64 total_aadlen, u64 total_datalen,
			     const u8 *authtag);
void aes_gcm_enc_final_aesni_avx(const struct aes_gcm_key *key,
				 const u8 nonce[12],
				 const struct polyval_elem *ghash_acc,
				 u64 total_aadlen, u64 total_datalen,
				 u8 *authtag);
bool aes_gcm_dec_final_aesni_avx(const struct aes_gcm_key *key,
				 const u8 nonce[12],
				 const struct polyval_elem *ghash_acc,
				 u64 total_aadlen, u64 total_datalen,
				 const u8 *authtag);
void aes_gcm_enc_final_vaes_avx2(const struct aes_gcm_key *key,
				 const u8 nonce[12],
				 const struct polyval_elem *ghash_acc,
				 u64 total_aadlen, u64 total_datalen,
				 u8 *authtag);
bool aes_gcm_dec_final_vaes_avx2(const struct aes_gcm_key *key,
				 const u8 nonce[12],
				 const struct polyval_elem *ghash_acc,
				 u64 total_aadlen, u64 total_datalen,
				 const u8 *authtag);
void aes_gcm_enc_final_vaes_avx512(const struct aes_gcm_key *key,
				   const u8 nonce[12],
				   const struct polyval_elem *ghash_acc,
				   u64 total_aadlen, u64 total_datalen,
				   u8 *authtag);
bool aes_gcm_dec_final_vaes_avx512(const struct aes_gcm_key *key,
				   const u8 nonce[12],
				   const struct polyval_elem *ghash_acc,
				   u64 total_aadlen, u64 total_datalen,
				   const u8 *authtag);

/*
 * En/decrypt and GHASH @len bytes inside an active FPU section.  @len must be
 * nonzero.  @len is a multiple of AES_BLOCK_SIZE for incremental AES-GCM, or
 * any length for one-shot AES-GCM.
 */
static __always_inline void
aes_gcm_update_x86_fpu(u8 *dst, const u8 *src, size_t len,
		       struct polyval_elem *ghash_acc, __be32 ctr32[4],
		       const struct aes_gcm_key *key, bool enc)
{
	for (;;) {
		size_t n = min(len, GCM_CHUNK_SIZE);

		static_assert(GCM_CHUNK_SIZE % AES_BLOCK_SIZE == 0);

		if (static_branch_likely(&have_vaes_avx512)) {
			if (enc)
				aes_gcm_enc_update_vaes_avx512(
					dst, src, n, ghash_acc, ctr32, key);
			else
				aes_gcm_dec_update_vaes_avx512(
					dst, src, n, ghash_acc, ctr32, key);
		} else if (static_branch_likely(&have_vaes_avx2)) {
			if (enc)
				aes_gcm_enc_update_vaes_avx2(
					dst, src, n, ghash_acc, ctr32, key);
			else
				aes_gcm_dec_update_vaes_avx2(
					dst, src, n, ghash_acc, ctr32, key);
		} else if (static_branch_likely(&have_aesni_avx)) {
			if (enc)
				aes_gcm_enc_update_aesni_avx(
					dst, src, n, ghash_acc, ctr32, key);
			else
				aes_gcm_dec_update_aesni_avx(
					dst, src, n, ghash_acc, ctr32, key);
		} else {
			if (enc)
				aes_gcm_enc_update_aesni(dst, src, n, ghash_acc,
							 ctr32, key);
			else
				aes_gcm_dec_update_aesni(dst, src, n, ghash_acc,
							 ctr32, key);
		}
		len -= n;
		if (likely(!len))
			break;
		kernel_fpu_end();
		be32_add_cpu(&ctr32[3], GCM_CHUNK_SIZE / AES_BLOCK_SIZE);
		dst += GCM_CHUNK_SIZE;
		src += GCM_CHUNK_SIZE;
		kernel_fpu_begin_mask(0);
	}
}

/* len is always a positive multiple of AES_BLOCK_SIZE here. */
static __always_inline bool
aes_gcm_crypt_update_x86(u8 *dst, const u8 *src, size_t len,
			 struct polyval_elem *ghash_acc, const __be32 ctr32[4],
			 const struct aes_gcm_key *key, bool enc)
{
	__be32 ctr[4];

	if (!static_branch_likely(&have_aesni_pclmul) ||
	    unlikely(!irq_fpu_usable()))
		return false;

	memcpy(ctr, ctr32, sizeof(ctr));
	kernel_fpu_begin_mask(0);
	aes_gcm_update_x86_fpu(dst, src, len, ghash_acc, ctr, key, enc);
	kernel_fpu_end();
	return true;
}

#define aes_gcm_encrypt_update_arch aes_gcm_encrypt_update_arch
static bool aes_gcm_encrypt_update_arch(u8 *dst, const u8 *src, size_t len,
					struct polyval_elem *ghash_acc,
					const __be32 ctr32[4],
					const struct aes_gcm_key *key)
{
	return aes_gcm_crypt_update_x86(dst, src, len, ghash_acc, ctr32, key,
					true);
}

#define aes_gcm_decrypt_update_arch aes_gcm_decrypt_update_arch
static bool aes_gcm_decrypt_update_arch(u8 *dst, const u8 *src, size_t len,
					struct polyval_elem *ghash_acc,
					const __be32 ctr32[4],
					const struct aes_gcm_key *key)
{
	return aes_gcm_crypt_update_x86(dst, src, len, ghash_acc, ctr32, key,
					false);
}

static void aes_gcm_process_ad_x86(const struct aes_gcm_key *key,
				   struct polyval_elem *ghash_acc, const u8 *ad,
				   size_t ad_len)
{
	size_t nblocks = ad_len / GHASH_BLOCK_SIZE;
	size_t ad_rem = ad_len % GHASH_BLOCK_SIZE;

	while (nblocks) {
		size_t n = min(nblocks, GCM_CHUNK_SIZE / GHASH_BLOCK_SIZE);

		ghash_blocks_x86_fpu(ghash_acc, &key->ghash.k, ad, n);
		ad += n * GHASH_BLOCK_SIZE;
		nblocks -= n;
		if (likely(!nblocks))
			break;
		kernel_fpu_end();
		kernel_fpu_begin_mask(0);
	}
	if (ad_rem) {
		for (size_t i = 0; i < ad_rem; i++)
			ghash_acc->bytes[GHASH_BLOCK_SIZE - 1 - i] ^= ad[i];
		gf128hash_mul_x86_fpu(ghash_acc, &key->ghash.k);
	}
}

static __always_inline bool
aes_gcm_crypt_x86(u8 *dst, const u8 *src, size_t data_len, u8 *authtag,
		  const u8 *ad, size_t ad_len, const u8 nonce[12],
		  const struct aes_gcm_key *key, bool enc, int *err)
{
	struct polyval_elem ghash_acc = {};
	__be32 ctr32[4];

	if (!static_branch_likely(&have_aesni_pclmul) ||
	    unlikely(!irq_fpu_usable()))
		return false;

	memcpy(ctr32, nonce, 12);
	ctr32[3] = cpu_to_be32(2);

	kernel_fpu_begin_mask(0);

	if (ad_len)
		aes_gcm_process_ad_x86(key, &ghash_acc, ad, ad_len);

	if (likely(data_len))
		aes_gcm_update_x86_fpu(dst, src, data_len, &ghash_acc, ctr32,
				       key, enc);

	if (enc) {
		if (static_branch_likely(&have_vaes_avx512))
			aes_gcm_enc_final_vaes_avx512(key, nonce, &ghash_acc,
						      ad_len, data_len,
						      authtag);
		else if (static_branch_likely(&have_vaes_avx2))
			aes_gcm_enc_final_vaes_avx2(key, nonce, &ghash_acc,
						    ad_len, data_len, authtag);
		else if (static_branch_likely(&have_aesni_avx))
			aes_gcm_enc_final_aesni_avx(key, nonce, &ghash_acc,
						    ad_len, data_len, authtag);
		else
			aes_gcm_enc_final_aesni(key, nonce, &ghash_acc, ad_len,
						data_len, authtag);
	} else {
		bool valid;

		if (static_branch_likely(&have_vaes_avx512))
			valid = aes_gcm_dec_final_vaes_avx512(key, nonce,
							      &ghash_acc,
							      ad_len, data_len,
							      authtag);
		else if (static_branch_likely(&have_vaes_avx2))
			valid = aes_gcm_dec_final_vaes_avx2(key, nonce,
							    &ghash_acc, ad_len,
							    data_len, authtag);
		else if (static_branch_likely(&have_aesni_avx))
			valid = aes_gcm_dec_final_aesni_avx(key, nonce,
							    &ghash_acc, ad_len,
							    data_len, authtag);
		else
			valid = aes_gcm_dec_final_aesni(key, nonce, &ghash_acc,
							ad_len, data_len,
							authtag);
		*err = valid ? 0 : -EBADMSG;
	}

	kernel_fpu_end();
	memzero_explicit(&ghash_acc, sizeof(ghash_acc));
	return true;
}

#define aes_gcm_encrypt_arch aes_gcm_encrypt_arch
static bool aes_gcm_encrypt_arch(u8 *dst, const u8 *src, size_t data_len,
				 u8 *authtag, const u8 *ad, size_t ad_len,
				 const u8 nonce[12],
				 const struct aes_gcm_key *key)
{
	return aes_gcm_crypt_x86(dst, src, data_len, authtag, ad, ad_len, nonce,
				 key, true, NULL);
}

#define aes_gcm_decrypt_arch aes_gcm_decrypt_arch
static bool aes_gcm_decrypt_arch(u8 *dst, const u8 *src, size_t data_len,
				 const u8 *authtag, const u8 *ad, size_t ad_len,
				 const u8 nonce[12],
				 const struct aes_gcm_key *key, int *err)
{
	return aes_gcm_crypt_x86(dst, src, data_len, (u8 *)authtag, ad, ad_len,
				 nonce, key, false, err);
}
#endif /* CONFIG_CRYPTO_LIB_AES_GCM && CONFIG_X86_64 */

#define aes_mod_init_arch aes_mod_init_arch
static void aes_mod_init_arch(void)
{
	if (!cpu_feature_enabled(X86_FEATURE_AES))
		return;

	/* All the AVX functions are 64-bit only. */
	if (IS_ENABLED(CONFIG_X86_64) && cpu_feature_enabled(X86_FEATURE_AVX)) {
		static_branch_enable(&have_aesni_avx);

		/*
		 * The *_vaes_avx2 functions additionally require VAES,
		 * VPCLMULQDQ, and AVX2.  (Not all actually need VPCLMULQDQ, but
		 * every CPU with VAES has VPCLMULQDQ too.)
		 *
		 * The *_vaes_avx512 functions require all of that, plus
		 * AVX512BW, AVX512VL, BMI2, and !PREFER_YMM.
		 *
		 * For AES-GCM, the *_vaes_avx2 and *_vaes_avx512 functions
		 * assume the *_vpclmul_avx2 and *_vpclmul_avx512 ghash_key
		 * layouts respectively.  The ghash_key layout is selected by
		 * libgf128hash.  Therefore, use the gf128hash_*() predicates
		 * (which check for all of these features including VAES) to
		 * ensure the two modules match.
		 */
		if (gf128hash_use_vpclmul_avx2()) {
			static_branch_enable(&have_vaes_avx2);
			if (gf128hash_use_vpclmul_avx512())
				static_branch_enable(&have_vaes_avx512);
		}
	}

	if (gf128hash_use_pclmul() && cpu_feature_enabled(X86_FEATURE_XMM4_1))
		static_branch_enable(&have_aesni_pclmul);

	static_branch_enable(&have_aesni);
}
