/*
 * Copyright 2023 Advanced Micro Devices, Inc.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE COPYRIGHT HOLDER(S) OR AUTHOR(S) BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 *
 * Authors: AMD
 *
 */
#include "dc_types.h"
#include "core_types.h"
#include "core_status.h"
#include "dc.h"
#include "dc_state.h"
#include "dc_state_priv.h"
#include "dc_stream_priv.h"
#include "dc_plane_priv.h"

#include "dm_services.h"
#include "resource.h"
#include "link_enc_cfg.h"

#if defined(CONFIG_DRM_AMD_DC_FP)
#include "dml2_wrapper/dml2_wrapper.h"
#include "dml2_wrapper/dml2_internal_types.h"
#endif

#define DC_LOGGER \
	dc->ctx->logger
#define DC_LOGGER_INIT(logger)

/* Private dc_state helper functions */
static bool dc_state_track_phantom_stream(struct dc_state *state,
		struct dc_stream_state *phantom_stream)
{
	if (state->phantom_stream_count >= MAX_PHANTOM_PIPES)
		return false;

	state->phantom_streams[state->phantom_stream_count++] = phantom_stream;

	return true;
}

static bool dc_state_untrack_phantom_stream(struct dc_state *state, struct dc_stream_state *phantom_stream)
{
	bool res = false;
	int i;

	/* first find phantom stream in the dc_state */
	for (i = 0; i < state->phantom_stream_count; i++) {
		if (state->phantom_streams[i] == phantom_stream) {
			state->phantom_streams[i] = NULL;
			res = true;
			break;
		}
	}

	/* failed to find stream in state */
	if (!res)
		return res;

	/* trim back phantom streams */
	state->phantom_stream_count--;
	for (; i < state->phantom_stream_count; i++)
		state->phantom_streams[i] = state->phantom_streams[i + 1];

	return res;
}

static bool dc_state_is_phantom_stream_tracked(struct dc_state *state, struct dc_stream_state *phantom_stream)
{
	int i;

	for (i = 0; i < state->phantom_stream_count; i++) {
		if (state->phantom_streams[i] == phantom_stream)
			return true;
	}

	return false;
}

static bool dc_state_track_phantom_plane(struct dc_state *state,
		struct dc_plane_state *phantom_plane)
{
	if (state->phantom_plane_count >= MAX_PHANTOM_PIPES)
		return false;

	state->phantom_planes[state->phantom_plane_count++] = phantom_plane;

	return true;
}

static bool dc_state_untrack_phantom_plane(struct dc_state *state, struct dc_plane_state *phantom_plane)
{
	bool res = false;
	int i;

	/* first find phantom plane in the dc_state */
	for (i = 0; i < state->phantom_plane_count; i++) {
		if (state->phantom_planes[i] == phantom_plane) {
			state->phantom_planes[i] = NULL;
			res = true;
			break;
		}
	}

	/* failed to find plane in state */
	if (!res)
		return res;

	/* trim back phantom planes */
	state->phantom_plane_count--;
	for (; i < state->phantom_plane_count; i++)
		state->phantom_planes[i] = state->phantom_planes[i + 1];

	return res;
}

static bool dc_state_is_phantom_plane_tracked(struct dc_state *state, struct dc_plane_state *phantom_plane)
{
	int i;

	for (i = 0; i < state->phantom_plane_count; i++) {
		if (state->phantom_planes[i] == phantom_plane)
			return true;
	}

	return false;
}

static void dc_state_copy_internal(struct dc_state *dst_state, struct dc_state *src_state)
{
	int i, j;

	memcpy(dst_state, src_state, sizeof(struct dc_state));

	for (i = 0; i < MAX_PIPES; i++) {
		struct pipe_ctx *cur_pipe = &dst_state->res_ctx.pipe_ctx[i];

		if (cur_pipe->top_pipe)
			cur_pipe->top_pipe =  &dst_state->res_ctx.pipe_ctx[cur_pipe->top_pipe->pipe_idx];

		if (cur_pipe->bottom_pipe)
			cur_pipe->bottom_pipe = &dst_state->res_ctx.pipe_ctx[cur_pipe->bottom_pipe->pipe_idx];

		if (cur_pipe->prev_odm_pipe)
			cur_pipe->prev_odm_pipe =  &dst_state->res_ctx.pipe_ctx[cur_pipe->prev_odm_pipe->pipe_idx];

		if (cur_pipe->next_odm_pipe)
			cur_pipe->next_odm_pipe = &dst_state->res_ctx.pipe_ctx[cur_pipe->next_odm_pipe->pipe_idx];
	}

	/* retain phantoms */
	for (i = 0; i < dst_state->phantom_stream_count; i++)
		dc_stream_retain(dst_state->phantom_streams[i]);

	for (i = 0; i < dst_state->phantom_plane_count; i++)
		dc_plane_state_retain(dst_state->phantom_planes[i]);

	/* retain streams and planes */
	for (i = 0; i < dst_state->stream_count; i++) {
		dc_stream_retain(dst_state->streams[i]);
		for (j = 0; j < dst_state->stream_status[i].plane_count; j++)
			dc_plane_state_retain(
					dst_state->stream_status[i].plane_states[j]);
	}

}

