// SPDX-License-Identifier: MIT
/*
 * Copyright © 2023 Intel Corporation
 */

#include "xe_pat.h"

#include <uapi/drm/xe_drm.h>

#include <generated/xe_wa_oob.h>

#include "regs/xe_gt_regs.h"
#include "regs/xe_reg_defs.h"
#include "xe_assert.h"
#include "xe_device.h"
#include "xe_force_wake.h"
#include "xe_gt.h"
#include "xe_gt_mcr.h"
#include "xe_log.h"
#include "xe_mmio.h"
#include "xe_sriov.h"
#include "xe_wa.h"

#define _PAT_ATS				0x47fc
#define _PAT_INDEX(index)			_PICK_EVEN_2RANGES(index, 8, \
								   0x4800, 0x4804, \
								   0x4848, 0x484c)
#define _PAT_PTA				0x4820
#define _PAT_TR_PTA				0x48cc

#define XE2_NO_PROMOTE				REG_BIT(10)
#define XE2_COMP_EN				REG_BIT(9)
#define XE2_L3_CLOS				REG_GENMASK(7, 6)
#define XE2_L3_POLICY				REG_GENMASK(5, 4)
#define XE2_L4_POLICY				REG_GENMASK(3, 2)
#define XE2_COH_MODE				REG_GENMASK(1, 0)

#define XELPG_L4_POLICY_MASK			REG_GENMASK(3, 2)
#define XELPG_PAT_3_UC				REG_FIELD_PREP(XELPG_L4_POLICY_MASK, 3)
#define XELPG_PAT_1_WT				REG_FIELD_PREP(XELPG_L4_POLICY_MASK, 1)
#define XELPG_PAT_0_WB				REG_FIELD_PREP(XELPG_L4_POLICY_MASK, 0)
#define XELPG_INDEX_COH_MODE_MASK		REG_GENMASK(1, 0)
#define XELPG_3_COH_2W				REG_FIELD_PREP(XELPG_INDEX_COH_MODE_MASK, 3)
#define XELPG_2_COH_1W				REG_FIELD_PREP(XELPG_INDEX_COH_MODE_MASK, 2)
#define XELPG_0_COH_NON				REG_FIELD_PREP(XELPG_INDEX_COH_MODE_MASK, 0)

#define XEHPC_CLOS_LEVEL_MASK			REG_GENMASK(3, 2)
#define XEHPC_PAT_CLOS(x)			REG_FIELD_PREP(XEHPC_CLOS_LEVEL_MASK, x)

#define XELP_MEM_TYPE_MASK			REG_GENMASK(1, 0)
#define XELP_PAT_WB				REG_FIELD_PREP(XELP_MEM_TYPE_MASK, 3)
#define XELP_PAT_WT				REG_FIELD_PREP(XELP_MEM_TYPE_MASK, 2)
#define XELP_PAT_WC				REG_FIELD_PREP(XELP_MEM_TYPE_MASK, 1)
#define XELP_PAT_UC				REG_FIELD_PREP(XELP_MEM_TYPE_MASK, 0)

#define PAT_LABEL_LEN 20

static const char *XELP_MEM_TYPE_STR_MAP[] = { "UC", "WC", "WT", "WB" };

static void xe_pat_index_label(char *label, size_t len, int index)
{
	snprintf(label, len, "PAT[%2d] ", index);
}

static void xelp_pat_entry_dump(struct drm_printer *p, int index, u32 pat)
{
	u8 mem_type = REG_FIELD_GET(XELP_MEM_TYPE_MASK, pat);

	drm_printf(p, "PAT[%2d] = %s (%#8x)\n", index,
		   XELP_MEM_TYPE_STR_MAP[mem_type], pat);
}

static void xehpc_pat_entry_dump(struct drm_printer *p, int index, u32 pat)
{
	drm_printf(p, "PAT[%2d] = [ %u, %u ] (%#8x)\n", index,
		   REG_FIELD_GET(XELP_MEM_TYPE_MASK, pat),
		   REG_FIELD_GET(XEHPC_CLOS_LEVEL_MASK, pat), pat);
}

static void xelpg_pat_entry_dump(struct drm_printer *p, int index, u32 pat)
{
	drm_printf(p, "PAT[%2d] = [ %u, %u ] (%#8x)\n", index,
		   REG_FIELD_GET(XELPG_L4_POLICY_MASK, pat),
		   REG_FIELD_GET(XELPG_INDEX_COH_MODE_MASK, pat), pat);
}

struct xe_pat_ops {
	void (*program_graphics)(struct xe_gt *gt, const struct xe_pat_table_entry table[],
				 int n_entries);
	void (*program_media)(struct xe_gt *gt, const struct xe_pat_table_entry table[],
			      int n_entries);
	int (*dump)(struct xe_gt *gt, struct drm_printer *p);
	void (*entry_dump)(struct drm_printer *p, const char *label, u32 pat, bool rsvd);
};

static const struct xe_pat_table_entry xelp_pat_table[] = {
	[0] = { XELP_PAT_WB, XE_COH_1WAY, 1 },
	[1] = { XELP_PAT_WC, XE_COH_NONE, 1 },
	[2] = { XELP_PAT_WT, XE_COH_NONE, 1 },
	[3] = { XELP_PAT_UC, XE_COH_NONE, 1 },
};

