// SPDX-License-Identifier: MIT
/*
 * Copyright 2026 Advanced Micro Devices, Inc.
 */

#include "dm_services.h"
#include "dc.h"
#include "core_types.h"
#include "resource.h"
#include "vm_helper.h"
#include "dc_bios_types.h"
#include "bls_builder/bls_builder.h"
#include "bls_executor/bls_executor.h"
#include "workaround_manager/workaround_manager.h"
#include "core2/dc_core2.h"
#include "core2/dc_core2_init.h"
#include "dc_api_dispatch/api_shim.h"

static void core2_hardware_release(struct dc *dc)
{
	dc2_legacy_funcs()->hardware_release(dc);
}

static bool core2_update_state_supported(
		const struct dc_update_scratch_space *scratch);
static void core2_update_state_execute(
		const struct dc_update_scratch_space *scratch);

static const struct dc2_funcs core2_funcs_table = {
	.hardware_init = core2_hardware_init,
	.hardware_release = core2_hardware_release,
	.commit_state_hw = core2_commit_state_hw,
	.update_state_supported = core2_update_state_supported,
	.update_state_execute = core2_update_state_execute,
};

const struct dc2_funcs *core2_funcs(void)
{
	return &core2_funcs_table;
}

void core2_construct(struct dc *dc)
{
	struct dc2 *dc2 = TO_DC2(dc);
	unsigned int name;

	for (name = 0; name < BLS_BUILDER_NAME_COUNT; name++)
		dc2->builders[name] = bls_builder_create(dc, name);

	pmfw_messenger_construct(&dc2->pmfw_messenger, dc->ctx);
}

void core2_destruct(struct dc *dc)
{
	(void)dc;
}

bool core2_run_sequence(struct dc *dc,
		const struct bls_builder *builder,
		const struct workaround_manager *wam,
		const struct dc_state *target,
		struct block_sequence *steps, unsigned int *num_steps)
{
	struct workaround_context wa_ctx = {0};
	struct block_sequence_state sequence;
	enum dc2_bls_exec_result result;

	sequence.steps = steps;
	sequence.num_steps = num_steps;
	wa_ctx.current_state = dc->current_state;
	wa_ctx.target = target;
	wa_ctx.builder_name = builder->name;
	wa_ctx.dcn_version = dc->ctx->dce_version;
	wa_ctx.bug_wa = &dc->work_arounds;
	wa_ctx.debug = &dc->debug;
	if (workaround_manager_apply(wam, &sequence, &wa_ctx) != WAM_OK ||
			*num_steps > DC2_BLS_MAX_STEPS)
		return false;

	result = dc2_bls_execute(TO_DC2(dc), steps, *num_steps);
	return result == DC2_BLS_EXEC_OK ||
			result == DC2_BLS_EXEC_CONTINUED_ON_ERROR;
}

/*
 * legacy_commit_state_hw reads this bit before it enables accelerated
 * mode. The commit and the update have no accelerated-mode entries, so
 * they run only after init has left VBIOS mode.
 */
static bool core2_query_accelerated_mode(struct dc *dc)
{
	const struct bls_builder *builder =
			TO_DC2(dc)->builders[DCN_DECL_QUERY_ACCELERATED_MODE];
	const struct workaround_manager *wam = dc2_workaround_manager_get();
	struct bls_builder_output_targets out_targets = {0};
	struct bls_builder_declarative_params *params;
	bool accelerated_mode = false;

	if (!builder || builder->kind != BLS_BUILDER_DECLARATIVE ||
			!builder->build.declarative || !wam)
		return false;

	/* 256 block-sequence entries; keep them off the kernel stack. */
	params = kvzalloc(sizeof(*params), GFP_KERNEL);
	if (!params)
		return false;
	params->dc = dc;
	params->current_state = dc->current_state;
	out_targets.DCN_DECL_QUERY_ACCELERATED_MODE = &accelerated_mode;
	params->out_targets = &out_targets;

	if (builder->build.declarative(params) != BLS_BUILD_SUCCESS ||
			params->tail_num_steps ||
			!core2_run_sequence(dc, builder, wam, NULL,
			params->head_sequence, &params->head_num_steps))
		accelerated_mode = false;

	kvfree(params);
	return accelerated_mode;
}

/*
 * dcn401_prepare_bandwidth's optimized_required writes. The Executor ORs
 * in the watermark and arbiter results.
 */
static void core2_commit_prepare_done(struct dc *dc, struct dc_state *context)
{
	if (context->bw_ctx.bw.dcn.clk.p_state_change_support ||
			context->bw_ctx.bw.dcn.arb_regs.compbuf_size !=
			dc->current_state->bw_ctx.bw.dcn.arb_regs.compbuf_size)
		dc->optimized_required = true;
}

