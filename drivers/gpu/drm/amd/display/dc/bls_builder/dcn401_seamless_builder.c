// SPDX-License-Identifier: MIT
/*
 * Copyright 2026 Advanced Micro Devices, Inc.
 */

#include "dm_services.h"
#include "core_types.h"
#include "resource.h"
#include "link_encoder.h"
#include "stream_encoder.h"
#include "clk_mgr.h"
#include "dccg.h"
#include "dc_bios_types.h"
#include "dc_dmub_srv.h"
#include "custom_float.h"
#include "dcn32/dcn32_resource.h"
#include "dce/dce_hwseq.h"
#include "bls_builder/bls_builder_internal.h"
#include "bls_builder/dcn401_init_builder.h"
#include "bls_builder/bls_builder_private_types.h"
#include "bls_builder/dcn401_builder_internal.h"
#include "state_facts/state_facts.h"

/*
 * DCN_DECL_SEAMLESS_UPDATE for one of the virtual streams that
 * DCN_DECL_NON_SEAMLESS_COMMIT (dcn401_non_seamless_builder.c) enabled.
 * The other streams keep their pipes and planes, and the update programs
 * none of them. The stream ends with one or two planes. Each of its pipes
 * keeps a plane on its HUBP, DPP and OPP, is added on a free pipe, or leaves
 * the stream, so the update can add and remove planes and change the ODM
 * and MPC layout on the same OTG. The sequence follows the full update in
 * commit_planes_for_stream on dcn401, all in head_sequence: the
 * outstanding updates, prepare_bandwidth and the pending-update waits,
 * then the locked front-end programming and
 * post_unlock_program_front_end. Under the lock, a removed pipe leaves its
 * MPCC; after it, the pipe powers down. A kept pipe skips the first-enable
 * steps of enable_plane. The bandwidth lower stays with
 * dc_post_update_surfaces_to_stream. When only the plane address of the
 * stream changes, the update is a flip: it locks the pipe, programs the
 * address and unlocks, with no DMUB command and no DMUB lock.
 *
 * Neither builder emits a tail_sequence. A tail runs only after a vsync,
 * and Core has no wait-for-vsync imperative yet, so Core rejects a tail.
 */

/*
 * The update keeps every stream. A stream other than the updated one keeps
 * its pipes, planes and blocks.
 */
static bool check_streams_kept(
		const struct dc_state_update_flags *update_flags,
		const struct dc_state *current_state,
		const struct dc_state *new_state, unsigned int i)
{
	int j;

	(void)update_flags;
	if (current_state->stream_count != new_state->stream_count)
		return false;
	for (j = 0; j < new_state->stream_count; j++)
		if (dcn401_stream_index(current_state,
				new_state->streams[j]) < 0 ||
				(j != (int)i && !dcn401_stream_unchanged(current_state,
				new_state, new_state->streams[j])))
			return false;
	return true;
}

static bool pipe_has_plane(const struct pipe_ctx *pipe)
{
	return pipe->plane_state != NULL;
}

static bool pipe_assigned_to_stream(const struct pipe_ctx *pipe,
		const struct dc_stream_state *stream)
{
	return pipe->stream && stream &&
			pipe->stream->stream_id == stream->stream_id;
}

static bool pipe_plane_resources_identical(const struct pipe_ctx *cur,
		const struct pipe_ctx *new)
{
	return cur->plane_res.hubp && new->plane_res.hubp &&
			cur->plane_res.dpp && new->plane_res.dpp &&
			cur->plane_res.hubp->inst == new->plane_res.hubp->inst &&
			cur->plane_res.dpp->inst == new->plane_res.dpp->inst;
}

static bool pipe_opp_identical(const struct pipe_ctx *cur,
		const struct pipe_ctx *new)
{
	return cur->stream_res.opp && new->stream_res.opp &&
			cur->stream_res.opp->inst == new->stream_res.opp->inst;
}

/*
 * The stream shows one or two planes. Each of its pipes was free, or kept
 * its OPP and either had no plane or keeps a plane on its HUBP and DPP. A
 * current pipe that does neither is removed.
 */
static bool check_pipes_kept_or_free(const struct dc *dc,
		const struct dc_state *current_state,
		const struct dc_state *new_state, unsigned int i)
{
	unsigned int planes = new_state->stream_status[i].plane_count;
	const struct pipe_ctx *cur, *new;
	struct dc_state_facts facts;
	unsigned int j;

	(void)dc;
	if (planes < 1 || planes > 2)
		return false;
	for (j = 0; j < MAX_PIPES; j++) {
		cur = &current_state->res_ctx.pipe_ctx[j];
		new = &new_state->res_ctx.pipe_ctx[j];
		if (new->stream != new_state->streams[i] || !cur->stream)
			continue;
		if (!pipe_assigned_to_stream(new, cur->stream) ||
				!pipe_opp_identical(cur, new) ||
				(pipe_has_plane(cur) && (!pipe_has_plane(new) ||
				!pipe_plane_resources_identical(cur, new))))
			return false;
	}
	dc_state_facts_derive(new_state, &facts);
	return facts.global.blend_tree[i].dpp_pipe_count == planes;
}

static bool check_same_otg(const struct dc *dc,
		const struct dc_state *current_state,
		const struct dc_state *new_state, unsigned int i)
{
	const struct pipe_ctx *cur = dcn401_otg_master(current_state,
			new_state->streams[i]);
	const struct pipe_ctx *new = dcn401_otg_master(new_state,
			new_state->streams[i]);

	(void)dc;
	return cur && new && cur->stream_res.tg && new->stream_res.tg &&
			cur->stream_res.tg->inst == new->stream_res.tg->inst;
}

static bool check_new_plane_blocks(const struct dc *dc,
		const struct dc_state *current_state,
		const struct dc_state *new_state, unsigned int i)
{
	struct dc_state_facts facts;

	(void)current_state;
	(void)dc;
	dc_state_facts_derive(new_state, &facts);
	return facts.pipe.count &&
			dc_state_facts_all_pipe(&facts, (uint8_t)i,
			DC_TRAIT_MATCH_ANY,
			DC_TRAIT_MATCH(DC_PIPE_TRAIT_PLANE |
			DC_PIPE_TRAIT_PLANE_RESOURCES, 0));
}

static bool check_pool_funcs(const struct dc *dc,
		const struct dc_state *current_state,
		const struct dc_state *new_state)
{
	(void)current_state;
	(void)new_state;
	return dc->res_pool->funcs && dc->res_pool->hubbub->funcs;
}

/* dcn401 programs DET by segments only. */
static bool check_det_by_segments(const struct dc *dc,
		const struct dc_state *current_state,
		const struct dc_state *new_state)
{
	(void)current_state;
	(void)new_state;
	return !dc->res_pool->hubbub->funcs->program_det_size;
}