static const struct xe_pat_table_entry xehpc_pat_table[] = {
	[0] = { XELP_PAT_UC, XE_COH_NONE, 1 },
	[1] = { XELP_PAT_WC, XE_COH_NONE, 1 },
	[2] = { XELP_PAT_WT, XE_COH_NONE, 1 },
	[3] = { XELP_PAT_WB, XE_COH_1WAY, 1 },
	[4] = { XEHPC_PAT_CLOS(1) | XELP_PAT_WT, XE_COH_NONE, 1 },
	[5] = { XEHPC_PAT_CLOS(1) | XELP_PAT_WB, XE_COH_1WAY, 1 },
	[6] = { XEHPC_PAT_CLOS(2) | XELP_PAT_WT, XE_COH_NONE, 1 },
	[7] = { XEHPC_PAT_CLOS(2) | XELP_PAT_WB, XE_COH_1WAY, 1 },
};

static const struct xe_pat_table_entry xelpg_pat_table[] = {
	[0] = { XELPG_PAT_0_WB, XE_COH_NONE, 1 },
	[1] = { XELPG_PAT_1_WT, XE_COH_NONE, 1 },
	[2] = { XELPG_PAT_3_UC, XE_COH_NONE, 1 },
	[3] = { XELPG_PAT_0_WB | XELPG_2_COH_1W, XE_COH_1WAY, 1 },
	[4] = { XELPG_PAT_0_WB | XELPG_3_COH_2W, XE_COH_2WAY, 1 },
};

/*
 * The Xe2 table is getting large/complicated so it's easier to review if
 * provided in a form that exactly matches the bspec's formatting.  The meaning
 * of the fields here are:
 *   - no_promote:  0=promotable, 1=no promote
 *   - comp_en:     0=disable, 1=enable
 *   - l3clos:      L3 class of service (0-3)
 *   - l3_policy:   0=WB, 1=XD ("WB - Transient Display"),
 *                  2=XA ("WB - Transient App" for Xe3p), 3=UC
 *   - l4_policy:   0=WB, 1=WT, 3=UC
 *   - coh_mode:    0=no snoop, 2=1-way coherent, 3=2-way coherent
 *
 * Reserved entries should be programmed with the maximum caching, minimum
 * coherency (which matches an all-0's encoding), so we can just omit them
 * in the table.
 *
 * Note: There is an implicit assumption in the driver that compression and
 * coh_1way+ are mutually exclusive for platforms prior to Xe3. Starting
 * with Xe3, compression can be combined with coherency. If using compression
 * with coherency, userptr and imported dma-buf from external device will
 * have uncleared ccs state. See also xe_bo_needs_ccs_pages().
 */
#define XE2_PAT(no_promote, comp_en, l3clos, l3_policy, l4_policy, __coh_mode) \
	{ \
		.value = (no_promote ? XE2_NO_PROMOTE : 0) | \
			(comp_en ? XE2_COMP_EN : 0) | \
			REG_FIELD_PREP(XE2_L3_CLOS, l3clos) | \
			REG_FIELD_PREP(XE2_L3_POLICY, l3_policy) | \
			REG_FIELD_PREP(XE2_L4_POLICY, l4_policy) | \
			REG_FIELD_PREP(XE2_COH_MODE, __coh_mode), \
		.coh_mode = __coh_mode ? __coh_mode : XE_COH_NONE, \
		.valid = 1 \
	}

static const struct xe_pat_table_entry xe2_pat_table[] = {
	[ 0] = XE2_PAT( 0, 0, 0, 0, 3, 0 ),
	[ 1] = XE2_PAT( 0, 0, 0, 0, 3, 2 ),
	[ 2] = XE2_PAT( 0, 0, 0, 0, 3, 3 ),
	[ 3] = XE2_PAT( 0, 0, 0, 3, 3, 0 ),
	[ 4] = XE2_PAT( 0, 0, 0, 3, 0, 2 ),
	[ 5] = XE2_PAT( 0, 0, 0, 3, 3, 2 ),
	[ 6] = XE2_PAT( 1, 0, 0, 1, 3, 0 ),
	[ 7] = XE2_PAT( 0, 0, 0, 3, 0, 3 ),
	[ 8] = XE2_PAT( 0, 0, 0, 3, 0, 0 ),
	[ 9] = XE2_PAT( 0, 1, 0, 0, 3, 0 ),
	[10] = XE2_PAT( 0, 1, 0, 3, 0, 0 ),
	[11] = XE2_PAT( 1, 1, 0, 1, 3, 0 ),
	[12] = XE2_PAT( 0, 1, 0, 3, 3, 0 ),
	[13] = XE2_PAT( 0, 0, 0, 0, 0, 0 ),
	[14] = XE2_PAT( 0, 1, 0, 0, 0, 0 ),
	[15] = XE2_PAT( 1, 1, 0, 1, 1, 0 ),
	/* 16..19 are reserved; leave set to all 0's */
	[20] = XE2_PAT( 0, 0, 1, 0, 3, 0 ),
	[21] = XE2_PAT( 0, 1, 1, 0, 3, 0 ),
	[22] = XE2_PAT( 0, 0, 1, 0, 3, 2 ),
	[23] = XE2_PAT( 0, 0, 1, 0, 3, 3 ),
	[24] = XE2_PAT( 0, 0, 2, 0, 3, 0 ),
	[25] = XE2_PAT( 0, 1, 2, 0, 3, 0 ),
	[26] = XE2_PAT( 0, 0, 2, 0, 3, 2 ),
	[27] = XE2_PAT( 0, 0, 2, 0, 3, 3 ),
	[28] = XE2_PAT( 0, 0, 3, 0, 3, 0 ),
	[29] = XE2_PAT( 0, 1, 3, 0, 3, 0 ),
	[30] = XE2_PAT( 0, 0, 3, 0, 3, 2 ),
	[31] = XE2_PAT( 0, 0, 3, 0, 3, 3 ),
};