/* The software state DC1 writes while it enables the stream. */
static void core2_commit_enable_done(struct pipe_ctx *pipe)
{
	struct dc_stream_state *stream = pipe->stream;
	struct dc_link *link = stream->link;

	link->phy_state.symclk_state = SYMCLK_ON_TX_ON;
	link->link_state_valid = true;
	link->link_status.link_active = true;
	link->psr_settings.psr_feature_enabled = false;
	link->replay_settings.replay_feature_enabled = false;
	stream->timing_adjust_pending = false;
	pipe->plane_res.scl_data.lb_params.alpha_en = false;
}

/* The software state DC1 writes while it disables the stream. */
static void core2_commit_disable_done(struct dc *dc, struct pipe_ctx *pipe)
{
	struct dc_link *link = pipe->stream->link;
	struct pipe_ctx *dpp_pipes[MAX_PIPES];
	int i, n = resource_get_dpp_pipes_for_stream(pipe->stream,
			&dc->current_state->res_ctx, dpp_pipes);

	for (i = 0; i < n; i++)
		dpp_pipes[i]->plane_res.hubp->power_gated = true;
	link->link_status.link_active = false;
	link->phy_state.symclk_state = SYMCLK_OFF_TX_OFF;
	pipe->stream->timing_adjust_pending = true;
	dc->optimized_required = true;
}

/* Builds and runs one declarative builder from dc->current_state to new_state. */
static enum dc_status core2_build_and_run(struct dc *dc,
		enum bls_builder_name name, struct dc_state *new_state,
		const struct dc_stream_state *stream)
{
	const struct bls_builder *builder = TO_DC2(dc)->builders[name];
	const struct workaround_manager *wam = dc2_workaround_manager_get();
	struct bls_builder_declarative_params *params;
	enum dc_status status = DC_ERROR_UNEXPECTED;
	struct dc_state_update_flags update_flags;
	enum bls_builder_result build_result;
	unsigned int stage = 0;

	/* 256 block-sequence entries; keep them off the kernel stack. */
	params = kvzalloc(sizeof(*params), GFP_KERNEL);
	if (!params)
		return DC_ERROR_UNEXPECTED;
	params->dc = dc;
	params->current_state = dc->current_state;
	params->new_state = new_state;
	params->stream = stream;
	if (dc_state_compute_update_flags(dc->current_state, new_state,
			&update_flags) != DC_OK)
		goto out;
	params->update_flags = &update_flags;

	do {
		if (stage++ >= BLS_BUILDER_INIT_MAX_STAGE_COUNT)
			goto out;

		build_result = builder->build.declarative(params);
		/*
		 * A tail runs on the vsync after the head, so Core would have to wait
		 * for that vsync on the stream first. Core has no wait-for-vsync
		 * imperative yet, so a builder that emits a tail is not supported.
		 */
		if ((build_result != BLS_BUILD_SUCCESS &&
				build_result != BLS_BUILD_MORE_STAGES) ||
				params->tail_num_steps) {
			status = DC_NOT_SUPPORTED;
			goto out;
		}
		if (!core2_run_sequence(dc, builder, wam, new_state,
				params->head_sequence, &params->head_num_steps))
			goto out;

		if (builder->postprocess)
			builder->postprocess(params);
	} while (build_result == BLS_BUILD_MORE_STAGES);

	status = DC_OK;

out:
	kvfree(params);
	return status;
}

static bool core2_builder_supports(struct dc *dc, enum bls_builder_name name,
		struct dc_state *new_state, const struct dc_stream_state *stream)
{
	const struct bls_builder *builder = TO_DC2(dc)->builders[name];
	struct dc_state_update_flags update_flags;
	struct bls_builder_check_capability_params check = {
		.dc = dc,
		.current_state = dc->current_state,
		.new_state = new_state,
		.stream = stream,
		.update_flags = &update_flags,
	};

	return dc_state_compute_update_flags(dc->current_state, new_state,
			&update_flags) == DC_OK &&
			builder && builder->check_capability &&
			builder->kind == BLS_BUILDER_DECLARATIVE &&
			builder->build.declarative &&
			dc2_workaround_manager_get() &&
			builder->check_capability(&check) &&
			core2_query_accelerated_mode(dc);
}

/*
 * The values DC1 computes into the context before it programs the planes.
 * The builder reads them from the context.
 */
