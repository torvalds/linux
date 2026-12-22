// SPDX-License-Identifier: GPL-2.0
/*
 * Adiantum length-preserving encryption mode
 *
 * Copyright 2018 Google LLC
 */

/*
 * Adiantum is a tweakable, length-preserving encryption mode designed for fast
 * and secure disk encryption, especially on CPUs without dedicated crypto
 * instructions.  Adiantum encrypts each sector using the XChaCha12 stream
 * cipher, two passes of an ε-almost-∆-universal (ε-∆U) hash function based on
 * NH and Poly1305, and an invocation of the AES-256 block cipher on a single
 * 16-byte block.  See the paper for details:
 *
 *	Adiantum: length-preserving encryption for entry-level processors
 *      (https://eprint.iacr.org/2018/720.pdf)
 *
 * This implementation also allows XChaCha20 to be used instead of XChaCha12.
 */

#include <crypto/aes.h>
#include <crypto/b128ops.h>
#include <crypto/chacha.h>
#include <crypto/internal/poly1305.h>
#include <crypto/internal/skcipher.h>
#include <crypto/nh.h>
#include <crypto/scatterwalk.h>
#include <linux/module.h>
#include <linux/unaligned.h>

/* Size of the hash key (K_H) in bytes */
#define HASH_KEY_SIZE		(2 * POLY1305_BLOCK_SIZE + NH_KEY_BYTES)

/*
 * The specification allows variable-length tweaks, but Linux's crypto API
 * currently only allows algorithms to support a single length.  The "natural"
 * tweak length for Adiantum is 16, since that fits into one Poly1305 block for
 * the best performance.  But longer tweaks are useful for fscrypt, to avoid
 * needing to derive per-file keys.  So instead we use two blocks, or 32 bytes.
 */
#define TWEAK_SIZE		32

struct adiantum_tfm_ctx {
	struct aes_key aes;
	u32 stream_key[CHACHA_KEY_WORDS];
	int nrounds;
	union {
		struct {
			struct poly1305_core_key header_hash_key;
			struct poly1305_core_key msg_poly_key;
			u32 nh_key[NH_KEY_WORDS];
		};
		/* Used only during adiantum_setkey() */
		u8 derived_keys[AES_KEYSIZE_256 + HASH_KEY_SIZE];
	};
};

struct nhpoly1305_ctx {
	/* Running total of polynomial evaluation */
	struct poly1305_state poly_state;

	/* Partial block buffer */
	u8 buffer[NH_MESSAGE_UNIT];
	unsigned int buflen;

	/*
	 * Number of bytes remaining until the current NH message reaches
	 * NH_MESSAGE_BYTES.  When nonzero, 'nh_hash' holds the partial NH hash.
	 */
	unsigned int nh_remaining;

	__le64 nh_hash[NH_NUM_PASSES];
};

/*
 * Given the XChaCha stream key K_S, derive the block cipher key K_E and the
 * hash key K_H as follows:
 *
 *     K_E || K_H || ... = XChaCha(key=K_S, nonce=1||0^191)
 *
 * Note that this denotes using bits from the XChaCha keystream, which here we
 * get indirectly by encrypting a buffer containing all 0's.
 */