static const struct xe_pat_table_entry xe3_lpg_pat_table[] = {
	[ 0] = XE2_PAT( 0, 0, 0, 0, 3, 0 ),
	[ 1] = XE2_PAT( 0, 0, 0, 0, 3, 2 ),
	[ 2] = XE2_PAT( 0, 0, 0, 0, 3, 3 ),
	[ 3] = XE2_PAT( 0, 0, 0, 3, 3, 0 ),
	[ 4] = XE2_PAT( 0, 0, 0, 3, 0, 2 ),
	[ 5] = XE2_PAT( 0, 0, 0, 3, 3, 2 ),
	[ 6] = XE2_PAT( 1, 0, 0, 1, 3, 0 ),
	[ 7] = XE2_PAT( 0, 0, 0, 3, 0, 3 ),
	[ 8] = XE2_PAT( 0, 0, 0, 3, 0, 0 ),
	[ 9] = XE2_PAT( 0, 1, 0, 0, 3, 0 ),
	[10] = XE2_PAT( 0, 1, 0, 3, 0, 0 ),
	[11] = XE2_PAT( 1, 1, 0, 1, 3, 0 ),
	[12] = XE2_PAT( 0, 1, 0, 3, 3, 0 ),
	[13] = XE2_PAT( 0, 0, 0, 0, 0, 0 ),
	[14] = XE2_PAT( 0, 1, 0, 0, 0, 0 ),
	[15] = XE2_PAT( 1, 1, 0, 1, 1, 0 ),
	[16] = XE2_PAT( 0, 1, 0, 0, 3, 2 ),
	/* 17..19 are reserved; leave set to all 0's */
	[20] = XE2_PAT( 0, 0, 1, 0, 3, 0 ),
	[21] = XE2_PAT( 0, 1, 1, 0, 3, 0 ),
	[22] = XE2_PAT( 0, 0, 1, 0, 3, 2 ),
	[23] = XE2_PAT( 0, 0, 1, 0, 3, 3 ),
	[24] = XE2_PAT( 0, 0, 2, 0, 3, 0 ),
	[25] = XE2_PAT( 0, 1, 2, 0, 3, 0 ),
	[26] = XE2_PAT( 0, 0, 2, 0, 3, 2 ),
	[27] = XE2_PAT( 0, 0, 2, 0, 3, 3 ),
	[28] = XE2_PAT( 0, 0, 3, 0, 3, 0 ),
	[29] = XE2_PAT( 0, 1, 3, 0, 3, 0 ),
	[30] = XE2_PAT( 0, 0, 3, 0, 3, 2 ),
	[31] = XE2_PAT( 0, 0, 3, 0, 3, 3 ),
};
/* Special PAT values programmed outside the main table */
static const struct xe_pat_table_entry xe2_pat_ats = XE2_PAT( 0, 0, 0, 0, 3, 3 );
static const struct xe_pat_table_entry xe2_pat_pta = XE2_PAT( 0, 0, 0, 0, 3, 0 );

/*
 * Xe3p_XPC PAT table uses the same layout as Xe2/Xe3, except that there's no
 * option for compression.  Also note that the "L3" and "L4" register fields
 * actually control L2 and L3 cache respectively on this platform.
 */
#define XE3P_XPC_PAT(no_promote, l3clos, l3_policy, l4_policy, __coh_mode) \
	XE2_PAT(no_promote, 0, l3clos, l3_policy, l4_policy, __coh_mode)

static const struct xe_pat_table_entry xe3p_xpc_pat_ats = XE3P_XPC_PAT( 0, 0, 0, 0, 3 );
static const struct xe_pat_table_entry xe3p_xpc_pat_pta = XE3P_XPC_PAT( 0, 0, 0, 0, 0 );

static const struct xe_pat_table_entry xe3p_xpc_pat_table[] = {
	[ 0] = XE3P_XPC_PAT( 0, 0, 0, 0, 0 ),
	[ 1] = XE3P_XPC_PAT( 0, 0, 0, 0, 2 ),
	[ 2] = XE3P_XPC_PAT( 0, 0, 0, 0, 3 ),
	[ 3] = XE3P_XPC_PAT( 0, 0, 3, 3, 0 ),
	[ 4] = XE3P_XPC_PAT( 0, 0, 3, 3, 2 ),
	[ 5] = XE3P_XPC_PAT( 0, 0, 3, 0, 0 ),
	[ 6] = XE3P_XPC_PAT( 0, 0, 3, 0, 2 ),
	[ 7] = XE3P_XPC_PAT( 0, 0, 3, 0, 3 ),
	[ 8] = XE3P_XPC_PAT( 0, 0, 0, 3, 0 ),
	[ 9] = XE3P_XPC_PAT( 0, 0, 0, 3, 2 ),
	[10] = XE3P_XPC_PAT( 0, 0, 0, 3, 3 ),
	/* 11..22 are reserved; leave set to all 0's */
	[23] = XE3P_XPC_PAT( 0, 1, 0, 0, 0 ),
	[24] = XE3P_XPC_PAT( 0, 1, 0, 0, 2 ),
	[25] = XE3P_XPC_PAT( 0, 1, 0, 0, 3 ),
	[26] = XE3P_XPC_PAT( 0, 2, 0, 0, 0 ),
	[27] = XE3P_XPC_PAT( 0, 2, 0, 0, 2 ),
	[28] = XE3P_XPC_PAT( 0, 2, 0, 0, 3 ),
	[29] = XE3P_XPC_PAT( 0, 3, 0, 0, 0 ),
	[30] = XE3P_XPC_PAT( 0, 3, 0, 0, 2 ),
	[31] = XE3P_XPC_PAT( 0, 3, 0, 0, 3 ),
};

static const struct xe_pat_table_entry xe3p_primary_pat_pta = XE2_PAT(0, 0, 0, 0, 0, 3);
static const struct xe_pat_table_entry xe3p_media_pat_pta = XE2_PAT(0, 0, 0, 0, 0, 2);
static const struct xe_pat_table_entry xe3p_pat_tr_pta = XE2_PAT(0, 0, 0, 0, 0, 0);

