// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for the generic radix tree (lib/generic-radix-tree.c).
 *
 * Exercises allocation, zero-initialization, sparse indexing across
 * multiple tree depths, power-of-two and non-power-of-two element sizes,
 * forward and reverse iteration, preallocation, boundary peek behavior,
 * and freeing/reinitialization.
 */
#include <kunit/resource.h>
#include <kunit/test.h>

#include <linux/generic-radix-tree.h>
#include <linux/gfp.h>
#include <linux/limits.h>
#include <linux/module.h>

struct odd_entry {
	u32 a;
	u32 b;
	u32 c;
};

struct u64_radix_ctx {
	GENRADIX(u64) radix;
};

struct odd_radix_ctx {
	GENRADIX(struct odd_entry) radix;
};

static void genradix_test_free_action(void *data)
{
	__genradix_free(data);
}

static struct u64_radix_ctx *alloc_u64_radix(struct kunit *test)
{
	struct u64_radix_ctx *ctx;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	genradix_init(&ctx->radix);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, genradix_test_free_action,
						  &ctx->radix.tree),
			0);
	return ctx;
}

static void genradix_test_empty(struct kunit *test)
{
	struct u64_radix_ctx *ctx = alloc_u64_radix(test);
	struct genradix_iter iter;
	u64 *p;
	unsigned int count = 0;

	KUNIT_EXPECT_NULL(test, genradix_ptr(&ctx->radix, 0));
	KUNIT_EXPECT_NULL(test, genradix_ptr(&ctx->radix, 1024));
	KUNIT_EXPECT_NULL(test, genradix_ptr_inlined(&ctx->radix, 0));

	genradix_for_each(&ctx->radix, iter, p)
		count++;
	KUNIT_EXPECT_EQ(test, count, 0U);

	genradix_for_each_reverse(&ctx->radix, iter, p)
		count++;
	KUNIT_EXPECT_EQ(test, count, 0U);
}

static void genradix_test_basic_alloc_and_lookup(struct kunit *test)
{
	struct u64_radix_ctx *ctx = alloc_u64_radix(test);
	u64 *p1, *p2;

	p1 = genradix_ptr_alloc(&ctx->radix, 0, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, p1);
	KUNIT_EXPECT_EQ(test, *p1, 0ULL);

	*p1 = 0xdeadbeefcafebabeULL;

	/* Re-allocating the same index returns the same slot without zeroing. */
	p2 = genradix_ptr_alloc(&ctx->radix, 0, GFP_KERNEL);
	KUNIT_EXPECT_PTR_EQ(test, p2, p1);
	KUNIT_EXPECT_EQ(test, *p2, 0xdeadbeefcafebabeULL);

	KUNIT_EXPECT_PTR_EQ(test, genradix_ptr(&ctx->radix, 0), p1);
	KUNIT_EXPECT_PTR_EQ(test, genradix_ptr_inlined(&ctx->radix, 0), p1);
}

static void genradix_test_sparse_growth(struct kunit *test)
{
	static const size_t indices[] = { 0, 1, 63, 64, 512, 4096, 100000, 1000000 };
	struct u64_radix_ctx *ctx = alloc_u64_radix(test);
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(indices); i++) {
		u64 *p = genradix_ptr_alloc(&ctx->radix, indices[i], GFP_KERNEL);

		KUNIT_ASSERT_NOT_NULL(test, p);
		KUNIT_EXPECT_EQ(test, *p, 0ULL);
		*p = (u64)indices[i] + 1;
	}

	for (i = 0; i < ARRAY_SIZE(indices); i++) {
		u64 *p = genradix_ptr(&ctx->radix, indices[i]);

		KUNIT_ASSERT_NOT_NULL(test, p);
		KUNIT_EXPECT_EQ(test, *p, (u64)indices[i] + 1);
	}

	/* Unallocated intermediate and out-of-range indices return NULL. */
	KUNIT_EXPECT_NULL(test, genradix_ptr(&ctx->radix, 50000));
	KUNIT_EXPECT_NULL(test, genradix_ptr(&ctx->radix, 2000000));
}