static int adiantum_setkey(struct crypto_skcipher *tfm,
			   const u8 key[CHACHA_KEY_SIZE], int nrounds)
{
	struct adiantum_tfm_ctx *tctx = crypto_skcipher_ctx(tfm);
	u8 poly_keys[2 * POLY1305_BLOCK_SIZE];
	static const u8 nonce[XCHACHA_NONCE_SIZE] = { 1 };
	struct chacha_state state;
	int err;

	tctx->nrounds = nrounds;

	/* Set the stream cipher key (K_S) */
	for (int i = 0; i < CHACHA_KEY_WORDS; i++)
		tctx->stream_key[i] = get_unaligned_le32(key + 4 * i);

	/* Derive the subkeys */
	memset(tctx->derived_keys, 0, sizeof(tctx->derived_keys));
	xchacha_init(&state, tctx->stream_key, nonce, nrounds);
	chacha_crypt(&state, tctx->derived_keys, tctx->derived_keys,
		     sizeof(tctx->derived_keys), nrounds);
	chacha_zeroize_state(&state);

	/* Set the block cipher key (K_E) */
	err = aes_preparekey(&tctx->aes, tctx->derived_keys, AES_KEYSIZE_256);
	if (WARN_ON_ONCE(err))
		goto out;

	/* Set the hash key (K_H) */
	memcpy(poly_keys, &tctx->derived_keys[AES_KEYSIZE_256],
	       2 * POLY1305_BLOCK_SIZE);
	memmove(tctx->nh_key,
		&tctx->derived_keys[AES_KEYSIZE_256 + 2 * POLY1305_BLOCK_SIZE],
		NH_KEY_BYTES);
	poly1305_core_setkey(&tctx->header_hash_key, &poly_keys[0]);
	poly1305_core_setkey(&tctx->msg_poly_key,
			     &poly_keys[POLY1305_BLOCK_SIZE]);
	le32_to_cpu_array(tctx->nh_key, NH_KEY_WORDS);
	memzero_explicit(poly_keys, sizeof(poly_keys));
out:
	if (err)
		memzero_explicit(tctx->derived_keys,
				 sizeof(tctx->derived_keys));
	return err;
}

static int adiantum_setkey_xchacha12(struct crypto_skcipher *tfm, const u8 *key,
				     unsigned int keylen)
{
	return adiantum_setkey(tfm, key, 12);
}

static int adiantum_setkey_xchacha20(struct crypto_skcipher *tfm, const u8 *key,
				     unsigned int keylen)
{
	return adiantum_setkey(tfm, key, 20);
}

/* Addition in Z/(2^{128}Z) */
static inline void le128_add(le128 *r, const le128 *v1, const le128 *v2)
{
	u64 x = le64_to_cpu(v1->b);
	u64 y = le64_to_cpu(v2->b);

	r->b = cpu_to_le64(x + y);
	r->a = cpu_to_le64(le64_to_cpu(v1->a) + le64_to_cpu(v2->a) +
			   (x + y < x));
}

/* Subtraction in Z/(2^{128}Z) */
static inline void le128_sub(le128 *r, const le128 *v1, const le128 *v2)
{
	u64 x = le64_to_cpu(v1->b);
	u64 y = le64_to_cpu(v2->b);

	r->b = cpu_to_le64(x - y);
	r->a = cpu_to_le64(le64_to_cpu(v1->a) - le64_to_cpu(v2->a) -
			   (x - y > x));
}

/*
 * Apply the Poly1305 ε-∆U hash function to (bulk length, tweak) and save the
 * result to @out.  This is the calculation
 *
 *	H_T ← Poly1305_{K_T}(bin_{128}(|L|) || T)
 *
 * from the procedure in section 6.4 of the Adiantum paper.  The resulting value
 * is reused in both the first and second hash steps.  Specifically, it's added
 * to the result of an independently keyed ε-∆U hash function (for equal length
 * inputs only) taken over the left-hand part (the "bulk") of the message, to
 * give the overall Adiantum hash of the (tweak, left-hand part) pair.
 */
static void adiantum_hash_header(struct skcipher_request *req, le128 *out)
{
	struct crypto_skcipher *tfm = crypto_skcipher_reqtfm(req);
	const struct adiantum_tfm_ctx *tctx = crypto_skcipher_ctx(tfm);
	const unsigned int bulk_len = req->cryptlen - AES_BLOCK_SIZE;
	struct {
		__le64 message_bits;
		__le64 padding;
	} header = {
		.message_bits = cpu_to_le64((u64)bulk_len * 8)
	};
	struct poly1305_state state;

	poly1305_core_init(&state);

	BUILD_BUG_ON(sizeof(header) % POLY1305_BLOCK_SIZE != 0);
	poly1305_core_blocks(&state, &tctx->header_hash_key,
			     &header, sizeof(header) / POLY1305_BLOCK_SIZE, 1);

	BUILD_BUG_ON(TWEAK_SIZE % POLY1305_BLOCK_SIZE != 0);
	poly1305_core_blocks(&state, &tctx->header_hash_key, req->iv,
			     TWEAK_SIZE / POLY1305_BLOCK_SIZE, 1);

	poly1305_core_emit(&state, NULL, out);
}