static const struct xe_pat_table_entry xe3p_lpg_pat_table[] = {
	[ 0] = XE2_PAT( 0, 0, 0, 0, 3, 0 ),
	[ 1] = XE2_PAT( 0, 0, 0, 0, 3, 2 ),
	[ 2] = XE2_PAT( 0, 0, 0, 0, 3, 3 ),
	[ 3] = XE2_PAT( 0, 0, 0, 3, 3, 0 ),
	[ 4] = XE2_PAT( 0, 0, 0, 3, 0, 2 ),
	[ 5] = XE2_PAT( 0, 0, 0, 3, 3, 2 ),
	[ 6] = XE2_PAT( 1, 0, 0, 1, 3, 0 ),
	[ 7] = XE2_PAT( 0, 0, 0, 3, 0, 3 ),
	[ 8] = XE2_PAT( 0, 0, 0, 3, 0, 0 ),
	[ 9] = XE2_PAT( 0, 1, 0, 0, 3, 0 ),
	[10] = XE2_PAT( 0, 1, 0, 3, 0, 0 ),
	[11] = XE2_PAT( 1, 1, 0, 1, 3, 0 ),
	[12] = XE2_PAT( 0, 1, 0, 3, 3, 0 ),
	[13] = XE2_PAT( 0, 0, 0, 0, 0, 0 ),
	[14] = XE2_PAT( 0, 1, 0, 0, 0, 0 ),
	[15] = XE2_PAT( 1, 1, 0, 1, 1, 0 ),
	[16] = XE2_PAT( 0, 1, 0, 0, 3, 2 ),
	/* 17 is reserved; leave set to all 0's */
	[18] = XE2_PAT( 1, 0, 0, 2, 3, 0 ),
	[19] = XE2_PAT( 1, 0, 0, 2, 3, 2 ),
	[20] = XE2_PAT( 0, 0, 1, 0, 3, 0 ),
	[21] = XE2_PAT( 0, 1, 1, 0, 3, 0 ),
	[22] = XE2_PAT( 0, 0, 1, 0, 3, 2 ),
	[23] = XE2_PAT( 0, 0, 1, 0, 3, 3 ),
	[24] = XE2_PAT( 0, 0, 2, 0, 3, 0 ),
	[25] = XE2_PAT( 0, 1, 2, 0, 3, 0 ),
	[26] = XE2_PAT( 0, 0, 2, 0, 3, 2 ),
	[27] = XE2_PAT( 0, 0, 2, 0, 3, 3 ),
	[28] = XE2_PAT( 0, 0, 3, 0, 3, 0 ),
	[29] = XE2_PAT( 0, 1, 3, 0, 3, 0 ),
	[30] = XE2_PAT( 0, 0, 3, 0, 3, 2 ),
	[31] = XE2_PAT( 0, 0, 3, 0, 3, 3 ),
};

bool xe_pat_index_is_valid(struct xe_device *xe, u16 pat_index)
{
	if (WARN_ON(pat_index >= xe->pat.n_entries))
		return false;

	return xe->pat.table[pat_index].valid;
}

u16 xe_pat_index_get_coh_mode(struct xe_device *xe, u16 pat_index)
{
	WARN_ON(!xe_pat_index_is_valid(xe, pat_index));
	WARN_ON(!xe->pat.table[pat_index].coh_mode ||
		xe->pat.table[pat_index].coh_mode > XE_COH_2WAY);
	return xe->pat.table[pat_index].coh_mode;
}

bool xe_pat_index_get_comp_en(struct xe_device *xe, u16 pat_index)
{
	WARN_ON(!xe_pat_index_is_valid(xe, pat_index));
	return !!(xe->pat.table[pat_index].value & XE2_COMP_EN);
}

u16 xe_pat_index_get_l3_policy(struct xe_device *xe, u16 pat_index)
{
	WARN_ON(!xe_pat_index_is_valid(xe, pat_index));

	return REG_FIELD_GET(XE2_L3_POLICY, xe->pat.table[pat_index].value);
}

bool xe_pat_wa_14026539277_reserved(struct xe_device *xe, u16 pat_index)
{
	struct xe_gt *gt;
	u8 id;
	bool has_wa = false;

	for_each_gt(gt, xe, id) {
		if (XE_GT_WA(gt, 14026539277)) {
			has_wa = true;
			break;
		}
	}

	/* Wa_14028564128 also sets NO_PROMOTE, so MOCS can't promote these */
	for_each_gt(gt, xe, id)
		if (XE_GT_WA(gt, 14028564128))
			return false;

	/*
	 * Disallow 2-way coherency for any L3 cache policy because
	 * XE_L3_POLICY_UC could still be promoted to a cached policy
	 * by MOCS indices.
	 */
	return has_wa && xe_pat_index_get_coh_mode(xe, pat_index) == XE_COH_2WAY;
}

static u32 wa_14026539277_fixup_pat_value(struct xe_gt *gt, u32 value)
{
	if (XE_GT_WA(gt, 14026539277)) {
		if (REG_FIELD_GET(XE2_COH_MODE, value) == XE_COH_2WAY) {
			value &= ~(XE2_L3_POLICY | XE2_COH_MODE);
			value |= REG_FIELD_PREP(XE2_L3_POLICY, XE_L3_POLICY_UC) |
				 REG_FIELD_PREP(XE2_COH_MODE, XE_COH_1WAY);
		}
	}

	return value;
}

