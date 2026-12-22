// SPDX-License-Identifier: MIT
/*
 * Copyright 2026 Advanced Micro Devices, Inc.
 */

#include "dm_services.h"
#include "core_types.h"
#include "workaround_manager/workaround_manager.h"

/* BSS, not the stack: 64 block_sequence entries exceed the kernel frame limit. */
static struct block_sequence dc2_wam_saved_steps[DC2_BLS_MAX_STEPS];
static struct block_sequence dc2_wam_input_steps[DC2_BLS_MAX_STEPS];

static bool wa_dpg_height_is_applicable(const struct block_sequence_state *bls,
		const struct workaround_context *ctx)
{
	unsigned int i = 0;

	if (!ctx->target)
		return false;
	for (i = 0; i < *bls->num_steps; i++)
		if (bls->steps[i].func == TG_ENABLE_RESET_TRIGGER)
			return true;
	return false;
}

static struct timing_generator *wa_reset_trigger_tg(
		const struct block_sequence *step)
{
	if (step->func == TG_ENABLE_RESET_TRIGGER)
		return step->params.tg_enable_reset_trigger_params.tg;
	return step->params.tg_disable_reset_trigger_params.tg;
}

static const struct pipe_ctx *wa_otg_master(const struct dc_state *state,
		const struct timing_generator *tg)
{
	const struct pipe_ctx *pipe = NULL;
	unsigned int i = 0;

	for (i = 0; i < MAX_PIPES; i++) {
		pipe = &state->res_ctx.pipe_ctx[i];
		if (pipe->stream && !pipe->top_pipe && !pipe->prev_odm_pipe &&
				pipe->stream_res.tg == tg)
			return pipe;
	}
	return NULL;
}

/*
 * The DPG spans twice the active height plus one while the OTGs reset, so
 * the reset does not trip the underflow counter.
 */
static bool wa_dpg_height_add(struct block_sequence *steps, unsigned int *n,
		const struct dc_state *target, const struct block_sequence *run,
		unsigned int count, bool raise)
{
	const struct pipe_ctx *pipe = NULL;
	const struct dc_crtc_timing *t = NULL;
	struct opp_program_dpg_dimensions_params *p = NULL;
	unsigned int i = 0;
	uint32_t height = 0;

	for (i = 0; i < count; i++) {
		pipe = wa_otg_master(target, wa_reset_trigger_tg(&run[i]));
		if (!pipe || !pipe->stream_res.opp ||
				!pipe->stream_res.opp->funcs ||
				!pipe->stream_res.opp->funcs->opp_program_dpg_dimensions)
			continue;
		if (*n >= DC2_BLS_MAX_STEPS)
			return false;
		t = &pipe->stream->timing;
		height = t->v_addressable + t->v_border_top + t->v_border_bottom;
		p = &steps[*n].params.opp_program_dpg_dimensions_params;
		p->opp = pipe->stream_res.opp;
		p->width = t->h_addressable + t->h_border_left +
				t->h_border_right;
		p->height = raise ? 2 * height + 1 : height;
		steps[(*n)++].func = OPP_PROGRAM_DPG_DIMENSIONS;
	}
	return true;
}

static enum workaround_manager_result wa_dpg_height_apply(
		struct block_sequence_state *bls,
		const struct workaround_context *ctx)
{
	struct block_sequence *in = dc2_wam_input_steps;
	unsigned int num = *bls->num_steps;
	unsigned int n = 0;
	unsigned int i = 0;
	unsigned int j = 0;

	memmove(in, bls->steps, num * sizeof(in[0]));
	for (i = 0; i < num; i = j) {
		for (j = i + 1; j < num && in[j].func == in[i].func; j++)
			;
		if (in[i].func == TG_ENABLE_RESET_TRIGGER &&
				!wa_dpg_height_add(bls->steps, &n, ctx->target,
				&in[i], j - i, true))
			return WAM_SIZE_EXCEEDED;
		if (n + j - i > DC2_BLS_MAX_STEPS)
			return WAM_SIZE_EXCEEDED;
		memmove(&bls->steps[n], &in[i], (j - i) * sizeof(in[0]));
		n += j - i;
		if (in[i].func == TG_DISABLE_RESET_TRIGGER &&
				!wa_dpg_height_add(bls->steps, &n, ctx->target,
				&in[i], j - i, false))
			return WAM_SIZE_EXCEEDED;
	}
	*bls->num_steps = n;
	return WAM_OK;
}

static const struct workaround dc2_wam_registry[] = {
	{ .name = "dpg_height_otg_reset",
	  .enabled = true,
	  .is_applicable = wa_dpg_height_is_applicable,
	  .apply = wa_dpg_height_apply },
};

static const struct workaround_manager dc2_wam = {
	.registry = dc2_wam_registry,
	.count = ARRAY_SIZE(dc2_wam_registry),
};

const struct workaround_manager *dc2_workaround_manager_get(void)
{
	return &dc2_wam;
}

enum workaround_manager_result workaround_manager_apply(
		const struct workaround_manager *wam,
		struct block_sequence_state *bls,
		const struct workaround_context *ctx)
{
	struct block_sequence *saved_steps = dc2_wam_saved_steps;
	enum workaround_manager_result result;
	unsigned int saved_num;
	unsigned int i;

	if (!wam || !bls || !bls->steps || !bls->num_steps || !ctx ||
			*bls->num_steps > MAX_HWSS_BLOCK_SEQUENCE_SIZE ||
			(wam->count && !wam->registry))
		return WAM_INVALID_INPUT;

	/* Snapshot buffer is DC2_BLS_MAX_STEPS; larger built lists stay unmodified. */
	if (*bls->num_steps > DC2_BLS_MAX_STEPS) {
		if (!wam->count)
			return WAM_OK;
		return WAM_INVALID_INPUT;
	}

	saved_num = *bls->num_steps;
	memmove(saved_steps, bls->steps,
			saved_num * sizeof(saved_steps[0]));

	for (i = 0; i < wam->count; i++) {
		const struct workaround *wa = &wam->registry[i];

		if (!wa->enabled)
			continue;
		if (!wa->is_applicable || !wa->apply) {
			memmove(bls->steps, saved_steps,
					saved_num * sizeof(saved_steps[0]));
			*bls->num_steps = saved_num;
			return WAM_INTERNAL_ERROR;
		}
		if (!wa->is_applicable(bls, ctx))
			continue;
		result = wa->apply(bls, ctx);
		if (result != WAM_OK ||
				*bls->num_steps > MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
			memmove(bls->steps, saved_steps,
					saved_num * sizeof(saved_steps[0]));
			*bls->num_steps = saved_num;
			if (result != WAM_OK)
				return result;
			return WAM_SIZE_EXCEEDED;
		}
	}

	return WAM_OK;
}