/* The update always emits the two triple-buffer calls DC1 makes with it. */
static bool check_triple_buffer(const struct dc *dc,
		const struct dc_state *current_state,
		const struct dc_state *new_state)
{
	(void)current_state;
	(void)new_state;
	return dc->debug.enable_tri_buf;
}

/* With sanity_checks DC1 adds p-state verification the update lacks. */
static bool check_no_sanity_checks(const struct dc *dc,
		const struct dc_state *current_state,
		const struct dc_state *new_state)
{
	(void)current_state;
	(void)new_state;
	return !dc->debug.sanity_checks;
}

static bool check_no_pipe_wait(const struct dc *dc,
		const struct dc_state *current_state,
		const struct dc_state *new_state, unsigned int i)
{
	struct dc_state_facts facts;

	(void)current_state;
	(void)dc;
	dc_state_facts_derive(new_state, &facts);
	return facts.pipe.count && !dc_state_facts_any_pipe(&facts, (uint8_t)i,
			DC_TRAIT_MATCH(DC_PIPE_TRAIT_WAIT, 0));
}

/* dcn20_blank_pixel_data does nothing while a test pattern is on. */
static bool check_no_test_pattern(const struct dc *dc,
		const struct dc_state *current_state,
		const struct dc_state *new_state, unsigned int i)
{
	const struct dc_stream_state *stream = new_state->streams[i];

	(void)dc;
	(void)current_state;
	return !stream->link->test_pattern_enabled &&
			stream->test_pattern.type == DP_TEST_PATTERN_VIDEO_MODE;
}

/* With force_dpg_enable DC1 unblanks to colour squares, not video. */
static bool check_no_forced_dpg(const struct dc *dc,
		const struct dc_state *current_state,
		const struct dc_state *new_state)
{
	(void)current_state;
	(void)new_state;
	(void)dc;
	return true;
}

/* dcn20_blank_pixel_data sets the ABM pipe on unblank when there is one. */
static bool check_no_abm_pipe(const struct dc *dc,
		const struct dc_state *current_state,
		const struct dc_state *new_state, unsigned int i)
{
	struct dc_state_facts facts;

	(void)current_state;
	(void)dc;
	dc_state_facts_derive(new_state, &facts);
	return facts.pipe.count && !dc_state_facts_any_pipe(&facts, (uint8_t)i,
			DC_TRAIT_MATCH(DC_PIPE_TRAIT_ABM, 0));
}

/* enable_plane programs the system aperture when VM is valid. */
static bool check_no_vm_aperture(const struct dc *dc,
		const struct dc_state *current_state,
		const struct dc_state *new_state)
{
	(void)current_state;
	(void)new_state;
	return !dc->vm_pa_config.valid;
}

/* enable_plane sets the flip interrupt when the plane asks for one. */
static bool check_no_flip_int(const struct dc *dc,
		const struct dc_state *current_state,
		const struct dc_state *new_state, unsigned int i)
{
	struct pipe_ctx *dpp_pipes[MAX_PIPES];
	int j, n = resource_get_dpp_pipes_for_stream(new_state->streams[i],
			(struct resource_context *)&new_state->res_ctx,
			dpp_pipes);

	(void)dc;
	(void)current_state;
	if (!n)
		return false;
	for (j = 0; j < n; j++)
		if (dpp_pipes[j]->plane_state->flip_int_enabled)
			return false;
	return true;
}

/* The update bypasses the plane gamut remap. */
static bool check_no_plane_gamut_remap(const struct dc *dc,
		const struct dc_state *current_state,
		const struct dc_state *new_state, unsigned int i)
{
	struct pipe_ctx *dpp_pipes[MAX_PIPES];
	int j, n = resource_get_dpp_pipes_for_stream(new_state->streams[i],
			(struct resource_context *)&new_state->res_ctx,
			dpp_pipes);

	(void)dc;
	(void)current_state;
	if (!n)
		return false;
	for (j = 0; j < n; j++)
		if (dpp_pipes[j]->plane_state->gamut_remap_matrix.enable_remap)
			return false;
	return true;
}

/* The update bypasses the stream gamut remap. */
static bool check_no_stream_gamut_remap(const struct dc *dc,
		const struct dc_state *current_state,
		const struct dc_state *new_state, unsigned int i)
{
	(void)dc;
	(void)current_state;
	return !new_state->streams[i]->gamut_remap_matrix.enable_remap;
}

/* The update sets the default output CSC. */
static bool check_no_output_csc(const struct dc *dc,
		const struct dc_state *current_state,
		const struct dc_state *new_state, unsigned int i)
{
	(void)dc;
	(void)current_state;
	return !new_state->streams[i]->csc_color_matrix.enable_adjustment;
}

/* The update programs the surface and its address without DCC. */
static bool check_no_dcc(const struct dc *dc,
		const struct dc_state *current_state,
		const struct dc_state *new_state, unsigned int i)
{
	struct dc_state_facts facts;

	(void)current_state;
	(void)dc;
	dc_state_facts_derive(new_state, &facts);
	return facts.pipe.count &&
			dc_state_facts_all_pipe(&facts, (uint8_t)i, DC_TRAIT_MATCH_ANY,
			DC_TRAIT_MATCH(DC_PIPE_TRAIT_PLANE, 0)) &&
			!dc_state_facts_any_plane(&facts, (uint8_t)i,
			DC_TRAIT_MATCH(DC_PLANE_TRAIT_DCC, 0));
}

/* The update programs a single graphics address, not stereo or video. */
static bool check_graphics_address(const struct dc *dc,
		const struct dc_state *current_state,
		const struct dc_state *new_state, unsigned int i)
{
	struct dc_state_facts facts;

	(void)current_state;
	(void)dc;
	dc_state_facts_derive(new_state, &facts);
	return facts.pipe.count &&
			dc_state_facts_all_pipe(&facts, (uint8_t)i, DC_TRAIT_MATCH_ANY,
			DC_TRAIT_MATCH(DC_PIPE_TRAIT_PLANE, 0)) &&
			dc_state_facts_all_plane(&facts, (uint8_t)i, DC_TRAIT_MATCH_ANY,
			DC_TRAIT_MATCH(DC_PLANE_TRAIT_GRAPHICS_ADDRESS, 0));
}

/* DC1 programs triple buffering and the flip only for a queued flip. */
static bool check_no_immediate_flip(const struct dc *dc,
		const struct dc_state *current_state,
		const struct dc_state *new_state, unsigned int i)
{
	struct dc_state_facts facts;

	(void)current_state;
	(void)dc;
	dc_state_facts_derive(new_state, &facts);
	return facts.pipe.count &&
			dc_state_facts_all_pipe(&facts, (uint8_t)i, DC_TRAIT_MATCH_ANY,
			DC_TRAIT_MATCH(DC_PIPE_TRAIT_PLANE, 0)) &&
			!dc_state_facts_any_plane(&facts, (uint8_t)i,
			DC_TRAIT_MATCH(DC_PLANE_TRAIT_FLIP_IMMEDIATE, 0));
}