static u32 wa_14028564128_fixup_pat_value(struct xe_gt *gt, u32 value)
{
	if (XE_GT_WA(gt, 14028564128) &&
	    REG_FIELD_GET(XE2_COH_MODE, value) == XE_COH_2WAY) {
		value &= ~(XE2_L3_POLICY | XE2_COH_MODE);
		value |= XE2_NO_PROMOTE |
			 REG_FIELD_PREP(XE2_L3_POLICY, XE_L3_POLICY_UC) |
			 REG_FIELD_PREP(XE2_COH_MODE, XE_COH_1WAY);
	}

	return value;
}

static const struct xe_pat_table_entry *gt_pta_entry(struct xe_gt *gt)
{
	struct xe_device *xe = gt_to_xe(gt);

	if (xe_gt_is_main_type(gt))
		return xe->pat.pat_primary_pta;

	if (xe_gt_is_media_type(gt))
		return xe->pat.pat_media_pta;

	xe_assert(xe, false);
	return NULL;
}

static const struct xe_pat_table_entry *gt_tr_pta_entry(struct xe_gt *gt)
{
	struct xe_device *xe = gt_to_xe(gt);

	if (xe_gt_is_main_type(gt))
		return xe->pat.pat_primary_tr_pta;

	if (xe_gt_is_media_type(gt))
		return xe->pat.pat_media_tr_pta;

	xe_assert(xe, false);
	return NULL;
}

static void program_pat(struct xe_gt *gt, const struct xe_pat_table_entry table[],
			int n_entries)
{
	struct xe_device *xe = gt_to_xe(gt);
	const struct xe_pat_table_entry *pta_entry = gt_pta_entry(gt);
	const struct xe_pat_table_entry *tr_pta_entry = gt_tr_pta_entry(gt);

	for (int i = 0; i < n_entries; i++) {
		struct xe_reg reg = XE_REG(_PAT_INDEX(i));

		xe_mmio_write32(&gt->mmio, reg, table[i].value);
	}

	if (xe->pat.pat_ats)
		xe_mmio_write32(&gt->mmio, XE_REG(_PAT_ATS), xe->pat.pat_ats->value);

	if (pta_entry)
		xe_mmio_write32(&gt->mmio, XE_REG(_PAT_PTA), pta_entry->value);

	if (tr_pta_entry)
		xe_mmio_write32(&gt->mmio, XE_REG(_PAT_TR_PTA), tr_pta_entry->value);
}

static void program_pat_mcr(struct xe_gt *gt, const struct xe_pat_table_entry table[],
			    int n_entries)
{
	struct xe_device *xe = gt_to_xe(gt);
	const struct xe_pat_table_entry *pta_entry = gt_pta_entry(gt);
	const struct xe_pat_table_entry *tr_pta_entry = gt_tr_pta_entry(gt);

	for (int i = 0; i < n_entries; i++) {
		struct xe_reg_mcr reg_mcr = XE_REG_MCR(_PAT_INDEX(i));
		u32 pat = table[i].value;

		/*
		 * Both WAs only act on 2-way coherent entries and turn them
		 * 1-way, so whichever runs first disables the other. Wa_14028564128
		 * is a superset of Wa_14026539277 and must be applied first.
		 */
		pat = wa_14028564128_fixup_pat_value(gt, pat);
		pat = wa_14026539277_fixup_pat_value(gt, pat);

		xe_gt_mcr_multicast_write(gt, reg_mcr, pat);
	}

	if (xe->pat.pat_ats)
		xe_gt_mcr_multicast_write(gt, XE_REG_MCR(_PAT_ATS),
					  wa_14026539277_fixup_pat_value(gt, xe->pat.pat_ats->value));

	if (pta_entry)
		xe_gt_mcr_multicast_write(gt, XE_REG_MCR(_PAT_PTA),
					  wa_14026539277_fixup_pat_value(gt, pta_entry->value));

	if (tr_pta_entry)
		xe_gt_mcr_multicast_write(gt, XE_REG_MCR(_PAT_TR_PTA),
					  wa_14026539277_fixup_pat_value(gt, tr_pta_entry->value));
}

static int xelp_dump(struct xe_gt *gt, struct drm_printer *p)
{
	struct xe_device *xe = gt_to_xe(gt);
	int i;

	CLASS(xe_force_wake, fw_ref)(gt_to_fw(gt), XE_FW_GT);
	if (!fw_ref.domains)
		return -ETIMEDOUT;

	drm_printf(p, "PAT table:\n");

	for (i = 0; i < xe->pat.n_entries; i++) {
		u32 pat = xe_mmio_read32(&gt->mmio, XE_REG(_PAT_INDEX(i)));

		xelp_pat_entry_dump(p, i, pat);
	}

	return 0;
}

static const struct xe_pat_ops xelp_pat_ops = {
	.program_graphics = program_pat,
	.dump = xelp_dump,
};

static int xehp_dump(struct xe_gt *gt, struct drm_printer *p)
{
	struct xe_device *xe = gt_to_xe(gt);
	int i;

	CLASS(xe_force_wake, fw_ref)(gt_to_fw(gt), XE_FW_GT);
	if (!fw_ref.domains)
		return -ETIMEDOUT;

	drm_printf(p, "PAT table:\n");

	for (i = 0; i < xe->pat.n_entries; i++) {
		u32 pat = xe_gt_mcr_unicast_read_any(gt, XE_REG_MCR(_PAT_INDEX(i)));

		xelp_pat_entry_dump(p, i, pat);
	}

	return 0;
}

static const struct xe_pat_ops xehp_pat_ops = {
	.program_graphics = program_pat_mcr,
	.dump = xehp_dump,
};

