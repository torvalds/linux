// SPDX-License-Identifier: MIT
#include "priv.h"

#include <core/memory.h>
#include <nvfw/acr.h>

static int
gv11b_acr_load_setup(struct nvkm_falcon_fw *fw)
{
	struct flcn_acr_desc_v1 *desc = (void *)&fw->fw.img[fw->dmem_base_img];
	struct nvkm_acr *acr = fw->falcon->owner->device->acr;

	desc->ucode_blob_base = nvkm_memory_addr(acr->wpr);
	desc->ucode_blob_size = nvkm_memory_size(acr->wpr);
	desc->regions.no_regions = 1;
	desc->wpr_offset = 0;
	flcn_acr_desc_v1_dump(&acr->subdev, desc);
	return 0;
}

static const struct nvkm_falcon_fw_func
gv11b_acr_load_0 = {
	.signature = gm200_flcn_fw_signature,
	.reset = gm200_flcn_fw_reset,
	.setup = gv11b_acr_load_setup,
	.load = gm200_flcn_fw_load,
	.load_bld = gp108_acr_hsfw_load_bld,
	.boot = gm200_flcn_fw_boot,
};

static int
gv11b_acr_wpr_build(struct nvkm_acr *acr, struct nvkm_acr_lsf *rtos)
{
	return gp102_acr_wpr_build_(acr, rtos, NVKM_ACR_LSF_PMU);
}

#if IS_ENABLED(CONFIG_ARCH_TEGRA_194_SOC)
MODULE_FIRMWARE("nvidia/gv11b/acr/bl.bin");
MODULE_FIRMWARE("nvidia/gv11b/acr/ucode_load.bin");
#endif

static const struct nvkm_acr_hsf_fwif
gv11b_acr_load_fwif[] = {
	{ 0, gm200_acr_hsfw_ctor, &gv11b_acr_load_0, NVKM_ACR_HSF_PMU, 0, 0x10 },
	{}
};

static const struct nvkm_acr_func
gv11b_acr = {
	.load = gv11b_acr_load_fwif,
	.wpr_parse = gp102_acr_wpr_parse,
	.wpr_layout = gp102_acr_wpr_layout,
	.wpr_alloc = gm20b_acr_wpr_alloc,
	.wpr_build = gv11b_acr_wpr_build,
	.wpr_patch = gp102_acr_wpr_patch,
	.wpr_check = gm200_acr_wpr_check,
	.init = gm200_acr_init,
};

static const struct nvkm_acr_fwif
gv11b_acr_fwif[] = {
	{ 0, gm20b_acr_load, &gv11b_acr },
	{}
};

int
gv11b_acr_new(struct nvkm_device *device, enum nvkm_subdev_type type, int inst,
	      struct nvkm_acr **pacr)
{
	return nvkm_acr_new_(gv11b_acr_fwif, device, type, inst, pacr);
}