static void init_state(struct dc *dc, struct dc_state *state)
{
	/* Each context must have their own instance of VBA and in order to
	 * initialize and obtain IP and SOC the base DML instance from DC is
	 * initially copied into every context
	 */
	memcpy(&state->bw_ctx.dml, &dc->dml, sizeof(struct display_mode_lib));
}

/* Public dc_state functions */
struct dc_state *dc_state_create(struct dc *dc, struct dc_state_create_params *params)
{
	struct dc_state *state;

	state = kvzalloc_obj(struct dc_state);

	if (!state)
		return NULL;

	init_state(dc, state);
	dc_state_construct(dc, state);
	state->power_source = params ? params->power_source : DC_POWER_SOURCE_AC;

#ifdef CONFIG_DRM_AMD_DC_FP
	bool status;

	if (dc->debug.using_dml2) {
		DC_FP_START();
		status = dml2_create(dc, &dc->dml2_options, &state->bw_ctx.dml2);
		DC_FP_END();

		if (!status) {
			dc_state_release(state);
			return NULL;
		}

		if (dc->caps.dcmode_power_limits_present) {
			bool dc_power_status;

			DC_FP_START();
			dc_power_status = dml2_create(dc, &dc->dml2_dc_power_options, &state->bw_ctx.dml2_dc_power_source);
			DC_FP_END();

			if (!dc_power_status) {
				dc_state_release(state);
				return NULL;
			}
		}

	}
#endif // CONFIG_DRM_AMD_DC_FP
	kref_init(&state->refcount);

	return state;
}

void dc_state_copy(struct dc_state *dst_state, struct dc_state *src_state)
{
	struct kref refcount = dst_state->refcount;
#ifdef CONFIG_DRM_AMD_DC_FP
	struct dml2_context *dst_dml2 = dst_state->bw_ctx.dml2;
	struct dml2_context *dst_dml2_dc_power_source = dst_state->bw_ctx.dml2_dc_power_source;
#endif

	dc_state_copy_internal(dst_state, src_state);

#ifdef CONFIG_DRM_AMD_DC_FP
	dst_state->bw_ctx.dml2 = dst_dml2;
	if (src_state->bw_ctx.dml2) {
		DC_FP_START();
		dml2_copy(dst_state->bw_ctx.dml2, src_state->bw_ctx.dml2);
		DC_FP_END();
	}

	dst_state->bw_ctx.dml2_dc_power_source = dst_dml2_dc_power_source;

	if (src_state->bw_ctx.dml2_dc_power_source) {
		DC_FP_START();
		dml2_copy(dst_state->bw_ctx.dml2_dc_power_source, src_state->bw_ctx.dml2_dc_power_source);
		DC_FP_END();
	}
#endif // CONFIG_DRM_AMD_DC_FP
	/* context refcount should not be overridden */
	dst_state->refcount = refcount;
}

struct dc_state *dc_state_create_copy(struct dc_state *src_state)
{
	struct dc_state *new_state;

	new_state = kvmalloc_obj(struct dc_state);
	if (!new_state)
		return NULL;

	dc_state_copy_internal(new_state, src_state);

#ifdef CONFIG_DRM_AMD_DC_FP
	bool status;

	new_state->bw_ctx.dml2 = NULL;
	new_state->bw_ctx.dml2_dc_power_source = NULL;

	if (src_state->bw_ctx.dml2) {
		DC_FP_START();
		status = dml2_create_copy(&new_state->bw_ctx.dml2, src_state->bw_ctx.dml2);
		DC_FP_END();

		if (!status) {
			dc_state_release(new_state);
			return NULL;
		}
	}


	if (src_state->bw_ctx.dml2_dc_power_source) {
		DC_FP_START();
		status = dml2_create_copy(&new_state->bw_ctx.dml2_dc_power_source,
					  src_state->bw_ctx.dml2_dc_power_source);
		DC_FP_END();

		if (!status) {
			dc_state_release(new_state);
			return NULL;
		}
	}
#endif // CONFIG_DRM_AMD_DC_FP
	kref_init(&new_state->refcount);

	return new_state;
}