static int xehpc_dump(struct xe_gt *gt, struct drm_printer *p)
{
	struct xe_device *xe = gt_to_xe(gt);
	int i;

	CLASS(xe_force_wake, fw_ref)(gt_to_fw(gt), XE_FW_GT);
	if (!fw_ref.domains)
		return -ETIMEDOUT;

	drm_printf(p, "PAT table:\n");

	for (i = 0; i < xe->pat.n_entries; i++) {
		u32 pat = xe_gt_mcr_unicast_read_any(gt, XE_REG_MCR(_PAT_INDEX(i)));

		xehpc_pat_entry_dump(p, i, pat);
	}

	return 0;
}

static const struct xe_pat_ops xehpc_pat_ops = {
	.program_graphics = program_pat_mcr,
	.dump = xehpc_dump,
};

static int xelpg_dump(struct xe_gt *gt, struct drm_printer *p)
{
	struct xe_device *xe = gt_to_xe(gt);
	int i;

	CLASS(xe_force_wake, fw_ref)(gt_to_fw(gt), XE_FW_GT);
	if (!fw_ref.domains)
		return -ETIMEDOUT;

	drm_printf(p, "PAT table:\n");

	for (i = 0; i < xe->pat.n_entries; i++) {
		u32 pat;

		if (xe_gt_is_media_type(gt))
			pat = xe_mmio_read32(&gt->mmio, XE_REG(_PAT_INDEX(i)));
		else
			pat = xe_gt_mcr_unicast_read_any(gt, XE_REG_MCR(_PAT_INDEX(i)));

		xelpg_pat_entry_dump(p, i, pat);
	}

	return 0;
}

/*
 * SAMedia register offsets are adjusted by the write methods and they target
 * registers that are not MCR, while for normal GT they are MCR
 */
static const struct xe_pat_ops xelpg_pat_ops = {
	.program_graphics = program_pat,
	.program_media = program_pat_mcr,
	.dump = xelpg_dump,
};

static void xe2_pat_entry_dump(struct drm_printer *p, const char *label, u32 pat, bool rsvd)
{
	drm_printf(p, "%s= [ %u, %u, %u, %u, %u, %u ]  (%#8x)%s\n", label,
		   !!(pat & XE2_NO_PROMOTE),
		   !!(pat & XE2_COMP_EN),
		   REG_FIELD_GET(XE2_L3_CLOS, pat),
		   REG_FIELD_GET(XE2_L3_POLICY, pat),
		   REG_FIELD_GET(XE2_L4_POLICY, pat),
		   REG_FIELD_GET(XE2_COH_MODE, pat),
		   pat, rsvd ? " *" : "");
}

static void xe3p_xpc_pat_entry_dump(struct drm_printer *p, const char *label, u32 pat, bool rsvd)
{
	drm_printf(p, "%s= [ %u, %u, %u, %u, %u ]  (%#8x)%s\n", label,
		   !!(pat & XE2_NO_PROMOTE),
		   REG_FIELD_GET(XE2_L3_CLOS, pat),
		   REG_FIELD_GET(XE2_L3_POLICY, pat),
		   REG_FIELD_GET(XE2_L4_POLICY, pat),
		   REG_FIELD_GET(XE2_COH_MODE, pat),
		   pat, rsvd ? " *" : "");
}

static int xe2_dump(struct xe_gt *gt, struct drm_printer *p)
{
	struct xe_device *xe = gt_to_xe(gt);
	u32 pat;
	int i;
	char label[PAT_LABEL_LEN];

	CLASS(xe_force_wake, fw_ref)(gt_to_fw(gt), XE_FW_GT);
	if (!fw_ref.domains)
		return -ETIMEDOUT;

	drm_printf(p, "PAT table: (* = reserved entry)\n");

	for (i = 0; i < xe->pat.n_entries; i++) {
		bool rsvd = !xe->pat.table[i].valid ||
			    xe_pat_wa_14026539277_reserved(xe, i);

		if (xe_gt_is_media_type(gt))
			pat = xe_mmio_read32(&gt->mmio, XE_REG(_PAT_INDEX(i)));
		else
			pat = xe_gt_mcr_unicast_read_any(gt, XE_REG_MCR(_PAT_INDEX(i)));

		xe_pat_index_label(label, sizeof(label), i);
		xe->pat.ops->entry_dump(p, label, pat, rsvd);
	}

	/*
	 * Also print PTA_MODE, which describes how the hardware accesses
	 * PPGTT entries.
	 */
	if (xe_gt_is_media_type(gt))
		pat = xe_mmio_read32(&gt->mmio, XE_REG(_PAT_PTA));
	else
		pat = xe_gt_mcr_unicast_read_any(gt, XE_REG_MCR(_PAT_PTA));

	drm_printf(p, "Page Table Access:\n");
	xe->pat.ops->entry_dump(p, "PTA_MODE", pat, false);

	if (gt_tr_pta_entry(gt)) {
		if (xe_gt_is_media_type(gt))
			pat = xe_mmio_read32(&gt->mmio, XE_REG(_PAT_TR_PTA));
		else
			pat = xe_gt_mcr_unicast_read_any(gt, XE_REG_MCR(_PAT_TR_PTA));

		drm_printf(p, "TRTT Page Table Access:\n");
		xe->pat.ops->entry_dump(p, "TR_PTA_MODE", pat, false);
	}

	if (xe_gt_is_media_type(gt))
		pat = xe_mmio_read32(&gt->mmio, XE_REG(_PAT_ATS));
	else
		pat = xe_gt_mcr_unicast_read_any(gt, XE_REG_MCR(_PAT_ATS));

	drm_printf(p, "PCIe ATS/PASID:\n");
	xe->pat.ops->entry_dump(p, "PAT_ATS ", pat, false);

	return 0;
}

static const struct xe_pat_ops xe2_pat_ops = {
	.program_graphics = program_pat_mcr,
	.program_media = program_pat,
	.dump = xe2_dump,
	.entry_dump = xe2_pat_entry_dump,
};

