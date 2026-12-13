// SPDX-License-Identifier: MIT

#include "gf100.h"
#include "ctxgf100.h"

#include <nvif/class.h>

static const struct gf100_grctx_func
gv11b_grctx = {
	.unkn88c = gv100_grctx_unkn88c,
	.main = gf100_grctx_generate_main,
	.unkn = gv100_grctx_generate_unkn,
	.bundle = gm107_grctx_generate_bundle,
	.bundle_size = 0x3000,
	.bundle_min_gpm_fifo_depth = 0x302,
	.bundle_token_limit = 0x380,
	.pagepool = gp100_grctx_generate_pagepool,
	.pagepool_size = 0x20000,
	.attrib_cb_size = gp102_grctx_generate_attrib_cb_size,
	.attrib_cb = gv100_grctx_generate_attrib_cb,
	.attrib = gv100_grctx_generate_attrib,
	.attrib_nr_max = 0x800,
	.attrib_nr = 0x800,
	.alpha_nr_max = 0x800,
	.alpha_nr = 0x800,
	.gfxp_nr = 0x1100,
	.sm_id = gv100_grctx_generate_sm_id,
	.rop_mapping = gv100_grctx_generate_rop_mapping,
	.dist_skip_table = gm200_grctx_generate_dist_skip_table,
	.r406500 = gm200_grctx_generate_r406500,
	.gpc_tpc_nr = gk104_grctx_generate_gpc_tpc_nr,
	.smid_config = gp100_grctx_generate_smid_config,
	.r400088 = gv100_grctx_generate_r400088,
};

static const struct gf100_gr_func
gv11b_gr = {
	.oneinit_tiles = gm200_gr_oneinit_tiles,
	.oneinit_sm_id = gv100_gr_oneinit_sm_id,
	.init = gf100_gr_init,
	.init_419bd8 = gv100_gr_init_419bd8,
	.init_gpc_mmu = gm200_gr_init_gpc_mmu,
	.init_vsc_stream_master = gk104_gr_init_vsc_stream_master,
	.init_zcull = gf117_gr_init_zcull,
	.init_num_active_ltcs = gf100_gr_init_num_active_ltcs,
	.init_rop_active_fbps = gp100_gr_init_rop_active_fbps,
	.init_swdx_pes_mask = gp102_gr_init_swdx_pes_mask,
	.init_fecs_exceptions = gp100_gr_init_fecs_exceptions,
	.init_ds_hww_esr_2 = gm200_gr_init_ds_hww_esr_2,
	.init_sked_hww_esr = gk104_gr_init_sked_hww_esr,
	.init_ppc_exceptions = gk104_gr_init_ppc_exceptions,
	.init_504430 = gv100_gr_init_504430,
	.init_shader_exceptions = gv100_gr_init_shader_exceptions,
	.init_rop_exceptions = gf100_gr_init_rop_exceptions,
	.init_exception2 = gf100_gr_init_exception2,
	.init_4188a4 = gv100_gr_init_4188a4,
	.trap_mp = gv100_gr_trap_mp,
	.fecs.reset = gf100_gr_fecs_reset,
	.fecs.watchdog_timeout_ack = true,
	.rops = gm200_gr_rops,
	.gpc_nr = 1,
	.tpc_nr = 4,
	.ppc_nr = 2,
	.grctx = &gv11b_grctx,
	.zbc = &gp102_gr_zbc,
	.sclass = {
		{ -1, -1, FERMI_TWOD_A },
		{ -1, -1, KEPLER_INLINE_TO_MEMORY_B },
		{ -1, -1, VOLTA_A, &gf100_fermi },
		{ -1, -1, VOLTA_COMPUTE_A },
		{}
	}
};

static int
gv11b_gr_load(struct gf100_gr *gr, int ver, const struct gf100_gr_fwif *fwif)
{
	int ret = gm200_gr_load(gr, ver, fwif);

	if (ret)
		return ret;

	return gk20a_gr_load_net(gr, "gr/", "sw_veid_bundle_init", ver,
			      tu102_gr_av_to_init_veid, &gr->bundle_veid);
}

#if IS_ENABLED(CONFIG_ARCH_TEGRA_194_SOC)
MODULE_FIRMWARE("nvidia/gv11b/gr/fecs_bl.bin");
MODULE_FIRMWARE("nvidia/gv11b/gr/fecs_inst.bin");
MODULE_FIRMWARE("nvidia/gv11b/gr/fecs_data.bin");
MODULE_FIRMWARE("nvidia/gv11b/gr/fecs_sig.bin");
MODULE_FIRMWARE("nvidia/gv11b/gr/gpccs_bl.bin");
MODULE_FIRMWARE("nvidia/gv11b/gr/gpccs_inst.bin");
MODULE_FIRMWARE("nvidia/gv11b/gr/gpccs_data.bin");
MODULE_FIRMWARE("nvidia/gv11b/gr/gpccs_sig.bin");
MODULE_FIRMWARE("nvidia/gv11b/gr/sw_ctx.bin");
MODULE_FIRMWARE("nvidia/gv11b/gr/sw_nonctx.bin");
MODULE_FIRMWARE("nvidia/gv11b/gr/sw_bundle_init.bin");
MODULE_FIRMWARE("nvidia/gv11b/gr/sw_method_init.bin");
MODULE_FIRMWARE("nvidia/gv11b/gr/sw_veid_bundle_init.bin");
#endif

static const struct gf100_gr_fwif
gv11b_gr_fwif[] = {
	{  0, gv11b_gr_load, &gv11b_gr, &gp108_gr_fecs_acr, &gp108_gr_gpccs_acr },
	{}
};

int
gv11b_gr_new(struct nvkm_device *device, enum nvkm_subdev_type type, int inst, struct nvkm_gr **pgr)
{
	return gf100_gr_new_(gv11b_gr_fwif, device, type, inst, pgr);
}