/*
 * DC1 waits for the DCC meta data to propagate before an immediate flip of
 * a DCC surface. The flip does not emit that wait.
 */
static bool check_no_immediate_dcc_flip(const struct dc *dc,
		const struct dc_state *current_state,
		const struct dc_state *new_state, unsigned int i)
{
	struct dc_state_facts facts;

	(void)current_state;
	(void)dc;
	dc_state_facts_derive(new_state, &facts);
	return !dc_state_facts_any_plane(&facts, (uint8_t)i,
			DC_TRAIT_MATCH(DC_PLANE_TRAIT_FLIP_IMMEDIATE |
			DC_PLANE_TRAIT_DCC, 0));
}

/*
 * DC1 translates a distributed-points curve into a LUT while it programs
 * the plane. The update programs only the predefined and bypass curves.
 */
static bool check_no_degamma_curve(const struct dc *dc,
		const struct dc_state *current_state,
		const struct dc_state *new_state, unsigned int i)
{
	struct dc_state_facts facts;

	(void)current_state;
	(void)dc;
	dc_state_facts_derive(new_state, &facts);
	return facts.pipe.count &&
			dc_state_facts_all_pipe(&facts, (uint8_t)i, DC_TRAIT_MATCH_ANY,
			DC_TRAIT_MATCH(DC_PIPE_TRAIT_PLANE, 0)) &&
			!dc_state_facts_any_plane(&facts, (uint8_t)i,
			DC_TRAIT_MATCH(DC_PLANE_TRAIT_DEGAMMA_CURVE, 0));
}

/* dcn401_set_mcm_luts then programs every MCM LUT off. */
static bool check_no_mcm_luts(const struct dc *dc,
		const struct dc_state *current_state,
		const struct dc_state *new_state, unsigned int i)
{
	struct dc_state_facts facts;

	(void)current_state;

	(void)dc;
	dc_state_facts_derive(new_state, &facts);
	return facts.pipe.count &&
			dc_state_facts_all_pipe(&facts, (uint8_t)i, DC_TRAIT_MATCH_ANY,
			DC_TRAIT_MATCH(DC_PIPE_TRAIT_PLANE, 0)) &&
			!dc_state_facts_any_plane(&facts, (uint8_t)i,
			DC_TRAIT_MATCH(DC_PLANE_TRAIT_MCM_LUTS, 0));
}

static bool check_no_shaper_curve(const struct dc *dc,
		const struct dc_state *current_state,
		const struct dc_state *new_state, unsigned int i)
{
	const struct dc_transfer_func *shaper = new_state->streams[i]->func_shaper;

	(void)dc;
	(void)current_state;
	return !shaper || shaper->type != TF_TYPE_DISTRIBUTED_POINTS;
}

static bool check_no_stream_3dlut(const struct dc *dc,
		const struct dc_state *current_state,
		const struct dc_state *new_state, unsigned int i)
{
	const struct dc_3dlut *lut3d = new_state->streams[i]->lut3d_func;

	(void)dc;
	(void)current_state;
	return !lut3d || !lut3d->state.bits.initialized;
}

static bool check_no_regamma_curve(const struct dc *dc,
		const struct dc_state *current_state,
		const struct dc_state *new_state, unsigned int i)
{
	(void)dc;
	(void)current_state;
	return new_state->streams[i]->out_transfer_func.type !=
			TF_TYPE_DISTRIBUTED_POINTS;
}

static bool check_no_cursor(const struct dc *dc,
		const struct dc_state *current_state,
		const struct dc_state *new_state, unsigned int i)
{
	(void)dc;
	(void)current_state;
	return !new_state->streams[i]->cursor_attributes.address.quad_part;
}

static bool check_dsc_odm_kept(const struct dc *dc,
		const struct dc_state *current_state,
		const struct dc_state *new_state, unsigned int i)
{
	(void)dc;
	return !new_state->streams[i]->timing.flags.DSC ||
			dcn401_same_opp_heads(current_state, new_state,
			new_state->streams[i]);
}

static bool check_no_dsc_change(const struct dc *dc,
		const struct dc_state *current_state,
		const struct dc_state *new_state, unsigned int i)
{
	(void)dc;
	(void)current_state;
	return !new_state->streams[i]->update_flags.bits.dsc_changed;
}

/*
 * The checks follow the update in the order it programs the pipe. Each one
 * rejects a state for which DC1 would make a call the update does not emit.
 */
#define CHECK_UPDATE(name, msg) \
	do { \
		if (!check_##name(dc, current_state, new_state, i)) { \
			dcn401_commit_check_failed(dc, msg); \
			return BLS_BUILD_ERROR_UNSUPPORTED_STATE_UPDATE; \
		} \
	} while (0)

#define CHECK_UPDATE_RESOURCE(name, msg) \
	do { \
		if (!check_##name(dc, current_state, new_state, i)) { \
			dcn401_commit_check_failed(dc, msg); \
			return BLS_BUILD_ERROR_RESOURCE_MAPPING; \
		} \
	} while (0)

/* The updated stream: the one named, else the state's only stream. */

static bool check_no_subvp(const struct dc *dc,
		const struct dc_state *current_state,
		const struct dc_state *new_state, unsigned int i)
{
	(void)dc;
	(void)current_state;
	return new_state->stream_status[i].mall_stream_config.type ==
			SUBVP_NONE;
}

/*
 * DC1 sends dirty rects to DMUB with PSR, Replay or an ABM level, and
 * takes the DMUB HW lock around the flip with Replay or HWFQ.
 */
static bool check_no_dmub_work(const struct dc *dc,
		const struct dc_state *current_state,
		const struct dc_state *new_state, unsigned int i)
{
	const struct dc_stream_state *stream = new_state->streams[i];
	const struct dc_link *link = stream->link;

	(void)current_state;
	(void)dc;
	return link->psr_settings.psr_version == DC_PSR_VERSION_UNSUPPORTED &&
			!link->replay_settings.config.replay_supported &&
			!link->replay_settings.replay_feature_enabled &&
			!stream->abm_level;
}

/*
 * Each stream update flag adds a step: cursor, info frame, dither,
 * gamut remap, output CSC, output transfer function and others.
 */
static bool check_no_stream_update_flags(const struct dc *dc,
		const struct dc_state *current_state,
		const struct dc_state *new_state, unsigned int i)
{
	(void)dc;
	(void)current_state;
	return !new_state->streams[i]->update_flags.raw;
}