void dc_state_copy_current(struct dc *dc, struct dc_state *dst_state)
{
	dc_state_copy(dst_state, dc->current_state);
}

struct dc_state *dc_state_create_current_copy(struct dc *dc)
{
	return dc_state_create_copy(dc->current_state);
}

void dc_state_construct(struct dc *dc, struct dc_state *state)
{
	state->clk_mgr = dc->clk_mgr;

	/* Initialise DIG link encoder resource tracking variables. */
	if (dc->res_pool)
		link_enc_cfg_init(dc, state);
}

void dc_state_destruct(struct dc_state *state)
{
	int i, j;

	for (i = 0; i < state->stream_count; i++) {
		for (j = 0; j < state->stream_status[i].plane_count; j++)
			dc_plane_state_release(
					state->stream_status[i].plane_states[j]);

		state->stream_status[i].plane_count = 0;
		dc_stream_release(state->streams[i]);
		state->streams[i] = NULL;
	}
	state->stream_count = 0;

	/* release tracked phantoms */
	for (i = 0; i < state->phantom_stream_count; i++) {
		dc_stream_release(state->phantom_streams[i]);
		state->phantom_streams[i] = NULL;
	}
	state->phantom_stream_count = 0;

	for (i = 0; i < state->phantom_plane_count; i++) {
		dc_plane_state_release(state->phantom_planes[i]);
		state->phantom_planes[i] = NULL;
	}
	state->phantom_plane_count = 0;

	memset(state->probes, 0, sizeof(state->probes));
	memset(state->probe_status, 0, sizeof(state->probe_status));
	state->probe_count = 0;

	state->stream_mask = 0;
	memset(&state->res_ctx, 0, sizeof(state->res_ctx));
	memset(&state->pp_display_cfg, 0, sizeof(state->pp_display_cfg));
	memset(&state->dcn_bw_vars, 0, sizeof(state->dcn_bw_vars));
	state->clk_mgr = NULL;
	memset(&state->bw_ctx.bw, 0, sizeof(state->bw_ctx.bw));
	memset(state->block_sequence, 0, sizeof(state->block_sequence));
	state->block_sequence_steps = 0;
	memset(state->dc_dmub_cmd, 0, sizeof(state->dc_dmub_cmd));
	state->dmub_cmd_count = 0;
	memset(&state->perf_params, 0, sizeof(state->perf_params));
}

void dc_state_retain(struct dc_state *state)
{
	kref_get(&state->refcount);
}

static void dc_state_free(struct kref *kref)
{
	struct dc_state *state = container_of(kref, struct dc_state, refcount);

	dc_state_destruct(state);

#ifdef CONFIG_DRM_AMD_DC_FP
	DC_FP_START();
	dml2_destroy(state->bw_ctx.dml2);
	state->bw_ctx.dml2 = 0;

	dml2_destroy(state->bw_ctx.dml2_dc_power_source);
	state->bw_ctx.dml2_dc_power_source = 0;
	DC_FP_END();
#endif

	kvfree(state);
}

void dc_state_release(struct dc_state *state)
{
	if (state != NULL)
		kref_put(&state->refcount, dc_state_free);
}
/*
 * dc_state_add_stream() - Add a new dc_stream_state to a dc_state.
 */
enum dc_status dc_state_add_stream(
		const struct dc *dc,
		struct dc_state *state,
		struct dc_stream_state *stream)
{
	(void)dc;
	enum dc_status res;

	DC_LOGGER_INIT(dc->ctx->logger);

	if (state->stream_count >= dc->res_pool->timing_generator_count) {
		DC_LOG_WARNING("Max streams reached, can't add stream %p !\n", stream);
		return DC_ERROR_UNEXPECTED;
	}

	state->streams[state->stream_count] = stream;
	dc_stream_retain(stream);
	state->stream_count++;

	res = resource_add_otg_master_for_stream_output(
			state, dc->res_pool, stream);
	if (res != DC_OK)
		DC_LOG_WARNING("Adding stream %p to context failed with err %d!\n", stream, res);

	return res;
}

/*
 * dc_state_remove_stream() - Remove a stream from a dc_state.
 */
enum dc_status dc_state_remove_stream(
		const struct dc *dc,
		struct dc_state *state,
		struct dc_stream_state *stream)
{
	int i;
	struct pipe_ctx *del_pipe = resource_get_otg_master_for_stream(
			&state->res_ctx, stream);

	if (!del_pipe) {
		dm_error("Pipe not found for stream %p !\n", stream);
		return DC_ERROR_UNEXPECTED;
	}

	resource_update_pipes_for_stream_with_slice_count(state,
			dc->current_state, dc->res_pool, stream, 1);
	resource_remove_otg_master_for_stream_output(
			state, dc->res_pool, stream);

