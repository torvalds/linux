// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for HFS b-tree node operations
 */

#include <kunit/test.h>
#include <linux/gfp.h>
#include <linux/hfs_common.h>
#include <linux/highmem.h>
#include <linux/mm.h>
#include <linux/overflow.h>
#include <linux/string.h>
#include "btree.h"

#define TEST_GUARD_BYTE		0xa5

static void hfs_bnode_test_free_page(void *data)
{
	__free_page(data);
}

static struct hfs_btree *hfs_bnode_test_tree(struct kunit *test)
{
	struct hfs_btree *tree;

	tree = kunit_kzalloc(test, sizeof(*tree), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, tree);
	tree->node_size = HFS_BTREE_NODE_SIZE;
	tree->pages_per_bnode = 1;

	return tree;
}

static struct page *hfs_bnode_test_alloc_page(struct kunit *test)
{
	struct page *page;
	void *p;

	page = alloc_page(GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, page);
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test,
						  hfs_bnode_test_free_page,
						  page));

	p = kmap_local_page(page);
	memset(p, TEST_GUARD_BYTE, PAGE_SIZE);
	kunmap_local(p);

	return page;
}

static struct hfs_bnode *hfs_bnode_test_init_node(struct kunit *test,
						  struct hfs_btree *tree,
						  struct page *page,
						  unsigned int page_offset)
{
	struct hfs_bnode *node;

	KUNIT_ASSERT_LE(test, page_offset + HFS_BTREE_NODE_SIZE, PAGE_SIZE);

	node = kunit_kzalloc(test, struct_size(node, page, 1), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, node);
	node->tree = tree;
	node->page_offset = page_offset;
	node->page[0] = page;
	memzero_page(page, page_offset, HFS_BTREE_NODE_SIZE);

	return node;
}

/* Offset of the first byte that differs, or @len */
static u32 hfs_bnode_test_diff(const u8 *a, const u8 *b, u32 len)
{
	u32 i;

	for (i = 0; i < len; i++)
		if (a[i] != b[i])
			break;

	return i;
}

static void hfs_bnode_test_check_guard(struct kunit *test, struct page *page,
				       unsigned int start, unsigned int len)
{
	const u8 *p, *bad;

	if (!len)
		return;

	p = kmap_local_page(page);
	bad = memchr_inv(p + start, TEST_GUARD_BYTE, len);
	KUNIT_EXPECT_NULL_MSG(test, bad,
			      "guard byte modified at page offset %td",
			      bad ? bad - p : 0);
	kunmap_local(p);
}

static void hfs_bnode_test_check_node(struct kunit *test,
				      struct hfs_bnode *node,
				      const u8 *expected)
{
	u8 buf[HFS_BTREE_NODE_SIZE];
	u32 diff;

	memcpy_from_page(buf, node->page[0], node->page_offset,
			 HFS_BTREE_NODE_SIZE);
	diff = hfs_bnode_test_diff(buf, expected, HFS_BTREE_NODE_SIZE);
	KUNIT_EXPECT_EQ_MSG(test, diff, HFS_BTREE_NODE_SIZE,
			    "node contents differ at offset %u", diff);
}

/* Check node contents and that the rest of the shared page is untouched */
static void hfs_bnode_test_check(struct kunit *test, struct hfs_bnode *node,
				 const u8 *expected)
{
	unsigned int end = node->page_offset + HFS_BTREE_NODE_SIZE;

	hfs_bnode_test_check_node(test, node, expected);
	hfs_bnode_test_check_guard(test, node->page[0], 0, node->page_offset);
	hfs_bnode_test_check_guard(test, node->page[0], end, PAGE_SIZE - end);
}