static void genradix_test_non_pow2_struct(struct kunit *test)
{
	/*
	 * 12 bytes does not evenly divide GENRADIX_NODE_SIZE (512), leaving
	 * a node remainder and exercising the non-power-of-two offset and
	 * iterator advance/rewind paths.
	 */
	static const size_t indices[] = { 0, 1, 41, 42, 43, 84, 200, 5000 };
	struct odd_radix_ctx *ctx;
	struct genradix_iter iter;
	struct odd_entry *p;
	unsigned int i, found;

	static_assert(sizeof(struct odd_entry) == 12);
	static_assert(GENRADIX_NODE_SIZE % sizeof(struct odd_entry) != 0);

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	genradix_init(&ctx->radix);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, genradix_test_free_action,
						  &ctx->radix.tree),
			0);

	for (i = 0; i < ARRAY_SIZE(indices); i++) {
		p = genradix_ptr_alloc(&ctx->radix, indices[i], GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, p);
		KUNIT_EXPECT_EQ(test, p->a, 0U);
		KUNIT_EXPECT_EQ(test, p->b, 0U);
		KUNIT_EXPECT_EQ(test, p->c, 0U);

		p->a = indices[i] + 1;
		p->b = (indices[i] + 1) * 3;
		p->c = (indices[i] + 1) * 7;
	}

	/* Forward iteration visits all populated entries in ascending order. */
	found = 0;
	genradix_for_each(&ctx->radix, iter, p) {
		if (!p->a)
			continue;
		KUNIT_ASSERT_LT(test, found, (unsigned int)ARRAY_SIZE(indices));
		KUNIT_EXPECT_EQ(test, iter.pos, indices[found]);
		KUNIT_EXPECT_EQ(test, p->a, (u32)(indices[found] + 1));
		KUNIT_EXPECT_EQ(test, p->b, (u32)((indices[found] + 1) * 3));
		KUNIT_EXPECT_EQ(test, p->c, (u32)((indices[found] + 1) * 7));
		found++;
	}
	KUNIT_EXPECT_EQ(test, found, (unsigned int)ARRAY_SIZE(indices));

	/* Reverse iteration visits all populated entries in descending order. */
	found = ARRAY_SIZE(indices);
	genradix_for_each_reverse(&ctx->radix, iter, p) {
		if (!p->a)
			continue;
		KUNIT_ASSERT_GT(test, found, 0U);
		found--;
		KUNIT_EXPECT_EQ(test, iter.pos, indices[found]);
		KUNIT_EXPECT_EQ(test, p->a, (u32)(indices[found] + 1));
	}
	KUNIT_EXPECT_EQ(test, found, 0U);
}

static void genradix_test_iter_from_and_reverse(struct kunit *test)
{
	static const size_t indices[] = { 3, 70, 1024, 65536 };
	struct u64_radix_ctx *ctx = alloc_u64_radix(test);
	struct genradix_iter iter;
	u64 *p;
	unsigned int i, found;

	for (i = 0; i < ARRAY_SIZE(indices); i++) {
		p = genradix_ptr_alloc(&ctx->radix, indices[i], GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, p);
		*p = indices[i] + 10;
	}

	/* genradix_for_each_from() skips entries strictly below @start. */
	found = 1;
	genradix_for_each_from(&ctx->radix, iter, p, 70) {
		if (!*p)
			continue;
		KUNIT_ASSERT_LT(test, found, (unsigned int)ARRAY_SIZE(indices));
		KUNIT_EXPECT_EQ(test, iter.pos, indices[found]);
		KUNIT_EXPECT_EQ(test, *p, (u64)(indices[found] + 10));
		found++;
	}
	KUNIT_EXPECT_EQ(test, found, (unsigned int)ARRAY_SIZE(indices));

	/* Reverse iteration covers all entries in strictly descending order. */
	found = ARRAY_SIZE(indices);
	genradix_for_each_reverse(&ctx->radix, iter, p) {
		if (!*p)
			continue;
		KUNIT_ASSERT_GT(test, found, 0U);
		found--;
		KUNIT_EXPECT_EQ(test, iter.pos, indices[found]);
		KUNIT_EXPECT_EQ(test, *p, (u64)(indices[found] + 10));
	}
	KUNIT_EXPECT_EQ(test, found, 0U);
}