	for (i = 0; i < state->stream_count; i++)
		if (state->streams[i] == stream)
			break;

	if (state->streams[i] != stream) {
		dm_error("Context doesn't have stream %p !\n", stream);
		return DC_ERROR_UNEXPECTED;
	}

	dc_stream_release(state->streams[i]);
	state->stream_count--;

	/* Trim back arrays */
	for (; i < state->stream_count; i++) {
		state->streams[i] = state->streams[i + 1];
		state->stream_status[i] = state->stream_status[i + 1];
	}

	state->streams[state->stream_count] = NULL;
	memset(
			&state->stream_status[state->stream_count],
			0,
			sizeof(state->stream_status[0]));

	return DC_OK;
}

static void remove_mpc_combine_for_stream(const struct dc *dc,
		struct dc_state *new_ctx,
		const struct dc_state *cur_ctx,
		struct dc_stream_status *status)
{
	int i;

	for (i = 0; i < status->plane_count; i++)
		resource_update_pipes_for_plane_with_slice_count(
				new_ctx, cur_ctx, dc->res_pool,
				status->plane_states[i], 1);
}

bool dc_state_add_plane(
		const struct dc *dc,
		struct dc_stream_state *stream,
		struct dc_plane_state *plane_state,
		struct dc_state *state)
{
	struct resource_pool *pool = dc->res_pool;
	struct pipe_ctx *otg_master_pipe;
	struct dc_stream_status *stream_status = NULL;
	bool added = false;
	int odm_slice_count;
	int i;

	stream_status = dc_state_get_stream_status(state, stream);
	otg_master_pipe = resource_get_otg_master_for_stream(
			&state->res_ctx, stream);
	if (stream_status == NULL) {
		dm_error("Existing stream not found; failed to attach surface!\n");
		goto out;
	} else if (stream_status->plane_count == MAX_SURFACES) {
		dm_error("Surface: can not attach plane_state %p! Maximum is: %d\n",
				plane_state, MAX_SURFACES);
		goto out;
	} else if (!otg_master_pipe) {
		goto out;
	}

	added = resource_append_dpp_pipes_for_plane_composition(state,
			dc->current_state, pool, otg_master_pipe, plane_state);

	if (!added) {
		/* try to remove MPC combine to free up pipes */
		for (i = 0; i < state->stream_count; i++)
			remove_mpc_combine_for_stream(dc, state,
					dc->current_state,
					&state->stream_status[i]);
		added = resource_append_dpp_pipes_for_plane_composition(state,
					dc->current_state, pool,
					otg_master_pipe, plane_state);
	}

	if (!added) {
		/* try to decrease ODM slice count gradually to free up pipes */
		odm_slice_count = resource_get_odm_slice_count(otg_master_pipe);
		for (i = odm_slice_count - 1; i > 0; i--) {
			resource_update_pipes_for_stream_with_slice_count(state,
					dc->current_state, dc->res_pool, stream,
					i);
			added = resource_append_dpp_pipes_for_plane_composition(
					state,
					dc->current_state, pool,
					otg_master_pipe, plane_state);
			if (added)
				break;
		}
	}

	if (added) {
		stream_status->plane_states[stream_status->plane_count] =
				plane_state;
		stream_status->plane_count++;
		dc_plane_state_retain(plane_state);
	}

out:
	return added;
}

bool dc_state_remove_plane(
		const struct dc *dc,
		struct dc_stream_state *stream,
		struct dc_plane_state *plane_state,
		struct dc_state *state)
{
	int i;
	struct dc_stream_status *stream_status = NULL;
	struct resource_pool *pool = dc->res_pool;

	if (!plane_state)
		return true;

	for (i = 0; i < state->stream_count; i++)
		if (state->streams[i] == stream) {
			stream_status = &state->stream_status[i];
			break;
		}

	if (stream_status == NULL) {
		dm_error("Existing stream not found; failed to remove plane.\n");
		return false;
	}

	resource_remove_dpp_pipes_for_plane_composition(
			state, pool, plane_state);

	for (i = 0; i < stream_status->plane_count; i++) {
		if (stream_status->plane_states[i] == plane_state) {
			dc_plane_state_release(stream_status->plane_states[i]);
			break;
		}
	}

	if (i == stream_status->plane_count) {
		dm_error("Existing plane_state not found; failed to detach it!\n");
		return false;
	}

	stream_status->plane_count--;

	/* Start at the plane we've just released, and move all the planes one index forward to "trim" the array */
	for (; i < stream_status->plane_count; i++)
		stream_status->plane_states[i] = stream_status->plane_states[i + 1];

	stream_status->plane_states[stream_status->plane_count] = NULL;