/*
 * Any other plane update bit adds a step to the flip. A plane without an
 * address update would still get HUBP_UPDATE_PLANE_ADDR, which DC1 skips,
 * so every plane of the stream flips. DC1 hands an offloaded flip to HWFQ.
 * With triple-buffer flips, the pipe lock is not a TG_LOCK leaf.
 */
static bool check_address_only_planes(const struct dc *dc,
		const struct dc_state *current_state,
		const struct dc_state *new_state, unsigned int i)
{
	struct pipe_ctx *dpp_pipes[MAX_PIPES];
	const struct dc_plane_state *plane;
	int j, n;

	(void)dc;
	(void)current_state;
	if (!new_state->stream_status[i].plane_count)
		return false;
	n = resource_get_dpp_pipes_for_stream(new_state->streams[i],
			(struct resource_context *)&new_state->res_ctx,
			dpp_pipes);
	if (n <= 0)
		return false;
	for (j = 0; j < n; j++) {
		plane = dpp_pipes[j]->plane_state;
		if (!plane || !dpp_pipes[j]->plane_res.hubp)
			return false;
		if (!dc_check_address_only_update(plane->update_bits) ||
				plane->triplebuffer_flips)
			return false;
	}
	return true;
}

static bool dcn401_pipe_on_either(const struct dc_state *current_state,
		const struct dc_state *new_state, unsigned int j,
		const struct dc_stream_state *stream)
{
	return dcn401_pipe_on_stream(&current_state->res_ctx.pipe_ctx[j],
			stream) ||
			dcn401_pipe_on_stream(&new_state->res_ctx.pipe_ctx[j],
			stream);
}

/* A pipe of the stream changes its blocks, its plane or its DET. */
static bool dcn401_is_hardware_remapped(
		const struct dc_state_update_flags *flags,
		const struct dc_state *current_state,
		const struct dc_state *new_state,
		const struct dc_stream_state *stream)
{
	const struct dc_state_pipe_flags *cur, *new;
	unsigned int j;

	if (!flags || !stream)
		return true;
	for (j = 0; j < MAX_PIPES; j++) {
		if (!dcn401_pipe_on_either(current_state, new_state, j, stream))
			continue;
		cur = &flags->cur_pipes[j];
		new = &flags->new_pipes[j];
		if (cur->enabled != new->enabled ||
				cur->has_plane != new->has_plane ||
				cur->det_size != new->det_size)
			return true;
	}
	return false;
}

/*
 * dc_core flags a stream change, or a plane change other than its
 * address, on a pipe of the stream.
 */
static bool dcn401_are_pipe_configs_changed(
		const struct dc_state_update_flags *flags,
		const struct dc_state *new_state,
		const struct dc_stream_state *stream)
{
	struct pipe_update_bits bits;
	int i = dcn401_stream_index(new_state, stream);
	unsigned int j;

	if (!flags || i < 0 || i >= MAX_STREAMS || flags->streams[i].raw)
		return true;
	for (j = 0; j < MAX_PIPES; j++) {
		if (!dcn401_pipe_on_stream(&new_state->res_ctx.pipe_ctx[j],
				stream))
			continue;
		bits = flags->new_pipes[j].plane;
		bits.addr_update = 0;
		if (dc_pipe_update_bits_is_any_set(&bits))
			return true;
	}
	return false;
}

/*
 * Each check rejects a state for which DC1 would make a call the flip
 * does not emit.
 */
static enum bls_builder_result dcn401_check_flip(const struct dc *dc,
		const struct dc_state *current_state,
		const struct dc_state *new_state, unsigned int i)
{
	CHECK_UPDATE(no_subvp, "subvp is set");
	CHECK_UPDATE(no_dmub_work, "psr, replay, abm or hwfq needs dmub");
	CHECK_UPDATE(no_stream_update_flags, "stream update flags are set");
	CHECK_UPDATE(address_only_planes,
			"a plane of the stream has no address-only update");
	CHECK_CONDITION(triple_buffer, "triple buffer is disabled");
	CHECK_UPDATE(no_immediate_dcc_flip, "immediate flip of a dcc surface");
	CHECK_UPDATE(no_mcm_luts, "an mcm lut is enabled");
	return BLS_BUILD_SUCCESS;
}

static const struct dc_stream_state *dcn401_updated_stream(
		const struct dc_state *new_state,
		const struct dc_stream_state *stream)
{
	if (!stream && new_state->stream_count == 1)
		return new_state->streams[0];
	return stream;
}

static enum bls_builder_result dcn401_check_seamless_update_support(
		const struct dc *dc, const struct dc_state *current_state,
		const struct dc_state *new_state,
		const struct dc_state_update_flags *update_flags,
		const struct dc_stream_state *stream)
{
	enum bls_builder_result result;
	int i;

	if (!dc || !current_state || !new_state || !update_flags)
		return BLS_BUILD_ERROR_UNSUPPORTED_STATE_UPDATE;
	i = dcn401_stream_index(new_state,
			dcn401_updated_stream(new_state, stream));
	if (i < 0)
		return BLS_BUILD_ERROR_UNSUPPORTED_STATE_UPDATE;

	result = dcn401_check_dc_support(dc);
	if (result != BLS_BUILD_SUCCESS)
		return result;

	result = dcn401_check_stream_support(dc, current_state, NULL);
	if (result != BLS_BUILD_SUCCESS)
		return result;
	result = dcn401_check_stream_support(dc, NULL, new_state);
	if (result != BLS_BUILD_SUCCESS)
		return result;

	CHECK_UPDATE_FLAGS(streams_kept,
			"a stream is not kept, or another stream changes");
	if (!dcn401_is_hardware_remapped(update_flags, current_state,
			new_state, new_state->streams[i]) &&
			!dcn401_are_pipe_configs_changed(update_flags, new_state,
			new_state->streams[i]))
		return dcn401_check_flip(dc, current_state, new_state,
				(unsigned int)i);
	/* Without a new state, the update can only flip. */
	if (current_state == new_state) {
		dcn401_commit_check_failed(dc,
				"state is kept and the update is not a flip");
		return BLS_BUILD_ERROR_UNSUPPORTED_STATE_UPDATE;
	}
	return dcn401_check_stream_update(dc, current_state, new_state, i);
}

bool dcn401_stream_kept(const struct dc *dc,
		const struct dc_state *current_state,
		const struct dc_state *new_state,
		const struct dc_stream_state *stream)
{
	int i = dcn401_stream_index(new_state, stream);

	if (i < 0 || dcn401_stream_index(current_state, stream) < 0)
		return false;
	return dcn401_stream_unchanged(current_state, new_state, stream) ||
			dcn401_check_stream_update(dc, current_state, new_state,
			(unsigned int)i) == BLS_BUILD_SUCCESS;
}

