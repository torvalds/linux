// SPDX-License-Identifier: MIT
#include "priv.h"

#include <core/memory.h>
#include <core/tegra.h>
#include <subdev/acr.h>
#include <nvfw/flcn.h>
#include <nvfw/pmu.h>

struct gv11b_pmu_args {
	u32 freq_hz;
	u32 trace[3];
	u8 secure_mode;
	u8 raise_priv_sec;
	u8 pad[2];
	u32 gc6_ctx[3];
	u32 gc6_bsod_ctx[3];
	u32 super_surface[3];
	u32 flags;
};

static void
gv11b_pmu_acr_bld_write(struct nvkm_acr *acr, u32 bld, struct nvkm_acr_lsfw *lsfw)
{
	const u64 base = lsfw->offset.img + lsfw->app_start_offset;
	const struct flcn_bl_dmem_desc_v2 desc = {
		.ctx_dma = FALCON_DMAIDX_UCODE,
		.code_dma_base = base,
		.non_sec_code_off = lsfw->app_resident_code_offset,
		.non_sec_code_size = lsfw->app_resident_code_size,
		.code_entry_point = lsfw->app_imem_entry,
		.data_dma_base = base + lsfw->app_resident_data_offset,
		.data_size = lsfw->app_resident_data_size,
		.argc = 1,
		.argv = lsfw->falcon->data.limit - sizeof(struct gv11b_pmu_args),
	};

	nvkm_wobj(acr->wpr, bld, &desc, sizeof(desc));
}

static void
gv11b_pmu_acr_bld_patch(struct nvkm_acr *acr, u32 bld, s64 adjust)
{
	struct flcn_bl_dmem_desc_v2 desc;

	nvkm_robj(acr->wpr, bld, &desc, sizeof(desc));
	desc.code_dma_base += adjust;
	desc.data_dma_base += adjust;
	nvkm_wobj(acr->wpr, bld, &desc, sizeof(desc));
}

static const struct nvkm_acr_lsf_func
gv11b_pmu_acr = {
	.flags = NVKM_ACR_LSF_DMACTL_REQ_CTX,
	.bld_size = sizeof(struct flcn_bl_dmem_desc_v2),
	.bld_write = gv11b_pmu_acr_bld_write,
	.bld_patch = gv11b_pmu_acr_bld_patch,
	.bootstrap_falcons = BIT_ULL(NVKM_ACR_LSF_PMU) |
			     BIT_ULL(NVKM_ACR_LSF_FECS) |
			     BIT_ULL(NVKM_ACR_LSF_GPCCS),
	.bootstrap_falcon = gm20b_pmu_acr_bootstrap_falcon,
	.bootstrap_multiple_falcons = gp10b_pmu_acr_bootstrap_multiple_falcons,
};

static int
gv11b_pmu_initmsg(struct nvkm_pmu *pmu)
{
	struct {
		struct nvfw_falcon_msg hdr;
		u8 msg_type;
		u8 queue_index[5];
		u16 queue_size[5];
		u16 queue_offset;
		u16 sw_managed_area_offset;
		u16 sw_managed_area_size;
		u16 os_debug_entry_point;
		u8 dummy[18];
		u8 pad[2];
	} __aligned(4) msg;
	u32 offset;
	int ret;

	ret = nvkm_falcon_msgq_recv_initmsg(pmu->msgq, &msg, sizeof(msg));
	if (ret)
		return ret;

	if (msg.hdr.unit_id != NV_PMU_UNIT_INIT ||
	    msg.msg_type != NV_PMU_INIT_MSG_INIT)
		return -EINVAL;

	offset = msg.queue_offset;
	nvkm_falcon_cmdq_init(pmu->hpq, msg.queue_index[0], offset, msg.queue_size[0]);
	offset += msg.queue_size[0];
	nvkm_falcon_cmdq_init(pmu->lpq, msg.queue_index[1], offset, msg.queue_size[1]);
	offset += msg.queue_size[1];
	nvkm_falcon_msgq_init(pmu->msgq, msg.queue_index[2], offset, msg.queue_size[2]);
	return gm20b_pmu_acr_init_wpr(pmu);
}

static int
gv11b_pmu_init(struct nvkm_pmu *pmu)
{
	struct nvkm_device *device = pmu->subdev.device;
	struct nvkm_device_tegra *tegra = device->func->tegra(device);
	struct nvkm_falcon *falcon = &pmu->falcon;
	struct gv11b_pmu_args args = {
		.freq_hz = clk_get_rate(tegra->clk_pwr),
		.secure_mode = true,
	};
	int ret;

	ret = nvkm_falcon_get(falcon, &pmu->subdev);
	if (ret)
		return ret;

	pmu->initmsg_received = false;
	ret = nvkm_falcon_pio_wr(falcon, (u8 *)&args, 0, 0, DMEM,
				 falcon->data.limit - sizeof(args), sizeof(args), 0, false);
	if (ret) {
		nvkm_falcon_put(falcon, &pmu->subdev);
		return ret;
	}
	nvkm_falcon_start(falcon);
	return 0;
}

static void
gv11b_pmu_flcn_bind_inst(struct nvkm_falcon *falcon, int target, u64 addr)
{
	u32 phys = 4; /* VRAM */

	if (target == 2)
		phys = 5; /* Coherent system memory */
	else if (target == 3)
		phys = 6; /* Noncoherent system memory */

	gm200_pmu_flcn_bind_inst(falcon, target, addr);
	nvkm_falcon_wr32(falcon, 0xe00, phys); /* DMAIDX_UCODE */
	nvkm_falcon_wr32(falcon, 0xe08, phys); /* DMAIDX_PHYS_VID */
}

static const struct nvkm_falcon_func
gv11b_pmu_flcn = {
	.disable = gm200_flcn_disable,
	.enable = gm200_flcn_enable,
	.reset_eng = gp102_flcn_reset_eng,
	.reset_wait_mem_scrubbing = gm200_flcn_reset_wait_mem_scrubbing,
	.debug = 0xc08,
	.bind_inst = gv11b_pmu_flcn_bind_inst,
	.bind_stat = gm200_flcn_bind_stat,
	.imem_pio = &gm200_flcn_imem_pio,
	.dmem_pio = &gm200_flcn_dmem_pio,
	.start = nvkm_falcon_v1_start,
	.cmdq = { 0x800, 0x820, 4 },
	.msgq = { 0x4c8, 0x4cc, 0 },
};

static const struct nvkm_pmu_func
gv11b_pmu = {
	.flcn = &gv11b_pmu_flcn,
	.init = gv11b_pmu_init,
	.fini = gm20b_pmu_fini,
	.intr = gt215_pmu_intr,
	.recv = gm20b_pmu_recv,
	.initmsg = gv11b_pmu_initmsg,
};

#if IS_ENABLED(CONFIG_ARCH_TEGRA_194_SOC)
MODULE_FIRMWARE("nvidia/gv11b/pmu/desc.bin");
MODULE_FIRMWARE("nvidia/gv11b/pmu/image.bin");
MODULE_FIRMWARE("nvidia/gv11b/pmu/sig.bin");
#endif

static const struct nvkm_pmu_fwif
gv11b_pmu_fwif[] = {
	{ 0, gm20b_pmu_load, &gv11b_pmu, &gv11b_pmu_acr },
	{}
};

int
gv11b_pmu_new(struct nvkm_device *device, enum nvkm_subdev_type type, int inst,
	      struct nvkm_pmu **ppmu)
{
	return nvkm_pmu_new_(gv11b_pmu_fwif, device, type, inst, ppmu);
}