/* Pass the next NH hash value through Poly1305 */
static void process_nh_hash_value(struct nhpoly1305_ctx *ctx,
				  const struct adiantum_tfm_ctx *key)
{
	static_assert(NH_HASH_BYTES % POLY1305_BLOCK_SIZE == 0);

	poly1305_core_blocks(&ctx->poly_state, &key->msg_poly_key, ctx->nh_hash,
			     NH_HASH_BYTES / POLY1305_BLOCK_SIZE, 1);
}

/*
 * Feed the next portion of the message data, as a whole number of 16-byte
 * "NH message units", through NH and Poly1305.  Each NH hash is taken over
 * 1024 bytes, except possibly the final one which is taken over a multiple of
 * 16 bytes up to 1024.  Also, in the case where data is passed in misaligned
 * chunks, we combine partial hashes; the end result is the same either way.
 */
static void nhpoly1305_units(struct nhpoly1305_ctx *ctx,
			     const struct adiantum_tfm_ctx *key,
			     const u8 *data, size_t len)
{
	do {
		unsigned int bytes;

		if (ctx->nh_remaining == 0) {
			/* Starting a new NH message */
			bytes = min(len, NH_MESSAGE_BYTES);
			nh(key->nh_key, data, bytes, ctx->nh_hash);
			ctx->nh_remaining = NH_MESSAGE_BYTES - bytes;
		} else {
			/* Continuing a previous NH message */
			__le64 tmp_hash[NH_NUM_PASSES];
			unsigned int pos;

			pos = NH_MESSAGE_BYTES - ctx->nh_remaining;
			bytes = min(len, ctx->nh_remaining);
			nh(&key->nh_key[pos / 4], data, bytes, tmp_hash);
			for (int i = 0; i < NH_NUM_PASSES; i++)
				le64_add_cpu(&ctx->nh_hash[i],
					     le64_to_cpu(tmp_hash[i]));
			ctx->nh_remaining -= bytes;
		}
		if (ctx->nh_remaining == 0)
			process_nh_hash_value(ctx, key);
		data += bytes;
		len -= bytes;
	} while (len);
}

static void nhpoly1305_init(struct nhpoly1305_ctx *ctx)
{
	poly1305_core_init(&ctx->poly_state);
	ctx->buflen = 0;
	ctx->nh_remaining = 0;
}

static void nhpoly1305_update(struct nhpoly1305_ctx *ctx,
			      const struct adiantum_tfm_ctx *key,
			      const u8 *data, size_t len)
{
	unsigned int bytes;

	if (ctx->buflen) {
		bytes = min(len, (int)NH_MESSAGE_UNIT - ctx->buflen);
		memcpy(&ctx->buffer[ctx->buflen], data, bytes);
		ctx->buflen += bytes;
		if (ctx->buflen < NH_MESSAGE_UNIT)
			return;
		nhpoly1305_units(ctx, key, ctx->buffer, NH_MESSAGE_UNIT);
		ctx->buflen = 0;
		data += bytes;
		len -= bytes;
	}

	if (len >= NH_MESSAGE_UNIT) {
		bytes = round_down(len, NH_MESSAGE_UNIT);
		nhpoly1305_units(ctx, key, data, bytes);
		data += bytes;
		len -= bytes;
	}

	if (len) {
		memcpy(ctx->buffer, data, len);
		ctx->buflen = len;
	}
}

static void nhpoly1305_final(struct nhpoly1305_ctx *ctx,
			     const struct adiantum_tfm_ctx *key, le128 *out)
{
	if (ctx->buflen) {
		memset(&ctx->buffer[ctx->buflen], 0,
		       NH_MESSAGE_UNIT - ctx->buflen);
		nhpoly1305_units(ctx, key, ctx->buffer, NH_MESSAGE_UNIT);
	}

	if (ctx->nh_remaining)
		process_nh_hash_value(ctx, key);

	poly1305_core_emit(&ctx->poly_state, NULL, out);
}