enum bls_builder_result dcn401_check_stream_update(const struct dc *dc,
		const struct dc_state *current_state,
		const struct dc_state *new_state, unsigned int i)
{
	CHECK_UPDATE(pipes_kept_or_free,
			"a pipe moves, or the stream has no or too many planes");
	CHECK_UPDATE(same_otg, "otg changes");
	CHECK_UPDATE_RESOURCE(new_plane_blocks, "plane is missing hubp or dpp");
	CHECK_RESOURCE(pool_funcs, "resource pool or hubbub has no funcs");
	CHECK_CONDITION(det_by_segments, "hubbub programs det size");

	/* Under the lock, before the pipe is programmed. */
	CHECK_CONDITION(triple_buffer, "triple buffer is disabled");
	CHECK_CONDITION(no_sanity_checks, "sanity checks are enabled");
	CHECK_UPDATE(no_pipe_wait, "pipe wait is required");

	/* Unblank / enable_plane: only the plane-add path emits these. */
	CHECK_UPDATE(no_test_pattern, "test pattern is set");
	CHECK_CONDITION(no_forced_dpg, "dpg is forced");
	CHECK_UPDATE(no_abm_pipe, "abm is set");
	CHECK_CONDITION(no_vm_aperture, "vm system aperture is valid");
	CHECK_UPDATE(no_flip_int, "flip interrupt is enabled");

	/* update_dchubp_dpp. */
	CHECK_UPDATE(no_plane_gamut_remap, "plane gamut remap is set");
	CHECK_UPDATE(no_stream_gamut_remap, "stream gamut remap is set");
	CHECK_UPDATE(no_output_csc, "output csc is set");
	CHECK_UPDATE(no_dcc, "dcc is enabled");
	CHECK_UPDATE(graphics_address, "address is not graphics");
	CHECK_UPDATE(no_immediate_flip, "flip is immediate");

	/* Input, MCM and output transfer functions. */
	CHECK_UPDATE(no_degamma_curve, "plane degamma is distributed points");
	CHECK_UPDATE(no_mcm_luts, "an mcm lut is enabled");
	CHECK_UPDATE(no_shaper_curve, "shaper is distributed points");
	CHECK_UPDATE(no_stream_3dlut, "stream 3dlut is set");
	CHECK_UPDATE(no_regamma_curve, "regamma is distributed points");

	/* Not programmed by this update. */
	CHECK_UPDATE(no_cursor, "cursor is set");
	CHECK_UPDATE(no_dsc_change, "dsc changes");
	CHECK_UPDATE(dsc_odm_kept, "odm changes on a dsc stream");
	return BLS_BUILD_SUCCESS;
}

/*
 * Net effect: dcn401_prepare_bandwidth without FAMS2, SubVP or DC-mode
 * softmax.
 */
static const struct dcn401_commit_step
prepare_bandwidth[] = {
	{ .func = CLK_MGR_UPDATE_CLOCKS_FOR_STATE,
	  .meta.clk_mgr_update_clocks_for_state.safe_to_lower = false,
	  .meta.skip_if.only_addresses_changed = true },
	{ .func = HUBBUB_PROGRAM_WATERMARKS,
	  .meta.hubbub_program_watermarks.safe_to_lower = false,
	  .meta.skip_if.only_addresses_changed = true },
	{ .func = HUBBUB_PROGRAM_ARBITER,
	  .meta.hubbub_program_arbiter.safe_to_lower = false,
	  .meta.skip_if.only_addresses_changed = true },
	{ .func = HUBBUB_PROGRAM_COMPBUF_SEGMENTS,
	  .meta.hubbub_program_compbuf_segments.safe_to_lower = false,
	  .meta.skip_if.only_addresses_changed = true },
};

/*
 * Net effect: hwss_process_outstanding_hw_updates on the current state,
 * which commit_planes_for_stream runs while optimized_required is set.
 * The update disconnects its removed pipes itself, so no MPCC disconnect
 * is pending.
 */
static const struct dcn401_commit_step preamble[] = {
	{ .func = TG_WAIT_FOR_ALL_PENDING_UPDATES,
	  .meta.skip_if.optimized_not_required = true,
	  .meta.skip_if.only_addresses_changed = true },
	{ .func = TG_WAIT_ODM_DOUBLEBUFFER_PENDING_CLEAR,
	  .meta.skip_if.optimized_not_required = true,
	  .meta.skip_if.only_addresses_changed = true },
	{ .func = OPP_WAIT_FOR_BLANK_COMPLETE,
	  .meta.skip_if.optimized_not_required = true,
	  .meta.skip_if.only_addresses_changed = true },
};

/* Net effect: dcn401_program_outstanding_updates on the current state. */
static const struct dcn401_commit_step global_preamble[] = {
	{ .func = HUBBUB_PROGRAM_COMPBUF_SEGMENTS,
	  .meta.hubbub_program_compbuf_segments.safe_to_lower = true,
	  .meta.hubbub_program_compbuf_segments.use_current_state_size = true,
	  .meta.skip_if.optimized_not_required = true,
	  .meta.skip_if.only_addresses_changed = true },
};

/*
 * Net effect: hwss_wait_for_outstanding_hw_updates on the current state,
 * which a full update runs before it takes the pipe lock.
 */
static const struct dcn401_commit_step pending[] = {
	{ .func = TG_WAIT_FOR_ALL_PENDING_UPDATES,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true },
	{ .func = TG_WAIT_ODM_DOUBLEBUFFER_PENDING_CLEAR,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true },
	{ .func = OPP_WAIT_FOR_BLANK_COMPLETE,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true },
};

/*
 * After the waits, the head adds the plane. Each table runs once per
 * stream, on the OTG master of the new state, and is named for the DC1
 * call it replaces in commit_planes_for_stream and dcn401_program_pipe.
 *
 * Pipe lock: the two triple-buffer offs, from commit_planes_for_stream and
 * dcn401_program_front_end_for_ctx, then the forced p-state and delay for
 * the first HUBP.
 */
static const struct dcn401_commit_step lock[] = {
	{ .func = TG_LOCK,
	  .meta.skip_if.stream_unchanged = true, .meta.tg_lock.lock = true },
};

static const struct dcn401_commit_step dpp_lock[] = {
	{ .func = HUBP_PROGRAM_TRIPLEBUFFER,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true },
	{ .func = HUBP_PROGRAM_TRIPLEBUFFER,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true },
};

static const struct dcn401_commit_step first_hubp[] = {
	{ .func = HUBBUB_FORCE_PSTATE_CHANGE_CONTROL,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.hubbub_force_pstate_change_control.enable = true },
	{ .func = DC_UDELAY,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true },
};

/*
 * blank_pixel_data (unblank) on each ODM slice, dcn401_program_tg and
 * update_odm. First enable of the HUBP/DPP only.
 */
static const struct dcn401_commit_step opp_unblank[] = {
	{ .func = OPP_SET_DISP_PATTERN_GENERATOR,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.opp_set_disp_pattern_generator.unblank = true,
	  .meta.skip_if.pipe_deltas.hubp_dpp_already_enabled = true },
};

