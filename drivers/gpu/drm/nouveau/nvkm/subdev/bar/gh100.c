// SPDX-License-Identifier: MIT
/*
 * Copyright 2026 Valve Corp.
 */
#include "gf100.h"

#include <nvhw/drf.h>
#include <nvhw/ref/gh100/pri_nv_xal_ep.h>
#include <subdev/gsp.h>
#include <subdev/timer.h>

static bool
check_completed_token(struct nvkm_device *device, u32 start_token)
{
	u32 v = nvkm_rd32(device, NV_XAL_EP_UFLUSH_FB_FLUSH_COMPLETED);
	u32 completed_token;

	completed_token = NVVAL_GET(v, NV_XAL_EP_UFLUSH, FB_FLUSH_COMPLETED, TOKEN);

	/* Token advanced past ours - our flush is done regardless of BUSY. */
	if (((start_token - completed_token) &
	     DRF_MASK(NV_XAL_EP_UFLUSH_FB_FLUSH_TOKEN)) >
	    NV_XAL_EP_MEMOP_MAX_OUTSTANDING)
		return true;

	if (NVDEF_TEST(v, NV_XAL_EP_UFLUSH, FB_FLUSH_COMPLETED, STATUS, ==, BUSY))
		return false;

	return true;
}

static void
gh100_bar_flush(struct nvkm_bar *bar)
{
	struct nvkm_device *device = bar->subdev.device;
	u32 start_token;

	start_token = nvkm_rd32(device, NV_XAL_EP_UFLUSH_FB_FLUSH);
	start_token = NVVAL_GET(start_token, NV_XAL_EP_UFLUSH, FB_FLUSH, TOKEN);

	nvkm_msec(device, 2000,
		if (check_completed_token(device, start_token))
			break;
	);
}

static const struct nvkm_bar_func
gh100_bar = {
	.dtor = gf100_bar_dtor,
	.oneinit = gf100_bar_oneinit,
	.bar1.vmm = gf100_bar_bar1_vmm,
	.bar2.vmm = gf100_bar_bar2_vmm,
	.flush = gh100_bar_flush,
};

int
gh100_bar_new(struct nvkm_device *device, enum nvkm_subdev_type type, int inst,
	      struct nvkm_bar **pbar)
{
	if (!nvkm_gsp_rm(device->gsp))
		return -ENODEV;

	return r535_bar_new_(&gh100_bar, device, type, inst, pbar);
}