/*
 * Hash the left-hand part (the "bulk") of the message as follows:
 *
 *	H_L ← Poly1305_{K_L}(NH_{K_N}(pad_{128}(L)))
 *
 * See section 6.4 of the Adiantum paper.  This is an ε-almost-∆-universal
 * (ε-∆U) hash function for equal-length inputs over Z/(2^{128}Z), where the "∆"
 * operation is addition.  It hashes 1024-byte chunks of the input with the NH
 * hash function, reducing the input length by 32x.  The resulting NH hashes are
 * evaluated as a polynomial in GF(2^{130}-5), like in the Poly1305 MAC.  Note
 * that the polynomial evaluation by itself would suffice to achieve the ε-∆U
 * property; NH is used for performance since it's much faster than Poly1305.
 */
static void adiantum_hash_message(struct skcipher_request *req,
				  struct scatterlist *sgl, le128 *out)
{
	struct crypto_skcipher *tfm = crypto_skcipher_reqtfm(req);
	const struct adiantum_tfm_ctx *tctx = crypto_skcipher_ctx(tfm);
	struct nhpoly1305_ctx *hash_ctx = skcipher_request_ctx(req);
	unsigned int len = req->cryptlen - AES_BLOCK_SIZE;
	struct scatter_walk walk;

	nhpoly1305_init(hash_ctx);
	scatterwalk_start(&walk, sgl);
	while (len) {
		unsigned int n = scatterwalk_next(&walk, len);

		nhpoly1305_update(hash_ctx, tctx, walk.addr, n);
		scatterwalk_done_src(&walk, n);
		len -= n;
	}
	nhpoly1305_final(hash_ctx, tctx, out);
}

static void adiantum_stream_xor(struct chacha_state *state, int nrounds,
				struct scatterlist *src,
				struct scatterlist *dst, unsigned int len)
{
	struct scatter_walk swalk, dwalk;

	scatterwalk_start(&swalk, src);
	scatterwalk_start(&dwalk, dst);
	while (len) {
		unsigned int n = min(scatterwalk_clamp(&swalk, len),
				     scatterwalk_clamp(&dwalk, len));

		/*
		 * The ChaCha counter advances in whole blocks, so every
		 * step except the last must be a whole number of blocks.
		 */
		if (n < len)
			n = round_down(n, CHACHA_BLOCK_SIZE);
		if (n) {
			const u8 *src_virt;
			u8 *dst_virt;

			scatterwalk_map(&dwalk);
			dst_virt = dwalk.addr;

			/* In-place: map the memory only once. */
			if (IS_ENABLED(CONFIG_HIGHMEM) &&
			    offset_in_page(swalk.offset) ==
				    offset_in_page(dwalk.offset) &&
			    sg_page(swalk.sg) + swalk.offset / PAGE_SIZE ==
				    sg_page(dwalk.sg) + dwalk.offset / PAGE_SIZE) {
				src_virt = dst_virt;
			} else {
				scatterwalk_map(&swalk);
				src_virt = swalk.addr;
			}

			chacha_crypt(state, dst_virt, src_virt, n, nrounds);

			if (src_virt != dst_virt)
				scatterwalk_unmap(&swalk);

			scatterwalk_advance(&swalk, n);
			scatterwalk_done_dst(&dwalk, n);
		} else {
			u8 buf[CHACHA_BLOCK_SIZE] __aligned(sizeof(long));

			n = min(len, CHACHA_BLOCK_SIZE);

			memcpy_from_scatterwalk(buf, &swalk, n);
			chacha_crypt(state, buf, buf, n, nrounds);
			memcpy_to_scatterwalk(&dwalk, buf, n);

			memzero_explicit(buf, sizeof(buf));
		}
		len -= n;
	}
}