static void core2_update_prepare(struct dc *dc, struct dc_state *context,
		const struct dc_stream_state *stream)
{
	struct pipe_ctx *dpp_pipes[MAX_PIPES];
	int i, n;

	if (dc->res_pool->funcs->prepare_mcache_programming)
		dc->res_pool->funcs->prepare_mcache_programming(dc, context);
	n = resource_get_dpp_pipes_for_stream(stream, &context->res_ctx,
			dpp_pipes);
	for (i = 0; i < n; i++)
		dpp_pipes[i]->plane_res.scl_data.lb_params.alpha_en =
				dpp_pipes[i]->plane_state->per_pixel_alpha;
}

static void core2_update_done(struct dc *dc, struct dc_state *context,
		struct dc_stream_state *stream, enum dc_update_type update_type);

/* Never falls back to legacy_commit_state_hw: DC2 must not call DC1. */
enum dc_status core2_commit_state_hw(struct dc *dc, struct dc_state *context)
{
	struct dc_state *current_state = dc->current_state;
	enum dc_status status;
	int i;

	if (!core2_builder_supports(dc, DCN_DECL_NON_SEAMLESS_COMMIT, context,
			NULL))
		return DC_NOT_SUPPORTED;

	/*
	 * link_set_dpms_on builds the info frame into the
	 * pipe before it programs the packets. Remove when the builder
	 * computes it.
	 */
	for (i = 0; i < context->stream_count; i++) {
		struct pipe_ctx *otg_master = resource_get_otg_master_for_stream(
				&context->res_ctx, context->streams[i]);

		if (otg_master)
			resource_build_info_frame(otg_master);
		if (dcn401_stream_kept(dc, current_state, context,
				context->streams[i]))
			core2_update_prepare(dc, context, context->streams[i]);
	}

	status = core2_build_and_run(dc, DCN_DECL_NON_SEAMLESS_COMMIT, context,
			NULL);
	if (status != DC_OK)
		return status;

	core2_commit_prepare_done(dc, context);
	for (i = 0; i < current_state->stream_count; i++) {
		struct pipe_ctx *otg_master = resource_get_otg_master_for_stream(
				&current_state->res_ctx,
				current_state->streams[i]);

		if (otg_master && !dcn401_stream_kept(dc, current_state,
				context, current_state->streams[i]))
			core2_commit_disable_done(dc, otg_master);
	}
	for (i = 0; i < context->stream_count; i++) {
		struct pipe_ctx *otg_master = resource_get_otg_master_for_stream(
				&context->res_ctx, context->streams[i]);

		if (dcn401_stream_kept(dc, current_state, context,
				context->streams[i]))
			core2_update_done(dc, context, context->streams[i],
					UPDATE_TYPE_FULL);
		else if (otg_master)
			core2_commit_enable_done(otg_master);
	}
	return DC_OK;
}

/*
 * The stream update may move the stream's source and destination
 * rectangles, which the new context already holds. Anything else asks
 * for stream programming that the full update does not build.
 */
static bool core2_stream_update_supported(
		const struct dc_stream_update *update)
{
	if (!update)
		return true;
	return !update->hdr_static_metadata && !update->abm_level &&
			!update->periodic_interrupt &&
			!update->vrr_infopacket && !update->vsc_infopacket &&
			!update->vsp_infopacket && !update->hfvsif_infopacket &&
			!update->vtem_infopacket &&
			!update->adaptive_sync_infopacket &&
			!update->avi_infopacket && !update->dpms_off &&
			!update->gamut_remap && !update->output_color_space &&
			!update->dither_option &&
			!update->output_csc_transform && !update->dsc_config &&
			!update->mst_bw_update && !update->func_shaper &&
			!update->lut3d_func && !update->pending_test_pattern &&
			!update->crtc_timing_adjust &&
			!update->cursor_attributes && !update->cursor_position &&
			!(update->wb_update && update->wb_update->num_wb_info);
}

/* Each surface of the update is a plane of the stream in the new context. */
static bool core2_surfaces_supported(
		const struct dc_update_scratch_space *scratch)
{
	struct pipe_ctx *dpp_pipes[MAX_PIPES];
	struct dc_stream_status *status;
	int i, j, n;

	if (!scratch->surface_updates)
		return false;
	status = dc_state_get_stream_status(scratch->new_context,
			scratch->stream);
	if (!status || status->plane_count != scratch->surface_count)
		return false;
	n = resource_get_dpp_pipes_for_stream(scratch->stream,
			&scratch->new_context->res_ctx, dpp_pipes);
	for (i = 0; i < scratch->surface_count; i++) {
		for (j = 0; j < n; j++)
			if (dpp_pipes[j]->plane_state ==
					scratch->surface_updates[i].surface)
				break;
		if (j == n)
			return false;
	}
	return true;
}