static const struct dcn401_commit_step global_sync[] = {
	{ .func = TG_PROGRAM_GLOBAL_SYNC,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.skip_if.pipe_deltas.hubp_dpp_already_enabled = true },
	{ .func = TG_WAIT_FOR_STATE,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.skip_if.pipe_deltas.hubp_dpp_already_enabled = true },
	{ .func = TG_SET_VTG_PARAMS,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.skip_if.pipe_deltas.hubp_dpp_already_enabled = true },
	{ .func = TG_SETUP_VERTICAL_INTERRUPT2,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.skip_if.pipe_deltas.hubp_dpp_already_enabled = true },
	{ .func = OPTC_SET_ODM_COMBINE,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.skip_if.pipe_deltas.hubp_dpp_already_enabled = true,
	  .meta.skip_if.pipe_deltas.odm_kept = true,
	  .meta.skip_if.pipe_deltas_all = true },
};

static const struct dcn401_commit_step opp_odm[] = {
	{ .func = OPP_PIPE_CLOCK_CONTROL,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.skip_if.pipe_deltas.hubp_dpp_already_enabled = true,
	  .meta.skip_if.pipe_deltas.odm_kept = true,
	  .meta.skip_if.pipe_deltas_all = true },
	{ .func = OPP_PROGRAM_LEFT_EDGE_EXTRA_PIXEL,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.skip_if.pipe_deltas.hubp_dpp_already_enabled = true,
	  .meta.skip_if.pipe_deltas.odm_kept = true,
	  .meta.skip_if.pipe_deltas_all = true },
};

static const struct dcn401_commit_step dsc[] = {
	{ .func = DCCG_SET_DTO_DSCCLK,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.skip_if.no_dsc = true,
	  .meta.skip_if.pipe_deltas.hubp_dpp_already_enabled = true,
	  .meta.skip_if.pipe_deltas.odm_kept = true,
	  .meta.skip_if.pipe_deltas_all = true },
	{ .func = DSC_SET_CONFIG,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.skip_if.no_dsc = true,
	  .meta.skip_if.pipe_deltas.hubp_dpp_already_enabled = true,
	  .meta.skip_if.pipe_deltas.odm_kept = true,
	  .meta.skip_if.pipe_deltas_all = true },
	{ .func = DSC_ENABLE,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.skip_if.no_dsc = true,
	  .meta.skip_if.pipe_deltas.hubp_dpp_already_enabled = true,
	  .meta.skip_if.pipe_deltas.odm_kept = true,
	  .meta.skip_if.pipe_deltas_all = true },
};

static const struct dcn401_commit_step optc_dsc[] = {
	{ .func = TG_SET_DSC_CONFIG, .meta.tg_set_dsc_config.enable = true,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.skip_if.no_dsc = true,
	  .meta.skip_if.pipe_deltas.hubp_dpp_already_enabled = true,
	  .meta.skip_if.pipe_deltas.odm_kept = true,
	  .meta.skip_if.pipe_deltas_all = true },
};

/* enable_plane, then the watermark propagate and the DET segments. */
/* Ungate and clock the HUBP and DPP of a pipe brought up. */
static const struct dcn401_commit_step ungate_hw[] = {
	{ .func = DC_IP_REQUEST_STATUS,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.skip_if.pipe_deltas.hubp_dpp_already_enabled = true,
	  .meta.skip_if.no_ip_request = true },
	{ .func = DC_IP_REQUEST_CNTL,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.dc_ip_request_cntl.enable = true,
	  .meta.skip_if.pipe_deltas.hubp_dpp_already_enabled = true,
	  .meta.skip_if.no_ip_request = true },
	{ .func = HUBP_PG_CONTROL,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.hubp_pg_control.power_on = true,
	  .meta.skip_if.pipe_deltas.hubp_dpp_already_enabled = true },
	{ .func = DC_IP_REQUEST_CNTL,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.dc_ip_request_cntl.enable = false,
	  .meta.skip_if.pipe_deltas.hubp_dpp_already_enabled = true,
	  .meta.skip_if.no_ip_request = true },
	{ .func = HUBP_CLK_CNTL,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.hubp_clk_cntl.enable = true,
	  .meta.skip_if.pipe_deltas.hubp_dpp_already_enabled = true },
	{ .func = HUBP_INIT,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.skip_if.pipe_deltas.hubp_dpp_already_enabled = true },
	{ .func = OPP_PIPE_CLOCK_CONTROL,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.skip_if.pipe_deltas.hubp_dpp_already_enabled = true },
	{ .func = HUBBUB_FORCE_WM_PROPAGATE_TO_PIPES,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.skip_if.pipe_deltas.hubp_dpp_already_enabled = true },
};

/* The DET, then update_dchubp_dpp up to the DPP bias and scale. */
static const struct dcn401_commit_step setup_pipe_1[] = {
	{ .func = HUBP_PROGRAM_DET_SEGMENTS,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.hubp_program_det_segments.allocate = true,
	  .meta.skip_if.pipe_deltas.hubp_dpp_already_enabled = true,
	  .meta.skip_if.pipe_deltas.det_unchanged = true,
	  .meta.skip_if.pipe_deltas_all = true },
	/*
	 * update_dchubp_dpp. First enable runs the whole table. A reconfigure
	 * skips the steps that only bring the HUBP/DPP up, and programs the
	 * scaler and viewport only when scaling or position changed. The MPCC is
	 * removed when the OPP tree already holds one.
	 */
	{ .func = DPP_DPPCLK_CONTROL,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.dpp_dppclk_control.enable = true,
	  .meta.skip_if.pipe_deltas.hubp_dpp_already_enabled = true },
	{ .func = DCCG_UPDATE_DPP_DTO,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.skip_if.pipe_deltas.hubp_dpp_already_enabled = true },
	{ .func = HUBP_VTG_SEL,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.skip_if.pipe_deltas.hubp_dpp_already_enabled = true },
	{ .func = HUBP_SETUP2,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.skip_if.pipe_deltas.hubp_dpp_already_enabled = true },
	{ .func = HUBP_SET_UNBOUNDED_REQUESTING,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.skip_if.pipe_deltas.hubp_dpp_already_enabled = true },
	{ .func = HUBP_SETUP_INTERDEPENDENT2,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.skip_if.pipe_deltas.hubp_dpp_already_enabled = true },
	{ .func = DPP_SETUP_DPP,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true },
	{ .func = DPP_SET_CURSOR_MATRIX,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true },
	{ .func = DPP_PROGRAM_BIAS_AND_SCALE,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true },
};