static int adiantum_crypt(struct skcipher_request *req, bool enc)
{
	struct crypto_skcipher *tfm = crypto_skcipher_reqtfm(req);
	const struct adiantum_tfm_ctx *tctx = crypto_skcipher_ctx(tfm);
	struct nhpoly1305_ctx *hash_ctx = skcipher_request_ctx(req);
	const unsigned int bulk_len = req->cryptlen - AES_BLOCK_SIZE;
	struct scatterlist *src = req->src, *dst = req->dst;
	/*
	 * Buffer for right-hand part of data, i.e.
	 *
	 *    P_L => P_M => C_M => C_R when encrypting, or
	 *    C_R => C_M => P_M => P_L when decrypting.
	 *
	 * Also used to build the nonce for the stream cipher.
	 */
	union {
		u8 bytes[XCHACHA_NONCE_SIZE];
		__le32 words[XCHACHA_NONCE_SIZE / sizeof(__le32)];
		le128 bignum; /* interpret as element of Z/(2^{128}Z) */
	} rbuf;
	le128 header_hash, msg_hash;

	if (req->cryptlen < AES_BLOCK_SIZE)
		return -EINVAL;

	/*
	 * First hash step
	 *	enc: P_M = P_R + H_{K_H}(T, P_L)
	 *	dec: C_M = C_R + H_{K_H}(T, C_L)
	 */
	adiantum_hash_header(req, &header_hash);
	if (src->length >= req->cryptlen &&
	    src->offset + req->cryptlen <= PAGE_SIZE) {
		/* Fast path for single-page source */
		void *virt = kmap_local_page(sg_page(src)) + src->offset;

		nhpoly1305_init(hash_ctx);
		nhpoly1305_update(hash_ctx, tctx, virt, bulk_len);
		nhpoly1305_final(hash_ctx, tctx, &msg_hash);
		memcpy(&rbuf.bignum, virt + bulk_len, sizeof(le128));
		kunmap_local(virt);
	} else {
		/* Slow path that works for any source scatterlist */
		adiantum_hash_message(req, src, &msg_hash);
		memcpy_from_sglist(&rbuf.bignum, src, bulk_len, sizeof(le128));
	}
	le128_add(&rbuf.bignum, &rbuf.bignum, &header_hash);
	le128_add(&rbuf.bignum, &rbuf.bignum, &msg_hash);

	/* If encrypting, encrypt P_M with the block cipher to get C_M */
	if (enc)
		aes_encrypt(&tctx->aes, rbuf.bytes, rbuf.bytes);

	/* Initialize the rest of the XChaCha nonce (first part is C_M) */
	BUILD_BUG_ON(AES_BLOCK_SIZE != 16);
	rbuf.words[4] = cpu_to_le32(1);
	rbuf.words[5] = 0;

	if (bulk_len) {
		struct chacha_state state;
		unsigned int stream_len = bulk_len;

		/*
		 * XChaCha needs to be done on all the data except the last
		 * 16 bytes; for disk encryption that usually means 4080 or 496
		 * bytes.  But ChaCha implementations tend to be most efficient
		 * when passed a whole number of 64-byte ChaCha blocks, or
		 * sometimes even a multiple of 256 bytes.  And here it doesn't
		 * matter whether the last 16 bytes are written to, as the
		 * second hash step will overwrite them.  Thus, round the
		 * XChaCha length up to the next 64-byte boundary if possible.
		 */
		if (round_up(stream_len, CHACHA_BLOCK_SIZE) <= req->cryptlen)
			stream_len = round_up(stream_len, CHACHA_BLOCK_SIZE);

		xchacha_init(&state, tctx->stream_key, rbuf.bytes,
			     tctx->nrounds);
		adiantum_stream_xor(&state, tctx->nrounds, src, dst,
				    stream_len);
		chacha_zeroize_state(&state);
	}

	/* If decrypting, decrypt C_M with the block cipher to get P_M */
	if (!enc)
		aes_decrypt(&tctx->aes, rbuf.bytes, rbuf.bytes);

	/*
	 * Second hash step
	 *	enc: C_R = C_M - H_{K_H}(T, C_L)
	 *	dec: P_R = P_M - H_{K_H}(T, P_L)
	 */
	le128_sub(&rbuf.bignum, &rbuf.bignum, &header_hash);
	if (dst->length >= req->cryptlen &&
	    dst->offset + req->cryptlen <= PAGE_SIZE) {
		/* Fast path for single-page destination */
		struct page *page = sg_page(dst);
		void *virt = kmap_local_page(page) + dst->offset;

		nhpoly1305_init(hash_ctx);
		nhpoly1305_update(hash_ctx, tctx, virt, bulk_len);
		nhpoly1305_final(hash_ctx, tctx, &msg_hash);
		le128_sub(&rbuf.bignum, &rbuf.bignum, &msg_hash);
		memcpy(virt + bulk_len, &rbuf.bignum, sizeof(le128));
		flush_dcache_page(page);
		kunmap_local(virt);
	} else {
		/* Slow path that works for any destination scatterlist */
		adiantum_hash_message(req, dst, &msg_hash);
		le128_sub(&rbuf.bignum, &rbuf.bignum, &msg_hash);
		memcpy_to_sglist(dst, bulk_len, &rbuf.bignum, sizeof(le128));
	}
	return 0;
}