	return true;
}

/**
 * dc_state_rem_all_planes_for_stream - Remove planes attached to the target stream.
 *
 * @dc: Current dc state.
 * @stream: Target stream, which we want to remove the attached plans.
 * @state: context from which the planes are to be removed.
 *
 * Return:
 * Return true if DC was able to remove all planes from the target
 * stream, otherwise, return false.
 */
bool dc_state_rem_all_planes_for_stream(
		const struct dc *dc,
		struct dc_stream_state *stream,
		struct dc_state *state)
{
	int i, old_plane_count;
	struct dc_stream_status *stream_status = NULL;
	struct dc_plane_state *del_planes[MAX_SURFACES] = { 0 };

	for (i = 0; i < state->stream_count; i++)
		if (state->streams[i] == stream) {
			stream_status = &state->stream_status[i];
			break;
		}

	if (stream_status == NULL) {
		dm_error("Existing stream %p not found!\n", stream);
		return false;
	}

	old_plane_count = stream_status->plane_count;

	for (i = 0; i < old_plane_count; i++)
		del_planes[i] = stream_status->plane_states[i];

	for (i = 0; i < old_plane_count; i++)
		if (!dc_state_remove_plane(dc, stream, del_planes[i], state))
			return false;

	return true;
}

bool dc_state_add_all_planes_for_stream(
		const struct dc *dc,
		struct dc_stream_state *stream,
		struct dc_plane_state * const *plane_states,
		int plane_count,
		struct dc_state *state)
{
	int i;
	bool result = true;

	for (i = 0; i < plane_count; i++)
		if (!dc_state_add_plane(dc, stream, plane_states[i], state)) {
			result = false;
			break;
		}

	return result;
}

/* Private dc_state functions */

/**
 * dc_state_get_status - Unified status readback for dc_state.
 * @status:  output object populated per options->types
 * @options: selects source state, status classes to fill, and optional filters
 *
 * Return: DC_OK on success, DC_ERROR_UNEXPECTED if options or state is NULL.
 */
enum dc_status dc_state_get_status(struct dc_state_status *status,
		const struct dc_get_status_options *options)
{
	uint8_t i;

	if (!status || !options || !options->state)
		return DC_ERROR_UNEXPECTED;

	if (options->types & DC_GET_STATUS_STREAM) {
		status->stream_count = 0;
		for (i = 0; i < options->state->stream_count; i++) {
			if (options->stream &&
					options->stream != options->state->streams[i])
				continue;
			status->stream_status[status->stream_count++] =
					&options->state->stream_status[i];
		}
	}

	if (options->types & DC_GET_STATUS_PROBE) {
		status->probe_count = 0;
		for (i = 0; i < options->state->probe_count; i++) {
			if (options->probe &&
					options->probe->type != options->state->probes[i].type)
				continue;
			status->probe_status[status->probe_count++] =
					&options->state->probe_status[i];
		}
	}

	return DC_OK;
}

/**
 * dc_state_get_stream_status - Shim for dc_state_get_status.
 * @state:  state to search
 * @stream: stream to find status for
 *
 * Return: pointer to the matching dc_stream_status, or NULL if not found.
 */
struct dc_stream_status *dc_state_get_stream_status(
		struct dc_state *state,
		const struct dc_stream_state *stream)
{
	struct dc_state_status status = {};
	struct dc_get_status_options options = {
		.state  = state,
		.types  = DC_GET_STATUS_STREAM,
		.stream = stream,
	};

	if (dc_state_get_status(&status, &options) != DC_OK)
		return NULL;

	return status.stream_count > 0 ? status.stream_status[0] : NULL;
}

enum mall_stream_type dc_state_get_pipe_subvp_type(const struct dc_state *state,
		const struct pipe_ctx *pipe_ctx)
{
	return dc_state_get_stream_subvp_type(state, pipe_ctx->stream);
}

enum mall_stream_type dc_state_get_stream_subvp_type(const struct dc_state *state,
		const struct dc_stream_state *stream)
{
	int i;

	enum mall_stream_type type = SUBVP_NONE;

	for (i = 0; i < state->stream_count; i++) {
		if (state->streams[i] == stream) {
			type = state->stream_status[i].mall_stream_config.type;
			break;
		}
	}

	return type;
}

struct dc_stream_state *dc_state_get_paired_subvp_stream(const struct dc_state *state,
		const struct dc_stream_state *stream)
{
	int i;

	struct dc_stream_state *paired_stream = NULL;

	for (i = 0; i < state->stream_count; i++) {
		if (state->streams[i] == stream) {
			paired_stream = state->stream_status[i].mall_stream_config.paired_stream;
			break;
		}
	}

	return paired_stream;
}