static void genradix_test_prealloc(struct kunit *test)
{
	const size_t nr = 300;
	struct u64_radix_ctx *ctx = alloc_u64_radix(test);
	size_t i;

	KUNIT_ASSERT_EQ(test, genradix_prealloc(&ctx->radix, nr, GFP_KERNEL), 0);

	for (i = 0; i < nr; i++) {
		u64 *p = genradix_ptr(&ctx->radix, i);

		KUNIT_ASSERT_NOT_NULL(test, p);
		KUNIT_EXPECT_EQ(test, *p, 0ULL);
		*p = i + 1;
	}

	for (i = 0; i < nr; i++) {
		u64 *p = genradix_ptr(&ctx->radix, i);

		KUNIT_ASSERT_NOT_NULL(test, p);
		KUNIT_EXPECT_EQ(test, *p, (u64)(i + 1));
	}
}

static void genradix_test_ptr_alloc_preallocated(struct kunit *test)
{
	struct u64_radix_ctx *ctx = alloc_u64_radix(test);
	struct genradix_node *prealloc;
	u64 *p;

	prealloc = genradix_alloc_node(GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, prealloc);

	p = genradix_ptr_alloc_preallocated(&ctx->radix, 5, &prealloc, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, p);
	KUNIT_EXPECT_NULL(test, prealloc);
	KUNIT_EXPECT_EQ(test, *p, 0ULL);

	*p = 0x12345678ULL;
	KUNIT_EXPECT_PTR_EQ(test, genradix_ptr(&ctx->radix, 5), p);
	KUNIT_EXPECT_EQ(test, *genradix_ptr(&ctx->radix, 5), 0x12345678ULL);
}

static void genradix_test_free_and_reuse(struct kunit *test)
{
	struct u64_radix_ctx *ctx = alloc_u64_radix(test);
	u64 *p;

	p = genradix_ptr_alloc(&ctx->radix, 128, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, p);
	*p = 0xabcdULL;

	genradix_free(&ctx->radix);
	KUNIT_EXPECT_NULL(test, genradix_ptr(&ctx->radix, 128));

	p = genradix_ptr_alloc(&ctx->radix, 128, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, p);
	KUNIT_EXPECT_EQ(test, *p, 0ULL);
}

static void genradix_test_iter_boundary(struct kunit *test)
{
	struct u64_radix_ctx *ctx = alloc_u64_radix(test);
	struct genradix_iter iter;
	u64 *p;

	p = genradix_ptr_alloc(&ctx->radix, 0, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, p);
	*p = 42;

	/* Peeking at SIZE_MAX offset must cleanly return NULL. */
	iter.offset = SIZE_MAX;
	iter.pos = SIZE_MAX;
	KUNIT_EXPECT_NULL(test, genradix_iter_peek(&iter, &ctx->radix));
	KUNIT_EXPECT_NULL(test, genradix_iter_peek_prev(&iter, &ctx->radix));

	/* Peeking past the allocated tree depth must cleanly return NULL. */
	iter = genradix_iter_init(&ctx->radix, 1000000);
	KUNIT_EXPECT_NULL(test, genradix_iter_peek(&iter, &ctx->radix));
}

static struct kunit_case genradix_test_cases[] = {
	KUNIT_CASE(genradix_test_empty),
	KUNIT_CASE(genradix_test_basic_alloc_and_lookup),
	KUNIT_CASE(genradix_test_sparse_growth),
	KUNIT_CASE(genradix_test_non_pow2_struct),
	KUNIT_CASE(genradix_test_iter_from_and_reverse),
	KUNIT_CASE(genradix_test_prealloc),
	KUNIT_CASE(genradix_test_ptr_alloc_preallocated),
	KUNIT_CASE(genradix_test_free_and_reuse),
	KUNIT_CASE(genradix_test_iter_boundary),
	{},
};

static struct kunit_suite genradix_test_suite = {
	.name = "genradix",
	.test_cases = genradix_test_cases,
};

kunit_test_suite(genradix_test_suite);

MODULE_DESCRIPTION("KUnit tests for generic radix trees");
MODULE_LICENSE("GPL");