/* Remove and insert the MPCC of the plane. */
static const struct dcn401_commit_step reconfigure_mpc[] = {
	{ .func = MPC_REMOVE_MPCC,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.skip_if.opp_tree_empty = true },
	/* insert_plane programs the blending; no update_blending follows. */
	{ .func = MPC_INSERT_PLANE,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true },
	{ .func = MPC_UPDATE_VISUAL_CONFIRM,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true },
};

/* The scaler, viewport, MCACHE, gamut remap and surface config. */
static const struct dcn401_commit_step setup_pipe_2[] = {
	{ .func = DPP_SET_SCALER,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.skip_if.scaling_unchanged = true },
	{ .func = HUBP_MEM_PROGRAM_VIEWPORT,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.skip_if.scaling_unchanged = true },
	{ .func = HUBP_PROGRAM_MCACHE_ID,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true },
	{ .func = MPC_SET_GAMUT_REMAP_BYPASS,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.mpc_set_gamut_remap_bypass.block_id =
			MPCC_MCM_FIRST_GAMUT_REMAP },
	{ .func = MPC_SET_GAMUT_REMAP_BYPASS,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.mpc_set_gamut_remap_bypass.block_id =
			MPCC_MCM_SECOND_GAMUT_REMAP },
	{ .func = MPC_SET_GAMUT_REMAP_BYPASS,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.mpc_set_gamut_remap_bypass.block_id = MPCC_OGAM_GAMUT_REMAP },
	{ .func = MPC_POWER_ON_MPC_MEM_PWR,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true },
	{ .func = MPC_SET_OCSC_DEFAULT,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true },
	{ .func = HUBP_PROGRAM_SURFACE_CONFIG,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true },
};

/*
 * The plane address. On a flip, also the GSL and triple buffer of
 * commit_planes_for_stream_fast; a new or reconfigured plane skips them.
 */
static const struct dcn401_commit_step program_flip[] = {
	{ .func = HUBP_SET_FLIP_CONTROL_GSL,
	  .meta.only_if.hardware_not_remapped = true,
	  .meta.only_if.pipe_configs_not_changed = true,
	  .meta.skip_if.no_addr_update = true },
	{ .func = HUBP_PROGRAM_TRIPLEBUFFER,
	  .meta.only_if.hardware_not_remapped = true,
	  .meta.only_if.pipe_configs_not_changed = true,
	  .meta.skip_if.no_addr_update = true },
	{ .func = HUBP_UPDATE_PLANE_ADDR,
	  .meta.skip_if.stream_unchanged = true },
};

/* Unblank, then the transfer functions and the OPP format. */
static const struct dcn401_commit_step setup_pipe_3[] = {
	{ .func = HUBP_SET_BLANK,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.hubp_set_blank.unblank = true,
	  .meta.skip_if.pipe_deltas.hubp_dpp_already_enabled = true },
	/* set_hdr_multiplier, the input and MCM transfer functions, the
	 * output transfer function and the OPP format. First enable only.
	 */
	{ .func = DPP_SET_HDR_MULTIPLIER,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.skip_if.pipe_deltas.hubp_dpp_already_enabled = true },
	{ .func = DPP_SET_PRE_DEGAM,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.skip_if.pipe_deltas.hubp_dpp_already_enabled = true },
	{ .func = DPP_PROGRAM_GAMCOR_LUT,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.skip_if.pipe_deltas.hubp_dpp_already_enabled = true },
	{ .func = MPC_SET_MOVABLE_CM_LOCATION,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.skip_if.pipe_deltas.hubp_dpp_already_enabled = true },
	{ .func = MPC_PROGRAM_LUT_MODE,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.mpc_program_lut_mode.id = MCM_LUT_1DLUT,
	  .meta.skip_if.pipe_deltas.hubp_dpp_already_enabled = true },
	{ .func = MPC_PROGRAM_LUT_MODE,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.mpc_program_lut_mode.id = MCM_LUT_SHAPER,
	  .meta.skip_if.pipe_deltas.hubp_dpp_already_enabled = true },
	{ .func = MPC_PROGRAM_LUT_MODE,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.mpc_program_lut_mode.id = MCM_LUT_3DLUT,
	  .meta.skip_if.pipe_deltas.hubp_dpp_already_enabled = true },
	{ .func = HUBP_PROGRAM_3DLUT_FL_CONFIG,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.skip_if.pipe_deltas.hubp_dpp_already_enabled = true },
	{ .func = HUBP_SET_3DLUT_FL,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.skip_if.pipe_deltas.hubp_dpp_already_enabled = true },
	{ .func = MPC_SET_OUTPUT_GAMMA,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.skip_if.pipe_deltas.hubp_dpp_already_enabled = true },
	{ .func = OPP_SET_DYN_EXPANSION,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.skip_if.pipe_deltas.hubp_dpp_already_enabled = true },
	{ .func = OPP_PROGRAM_FMT,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.skip_if.pipe_deltas.hubp_dpp_already_enabled = true },
};

static const struct dcn401_stage enable_plane[] = {
	{ ungate_hw, ARRAY_SIZE(ungate_hw) },
	{ setup_pipe_1, ARRAY_SIZE(setup_pipe_1) },
	{ reconfigure_mpc, ARRAY_SIZE(reconfigure_mpc) },
	{ setup_pipe_2, ARRAY_SIZE(setup_pipe_2) },
	{ program_flip, ARRAY_SIZE(program_flip) },
	{ setup_pipe_3, ARRAY_SIZE(setup_pipe_3) },
};

/*
 * The pipe unlock, then dcn401_post_unlock_program_front_end: the
 * flip-pending wait, the p-state release and the MALL selection. Last,
 * the manual trigger.
 */
static const struct dcn401_commit_step unlock[] = {
	{ .func = TG_LOCK,
	  .meta.skip_if.stream_unchanged = true, .meta.tg_lock.lock = false },
};

static const struct dcn401_commit_step dpp_flip[] = {
	{ .func = HUBP_WAIT_FLIP_PENDING,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true },
};

static const struct dcn401_commit_step pstate[] = {
	{ .func = HUBBUB_FORCE_PSTATE_CHANGE_CONTROL,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true },
};

static const struct dcn401_commit_step dpp_mall[] = {
	{ .func = HUBP_UPDATE_MALL_SEL,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.hubp_update_mall_sel.from_new_state = true },
};

/* A changed ODM layout takes effect before the update returns. */
static const struct dcn401_commit_step odm_wait[] = {
	{ .func = TG_WAIT_ODM_DOUBLEBUFFER_PENDING_CLEAR,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.only_addresses_changed = true,
	  .meta.skip_if.pipe_deltas.odm_kept = true },
};

static const struct dcn401_commit_step trigger[] = {
	{ .func = OPTC_PROGRAM_MANUAL_TRIGGER,
	  .meta.skip_if.stream_unchanged = true,
	  .meta.skip_if.no_manual_trigger = true },
};