struct dc_stream_state *dc_state_create_phantom_stream(const struct dc *dc,
		struct dc_state *state,
		struct dc_stream_state *main_stream)
{
	struct dc_stream_state *phantom_stream;

	DC_LOGGER_INIT(dc->ctx->logger);

	phantom_stream = dc_create_stream_for_sink(main_stream->sink);

	if (!phantom_stream) {
		DC_LOG_ERROR("Failed to allocate phantom stream.\n");
		return NULL;
	}

	/* track phantom stream in dc_state */
	dc_state_track_phantom_stream(state, phantom_stream);

	phantom_stream->is_phantom = true;
	phantom_stream->signal = SIGNAL_TYPE_VIRTUAL;
	phantom_stream->dpms_off = true;

	return phantom_stream;
}

void dc_state_release_phantom_stream(const struct dc *dc,
		struct dc_state *state,
		struct dc_stream_state *phantom_stream)
{
	DC_LOGGER_INIT(dc->ctx->logger);

	if (!dc_state_untrack_phantom_stream(state, phantom_stream)) {
		DC_LOG_ERROR("Failed to free phantom stream %p in dc state %p.\n", phantom_stream, state);
		return;
	}

	dc_stream_release(phantom_stream);
}

struct dc_plane_state *dc_state_create_phantom_plane(const struct dc *dc,
		struct dc_state *state,
		struct dc_plane_state *main_plane)
{
	(void)main_plane;
	struct dc_plane_state *phantom_plane = dc_create_plane_state(dc);

	DC_LOGGER_INIT(dc->ctx->logger);

	if (!phantom_plane) {
		DC_LOG_ERROR("Failed to allocate phantom plane.\n");
		return NULL;
	}

	/* track phantom inside dc_state */
	dc_state_track_phantom_plane(state, phantom_plane);

	phantom_plane->is_phantom = true;

	return phantom_plane;
}

void dc_state_release_phantom_plane(const struct dc *dc,
		struct dc_state *state,
		struct dc_plane_state *phantom_plane)
{
	DC_LOGGER_INIT(dc->ctx->logger);

	if (!dc_state_untrack_phantom_plane(state, phantom_plane)) {
		DC_LOG_ERROR("Failed to free phantom plane %p in dc state %p.\n", phantom_plane, state);
		return;
	}

	dc_plane_state_release(phantom_plane);
}

/* add phantom streams to context and generate correct meta inside dc_state */
enum dc_status dc_state_add_phantom_stream(const struct dc *dc,
		struct dc_state *state,
		struct dc_stream_state *phantom_stream,
		struct dc_stream_state *main_stream)
{
	struct dc_stream_status *main_stream_status;
	struct dc_stream_status *phantom_stream_status;
	enum dc_status res = dc_state_add_stream(dc, state, phantom_stream);

	/* check if stream is tracked */
	if (res == DC_OK && !dc_state_is_phantom_stream_tracked(state, phantom_stream)) {
		/* stream must be tracked if added to state */
		dc_state_track_phantom_stream(state, phantom_stream);
	}

	/* setup subvp meta */
	main_stream_status = dc_state_get_stream_status(state, main_stream);
	if (main_stream_status) {
		main_stream_status->mall_stream_config.type = SUBVP_MAIN;
		main_stream_status->mall_stream_config.paired_stream = phantom_stream;
	}

	phantom_stream_status = dc_state_get_stream_status(state, phantom_stream);
	if (phantom_stream_status) {
		phantom_stream_status->mall_stream_config.type = SUBVP_PHANTOM;
		phantom_stream_status->mall_stream_config.paired_stream = main_stream;
		phantom_stream_status->mall_stream_config.subvp_limit_cursor_size = false;
		phantom_stream_status->mall_stream_config.cursor_size_limit_subvp = false;
	}

	dc_state_set_stream_subvp_cursor_limit(main_stream, state, true);

	return res;
}

enum dc_status dc_state_remove_phantom_stream(const struct dc *dc,
		struct dc_state *state,
		struct dc_stream_state *phantom_stream)
{
	struct dc_stream_status *main_stream_status = NULL;
	struct dc_stream_status *phantom_stream_status;

	/* reset subvp meta */
	phantom_stream_status = dc_state_get_stream_status(state, phantom_stream);
	if (phantom_stream_status) {
		main_stream_status = dc_state_get_stream_status(state, phantom_stream_status->mall_stream_config.paired_stream);
		phantom_stream_status->mall_stream_config.type = SUBVP_NONE;
		phantom_stream_status->mall_stream_config.paired_stream = NULL;
	}

	if (main_stream_status) {
		main_stream_status->mall_stream_config.type = SUBVP_NONE;
		main_stream_status->mall_stream_config.paired_stream = NULL;
	}