static u8 *hfs_bnode_test_pattern(struct kunit *test, u32 size, u8 seed)
{
	u8 *buf;
	u32 i;

	buf = kunit_kmalloc(test, size, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	for (i = 0; i < size; i++)
		buf[i] = seed + i * 7 + (i >> 8);

	return buf;
}

static void hfs_bnode_write_test(struct kunit *test)
{
	struct hfs_btree *tree = hfs_bnode_test_tree(test);
	struct page *page = hfs_bnode_test_alloc_page(test);
	struct hfs_bnode *node;
	const struct { u32 off, len; } ranges[] = {
		{ 0, sizeof(struct hfs_bnode_desc) },
		{ 14, 100 },
		{ 250, 128 },
		{ HFS_BTREE_NODE_SIZE - 6, 6 },
	};
	u8 *expected, *data, *buf;
	u32 i;

	node = hfs_bnode_test_init_node(test, tree, page, HFS_BTREE_NODE_SIZE);

	expected = kunit_kzalloc(test, HFS_BTREE_NODE_SIZE, GFP_KERNEL);
	buf = kunit_kzalloc(test, HFS_BTREE_NODE_SIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, expected);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	data = hfs_bnode_test_pattern(test, HFS_BTREE_NODE_SIZE, 0x11);

	for (i = 0; i < ARRAY_SIZE(ranges); i++) {
		hfs_bnode_write(node, data, ranges[i].off, ranges[i].len);
		memcpy(expected + ranges[i].off, data, ranges[i].len);

		hfs_bnode_read(node, buf, ranges[i].off, ranges[i].len);
		KUNIT_EXPECT_MEMEQ_MSG(test, buf, data, ranges[i].len,
				       "read back at offset %u", ranges[i].off);
	}

	/* record offset at the end of the node and single-byte helper */
	hfs_bnode_write_u16(node, HFS_BTREE_NODE_SIZE - 2, 0x1234);
	expected[HFS_BTREE_NODE_SIZE - 2] = 0x12;
	expected[HFS_BTREE_NODE_SIZE - 1] = 0x34;
	KUNIT_EXPECT_EQ(test, 0x1234,
			hfs_bnode_read_u16(node, HFS_BTREE_NODE_SIZE - 2));

	hfs_bnode_write_u8(node, 8, 0xab);
	expected[8] = 0xab;
	KUNIT_EXPECT_EQ(test, 0xab, hfs_bnode_read_u8(node, 8));

	/* write past the end of the node must clamp and leave guard bytes */
	hfs_bnode_write(node, data, HFS_BTREE_NODE_SIZE - 4, 16);
	memcpy(expected + HFS_BTREE_NODE_SIZE - 4, data, 4);

	/* out-of-range offset and zero-length writes are no-ops */
	hfs_bnode_write(node, data, HFS_BTREE_NODE_SIZE, 4);
	hfs_bnode_write(node, data, 0, 0);

	hfs_bnode_test_check(test, node, expected);
}

static void hfs_bnode_clear_test(struct kunit *test)
{
	struct hfs_btree *tree = hfs_bnode_test_tree(test);
	struct page *page = hfs_bnode_test_alloc_page(test);
	struct hfs_bnode *node;
	u8 *expected;

	node = hfs_bnode_test_init_node(test, tree, page,
					HFS_BTREE_NODE_SIZE * 2);
	expected = hfs_bnode_test_pattern(test, HFS_BTREE_NODE_SIZE, 0x5a);
	hfs_bnode_write(node, expected, 0, HFS_BTREE_NODE_SIZE);
	hfs_bnode_test_check(test, node, expected);

	hfs_bnode_clear(node, 14, 20);
	memset(expected + 14, 0, 20);
	hfs_bnode_test_check(test, node, expected);

	/* clear past the end of the node clamps to node_size */
	hfs_bnode_clear(node, HFS_BTREE_NODE_SIZE - 8, 32);
	memset(expected + HFS_BTREE_NODE_SIZE - 8, 0, 8);
	hfs_bnode_test_check(test, node, expected);

	/* out-of-range offset and zero-length clears are no-ops */
	hfs_bnode_clear(node, HFS_BTREE_NODE_SIZE, 8);
	hfs_bnode_clear(node, 0, 0);
	hfs_bnode_test_check(test, node, expected);

	/* what hfs_bnode_put() does for a deleted node */
	hfs_bnode_clear(node, 0, HFS_BTREE_NODE_SIZE);
	memset(expected, 0, HFS_BTREE_NODE_SIZE);
	hfs_bnode_test_check(test, node, expected);
}

static void hfs_bnode_copy_test(struct kunit *test)
{
	struct hfs_btree *tree = hfs_bnode_test_tree(test);
	struct page *src_page = hfs_bnode_test_alloc_page(test);
	struct page *dst_page = hfs_bnode_test_alloc_page(test);
	struct page *shared_page = hfs_bnode_test_alloc_page(test);
	struct hfs_bnode *src, *dst, *shared_a, *shared_b;
	const struct { u32 dst, src, len; } copies[] = {
		{ 14, 20, 100 },
		{ HFS_BTREE_NODE_SIZE - 64, 10, 64 },
		{ 3, 5, HFS_BTREE_NODE_SIZE - 8 },
		/* clamped to destination end */
		{ HFS_BTREE_NODE_SIZE - 10, 0, 32 },
		/* clamped to source end */
		{ 0, HFS_BTREE_NODE_SIZE - 12, 32 },
		/* zero-length no-op */
		{ 0, 0, 0 },
	};
	u8 *data, *expected;
	u32 i, eff_len;

	src = hfs_bnode_test_init_node(test, tree, src_page,
				       HFS_BTREE_NODE_SIZE);
	dst = hfs_bnode_test_init_node(test, tree, dst_page,
				       HFS_BTREE_NODE_SIZE * 3);

	data = hfs_bnode_test_pattern(test, HFS_BTREE_NODE_SIZE, 0x21);
	hfs_bnode_write(src, data, 0, HFS_BTREE_NODE_SIZE);
	hfs_bnode_test_check(test, src, data);

	expected = kunit_kzalloc(test, HFS_BTREE_NODE_SIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, expected);
	for (i = 0; i < ARRAY_SIZE(copies); i++) {
		hfs_bnode_copy(dst, copies[i].dst, src, copies[i].src,
			       copies[i].len);
		eff_len = min(copies[i].len,
			      HFS_BTREE_NODE_SIZE - copies[i].src);
		eff_len = min(eff_len, HFS_BTREE_NODE_SIZE - copies[i].dst);
		if (eff_len)
			memcpy(expected + copies[i].dst,
			       data + copies[i].src, eff_len);
		hfs_bnode_test_check(test, dst, expected);
	}
	hfs_bnode_test_check(test, src, data);

	/* copy between two 512-byte nodes sharing the same page */
	shared_a = hfs_bnode_test_init_node(test, tree, shared_page,
					    HFS_BTREE_NODE_SIZE);
	shared_b = hfs_bnode_test_init_node(test, tree, shared_page,
					    HFS_BTREE_NODE_SIZE * 3);
	hfs_bnode_write(shared_a, data, 0, HFS_BTREE_NODE_SIZE);
	hfs_bnode_copy(shared_b, 0, shared_a, 0, HFS_BTREE_NODE_SIZE);

	hfs_bnode_test_check_node(test, shared_a, data);
	hfs_bnode_test_check_node(test, shared_b, data);
	hfs_bnode_test_check_guard(test, shared_page, 0, HFS_BTREE_NODE_SIZE);
	hfs_bnode_test_check_guard(test, shared_page, HFS_BTREE_NODE_SIZE * 2,
				   HFS_BTREE_NODE_SIZE);
	hfs_bnode_test_check_guard(test, shared_page, HFS_BTREE_NODE_SIZE * 4,
				   PAGE_SIZE - HFS_BTREE_NODE_SIZE * 4);
}

static void hfs_bnode_move_test(struct kunit *test)
{
	struct hfs_btree *tree = hfs_bnode_test_tree(test);
	struct page *page = hfs_bnode_test_alloc_page(test);
	struct hfs_bnode *node;
	const struct { u32 dst, src, len; } moves[] = {
		/* overlapping, towards the end (hfs_brec_insert()) */
		{ 102, 100, HFS_BTREE_NODE_SIZE - 200 },
		{ 260, 250, 120 },
		/* overlapping, towards the start (hfs_brec_remove()) */
		{ 100, 102, HFS_BTREE_NODE_SIZE - 200 },
		{ 250, 260, 120 },
		/* disjoint */
		{ 260, 14, 200 },
		{ 14, 260, 200 },
		/* small move */
		{ 16, 14, 2 },
		/* clamped to node end */
		{ HFS_BTREE_NODE_SIZE - 10, 0, 32 },
		/* zero-length no-op */
		{ 0, 10, 0 },
	};
	u8 *expected;
	u32 i, eff_len;

	node = hfs_bnode_test_init_node(test, tree, page, HFS_BTREE_NODE_SIZE);
	expected = hfs_bnode_test_pattern(test, HFS_BTREE_NODE_SIZE, 0x37);
	hfs_bnode_write(node, expected, 0, HFS_BTREE_NODE_SIZE);

	for (i = 0; i < ARRAY_SIZE(moves); i++) {
		hfs_bnode_move(node, moves[i].dst, moves[i].src, moves[i].len);
		eff_len = min(moves[i].len, HFS_BTREE_NODE_SIZE - moves[i].src);
		eff_len = min(eff_len, HFS_BTREE_NODE_SIZE - moves[i].dst);
		if (eff_len)
			memmove(expected + moves[i].dst,
				expected + moves[i].src, eff_len);
		hfs_bnode_test_check(test, node, expected);
	}
}

static struct kunit_case hfs_bnode_test_cases[] = {
	KUNIT_CASE(hfs_bnode_write_test),
	KUNIT_CASE(hfs_bnode_clear_test),
	KUNIT_CASE(hfs_bnode_copy_test),
	KUNIT_CASE(hfs_bnode_move_test),
	{}
};

static struct kunit_suite hfs_bnode_test_suite = {
	.name = "hfs_bnode",
	.test_cases = hfs_bnode_test_cases,
};

kunit_test_suite(hfs_bnode_test_suite);

MODULE_DESCRIPTION("KUnit tests for HFS b-tree node operations");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");