/*
 * The waits and the bandwidth raise, then the updated stream only.
 * skip_if drops the steps a kept pipe or ODM layout does not need, so
 * every transition is the same table. Each DPP pipe runs every
 * enable_plane stage before the next pipe, top pipe first, so the top
 * MPCC is inserted before the bottom one. A flip runs only the lock,
 * program_flip, the unlock and the trigger.
 */
static const struct dcn401_sub_sequence bls_update_head[] = {
	{ .flags = DCN401_CURRENT_STATE | DCN401_PER_STREAM_PER_OTG_MASTER,
	  .steps = preamble,
	  .count = ARRAY_SIZE(preamble) },
	{ .flags = DCN401_NEW_STATE,
	  .steps = global_preamble,
	  .count = ARRAY_SIZE(global_preamble) },
	{ .flags = DCN401_NEW_STATE,
	  .steps = prepare_bandwidth,
	  .count = ARRAY_SIZE(prepare_bandwidth) },
};

/* The front end of one stream, which a commit also runs for a kept stream. */
static const struct dcn401_sub_sequence bls_stream_update[] = {
	{ .flags = DCN401_CURRENT_STATE | DCN401_PER_STREAM_PER_OTG_MASTER,
	  .steps = pending,
	  .count = ARRAY_SIZE(pending) },
	{ .flags = DCN401_NEW_STATE | DCN401_PER_STREAM_PER_OTG_MASTER,
	  .steps = lock,
	  .count = ARRAY_SIZE(lock) },
	{ .flags = DCN401_NEW_STATE | DCN401_PER_STREAM_PER_DPP_PIPE,
	  .steps = dpp_lock,
	  .count = ARRAY_SIZE(dpp_lock) },
	{ .flags = DCN401_CURRENT_STATE | DCN401_PER_STREAM_PER_DPP_PIPE,
	  .steps = dcn401_disconnect,
	  .count = ARRAY_SIZE(dcn401_disconnect) },
	{ .flags = DCN401_NEW_STATE | DCN401_PER_STREAM_PER_OTG_MASTER,
	  .steps = first_hubp,
	  .count = ARRAY_SIZE(first_hubp) },
	{ .flags = DCN401_NEW_STATE | DCN401_PER_STREAM_PER_OPP_HEAD,
	  .steps = opp_unblank,
	  .count = ARRAY_SIZE(opp_unblank) },
	{ .flags = DCN401_NEW_STATE | DCN401_PER_STREAM_PER_OTG_MASTER,
	  .steps = global_sync,
	  .count = ARRAY_SIZE(global_sync) },
	{ .flags = DCN401_NEW_STATE | DCN401_PER_STREAM_PER_OPP_HEAD,
	  .steps = opp_odm,
	  .count = ARRAY_SIZE(opp_odm) },
	{ .flags = DCN401_NEW_STATE | DCN401_PER_STREAM_PER_OPP_HEAD,
	  .steps = dsc,
	  .count = ARRAY_SIZE(dsc) },
	{ .flags = DCN401_NEW_STATE | DCN401_PER_STREAM_PER_OTG_MASTER,
	  .steps = optc_dsc,
	  .count = ARRAY_SIZE(optc_dsc) },
	{ .flags = DCN401_NEW_STATE | DCN401_PER_STREAM_PER_DPP_PIPE,
	  .stages = enable_plane,
	  .stage_count = ARRAY_SIZE(enable_plane) },
	{ .flags = DCN401_NEW_STATE | DCN401_PER_STREAM_PER_OTG_MASTER,
	  .steps = unlock,
	  .count = ARRAY_SIZE(unlock) },
	{ .flags = DCN401_CURRENT_STATE | DCN401_PER_STREAM_PER_DPP_PIPE,
	  .steps = dcn401_power_down,
	  .count = ARRAY_SIZE(dcn401_power_down) },
	{ .flags = DCN401_NEW_STATE | DCN401_PER_STREAM_PER_DPP_PIPE,
	  .steps = dpp_flip,
	  .count = ARRAY_SIZE(dpp_flip) },
	{ .flags = DCN401_NEW_STATE | DCN401_PER_STREAM_PER_OTG_MASTER,
	  .steps = pstate,
	  .count = ARRAY_SIZE(pstate) },
	{ .flags = DCN401_NEW_STATE | DCN401_PER_STREAM_PER_DPP_PIPE,
	  .steps = dpp_mall,
	  .count = ARRAY_SIZE(dpp_mall) },
	{ .flags = DCN401_NEW_STATE | DCN401_PER_STREAM_PER_OTG_MASTER,
	  .steps = odm_wait,
	  .count = ARRAY_SIZE(odm_wait) },
	{ .flags = DCN401_NEW_STATE | DCN401_PER_STREAM_PER_OTG_MASTER,
	  .steps = trigger,
	  .count = ARRAY_SIZE(trigger) },
};

void dcn401_add_stream_update(struct block_sequence_state *sequence,
		const struct dcn401_commit_step_args *args)
{
	DCN401_ADD_SUB_SEQUENCES(sequence, args, bls_stream_update);
}

static enum bls_builder_result dcn401_build_seamless_update(
		struct bls_builder_declarative_params *params)
{
	struct dcn401_commit_step_args state_args;
	struct block_sequence_state head;
	enum bls_builder_result result;

	if (!params)
		return BLS_BUILD_ERROR_UNSUPPORTED_STATE_UPDATE;
	result = dcn401_check_seamless_update_support(params->dc,
			params->current_state, params->new_state,
			params->update_flags, params->stream);
	if (result != BLS_BUILD_SUCCESS)
		return result;

	dcn401_init_and_unpack_params(params, &state_args, &head);
	state_args.stream = dcn401_updated_stream(params->new_state,
			params->stream);
	state_args.hardware_remapped = dcn401_is_hardware_remapped(
			params->update_flags, params->current_state,
			params->new_state, state_args.stream);
	state_args.pipe_configs_changed = dcn401_are_pipe_configs_changed(
			params->update_flags, params->new_state, state_args.stream);
	DCN401_ADD_SUB_SEQUENCES(&head, &state_args, bls_update_head);
	dcn401_add_stream_update(&head, &state_args);

	return BLS_BUILD_SUCCESS;
}

static bool dcn401_seamless_update_check_capability(
		const struct bls_builder_check_capability_params *params)
{
	return params && dcn401_check_seamless_update_support(params->dc,
			params->current_state, params->new_state,
			params->update_flags, params->stream) ==
			BLS_BUILD_SUCCESS;
}

const struct bls_builder *dcn401_seamless_update_builder(void)
{
	static const struct bls_builder builder = {
		.name = DCN_DECL_SEAMLESS_UPDATE,
		.kind = BLS_BUILDER_DECLARATIVE,
		.check_capability = dcn401_seamless_update_check_capability,
		.build.declarative = dcn401_build_seamless_update,
	};

	return &builder;
}