	/* remove stream from state */
	return dc_state_remove_stream(dc, state, phantom_stream);
}

bool dc_state_add_phantom_plane(
		const struct dc *dc,
		struct dc_stream_state *phantom_stream,
		struct dc_plane_state *phantom_plane,
		struct dc_state *state)
{
	bool res = dc_state_add_plane(dc, phantom_stream, phantom_plane, state);

	/* check if stream is tracked */
	if (res && !dc_state_is_phantom_plane_tracked(state, phantom_plane)) {
		/* stream must be tracked if added to state */
		dc_state_track_phantom_plane(state, phantom_plane);
	}

	return res;
}

bool dc_state_remove_phantom_plane(
		const struct dc *dc,
		struct dc_stream_state *phantom_stream,
		struct dc_plane_state *phantom_plane,
		struct dc_state *state)
{
	return dc_state_remove_plane(dc, phantom_stream, phantom_plane, state);
}

bool dc_state_rem_all_phantom_planes_for_stream(
		const struct dc *dc,
		struct dc_stream_state *phantom_stream,
		struct dc_state *state,
		bool should_release_planes)
{
	int i, old_plane_count;
	struct dc_stream_status *stream_status = NULL;
	struct dc_plane_state *del_planes[MAX_SURFACES] = { 0 };

	for (i = 0; i < state->stream_count; i++)
		if (state->streams[i] == phantom_stream) {
			stream_status = &state->stream_status[i];
			break;
		}

	if (stream_status == NULL) {
		dm_error("Existing stream %p not found!\n", phantom_stream);
		return false;
	}

	old_plane_count = stream_status->plane_count;

	for (i = 0; i < old_plane_count; i++)
		del_planes[i] = stream_status->plane_states[i];

	for (i = 0; i < old_plane_count; i++) {
		if (!dc_state_remove_plane(dc, phantom_stream, del_planes[i], state))
			return false;
		if (should_release_planes)
			dc_state_release_phantom_plane(dc, state, del_planes[i]);
	}

	return true;
}

bool dc_state_add_all_phantom_planes_for_stream(
		const struct dc *dc,
		struct dc_stream_state *phantom_stream,
		struct dc_plane_state * const *phantom_planes,
		int plane_count,
		struct dc_state *state)
{
	return dc_state_add_all_planes_for_stream(dc, phantom_stream, phantom_planes, plane_count, state);
}

bool dc_state_remove_phantom_streams_and_planes(
	const struct dc *dc,
	struct dc_state *state)
{
	unsigned int i;
	bool removed_phantom = false;
	struct dc_stream_state *phantom_stream = NULL;

	for (i = 0; i < dc->res_pool->pipe_count; i++) {
		struct pipe_ctx *pipe = &state->res_ctx.pipe_ctx[i];

		if (pipe->plane_state && pipe->stream && dc_state_get_pipe_subvp_type(state, pipe) == SUBVP_PHANTOM) {
			phantom_stream = pipe->stream;

			dc_state_rem_all_phantom_planes_for_stream(dc, phantom_stream, state, false);
			dc_state_remove_phantom_stream(dc, state, phantom_stream);
			removed_phantom = true;
		}
	}
	return removed_phantom;
}

void dc_state_release_phantom_streams_and_planes(
		const struct dc *dc,
		struct dc_state *state)
{
	unsigned int phantom_count;
	struct dc_stream_state *phantom_streams[MAX_PHANTOM_PIPES];
	struct dc_plane_state *phantom_planes[MAX_PHANTOM_PIPES];
	unsigned int i;

	phantom_count = state->phantom_stream_count;
	memcpy(phantom_streams, state->phantom_streams, sizeof(struct dc_stream_state *) * MAX_PHANTOM_PIPES);
	for (i = 0; i < phantom_count; i++)
		dc_state_release_phantom_stream(dc, state, phantom_streams[i]);

	phantom_count = state->phantom_plane_count;
	memcpy(phantom_planes, state->phantom_planes, sizeof(struct dc_plane_state *) * MAX_PHANTOM_PIPES);
	for (i = 0; i < phantom_count; i++)
		dc_state_release_phantom_plane(dc, state, phantom_planes[i]);
}

struct dc_stream_state *dc_state_get_stream_from_id(const struct dc_state *state, unsigned int id)
{
	struct dc_stream_state *stream = NULL;
	int i;

	for (i = 0; i < state->stream_count; i++) {
		if (state->streams[i] && state->streams[i]->stream_id == id) {
			stream = state->streams[i];
			break;
		}
	}

	return stream;
}