static const struct xe_pat_ops xe3p_xpc_pat_ops = {
	.program_graphics = program_pat_mcr,
	.program_media = program_pat,
	.dump = xe2_dump,
	.entry_dump = xe3p_xpc_pat_entry_dump,
};

/**
 * xe_pat_init_early() - Init early pat table operation.
 * @xe: the &xe_device
 *
 * Return: 0 on success or a negative error code on failure.
 */
int xe_pat_init_early(struct xe_device *xe)
{
	xe->pat.idx[XE_CACHE_WB_COMPRESSION] = XE_PAT_INVALID_IDX;
	xe->pat.idx[XE_CACHE_NONE_COMPRESSION] = XE_PAT_INVALID_IDX;
	if (GRAPHICS_VERx100(xe) == 3511) {
		xe->pat.ops = &xe3p_xpc_pat_ops;
		xe->pat.table = xe3p_xpc_pat_table;
		xe->pat.pat_ats = &xe3p_xpc_pat_ats;
		xe->pat.pat_primary_pta = &xe3p_xpc_pat_pta;
		xe->pat.pat_media_pta = &xe3p_xpc_pat_pta;
		xe->pat.n_entries = ARRAY_SIZE(xe3p_xpc_pat_table);
		xe->pat.idx[XE_CACHE_NONE] = 3;
		xe->pat.idx[XE_CACHE_WT] = 3;	/* N/A (no display); use UC */
		xe->pat.idx[XE_CACHE_WB] = 2;
	} else if (GRAPHICS_VER(xe) == 35) {
		xe->pat.ops = &xe2_pat_ops;
		xe->pat.table = xe3p_lpg_pat_table;
		xe->pat.pat_ats = &xe2_pat_ats;
		if (!IS_DGFX(xe)) {
			xe->pat.pat_primary_pta = &xe3p_primary_pat_pta;
			xe->pat.pat_media_pta = &xe3p_media_pat_pta;
			xe->pat.pat_primary_tr_pta = &xe3p_pat_tr_pta;
			xe->pat.pat_media_tr_pta = &xe3p_pat_tr_pta;
		}
		xe->pat.n_entries = ARRAY_SIZE(xe3p_lpg_pat_table);
		xe->pat.idx[XE_CACHE_NONE] = 3;
		xe->pat.idx[XE_CACHE_WT] = 15;
		xe->pat.idx[XE_CACHE_WB] = 2;
		xe->pat.idx[XE_CACHE_NONE_COMPRESSION] = 12;
		xe->pat.idx[XE_CACHE_WB_COMPRESSION] = 16;
	} else if (GRAPHICS_VER(xe) == 30 || GRAPHICS_VER(xe) == 20) {
		xe->pat.ops = &xe2_pat_ops;
		if (GRAPHICS_VER(xe) == 30) {
			xe->pat.table = xe3_lpg_pat_table;
			xe->pat.idx[XE_CACHE_WB_COMPRESSION] = 16;
		} else {
			xe->pat.table = xe2_pat_table;
		}
		xe->pat.pat_ats = &xe2_pat_ats;
		if (IS_DGFX(xe)) {
			xe->pat.pat_primary_pta = &xe2_pat_pta;
			xe->pat.pat_media_pta = &xe2_pat_pta;
		}

		/* Wa_16023588340. XXX: Should use XE_WA */
		if (GRAPHICS_VERx100(xe) == 2001)
			xe->pat.n_entries = 28; /* Disable CLOS3 */
		else
			xe->pat.n_entries = ARRAY_SIZE(xe2_pat_table);

		xe->pat.idx[XE_CACHE_NONE] = 3;
		xe->pat.idx[XE_CACHE_WT] = 15;
		xe->pat.idx[XE_CACHE_WB] = 2;
		xe->pat.idx[XE_CACHE_NONE_COMPRESSION] = 12; /*Applicable on xe2 and beyond */
	} else if (xe->info.platform == XE_METEORLAKE) {
		xe->pat.ops = &xelpg_pat_ops;
		xe->pat.table = xelpg_pat_table;
		xe->pat.n_entries = ARRAY_SIZE(xelpg_pat_table);
		xe->pat.idx[XE_CACHE_NONE] = 2;
		xe->pat.idx[XE_CACHE_WT] = 1;
		xe->pat.idx[XE_CACHE_WB] = 3;
	} else if (xe->info.platform == XE_PVC) {
		xe->pat.ops = &xehpc_pat_ops;
		xe->pat.table = xehpc_pat_table;
		xe->pat.n_entries = ARRAY_SIZE(xehpc_pat_table);
		xe->pat.idx[XE_CACHE_NONE] = 0;
		xe->pat.idx[XE_CACHE_WT] = 2;
		xe->pat.idx[XE_CACHE_WB] = 3;
	} else if (xe->info.platform == XE_DG2) {
		/*
		 * Table is the same as previous platforms, but programming
		 * method has changed.
		 */
		xe->pat.ops = &xehp_pat_ops;
		xe->pat.table = xelp_pat_table;
		xe->pat.n_entries = ARRAY_SIZE(xelp_pat_table);
		xe->pat.idx[XE_CACHE_NONE] = 3;
		xe->pat.idx[XE_CACHE_WT] = 2;
		xe->pat.idx[XE_CACHE_WB] = 0;
	} else if (GRAPHICS_VERx100(xe) <= 1210) {
		WARN_ON_ONCE(!IS_DGFX(xe) && !xe->info.has_llc);
		xe->pat.ops = &xelp_pat_ops;
		xe->pat.table = xelp_pat_table;
		xe->pat.n_entries = ARRAY_SIZE(xelp_pat_table);
		xe->pat.idx[XE_CACHE_NONE] = 3;
		xe->pat.idx[XE_CACHE_WT] = 2;
		xe->pat.idx[XE_CACHE_WB] = 0;
	} else {
		/*
		 * Going forward we expect to need new PAT settings for most
		 * new platforms; failure to provide a new table can easily
		 * lead to subtle, hard-to-debug problems.  If none of the
		 * conditions above match the platform we're running on we'll
		 * raise an error rather than trying to silently inherit the
		 * most recent platform's behavior.
		 */
		xe_log_err(xe, PAT, -ENODATA,
			   "Missing PAT table for platform with graphics version %d.%02d!\n",
			   GRAPHICS_VER(xe), GRAPHICS_VERx100(xe) % 100);
		return -ENODATA;
	}

	xe_assert(xe, xe->pat.ops);
	xe_assert(xe, xe->pat.ops->dump);
	xe_assert(xe, xe->pat.ops->program_graphics);
	xe_assert(xe, MEDIA_VER(xe) < 13 || xe->pat.ops->program_media);
	xe_assert(xe, GRAPHICS_VER(xe) < 20 || xe->pat.ops->entry_dump);
	return 0;
}