static bool core2_update_state_supported(
		const struct dc_update_scratch_space *scratch)
{
	/* Probes and v2 updates have no DC2 path. */
	if (!scratch->stream || !scratch->update_v3 || scratch->probe_updates)
		return false;
	/*
	 * The builder takes both states: a full update on a new context, or
	 * a fast update on the kept one. A context-full flow keeps
	 * dc->current_state with an update type below FULL, and has no
	 * builder.
	 */
	if (!(scratch->update_type == UPDATE_TYPE_FULL &&
			scratch->flow == UPDATE_V3_FLOW_NEW_CONTEXT_SEAMLESS) &&
			!(scratch->update_type == UPDATE_TYPE_FAST &&
			scratch->flow == UPDATE_V3_FLOW_NO_NEW_CONTEXT_CONTEXT_FAST &&
			scratch->new_context == scratch->dc->current_state))
		return false;
	/* The builder adds one or two planes, keeps them, or flips one. */
	if (scratch->surface_count != 1 && scratch->surface_count != 2)
		return false;
	if (!core2_surfaces_supported(scratch))
		return false;
	if (!core2_stream_update_supported(scratch->stream_update))
		return false;
	return core2_builder_supports(scratch->dc, DCN_DECL_SEAMLESS_UPDATE,
			scratch->new_context, scratch->stream);
}

/*
 * The software state commit_planes_for_stream writes while it programs
 * the plane, and that the HUBP_UPDATE_PLANE_ADDR entry does not write.
 * The swap to the new context stays in dc_update_state_cleanup.
 */
static void core2_update_done(struct dc *dc, struct dc_state *context,
		struct dc_stream_state *stream, enum dc_update_type update_type)
{
	struct pipe_ctx *dpp_pipes[MAX_PIPES];
	struct pipe_ctx *pipe;
	struct dc_plane_state *plane;
	struct hubp *hubp;
	int i, n = resource_get_dpp_pipes_for_stream(stream,
			&dc->current_state->res_ctx, dpp_pipes);

	/* The update powers down the pipes that leave the stream. */
	for (i = 0; i < n; i++)
		if (dpp_pipes[i]->plane_res.hubp)
			dpp_pipes[i]->plane_res.hubp->power_gated = true;
	n = resource_get_dpp_pipes_for_stream(stream, &context->res_ctx,
			dpp_pipes);
	for (i = 0; i < n; i++) {
		pipe = dpp_pipes[i];
		if (!pipe->plane_state || !pipe->plane_res.hubp ||
				!pipe->stream_res.opp)
			return;
		plane = pipe->plane_state;
		hubp = pipe->plane_res.hubp;

		vm_helper_mark_vmid_used(dc->vm_helper, plane->address.vmid,
				(uint8_t)hubp->inst);
		plane->status.requested_address = plane->address;
		if (plane->flip_immediate)
			plane->status.current_address = plane->address;
		hubp->opp_id = pipe->stream_res.opp->inst;
		hubp->mpcc_id = hubp->inst;
		hubp->power_gated = false;
	}
	/* DC1 prepares bandwidth only on a full update. */
	if (update_type == UPDATE_TYPE_FULL)
		core2_commit_prepare_done(dc, context);
}

static void core2_update_state_execute(
		const struct dc_update_scratch_space *scratch)
{
	struct dc *dc = scratch->dc;
	struct dc_state *context = scratch->new_context;
	struct pipe_ctx *pipe = resource_get_otg_master_for_stream(
			&context->res_ctx, scratch->stream);

	struct pipe_ctx *dpp_pipes[MAX_PIPES];
	int i, n;

	if (!pipe || !pipe->plane_state)
		return;
	if (scratch->update_type != UPDATE_TYPE_FAST)
		core2_update_prepare(dc, context, scratch->stream);
	if (!dc->debug.using_dml2) {
		n = resource_get_dpp_pipes_for_stream(scratch->stream,
				&context->res_ctx, dpp_pipes);
		for (i = 0; i < n; i++)
			set_p_state_switch_method(dc, context, dpp_pipes[i]);
	}

	if (core2_build_and_run(dc, DCN_DECL_SEAMLESS_UPDATE, context,
			scratch->stream) != DC_OK) {
		ASSERT(false);
		return;
	}
	stream_update_flags_clear(&scratch->stream->update_flags);
	core2_update_done(dc, context, scratch->stream, scratch->update_type);
}