bool dc_state_is_fams2_in_use(
		const struct dc *dc,
		const struct dc_state *state)
{
	bool is_fams2_in_use = false;

	if (state)
		is_fams2_in_use |= state->bw_ctx.bw.dcn.fams2_global_config.features.bits.enable;

	if (dc->current_state)
		is_fams2_in_use |= dc->current_state->bw_ctx.bw.dcn.fams2_global_config.features.bits.enable;

	return is_fams2_in_use;
}

void dc_state_set_stream_subvp_cursor_limit(const struct dc_stream_state *stream,
		struct dc_state *state,
		bool limit)
{
	struct dc_stream_status *stream_status;

	stream_status = dc_state_get_stream_status(state, stream);

	if (stream_status) {
		stream_status->mall_stream_config.subvp_limit_cursor_size = limit;
	}
}

bool dc_state_get_stream_subvp_cursor_limit(const struct dc_stream_state *stream,
		struct dc_state *state)
{
	bool limit = false;

	struct dc_stream_status *stream_status;

	stream_status = dc_state_get_stream_status(state, stream);

	if (stream_status) {
		limit = stream_status->mall_stream_config.subvp_limit_cursor_size;
	}

	return limit;
}

void dc_state_set_stream_cursor_subvp_limit(const struct dc_stream_state *stream,
		struct dc_state *state,
		bool limit)
{
	struct dc_stream_status *stream_status;

	stream_status = dc_state_get_stream_status(state, stream);

	if (stream_status) {
		stream_status->mall_stream_config.cursor_size_limit_subvp = limit;
	}
}

bool dc_state_get_stream_cursor_subvp_limit(const struct dc_stream_state *stream,
		struct dc_state *state)
{
	bool limit = false;

	struct dc_stream_status *stream_status;

	stream_status = dc_state_get_stream_status(state, stream);

	if (stream_status) {
		limit = stream_status->mall_stream_config.cursor_size_limit_subvp;
	}

	return limit;
}

bool dc_state_can_clear_stream_cursor_subvp_limit(const struct dc_stream_state *stream,
		struct dc_state *state)
{
	bool can_clear_limit = false;

	struct dc_stream_status *stream_status;

	stream_status = dc_state_get_stream_status(state, stream);

	if (stream_status) {
		can_clear_limit = dc_state_get_stream_cursor_subvp_limit(stream, state) &&
				(stream_status->mall_stream_config.type == SUBVP_PHANTOM ||
				stream->hw_cursor_req ||
				!stream_status->mall_stream_config.subvp_limit_cursor_size ||
				!stream->cursor_position.enable ||
				dc_stream_check_cursor_attributes(stream, state, &stream->cursor_attributes));
	}

	return can_clear_limit;
}

bool dc_state_is_subvp_in_use(struct dc_state *state)
{
	uint32_t i;

	for (i = 0; i < state->stream_count; i++) {
		if (dc_state_get_stream_subvp_type(state, state->streams[i]) != SUBVP_NONE)
			return true;
	}

	return false;
}
bool dc_state_is_alt_in_use(const struct dc *dc, const struct dc_state *state)
{
	uint32_t i;
	const struct pipe_ctx *pipe;

	for (i = 0; i < dc->res_pool->pipe_count; i++) {
		pipe = &state->res_ctx.pipe_ctx[i];
		if (pipe->p_state_type == P_STATE_ALT)
			return true;
	}
	return false;
}

static void pipe_flags(const struct pipe_ctx *pipe,
		struct dc_state_pipe_flags *flags)
{
	flags->has_plane = pipe->plane_state != NULL;
	flags->enabled = flags->has_plane && pipe->stream &&
			pipe->plane_res.hubp && pipe->plane_res.dpp &&
			pipe->stream_res.opp;
	flags->det_size = pipe->hubp_regs.det_size;
	if (pipe->plane_state)
		flags->plane = pipe->plane_state->update_bits;
}

enum dc_status dc_state_compute_update_flags(const struct dc_state *cur_state,
		const struct dc_state *target_state,
		struct dc_state_update_flags *out_flags)
{
	unsigned int i;

	if (!cur_state || !target_state || !out_flags)
		return DC_ERROR_UNEXPECTED;
	memset(out_flags, 0, sizeof(*out_flags));
	for (i = 0; i < MAX_PIPES; i++) {
		pipe_flags(&cur_state->res_ctx.pipe_ctx[i],
				&out_flags->cur_pipes[i]);
		pipe_flags(&target_state->res_ctx.pipe_ctx[i],
				&out_flags->new_pipes[i]);
	}
	for (i = 0; i < target_state->stream_count && i < MAX_STREAMS; i++)
		out_flags->streams[i] = target_state->streams[i]->update_flags;
	return DC_OK;
}
