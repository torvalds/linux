// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for ecc_make_pub_key() on NIST P-521.
 *
 * The expected points were computed with a Python reference and checked
 * against OpenSSL.
 */
#include <kunit/test.h>
#include <linux/module.h>
#include <crypto/ecdh.h>
#include <crypto/internal/ecc.h>

#define P521_DIGITS	ECC_CURVE_NIST_P521_DIGITS

struct ecc_p521_vec {
	const char *desc;
	u64 k[P521_DIGITS];
	u64 x[P521_DIGITS];
	u64 y[P521_DIGITS];
};

static const struct ecc_p521_vec ecc_p521_vecs[] = {
	{
		.desc = "k = 2",
		.k = { 2 },
		.x = { 0xf43e3933ba6d783dull, 0xcf2fa364d60fd967ull,
			0xaa104a3a35c5af41ull, 0xb3b204da6ef55507ull,
			0x2c6e5505d769be97ull, 0x7403279b1ccc0635ull,
			0x2fcb288148c28274ull, 0x3c219024277e7e68ull, 0x43ull },
		.y = { 0x1be356d661f41b02ull, 0xeafcbe95edc0f4f7ull,
			0x93937fa99a3248f4ull, 0xb3e377de9f251f6bull,
			0xab21a29906c42dbbull, 0xc6b5107c4da97740ull,
			0xa7f3eceeeed3f0b5ull, 0xbb8cc7f86db26700ull, 0xf4ull },
	},
	{
		.desc = "k = 2^259",
		.k = { [4] = 0x8ull },
		.x = { 0xdfbfa8c0b9f59031ull, 0x683df70ba5e17023ull,
			0x07958fdc42ce28b7ull, 0xb8965b5bc6d4dc78ull,
			0x78441b9a6e4b4290ull, 0x3909e659ea4b4aa1ull,
			0x9c8f59c629b6cd62ull, 0xf400a01919a026ccull, 0xcfull },
		.y = { 0x09844edef77fa34full, 0x9da8cdc495b4acfaull,
			0x5bb762074d52835bull, 0xc39505e29c0584e1ull,
			0x4c9a0f296c4f318eull, 0xdd1a8f417d87f206ull,
			0x423805cd95ec312cull, 0x21639f519304343eull, 0x92ull },
	},
	{
		.desc = "k = n - 3",
		.k = { 0xbb6fb71e91386406ull, 0x3bb5c9b8899c47aeull,
			0x7fcc0148f709a5d0ull, 0x51868783bf2f966bull,
			0xfffffffffffffffaull, 0xffffffffffffffffull,
			0xffffffffffffffffull, 0xffffffffffffffffull,
			0x1ffull },
		.x = { 0xa5919d2ede37ad7dull, 0xaeb490862c32ea05ull,
			0x1da6bd16b59fe21bull, 0xad3f164a3a483205ull,
			0xe5ad7a112d7a8dd1ull, 0xb52a6e5b123d9ab9ull,
			0xd91d6a64b5959479ull, 0x3d352443de29195dull,
			0x1a7ull },
		.y = { 0xa0a7735e11793f1aull, 0x0efa36436c5a6fbdull,
			0xd2a5312e213c38f3ull, 0xd1d22b30723a8a4full,
			0x2d0754e05caa3113ull, 0x0eaa8057d562fce8ull,
			0x686079393547eb0dull, 0x64fc4682059d2226ull, 0xc1ull },
	},
};

KUNIT_ARRAY_PARAM_DESC(ecc_p521, ecc_p521_vecs, desc);

static void ecc_p521_make_pub_key(struct kunit *test)
{
	const struct ecc_p521_vec *v = test->param_value;
	u64 pub[2 * P521_DIGITS], x[P521_DIGITS], y[P521_DIGITS];

	KUNIT_ASSERT_EQ(test, ecc_make_pub_key(ECC_CURVE_NIST_P521, P521_DIGITS,
					       v->k, pub), 0);
	ecc_swap_digits(pub, x, P521_DIGITS);
	ecc_swap_digits(&pub[P521_DIGITS], y, P521_DIGITS);
	KUNIT_EXPECT_MEMEQ(test, x, v->x, sizeof(x));
	KUNIT_EXPECT_MEMEQ(test, y, v->y, sizeof(y));
}

static struct kunit_case ecc_test_cases[] = {
	KUNIT_CASE_PARAM(ecc_p521_make_pub_key, ecc_p521_gen_params),
	{}
};

static struct kunit_suite ecc_test_suite = {
	.name = "ecc",
	.test_cases = ecc_test_cases,
};

kunit_test_suite(ecc_test_suite);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("KUnit tests for ECC public key generation");