static int adiantum_encrypt(struct skcipher_request *req)
{
	return adiantum_crypt(req, true);
}

static int adiantum_decrypt(struct skcipher_request *req)
{
	return adiantum_crypt(req, false);
}

static struct skcipher_alg adiantum_algs[] = {
	{
		.base.cra_name = "adiantum(xchacha12,aes)",
		.base.cra_driver_name = "adiantum(xchacha12-lib,aes-lib)",
		.base.cra_priority = 300,
		.base.cra_blocksize = AES_BLOCK_SIZE,
		.base.cra_ctxsize = sizeof(struct adiantum_tfm_ctx),
		.base.cra_reqsize = sizeof(struct nhpoly1305_ctx),
		.base.cra_module = THIS_MODULE,
		.setkey = adiantum_setkey_xchacha12,
		.encrypt = adiantum_encrypt,
		.decrypt = adiantum_decrypt,
		.min_keysize = CHACHA_KEY_SIZE,
		.max_keysize = CHACHA_KEY_SIZE,
		.ivsize = TWEAK_SIZE,
	}, {
		.base.cra_name = "adiantum(xchacha20,aes)",
		.base.cra_driver_name = "adiantum(xchacha20-lib,aes-lib)",
		.base.cra_priority = 300,
		.base.cra_blocksize = AES_BLOCK_SIZE,
		.base.cra_ctxsize = sizeof(struct adiantum_tfm_ctx),
		.base.cra_reqsize = sizeof(struct nhpoly1305_ctx),
		.base.cra_module = THIS_MODULE,
		.setkey = adiantum_setkey_xchacha20,
		.encrypt = adiantum_encrypt,
		.decrypt = adiantum_decrypt,
		.min_keysize = CHACHA_KEY_SIZE,
		.max_keysize = CHACHA_KEY_SIZE,
		.ivsize = TWEAK_SIZE,
	}
};

static int __init adiantum_module_init(void)
{
	return crypto_register_skciphers(adiantum_algs,
					 ARRAY_SIZE(adiantum_algs));
}

static void __exit adiantum_module_exit(void)
{
	crypto_unregister_skciphers(adiantum_algs, ARRAY_SIZE(adiantum_algs));
}

module_init(adiantum_module_init);
module_exit(adiantum_module_exit);

MODULE_DESCRIPTION("Adiantum length-preserving encryption mode");
MODULE_LICENSE("GPL v2");
MODULE_AUTHOR("Eric Biggers <ebiggers@google.com>");
MODULE_ALIAS_CRYPTO("adiantum(xchacha12,aes)");
MODULE_ALIAS_CRYPTO("adiantum(xchacha12-lib,aes-lib)");
MODULE_ALIAS_CRYPTO("adiantum(xchacha20,aes)");
MODULE_ALIAS_CRYPTO("adiantum(xchacha20-lib,aes-lib)");