void xe_pat_init(struct xe_gt *gt)
{
	struct xe_device *xe = gt_to_xe(gt);

	if (IS_SRIOV_VF(xe))
		return;

	if (xe_gt_is_media_type(gt))
		xe->pat.ops->program_media(gt, xe->pat.table, xe->pat.n_entries);
	else
		xe->pat.ops->program_graphics(gt, xe->pat.table, xe->pat.n_entries);
}

/**
 * xe_pat_dump() - Dump GT PAT table into a drm printer.
 * @gt: the &xe_gt
 * @p: the &drm_printer
 *
 * Return: 0 on success or a negative error code on failure.
 */
int xe_pat_dump(struct xe_gt *gt, struct drm_printer *p)
{
	struct xe_device *xe = gt_to_xe(gt);

	if (IS_SRIOV_VF(xe))
		return -EOPNOTSUPP;

	return xe->pat.ops->dump(gt, p);
}

/**
 * xe_pat_dump_sw_config() - Dump the software-configured GT PAT table into a drm printer.
 * @gt: the &xe_gt
 * @p: the &drm_printer
 *
 * Return: 0 on success or a negative error code on failure.
 */
int xe_pat_dump_sw_config(struct xe_gt *gt, struct drm_printer *p)
{
	struct xe_device *xe = gt_to_xe(gt);
	const struct xe_pat_table_entry *pta_entry = gt_pta_entry(gt);
	const struct xe_pat_table_entry *tr_pta_entry = gt_tr_pta_entry(gt);
	char label[PAT_LABEL_LEN];

	if (!xe->pat.table || !xe->pat.n_entries)
		return -EOPNOTSUPP;

	drm_printf(p, "PAT table:%s\n", GRAPHICS_VER(xe) >= 20 ? " (* = reserved entry)" : "");
	for (u32 i = 0; i < xe->pat.n_entries; i++) {
		u32 pat = xe->pat.table[i].value;

		pat = wa_14028564128_fixup_pat_value(gt, pat);
		pat = wa_14026539277_fixup_pat_value(gt, pat);

		if (GRAPHICS_VER(xe) >= 20) {
			bool rsvd = !xe->pat.table[i].valid ||
				    xe_pat_wa_14026539277_reserved(xe, i);

			xe_pat_index_label(label, sizeof(label), i);
			xe->pat.ops->entry_dump(p, label, pat, rsvd);
		} else if (xe->info.platform == XE_METEORLAKE) {
			xelpg_pat_entry_dump(p, i, pat);
		} else if (xe->info.platform == XE_PVC) {
			xehpc_pat_entry_dump(p, i, pat);
		} else if (xe->info.platform == XE_DG2 || GRAPHICS_VERx100(xe) <= 1210) {
			xelp_pat_entry_dump(p, i, pat);
		} else {
			return -EOPNOTSUPP;
		}
	}

	if (pta_entry) {
		u32 pat = pta_entry->value;

		pat = wa_14026539277_fixup_pat_value(gt, pat);

		drm_printf(p, "Page Table Access:\n");
		xe->pat.ops->entry_dump(p, "PTA_MODE", pat, false);
	}

	if (tr_pta_entry) {
		u32 pat = tr_pta_entry->value;

		pat = wa_14026539277_fixup_pat_value(gt, pat);

		drm_printf(p, "TRTT Page Table Access:\n");
		xe->pat.ops->entry_dump(p, "TR_PTA_MODE", pat, false);
	}

	if (xe->pat.pat_ats) {
		u32 pat = xe->pat.pat_ats->value;

		pat = wa_14026539277_fixup_pat_value(gt, pat);

		drm_printf(p, "PCIe ATS/PASID:\n");
		xe->pat.ops->entry_dump(p, "PAT_ATS ", pat, false);
	}

	drm_printf(p, "Cache Level:\n");
	drm_printf(p, "IDX[XE_CACHE_NONE] = %d\n", xe->pat.idx[XE_CACHE_NONE]);
	drm_printf(p, "IDX[XE_CACHE_WT] = %d\n", xe->pat.idx[XE_CACHE_WT]);
	drm_printf(p, "IDX[XE_CACHE_WB] = %d\n", xe->pat.idx[XE_CACHE_WB]);
	if (GRAPHICS_VER(xe) >= 20) {
		drm_printf(p, "IDX[XE_CACHE_NONE_COMPRESSION] = %d\n",
			   xe->pat.idx[XE_CACHE_NONE_COMPRESSION]);
		drm_printf(p, "IDX[XE_CACHE_WB_COMPRESSION] = %d\n",
			   xe->pat.idx[XE_CACHE_WB_COMPRESSION]);
	}

	return 0;
}
