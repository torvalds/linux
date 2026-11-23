/*
 * Copyright 2015-2026 Advanced Micro Devices, Inc.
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

#include "dm_services.h"
#include "core_types.h"
#include "timing_generator.h"
#include "hw_sequencer.h"
#include "hw_sequencer_private.h"
#include "basics/dc_common.h"
#include "resource.h"
#include "dc_dmub_srv.h"
#include "dc_state_priv.h"
#include "opp.h"
#include "dsc.h"
#include "dchubbub.h"
#include "dccg.h"
#include "abm.h"
#include "clk_mgr.h"
#include "dcn10/dcn10_hubbub.h"
#include "dce/dmub_hw_lock_mgr.h"
#include "dce/dmub_abm.h"
#include "link_service.h"
#include "custom_float.h"

static union dmub_inbox0_cmd_lock_hw hwss_build_dmub_lock_command(bool lock)
{
	union dmub_inbox0_cmd_lock_hw command = { 0 };

	command.bits.command_code = DMUB_INBOX0_CMD__HW_LOCK;
	command.bits.hw_lock_client = HW_LOCK_CLIENT_DRIVER;
	command.bits.lock = lock;
	command.bits.should_release = !lock;

	return command;
}

void hwss_add_dmub_hw_control_lock_fast(struct block_sequence_state *seq_state,
		struct dc *dc, bool lock)
{
	struct dmub_hw_control_lock_fast_params *params;

	if (!seq_state || !seq_state->steps || !seq_state->num_steps || !dc || !dc->ctx ||
			!dc->ctx->dmub_srv || !dc->ctx->dmub_srv->dmub ||
			*seq_state->num_steps >= MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		/* Dropping a lock or unlock step can leave the pair unbalanced. */
		ASSERT(!seq_state || !seq_state->num_steps ||
				*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE);
		return;
	}

	params = &seq_state->steps[*seq_state->num_steps].params.dmub_hw_control_lock_fast_params;
	params->dmub_srv = dc->ctx->dmub_srv;
	params->command = hwss_build_dmub_lock_command(lock);
	seq_state->steps[(*seq_state->num_steps)++].func = DMUB_HW_CONTROL_LOCK_FAST;
}

void hwss_dmub_hw_control_lock_fast(union block_sequence_params *params)
{
	struct dmub_hw_control_lock_fast_params *p;

	if (!params)
		return;

	p = &params->dmub_hw_control_lock_fast_params;

	if (p->dmub_srv && p->dmub_srv->dmub)
		dmub_hw_lock_mgr_inbox0_cmd(p->dmub_srv, p->command);
}

void hwss_add_dmub_fams2_update_config(struct block_sequence_state *seq_state,
		struct dc *dc, struct dc_state *context, bool enable)
{
	struct dmub_fams2_update_config_params *params;

	if (!seq_state || !seq_state->steps || !seq_state->num_steps || !dc || !dc->ctx ||
			!dc->hwss.fams2_build_update_config ||
			*seq_state->num_steps >= MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		ASSERT(!seq_state || !seq_state->num_steps || *seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE);
		return;
	}

	params = &seq_state->steps[*seq_state->num_steps].params.dmub_fams2_update_config_params;
	if (!dc->hwss.fams2_build_update_config(dc, context, enable, &params->data))
		return;

	params->dmub_srv = dc->ctx->dmub_srv;
	seq_state->steps[(*seq_state->num_steps)++].func = DMUB_FAMS2_UPDATE_CONFIG;
}

void hwss_dmub_fams2_update_config(union block_sequence_params *params)
{
	struct dmub_fams2_update_config_params *p = &params->dmub_fams2_update_config_params;

	dc_dmub_srv_fams2_update_config(p->dmub_srv, &p->data);
}

/*
 * Resolve everything DPP_SET_INPUT_TRANSFER_FUNC needs from the pipe and plane,
 * so the hwseq implementation never reads dc, stream or plane state.
 */
void hwss_resolve_set_input_transfer_func_params(struct dc *dc,
		struct pipe_ctx *pipe_ctx,
		struct set_input_transfer_func_params *params)
{
	struct pipe_ctx *primary_dpp_pipe = resource_get_primary_dpp_pipe(pipe_ctx);
	const struct dc_plane_state *plane_state = pipe_ctx->plane_state;

	*params = (struct set_input_transfer_func_params) {
		.hws = dc->hwseq,
		.dpp = pipe_ctx->plane_res.dpp,
		.hubp = pipe_ctx->plane_res.hubp,
		.primary_hubp = primary_dpp_pipe ?
			primary_dpp_pipe->plane_res.hubp : pipe_ctx->plane_res.hubp,
		.mpc = dc->res_pool->mpc,
		.rmcm = pipe_ctx->plane_res.rmcm,
		.mpcc_id = pipe_ctx->plane_res.mpcc_inst,
		.ipp = pipe_ctx->plane_res.ipp,
		.always_use_regamma = dc->debug.always_use_regamma,
	};

	if (dc->res_pool->res_cap) {
		int rmcm_count = dc->res_pool->res_cap->num_rmcm;

		params->rmcm_pool = dc->res_pool->rmcm;
		params->rmcm_count = rmcm_count < MAX_RMCM_INST ? rmcm_count : MAX_RMCM_INST;
	}

	if (!plane_state)
		return;

	params->format = plane_state->format;
	params->scaling_linearity = plane_state->scaling_linearity;
	params->blend_enable = plane_state->cm.flags.bits.blend_enable != 0;
	params->shaper_enable = plane_state->cm.flags.bits.shaper_enable != 0;
	params->lut3d_enable = plane_state->cm.flags.bits.lut3d_enable != 0;
	params->lut3d_dma_enable = plane_state->cm.flags.bits.lut3d_dma_enable != 0;
	params->rmcm_enable = plane_state->cm.flags.bits.rmcm_enable != 0;
	params->in_transfer_func = &plane_state->in_transfer_func;
	params->gamma_correction = &plane_state->gamma_correction;
	params->cm = &plane_state->cm;
}

#define MAX_NUM_MCACHE 8

/* used as index in array of black_color_format */
enum black_color_format {
	BLACK_COLOR_FORMAT_RGB_FULLRANGE = 0,
	BLACK_COLOR_FORMAT_RGB_LIMITED,
	BLACK_COLOR_FORMAT_YUV_TV,
	BLACK_COLOR_FORMAT_YUV_CV,
	BLACK_COLOR_FORMAT_YUV_SUPER_AA,
	BLACK_COLOR_FORMAT_DEBUG,
};

enum dc_color_space_type {
	COLOR_SPACE_RGB_TYPE,
	COLOR_SPACE_RGB_LIMITED_TYPE,
	COLOR_SPACE_YCBCR601_TYPE,
	COLOR_SPACE_YCBCR709_TYPE,
	COLOR_SPACE_YCBCR2020_LIMITED_TYPE,
	COLOR_SPACE_YCBCR2020_FULL_TYPE,
	COLOR_SPACE_YCBCR601_LIMITED_TYPE,
	COLOR_SPACE_YCBCR709_LIMITED_TYPE,
	COLOR_SPACE_YCBCR709_BLACK_TYPE,
};

static const struct tg_color black_color_format[] = {
	/* BlackColorFormat_RGB_FullRange */
	{0, 0, 0},
	/* BlackColorFormat_RGB_Limited */
	{0x40, 0x40, 0x40},
	/* BlackColorFormat_YUV_TV */
	{0x200, 0x40, 0x200},
	/* BlackColorFormat_YUV_CV */
	{0x1f4, 0x40, 0x1f4},
	/* BlackColorFormat_YUV_SuperAA */
	{0x1a2, 0x20, 0x1a2},
	/* visual confirm debug */
	{0xff, 0xff, 0},
};

struct out_csc_color_matrix_type {
	enum dc_color_space_type color_space_type;
	uint16_t regval[12];
};

static const struct out_csc_color_matrix_type output_csc_matrix[] = {
	{ COLOR_SPACE_RGB_TYPE,
		{ 0x2000, 0,      0,      0,
		  0,      0x2000, 0,      0,
		  0,      0,      0x2000, 0} },
	{ COLOR_SPACE_RGB_LIMITED_TYPE,
		{ 0x1B67, 0,      0,      0x201,
		  0,      0x1B67, 0,      0x201,
		  0,      0,      0x1B67, 0x201} },
	{ COLOR_SPACE_YCBCR601_TYPE,
		{ 0xE04,  0xF444, 0xFDB9, 0x1004,
		  0x831,  0x1016, 0x320,  0x201,
		  0xFB45, 0xF6B7, 0xE04,  0x1004} },
	{ COLOR_SPACE_YCBCR709_TYPE,
		{ 0xE04,  0xF345, 0xFEB7, 0x1004,
		  0x5D3,  0x1399, 0x1FA,  0x201,
		  0xFCCA, 0xF533, 0xE04,  0x1004} },
	/* TODO: correct values below */
	{ COLOR_SPACE_YCBCR601_LIMITED_TYPE,
		{ 0xE00,  0xF447, 0xFDB9, 0x1000,
		  0x991,  0x12C9, 0x3A6,  0x200,
		  0xFB47, 0xF6B9, 0xE00,  0x1000} },
	{ COLOR_SPACE_YCBCR709_LIMITED_TYPE,
		{ 0xE00, 0xF349, 0xFEB7, 0x1000,
		  0x6CE, 0x16E3, 0x24F,  0x200,
		  0xFCCB, 0xF535, 0xE00, 0x1000} },
	/* Corrected. Not included in the TODO above. */
	{ COLOR_SPACE_YCBCR2020_LIMITED_TYPE,
		{ 0x0E04, 0xF31D, 0xFEDF, 0x1004,
		  0x0733, 0x1294, 0x01A0, 0x0201,
		  0xFC16, 0xF5E6, 0x0E04, 0x1004} },
	/* Corrected. Not included in the TODO above. */
	{ COLOR_SPACE_YCBCR2020_FULL_TYPE,
		{ 0x1000, 0xF149, 0xFEB7, 0x1004,
		  0x0868, 0x15B2, 0x01E6, 0,
		  0xFB88, 0xF478, 0x1000, 0x1004} },
	{ COLOR_SPACE_YCBCR709_BLACK_TYPE,
		{ 0x0000, 0x0000, 0x0000, 0x1000,
		  0x0000, 0x0000, 0x0000, 0x0200,
		  0x0000, 0x0000, 0x0000, 0x1000} },
};

static bool is_rgb_type(
		enum dc_color_space color_space)
{
	bool ret = false;

	if (color_space == COLOR_SPACE_SRGB			||
		color_space == COLOR_SPACE_XR_RGB		||
		color_space == COLOR_SPACE_MSREF_SCRGB		||
		color_space == COLOR_SPACE_2020_RGB_FULLRANGE	||
		color_space == COLOR_SPACE_ADOBERGB		||
		color_space == COLOR_SPACE_DCIP3	||
		color_space == COLOR_SPACE_DOLBYVISION)
		ret = true;
	return ret;
}

static bool is_rgb_limited_type(
		enum dc_color_space color_space)
{
	bool ret = false;

	if (color_space == COLOR_SPACE_SRGB_LIMITED		||
		color_space == COLOR_SPACE_2020_RGB_LIMITEDRANGE)
		ret = true;
	return ret;
}

static bool is_ycbcr601_type(
		enum dc_color_space color_space)
{
	bool ret = false;

	if (color_space == COLOR_SPACE_YCBCR601	||
		color_space == COLOR_SPACE_XV_YCC_601)
		ret = true;
	return ret;
}

static bool is_ycbcr601_limited_type(
		enum dc_color_space color_space)
{
	bool ret = false;

	if (color_space == COLOR_SPACE_YCBCR601_LIMITED)
		ret = true;
	return ret;
}

static bool is_ycbcr709_type(
		enum dc_color_space color_space)
{
	bool ret = false;

	if (color_space == COLOR_SPACE_YCBCR709	||
		color_space == COLOR_SPACE_XV_YCC_709)
		ret = true;
	return ret;
}

static bool is_ycbcr2020_limited_type(enum dc_color_space color_space)
{
	return color_space == COLOR_SPACE_2020_YCBCR_LIMITED;
}

static bool is_ycbcr2020_full_type(enum dc_color_space color_space)
{
	return color_space == COLOR_SPACE_2020_YCBCR_FULL;
}

static bool is_ycbcr709_limited_type(
		enum dc_color_space color_space)
{
	bool ret = false;

	if (color_space == COLOR_SPACE_YCBCR709_LIMITED)
		ret = true;
	return ret;
}

static enum dc_color_space_type get_color_space_type(enum dc_color_space color_space)
{
	enum dc_color_space_type type = COLOR_SPACE_RGB_TYPE;

	if (is_rgb_type(color_space))
		type = COLOR_SPACE_RGB_TYPE;
	else if (is_rgb_limited_type(color_space))
		type = COLOR_SPACE_RGB_LIMITED_TYPE;
	else if (is_ycbcr601_type(color_space))
		type = COLOR_SPACE_YCBCR601_TYPE;
	else if (is_ycbcr709_type(color_space))
		type = COLOR_SPACE_YCBCR709_TYPE;
	else if (is_ycbcr601_limited_type(color_space))
		type = COLOR_SPACE_YCBCR601_LIMITED_TYPE;
	else if (is_ycbcr709_limited_type(color_space))
		type = COLOR_SPACE_YCBCR709_LIMITED_TYPE;
	else if (is_ycbcr2020_limited_type(color_space))
		type = COLOR_SPACE_YCBCR2020_LIMITED_TYPE;
	else if (is_ycbcr2020_full_type(color_space))
		type = COLOR_SPACE_YCBCR2020_FULL_TYPE;
	else if (color_space == COLOR_SPACE_YCBCR709)
		type = COLOR_SPACE_YCBCR709_BLACK_TYPE;
	else if (color_space == COLOR_SPACE_YCBCR709_BLACK)
		type = COLOR_SPACE_YCBCR709_BLACK_TYPE;
	return type;
}

const uint16_t *find_color_matrix(enum dc_color_space color_space,
							uint32_t *array_size)
{
	int i;
	enum dc_color_space_type type;
	const uint16_t *val = NULL;
	int arr_size = ARRAY_SIZE(output_csc_matrix);

	type = get_color_space_type(color_space);
	for (i = 0; i < arr_size; i++)
		if (output_csc_matrix[i].color_space_type == type) {
			val = output_csc_matrix[i].regval;
			*array_size = 12;
			break;
		}

	return val;
}


void color_space_to_black_color(
	const struct dc *dc,
	enum dc_color_space colorspace,
	struct tg_color *black_color)
{
	(void)dc;
	switch (colorspace) {
	case COLOR_SPACE_YCBCR601:
	case COLOR_SPACE_YCBCR709:
	case COLOR_SPACE_YCBCR709_BLACK:
	case COLOR_SPACE_YCBCR601_LIMITED:
	case COLOR_SPACE_YCBCR709_LIMITED:
	case COLOR_SPACE_2020_YCBCR_LIMITED:
	case COLOR_SPACE_2020_YCBCR_FULL:
		*black_color = black_color_format[BLACK_COLOR_FORMAT_YUV_CV];
		break;

	case COLOR_SPACE_SRGB_LIMITED:
		*black_color =
			black_color_format[BLACK_COLOR_FORMAT_RGB_LIMITED];
		break;

	/*
	 * Remove default and add case for all color space
	 * so when we forget to add new color space
	 * compiler will give a warning
	 */
	case COLOR_SPACE_UNKNOWN:
	case COLOR_SPACE_SRGB:
	case COLOR_SPACE_XR_RGB:
	case COLOR_SPACE_MSREF_SCRGB:
	case COLOR_SPACE_XV_YCC_709:
	case COLOR_SPACE_XV_YCC_601:
	case COLOR_SPACE_2020_RGB_FULLRANGE:
	case COLOR_SPACE_2020_RGB_LIMITEDRANGE:
	case COLOR_SPACE_ADOBERGB:
	case COLOR_SPACE_DCIP3:
	case COLOR_SPACE_DISPLAYNATIVE:
	case COLOR_SPACE_DOLBYVISION:
	case COLOR_SPACE_APPCTRL:
	case COLOR_SPACE_CUSTOMPOINTS:
		/* fefault is sRGB black (full range). */
		*black_color =
			black_color_format[BLACK_COLOR_FORMAT_RGB_FULLRANGE];
		/* default is sRGB black 0. */
		break;
	}
}

bool hwss_wait_for_blank_complete(
		struct timing_generator *tg)
{
	int counter;

	/* Not applicable if the pipe is not primary, save 300ms of boot time */
	if (!tg->funcs->is_blanked)
		return true;
	for (counter = 0; counter < 100; counter++) {
		if (tg->funcs->is_blanked(tg))
			break;

		msleep(1);
	}

	if (counter == 100) {
		dm_error("DC: failed to blank crtc!\n");
		return false;
	}

	return true;
}

void get_mpctree_visual_confirm_color(
		struct pipe_ctx *pipe_ctx,
		struct tg_color *color)
{
	const struct tg_color pipe_colors[6] = {
			{MAX_TG_COLOR_VALUE, 0, 0}, /* red */
			{MAX_TG_COLOR_VALUE, MAX_TG_COLOR_VALUE, 0}, /* yellow */
			{0, MAX_TG_COLOR_VALUE, 0}, /* green */
			{0, MAX_TG_COLOR_VALUE, MAX_TG_COLOR_VALUE}, /* cyan */
			{0, 0, MAX_TG_COLOR_VALUE}, /* blue */
			{MAX_TG_COLOR_VALUE, 0, MAX_TG_COLOR_VALUE}, /* magenta */
	};

	struct pipe_ctx *top_pipe = pipe_ctx;

	while (top_pipe->top_pipe)
		top_pipe = top_pipe->top_pipe;

	*color = pipe_colors[top_pipe->pipe_idx];
}

void get_surface_visual_confirm_color(
		const struct pipe_ctx *pipe_ctx,
		struct tg_color *color)
{
	uint32_t color_value = MAX_TG_COLOR_VALUE;

	switch (pipe_ctx->plane_res.scl_data.format) {
	case PIXEL_FORMAT_ARGB8888:
		/* set border color to red */
		color->color_r_cr = (uint16_t)color_value;
		if (pipe_ctx->plane_state->layer_index > 0) {
			/* set border color to pink */
			color->color_b_cb = (uint16_t)color_value;
			color->color_g_y = (uint16_t)(color_value / 2);
		}
		break;

	case PIXEL_FORMAT_ARGB2101010:
		/* set border color to blue */
		color->color_b_cb = (uint16_t)color_value;
		if (pipe_ctx->plane_state->layer_index > 0) {
			/* set border color to cyan */
			color->color_g_y = (uint16_t)color_value;
		}
		break;
	case PIXEL_FORMAT_420BPP8:
		/* set border color to green */
		color->color_g_y = (uint16_t)color_value;
		break;
	case PIXEL_FORMAT_420BPP10:
		/* set border color to yellow */
		color->color_g_y = (uint16_t)color_value;
		color->color_r_cr = (uint16_t)color_value;
		break;
	case PIXEL_FORMAT_FP16:
		/* set border color to white */
		color->color_r_cr = (uint16_t)color_value;
		color->color_b_cb = (uint16_t)color_value;
		color->color_g_y = (uint16_t)color_value;
		if (pipe_ctx->plane_state->layer_index > 0) {
			/* set border color to orange */
			color->color_g_y = (uint16_t)((color_value * 22) / 100);
			color->color_b_cb = 0;
		}
		break;
	default:
		break;
	}
}

void get_hdr_visual_confirm_color(
		struct pipe_ctx *pipe_ctx,
		struct tg_color *color)
{
	uint32_t color_value = MAX_TG_COLOR_VALUE;
	bool is_sdr = false;

	switch (pipe_ctx->plane_res.scl_data.format) {
	case PIXEL_FORMAT_ARGB2101010:
		if (pipe_ctx->stream->out_transfer_func.tf == TRANSFER_FUNCTION_PQ) {
			/* HDR10, ARGB2101010 - set border color to red */
			color->color_r_cr = (uint16_t)color_value;
		} else if (pipe_ctx->stream->out_transfer_func.tf == TRANSFER_FUNCTION_GAMMA22) {
			/* FreeSync 2 ARGB2101010 - set border color to pink */
			color->color_r_cr = (uint16_t)color_value;
			color->color_b_cb = (uint16_t)color_value;
		} else
			is_sdr = true;
		break;
	case PIXEL_FORMAT_FP16:
		if (pipe_ctx->stream->out_transfer_func.tf == TRANSFER_FUNCTION_PQ) {
			/* HDR10, FP16 - set border color to blue */
			color->color_b_cb = (uint16_t)color_value;
		} else if (pipe_ctx->stream->out_transfer_func.tf == TRANSFER_FUNCTION_GAMMA22) {
			/* FreeSync 2 HDR - set border color to green */
			color->color_g_y = (uint16_t)color_value;
		} else
			is_sdr = true;
		break;
	default:
		is_sdr = true;
		break;
	}

	if (is_sdr) {
		/* SDR - set border color to Gray */
		color->color_r_cr = (uint16_t)(color_value / 2);
		color->color_b_cb = (uint16_t)(color_value / 2);
		color->color_g_y = (uint16_t)(color_value / 2);
	}
}

/* Visual Confirm color definition for Smart Mux */
void get_smartmux_visual_confirm_color(
	struct dc *dc,
	struct tg_color *color)
{
	uint32_t color_value = MAX_TG_COLOR_VALUE;

	const struct tg_color sm_ver_colors[5] = {
			{0, 0, 0},					/* SMUX_MUXCONTROL_UNSUPPORTED - Black */
			{0, MAX_TG_COLOR_VALUE, 0},			/* SMUX_MUXCONTROL_v10 - Green */
			{0, MAX_TG_COLOR_VALUE, MAX_TG_COLOR_VALUE},	/* SMUX_MUXCONTROL_v15 - Cyan */
			{MAX_TG_COLOR_VALUE, MAX_TG_COLOR_VALUE, 0}, 	/* SMUX_MUXCONTROL_MDM - Yellow */
			{MAX_TG_COLOR_VALUE, 0, MAX_TG_COLOR_VALUE}, 	/* SMUX_MUXCONTROL_vUNKNOWN - Magenta*/
	};

	if (dc->caps.is_apu) {
		/* APU driving the eDP */
		*color = sm_ver_colors[dc->config.smart_mux_version];
	} else {
		/* dGPU driving the eDP - red */
		color->color_r_cr = (uint16_t)color_value;
		color->color_g_y = 0;
		color->color_b_cb = 0;
	}
}

/* Visual Confirm color definition for VABC */
void get_vabc_visual_confirm_color(
	struct pipe_ctx *pipe_ctx,
	struct tg_color *color)
{
	uint32_t color_value = MAX_TG_COLOR_VALUE;
	struct dc_link *edp_link = NULL;

	if (pipe_ctx && pipe_ctx->stream && pipe_ctx->stream->link) {
		if (pipe_ctx->stream->link->connector_signal == SIGNAL_TYPE_EDP)
			edp_link = pipe_ctx->stream->link;
	}

	if (edp_link) {
		switch (edp_link->backlight_control_type) {
		case BACKLIGHT_CONTROL_PWM:
			color->color_r_cr = (uint16_t)color_value;
			color->color_g_y = 0;
			color->color_b_cb = 0;
			break;
		case BACKLIGHT_CONTROL_AMD_AUX:
			color->color_r_cr = 0;
			color->color_g_y = (uint16_t)color_value;
			color->color_b_cb = 0;
			break;
		case BACKLIGHT_CONTROL_VESA_AUX:
			color->color_r_cr = 0;
			color->color_g_y = 0;
			color->color_b_cb = (uint16_t)color_value;
			break;
		}
	} else {
		color->color_r_cr = 0;
		color->color_g_y = 0;
		color->color_b_cb = 0;
	}
}

void get_subvp_visual_confirm_color(
		struct pipe_ctx *pipe_ctx,
		struct tg_color *color)
{
	uint32_t color_value = MAX_TG_COLOR_VALUE;
	if (pipe_ctx) {
		switch (pipe_ctx->p_state_type) {
		case P_STATE_SUB_VP:
			color->color_r_cr = (uint16_t)color_value;
			color->color_g_y  = 0;
			color->color_b_cb = 0;
			break;
		case P_STATE_DRR_SUB_VP:
			color->color_r_cr = 0;
			color->color_g_y  = (uint16_t)color_value;
			color->color_b_cb = 0;
			break;
		case P_STATE_V_BLANK_SUB_VP:
			color->color_r_cr = 0;
			color->color_g_y  = 0;
			color->color_b_cb = (uint16_t)color_value;
			break;
		default:
			break;
		}
	}
}

void get_mclk_switch_visual_confirm_color(
		struct pipe_ctx *pipe_ctx,
		struct tg_color *color)
{
	uint32_t color_value = MAX_TG_COLOR_VALUE;

	if (pipe_ctx) {
		switch (pipe_ctx->p_state_type) {
		case P_STATE_V_BLANK:
			color->color_r_cr = (uint16_t)color_value;
			color->color_g_y = (uint16_t)color_value;
			color->color_b_cb = 0;
			break;
		case P_STATE_FPO:
			color->color_r_cr = 0;
			color->color_g_y  = (uint16_t)color_value;
			color->color_b_cb = (uint16_t)color_value;
			break;
		case P_STATE_V_ACTIVE:
			color->color_r_cr = (uint16_t)color_value;
			color->color_g_y  = 0;
			color->color_b_cb = (uint16_t)color_value;
			break;
		case P_STATE_SUB_VP:
			color->color_r_cr = (uint16_t)color_value;
			color->color_g_y  = 0;
			color->color_b_cb = 0;
			break;
		case P_STATE_DRR_SUB_VP:
			color->color_r_cr = 0;
			color->color_g_y  = (uint16_t)color_value;
			color->color_b_cb = 0;
			break;
		case P_STATE_V_BLANK_SUB_VP:
			color->color_r_cr = 0;
			color->color_g_y  = 0;
			color->color_b_cb = (uint16_t)color_value;
			break;
		default:
			break;
		}
	}
}

void get_cursor_visual_confirm_color(
		struct pipe_ctx *pipe_ctx,
		struct tg_color *color)
{
	uint32_t color_value = MAX_TG_COLOR_VALUE;

	if (pipe_ctx->stream && pipe_ctx->stream->cursor_position.enable) {
		color->color_r_cr = (uint16_t)color_value;
		color->color_g_y = 0;
		color->color_b_cb = 0;
	} else {
		color->color_r_cr = 0;
		color->color_g_y = 0;
		color->color_b_cb = (uint16_t)color_value;
	}
}

void get_dcc_visual_confirm_color(
	struct dc *dc,
	struct pipe_ctx *pipe_ctx,
	struct tg_color *color)
{
	const uint32_t MCACHE_ID_UNASSIGNED = 0xF;

	if (!pipe_ctx->plane_state->dcc.enable) {
		color->color_r_cr = 0; /* black - DCC disabled */
		color->color_g_y = 0;
		color->color_b_cb = 0;
		return;
	}

	if (dc->ctx->dce_version < DCN_VERSION_4_01) {
		color->color_r_cr = MAX_TG_COLOR_VALUE; /* red - DCC enabled */
		color->color_g_y = 0;
		color->color_b_cb = 0;
		return;
	}

	uint32_t first_id = pipe_ctx->mcache_regs.main.p0.mcache_id_first;
	uint32_t second_id = pipe_ctx->mcache_regs.main.p0.mcache_id_second;

	if (first_id != MCACHE_ID_UNASSIGNED && second_id != MCACHE_ID_UNASSIGNED && first_id != second_id) {
		color->color_r_cr = MAX_TG_COLOR_VALUE/2; /* grey - 2 mcache */
		color->color_g_y = MAX_TG_COLOR_VALUE/2;
		color->color_b_cb = MAX_TG_COLOR_VALUE/2;
	}

	else if (first_id != MCACHE_ID_UNASSIGNED || second_id != MCACHE_ID_UNASSIGNED) {
		const struct tg_color id_colors[MAX_NUM_MCACHE] = {
		{0, MAX_TG_COLOR_VALUE, 0}, /* green */
		{0, 0, MAX_TG_COLOR_VALUE}, /* blue */
		{MAX_TG_COLOR_VALUE, MAX_TG_COLOR_VALUE, 0}, /* yellow */
		{MAX_TG_COLOR_VALUE, 0, MAX_TG_COLOR_VALUE}, /* magenta */
		{0, MAX_TG_COLOR_VALUE, MAX_TG_COLOR_VALUE}, /* cyan */
		{MAX_TG_COLOR_VALUE, MAX_TG_COLOR_VALUE, MAX_TG_COLOR_VALUE}, /* white */
		{MAX_TG_COLOR_VALUE/2, 0, 0}, /* dark red */
		{0, MAX_TG_COLOR_VALUE/2, 0}, /* dark green */
		};

		uint32_t assigned_id = (first_id != MCACHE_ID_UNASSIGNED) ? first_id : second_id;
		*color = id_colors[assigned_id];
	}
}

void set_p_state_switch_method(
		struct dc *dc,
		struct dc_state *context,
		struct pipe_ctx *pipe_ctx)
{
	struct vba_vars_st *vba = &context->bw_ctx.dml.vba;
	bool enable_subvp;

	if (!dc->ctx || !dc->ctx->dmub_srv || !pipe_ctx || !vba)
		return;

	pipe_ctx->p_state_type = P_STATE_UNKNOWN;
	if (vba->DRAMClockChangeSupport[vba->VoltageLevel][vba->maxMpcComb] !=
			dm_dram_clock_change_unsupported) {
		/* MCLK switching is supported */
		if (!pipe_ctx->has_vactive_margin) {
			/* In Vblank - yellow */
			pipe_ctx->p_state_type = P_STATE_V_BLANK;

			if (context->bw_ctx.bw.dcn.clk.fw_based_mclk_switching) {
				/* FPO + Vblank - cyan */
				pipe_ctx->p_state_type = P_STATE_FPO;
			}
		} else {
			/* In Vactive - pink */
			pipe_ctx->p_state_type = P_STATE_V_ACTIVE;
		}

		/* SubVP */
		enable_subvp = false;

		for (unsigned int i = 0; i < dc->res_pool->pipe_count; i++) {
			struct pipe_ctx *pipe = &context->res_ctx.pipe_ctx[i];

			if (pipe->stream && dc_state_get_paired_subvp_stream(context, pipe->stream) &&
					dc_state_get_pipe_subvp_type(context, pipe) == SUBVP_MAIN) {
				/* SubVP enable - red */
				pipe_ctx->p_state_type = P_STATE_SUB_VP;
				enable_subvp = true;

				if (pipe_ctx->stream == pipe->stream)
					return;
				break;
			}
		}

		if (enable_subvp && dc_state_get_pipe_subvp_type(context, pipe_ctx) == SUBVP_NONE) {
			if (pipe_ctx->stream->allow_freesync == 1) {
				/* SubVP enable and DRR on - green */
				pipe_ctx->p_state_type = P_STATE_DRR_SUB_VP;
			} else {
				/* SubVP enable and No DRR - blue */
				pipe_ctx->p_state_type = P_STATE_V_BLANK_SUB_VP;
			}
		}
	}
}

void set_drr_and_clear_adjust_pending(
		struct pipe_ctx *pipe_ctx,
		struct dc_stream_state *stream,
		struct drr_params *params)
{
	/* params can be null.*/
	if (pipe_ctx && pipe_ctx->stream_res.tg &&
			pipe_ctx->stream_res.tg->funcs->set_drr)
		pipe_ctx->stream_res.tg->funcs->set_drr(
				pipe_ctx->stream_res.tg, params);

	if (stream)
		/* A null params resets DRR in hw, leaving stream->adjust stale. */
		stream->timing_adjust_pending = (params == NULL);
}

void get_fams2_visual_confirm_color(
		struct dc *dc,
		struct dc_state *context,
		struct pipe_ctx *pipe_ctx,
		struct tg_color *color)
{
	uint32_t color_value = MAX_TG_COLOR_VALUE;

	if (!dc->ctx || !dc->ctx->dmub_srv || !pipe_ctx || !context || !dc->debug.fams2_config.bits.enable)
		return;

	/* driver only handles visual confirm when FAMS2 is disabled */
	if (!dc_state_is_fams2_in_use(dc, context)) {
		/* when FAMS2 is disabled, all pipes are grey */
		color->color_g_y = (uint16_t)(color_value / 2);
		color->color_b_cb = (uint16_t)(color_value / 2);
		color->color_r_cr = (uint16_t)(color_value / 2);
	}
}

bool should_driver_program_visual_confirm(const struct dc *dc, const struct dc_state *context)
{
	switch (dc->debug.visual_confirm) {
	case VISUAL_CONFIRM_DISABLE:
		return false;
	/* DMCUB owns the color for these modes. Programming ours stomps what FW
	 * wrote, and FW only repaints across a modeset, so the bar stays stale.
	 */
	case VISUAL_CONFIRM_PSR:
	case VISUAL_CONFIRM_FAMS:
	case VISUAL_CONFIRM_REPLAY:
		return false;
	case VISUAL_CONFIRM_FAMS2:
		/* FW owns the color only while FAMS2 runs. When it is not in use the
		 * driver paints all pipes grey, and FW does not cover that case.
		 */
		return !dc_state_is_fams2_in_use(dc, context);
	default:
		return true;
	}
}

static bool get_update_dchubp_dpp_flags_status(struct pipe_ctx *pipe)
{
	if (!pipe->plane_state) {
		return false;
	}

	if ((pipe->update_flags.raw ||
		dc_pipe_update_bits_is_any_set(&pipe->plane_state->update_bits) ||
		pipe->stream->update_flags.raw)) {
		return true;
	}

	return false;
}

static void calc_vline_position(
		struct dc *dc,
		struct pipe_ctx *pipe_ctx,
		uint32_t *start_line,
		uint32_t *end_line)
{
	if (!dc->hwss.get_vupdate_offset_from_vsync)
		return;

	const struct dc_crtc_timing *timing = &pipe_ctx->stream->timing;
	int vline_pos = pipe_ctx->stream->periodic_interrupt.lines_offset;

	if (pipe_ctx->stream->periodic_interrupt.ref_point == START_V_UPDATE) {
		if (vline_pos > 0)
			vline_pos--;
		else if (vline_pos < 0)
			vline_pos++;

		vline_pos += dc->hwss.get_vupdate_offset_from_vsync(pipe_ctx);
		if (vline_pos >= 0)
			*start_line = vline_pos - ((vline_pos / timing->v_total) * timing->v_total);
		else
			*start_line = vline_pos + ((-vline_pos / timing->v_total) + 1) * timing->v_total - 1;
		*end_line = (*start_line + 2) % timing->v_total;
	} else if (pipe_ctx->stream->periodic_interrupt.ref_point == START_V_SYNC) {
		// vsync is line 0 so start_line is just the requested line offset
		*start_line = vline_pos;
		*end_line = (*start_line + 2) % timing->v_total;
	} else
		ASSERT(0);
}

struct dpp_cursor_attributes calc_sdr_cursor_attributes(struct pipe_ctx *pipe_ctx)
{
	uint32_t sdr_white_level = pipe_ctx->stream->cursor_attributes.sdr_white_level;
	struct fixed31_32 multiplier;
	struct dpp_cursor_attributes opt_attr = { 0 };
	uint32_t hw_scale = 0x3c00; // 1.0 default multiplier
	struct custom_float_format fmt;

	fmt.exponenta_bits = 5;
	fmt.mantissa_bits = 10;
	fmt.sign = true;

	if (sdr_white_level > 80) {
		multiplier = dc_fixpt_from_fraction(sdr_white_level, 80);
		convert_to_custom_float_format(multiplier, &fmt, &hw_scale);
	}

	opt_attr.scale = hw_scale;
	opt_attr.bias = 0;

	return opt_attr;
}

// Function to check if any update flags are set
static bool get_pipe_update_bits_status(struct pipe_ctx *pipe, struct dc_plane_state *plane, struct dc_stream_state *stream)
{
	(void)stream;
	if (plane) {
		return (pipe->update_flags.bits.enable ||
			pipe->update_flags.bits.plane_changed ||
			pipe->update_flags.bits.opp_changed ||
			plane->update_bits.pixel_format_change ||
			plane->update_bits.horizontal_mirror_change ||
			plane->update_bits.rotation_change ||
			plane->update_bits.swizzle_change ||
			plane->update_bits.dcc_change ||
			plane->update_bits.bpp_change ||
			plane->update_bits.scaling_change ||
			plane->update_bits.plane_size_change);
	}
	return false;
}

void hwss_build_full_sequence(struct dc *dc,
	struct block_sequence block_sequence[MAX_HWSS_BLOCK_SEQUENCE_SIZE],
	unsigned int *num_steps,
	struct dc_state *context, bool program_phantom_pipe)
{
	(void)program_phantom_pipe;
	struct dc_plane_state *plane = NULL;
	struct dc_stream_state *stream = NULL;
	struct pipe_ctx *current_pipe = NULL;
	struct pipe_ctx *pipe = NULL;
	struct dce_hwseq *hws = dc->hwseq;
	unsigned int i;
	*num_steps = 0; // Initialize to 0
	struct block_sequence_state seq_state = { .steps = block_sequence, .num_steps = num_steps };

	for (i = 0; i < dc->res_pool->pipe_count; i++)
		dc->hwss.detect_pipe_changes(dc->current_state, context, &dc->current_state->res_ctx.pipe_ctx[i],
			&context->res_ctx.pipe_ctx[i]);

	/* Program triplebuffer if enabled */
	if (dc->hwss.program_triplebuffer != NULL && dc->debug.enable_tri_buf) {
		for (i = 0; i < dc->res_pool->pipe_count; i++) {
			pipe = &context->res_ctx.pipe_ctx[i];

			if (pipe->plane_state) {
				/* Turn off triple buffer for full update */
				hwss_add_hubp_program_triplebuffer(&seq_state,
					pipe->plane_res.hubp,
					pipe->plane_state->triplebuffer_flips);
			}
		}
	}

	/* Count hubp usage and force pstate change if needed */
	unsigned int prev_hubp_count = 0;
	unsigned int hubp_count = 0;

	for (i = 0; i < dc->res_pool->pipe_count; i++) {
		if (dc->current_state->res_ctx.pipe_ctx[i].plane_state)
			prev_hubp_count++;
		if (context->res_ctx.pipe_ctx[i].plane_state)
			hubp_count++;
	}

	if (prev_hubp_count == 0 && hubp_count > 0) {
		if (dc->res_pool->hubbub->funcs->force_pstate_change_control)
			hwss_add_hubbub_force_pstate_change_control(&seq_state, dc->res_pool->hubbub, true, false);
	}

	/* When disabling phantom pipes, turn on phantom OTG first */
	for (i = 0; i < dc->res_pool->pipe_count; i++) {
		struct dc_stream_state *pipe_stream = dc->current_state->res_ctx.pipe_ctx[i].stream;

		pipe = &dc->current_state->res_ctx.pipe_ctx[i];

		if (context->res_ctx.pipe_ctx[i].update_flags.bits.disable && pipe_stream &&
			dc_state_get_pipe_subvp_type(dc->current_state, pipe) == SUBVP_PHANTOM) {
			struct timing_generator *tg = dc->current_state->res_ctx.pipe_ctx[i].stream_res.tg;

			if (tg->funcs->enable_crtc) {
				if (dc->hwseq->funcs.blank_pixel_data_sequence)
					dc->hwseq->funcs.blank_pixel_data_sequence(dc, pipe, true, &seq_state);
				hwss_add_tg_enable_crtc(&seq_state, tg);
			}
		}
	}

	/* OTG blank before disabling all front ends */
	for (i = 0; i < dc->res_pool->pipe_count; i++) {
		if (context->res_ctx.pipe_ctx[i].update_flags.bits.disable
				&& !context->res_ctx.pipe_ctx[i].top_pipe
				&& !context->res_ctx.pipe_ctx[i].prev_odm_pipe
				&& context->res_ctx.pipe_ctx[i].stream) {

			if (dc->hwseq->funcs.blank_pixel_data_sequence) {
				dc->hwseq->funcs.blank_pixel_data_sequence(dc, &context->res_ctx.pipe_ctx[i],
					true, &seq_state);
			}
		}
	}

	/* Disconnect mpcc for pipes being disabled or with opp changes */
	for (i = 0; i < dc->res_pool->pipe_count; i++) {
		if (context->res_ctx.pipe_ctx[i].update_flags.bits.disable
			|| context->res_ctx.pipe_ctx[i].update_flags.bits.opp_changed) {
			struct hubbub *hubbub = dc->res_pool->hubbub;

			/* Phantom pipe DET should be 0, but if a pipe in use is being transitioned to phantom
			 * then we want to do the programming here (effectively it's being disabled). If we do
			 * the programming later the DET won't be updated until the OTG for the phantom pipe is
			 * turned on (i.e. in an MCLK switch) which can come in too late and cause issues with
			 * DET allocation.
			 */
			if ((context->res_ctx.pipe_ctx[i].update_flags.bits.disable ||
					(context->res_ctx.pipe_ctx[i].plane_state &&
					dc_state_get_pipe_subvp_type(context, &context->res_ctx.pipe_ctx[i]) ==
					SUBVP_PHANTOM))) {

				if (hubbub->funcs->program_det_size) {
					hwss_add_hubp_program_det_size(&seq_state, hubbub,
						dc->current_state->res_ctx.pipe_ctx[i].plane_res.hubp->inst, 0);
				}

				if (dc->res_pool->hubbub->funcs->program_det_segments) {
					hwss_add_hubp_program_det_segments(&seq_state, hubbub,
						dc->current_state->res_ctx.pipe_ctx[i].plane_res.hubp->inst, 0);
				}
			}

			if (hws->funcs.plane_atomic_disconnect_sequence)
				hws->funcs.plane_atomic_disconnect_sequence(dc, dc->current_state,
					&dc->current_state->res_ctx.pipe_ctx[i], &seq_state);
		}
	}

	/* update ODM for blanked OTG master pipes */
	for (i = 0; i < dc->res_pool->pipe_count; i++) {
		pipe = &context->res_ctx.pipe_ctx[i];
		if (resource_is_pipe_type(pipe, OTG_MASTER) &&
				!resource_is_pipe_type(pipe, DPP_PIPE) &&
				pipe->update_flags.bits.odm) {
			if (hws->funcs.update_odm_sequence)
				hws->funcs.update_odm_sequence(dc, context, pipe, &seq_state);
		}
	}

	for (i = 0; i < dc->res_pool->pipe_count; i++) {
		pipe = &context->res_ctx.pipe_ctx[i];
		if (pipe->update_flags.bits.disable) {
			struct cm_hist_control hist_disable = { .channels_enabled = 0 };

			hwss_add_dpp_program_cm_hist(&seq_state, pipe->plane_res.dpp,
				hist_disable, COLOR_SPACE_UNKNOWN);
		}
	}

	for (i = 0; i < dc->res_pool->pipe_count; i++) {
		pipe = &context->res_ctx.pipe_ctx[i];

		if (pipe->plane_state && !pipe->top_pipe) {
			while (pipe) {
				if (pipe->stream &&
						dc_state_get_pipe_subvp_type(context, pipe) != SUBVP_PHANTOM) {
					if (hws->funcs.program_pipe_sequence)
						hws->funcs.program_pipe_sequence(dc, pipe, context, &seq_state);
				}

				pipe = pipe->bottom_pipe;
			}
		}

		/* Program secondary blending tree and writeback pipes */
		pipe = &context->res_ctx.pipe_ctx[i];
		if (!pipe->top_pipe && !pipe->prev_odm_pipe
			&& pipe->stream && pipe->stream->num_wb_info > 0
			&& (pipe->update_flags.raw || (pipe->plane_state && dc_pipe_update_bits_is_any_set(&pipe->plane_state->update_bits))
				|| pipe->stream->update_flags.raw)) {

			if (hws->funcs.program_all_writeback_pipes_in_tree_sequence)
				hws->funcs.program_all_writeback_pipes_in_tree_sequence(dc, pipe->stream,
					context, &seq_state);
		}

		/* Avoid underflow by check of pipe line read when adding 2nd plane. */
		if (hws->wa.wait_hubpret_read_start_during_mpo_transition &&
				!pipe->top_pipe &&
				pipe->stream &&
				pipe->plane_res.hubp->funcs->hubp_wait_pipe_read_start &&
				dc->current_state->stream_status[0].plane_count == 1 &&
				context->stream_status[0].plane_count > 1) {
			hwss_add_hubp_wait_pipe_read_start(&seq_state, pipe->plane_res.hubp);
		}
	}

	for (i = 0; i < dc->res_pool->pipe_count; i++) {
		current_pipe = &context->res_ctx.pipe_ctx[i];

		while (current_pipe) {
			plane = current_pipe->plane_state;
			stream = current_pipe->stream;
			bool is_phantom = (dc_state_get_pipe_subvp_type(context, current_pipe) == SUBVP_PHANTOM);

			if (get_update_dchubp_dpp_flags_status(current_pipe)) {
				if (!is_phantom && plane && stream) {
					if (get_pipe_update_bits_status(current_pipe, plane, stream)) {
						struct plane_size size = plane->plane_size;

						size.surface_size = current_pipe->plane_res.scl_data.viewport;
						hwss_add_hubp_program_surface_config(&seq_state, current_pipe->plane_res.hubp,
							plane->format, &plane->tiling_info, size, plane->rotation, &plane->dcc,
							plane->horizontal_mirror, 0);
					}

					if (current_pipe->plane_res.hubp->funcs->hubp_program_mcache_id_and_split_coordinate)
						hwss_add_hubp_program_mcache_id(&seq_state, current_pipe->plane_res.hubp, &current_pipe->mcache_regs);

					if (current_pipe->plane_res.dpp->funcs->dpp_program_upsp)
						hwss_add_dpp_program_upsp(&seq_state, current_pipe->plane_res.dpp,
							&current_pipe->plane_res.scl_data.dscl_prog_data);
				}
			}
			current_pipe = current_pipe->bottom_pipe;
		}
	}
}

void hwss_build_post_unlock_full_sequence(struct dc *dc,
	struct block_sequence block_sequence[MAX_HWSS_BLOCK_SEQUENCE_SIZE],
	unsigned int *num_steps,
	struct dc_state *context)
{
	unsigned int i;
	struct dce_hwseq *hwseq = dc->hwseq;
	*num_steps = 0; // Initialize to 0
	struct block_sequence_state seq_state = { .steps = block_sequence, .num_steps = num_steps };

	/* Reset OPP for pipes transitioning from OPP_HEAD to non-OPP_HEAD */
	for (i = 0; i < dc->res_pool->pipe_count; i++) {
		if (resource_is_pipe_type(&dc->current_state->res_ctx.pipe_ctx[i], OPP_HEAD) &&
				!resource_is_pipe_type(&context->res_ctx.pipe_ctx[i], OPP_HEAD)) {

			if (dc->hwss.post_unlock_reset_opp_sequence)
				dc->hwss.post_unlock_reset_opp_sequence(dc, &dc->current_state->res_ctx.pipe_ctx[i],
					&seq_state);
		}
	}

	/* Disable planes that are being disabled */
	for (i = 0; i < dc->res_pool->pipe_count; i++) {
		if (context->res_ctx.pipe_ctx[i].update_flags.bits.disable) {
			if (dc->hwss.disable_plane_sequence)
				dc->hwss.disable_plane_sequence(dc, dc->current_state, &dc->current_state->res_ctx.pipe_ctx[i],
					&seq_state);
		}
	}

	/* Wait for flip pending on pipes being enabled */
	for (i = 0; i < dc->res_pool->pipe_count; i++) {
		struct pipe_ctx *pipe = &context->res_ctx.pipe_ctx[i];

		if (pipe->plane_state && !pipe->top_pipe && pipe->update_flags.bits.enable &&
			dc_state_get_pipe_subvp_type(context, pipe) != SUBVP_PHANTOM) {

			unsigned int polling_interval_us;
				polling_interval_us = 1;
			hwss_add_hubp_wait_flip_pending(&seq_state, pipe->plane_res.hubp, polling_interval_us);
		}
	}

	/* Wait for double buffer pending when ODM slice count increases */
	for (i = 0; i < dc->res_pool->pipe_count; i++) {
		struct pipe_ctx *pipe = &context->res_ctx.pipe_ctx[i];
		struct pipe_ctx *old_pipe = &dc->current_state->res_ctx.pipe_ctx[i];

		if (resource_is_pipe_type(old_pipe, OTG_MASTER) && resource_is_pipe_type(pipe, OTG_MASTER) &&
			resource_get_odm_slice_count(old_pipe) < resource_get_odm_slice_count(pipe) &&
			dc_state_get_pipe_subvp_type(context, pipe) != SUBVP_PHANTOM) {

			unsigned int polling_interval_us;
			polling_interval_us = 1;
			hwss_add_tg_wait_double_buffer_pending(&seq_state, pipe->stream_res.tg, 100000, polling_interval_us);
		}
	}

	/* Force pstate change control to false */
	if (dc->res_pool->hubbub->funcs->force_pstate_change_control)
		hwss_add_hubbub_force_pstate_change_control(&seq_state, dc->res_pool->hubbub, false, false);

	/* Program phantom pipes */
	for (i = 0; i < dc->res_pool->pipe_count; i++) {
		struct pipe_ctx *pipe = &context->res_ctx.pipe_ctx[i];

		if (pipe->plane_state && !pipe->top_pipe) {
			while (pipe) {
				if (pipe->stream && dc_state_get_pipe_subvp_type(context, pipe) == SUBVP_PHANTOM) {
					/* Phantom SW state must be updated before the pipe sequence is built,
					 * since the build reads the update flags and scaling params.
					 */
					if (dc->hwss.apply_update_flags_for_phantom)
						dc->hwss.apply_update_flags_for_phantom(pipe);
					if (dc->hwss.update_phantom_vp_position)
						dc->hwss.update_phantom_vp_position(dc, context, pipe);

					/* Program the phantom pipe - use program_pipe_sequence if available */
					if (dc->hwseq && dc->hwseq->funcs.program_pipe_sequence)
						dc->hwseq->funcs.program_pipe_sequence(dc, pipe, context, &seq_state);
				}
				pipe = pipe->bottom_pipe;
			}
		}
	}

	for (i = 0; i < dc->res_pool->pipe_count; i++) {
		struct pipe_ctx *pipe = &context->res_ctx.pipe_ctx[i];

		while (pipe) {
			struct dc_plane_state *plane = pipe->plane_state;
			struct dc_stream_state *stream = pipe->stream;
			bool is_phantom = (dc_state_get_pipe_subvp_type(context, pipe) == SUBVP_PHANTOM);

			if (get_update_dchubp_dpp_flags_status(pipe)) {
				if (is_phantom && plane && stream) {
					if (get_pipe_update_bits_status(pipe, plane, stream)) {
						struct plane_size size = plane->plane_size;

						size.surface_size = pipe->plane_res.scl_data.viewport;
						hwss_add_hubp_program_surface_config(&seq_state, pipe->plane_res.hubp,
							plane->format, &plane->tiling_info, size, plane->rotation, &plane->dcc,
							plane->horizontal_mirror, 0);
					}

					if (pipe->plane_res.hubp->funcs->hubp_program_mcache_id_and_split_coordinate)
						hwss_add_hubp_program_mcache_id(&seq_state, pipe->plane_res.hubp, &pipe->mcache_regs);
				}
			}
			pipe = pipe->bottom_pipe;
		}
	}

	/* Update force pstate if hwseq is available */
	if (hwseq && hwseq->funcs.update_force_pstate)
		hwss_add_update_force_pstate(&seq_state, dc, context);

	/* Program MALL pipe configuration */
	if (hwseq && hwseq->funcs.program_mall_pipe_config_sequence)
		hwseq->funcs.program_mall_pipe_config_sequence(dc, context, &seq_state);

	/* Apply DEDCN21 147 WA if needed */
	if (hwseq && hwseq->wa.DEGVIDCN21)
		hwss_add_hubbub_apply_dedcn21_147_wa(&seq_state, dc->res_pool->hubbub);

}

static uint32_t get_dcc_meta_propagation_delay(struct dc *dc, struct pipe_ctx *pipe_ctx)
{
	/* check if any surfaces are updating address while using flip immediate and dcc */
	while (pipe_ctx != NULL) {
		if (pipe_ctx->plane_state &&
				pipe_ctx->plane_state->dcc.enable &&
				pipe_ctx->plane_state->flip_immediate &&
				pipe_ctx->plane_state->update_bits.addr_update) {
			return dc->debug.dcc_meta_propagation_delay_us;
		}
		/* check next pipe */
		pipe_ctx = pipe_ctx->bottom_pipe;
	}
	return 0;
}

void hwss_build_fast_sequence(struct dc *dc,
		struct dc_dmub_cmd *dc_dmub_cmd,
		unsigned int dmub_cmd_count,
		struct block_sequence block_sequence[MAX_HWSS_BLOCK_SEQUENCE_SIZE],
		unsigned int *num_steps,
		struct pipe_ctx *pipe_ctx,
		struct dc_stream_status *stream_status,
		struct dc_state *context)
{
	struct dc_plane_state *plane = pipe_ctx->plane_state;
	struct dc_stream_state *stream = pipe_ctx->stream;
	struct dce_hwseq *hws = dc->hwseq;
	struct pipe_ctx *current_pipe = NULL;
	struct pipe_ctx *current_mpc_pipe = NULL;
	bool is_dmub_lock_required = false;
	unsigned int i = 0;
	struct block_sequence_state seq_state = { .steps = block_sequence, .num_steps = num_steps };

	*num_steps = 0; // Initialize to 0

	if (!plane || !stream)
		return;

	if (dc->hwss.wait_for_dcc_meta_propagation) {
		block_sequence[*num_steps].params.wait_for_dcc_meta_propagation_params.delay = get_dcc_meta_propagation_delay(dc, pipe_ctx);
		block_sequence[*num_steps].func = HUBP_WAIT_FOR_DCC_META_PROP;
		(*num_steps)++;
	}

	if (plane->flip_immediate && stream_status->mall_stream_config.type == SUBVP_MAIN &&
			dc->hwss.is_subvp_hw_lock_supported && dc->hwss.is_subvp_hw_lock_supported(dc))
		is_dmub_lock_required = true;

	if (dc->hwss.is_dmub_hw_lock_supported && dc->hwss.is_dmub_hw_lock_supported(dc)) {
		/* is_dmub_lock_required is reused by the matching unlock step below. */
		is_dmub_lock_required |= dc_state_is_fams2_in_use(dc, context) ||
					dmub_hw_lock_mgr_does_link_require_lock(dc, stream->link);
	}

	if (is_dmub_lock_required)
		hwss_add_dmub_hw_control_lock_fast(&seq_state, dc, true);

	hwss_add_optc_pipe_control_lock(&seq_state, dc, pipe_ctx, true);

	for (i = 0; i < dmub_cmd_count; i++) {
		block_sequence[*num_steps].params.send_dmcub_cmd_params.ctx = dc->ctx;
		block_sequence[*num_steps].params.send_dmcub_cmd_params.cmd = &(dc_dmub_cmd[i].dmub_cmd);
		block_sequence[*num_steps].params.send_dmcub_cmd_params.wait_type = dc_dmub_cmd[i].wait_type;
		block_sequence[*num_steps].func = DMUB_SEND_DMCUB_CMD;
		(*num_steps)++;
	}

	if (dc->hwss.setup_periodic_interrupt && stream->update_flags.bits.periodic_interrupt) {
		uint32_t start_line = 0;
		uint32_t end_line = 0;

		calc_vline_position(dc, pipe_ctx, &start_line, &end_line);
		block_sequence[*num_steps].params.setup_periodic_interrupt_params.tg =
				pipe_ctx->stream_res.tg;
		block_sequence[*num_steps].params.setup_periodic_interrupt_params.start_line =
				start_line;
		block_sequence[*num_steps].params.setup_periodic_interrupt_params.end_line =
				end_line;
		block_sequence[*num_steps].func = HWSS_SETUP_PERIODIC_INTERRUPT;
		(*num_steps)++;
	}

	if (stream->update_flags.bits.info_frame) {
		resource_build_info_frame(pipe_ctx);
		block_sequence[*num_steps].params.update_info_frame_params.dc = dc;
		block_sequence[*num_steps].params.update_info_frame_params.pipe_ctx = pipe_ctx;
		block_sequence[*num_steps].func = HWSS_UPDATE_INFO_FRAME;
		(*num_steps)++;

		/* The step only writes DPCD when the debug flag is set, so gate emission on it here. */
		if (dc_is_dp_signal(pipe_ctx->stream->signal) && dc->debug.enable_driver_sequence_debug)
			hwss_add_dp_trace_source_sequence(&seq_state, pipe_ctx->stream->link,
					DPCD_SOURCE_SEQ_AFTER_UPDATE_INFO_FRAME);
	}

	if (dc->hwss.set_dmdata_attributes && stream->update_flags.bits.dmdata &&
			stream->use_dynamic_meta && pipe_ctx->stream->dmdata_address.quad_part != 0) {
		struct dc_dmdata_attributes attr = { 0 };

		attr.dmdata_mode = DMDATA_HW_MODE;
		attr.dmdata_size = dc_is_hdmi_signal(pipe_ctx->stream->signal) ? 32 : 36;
		attr.address.quad_part = pipe_ctx->stream->dmdata_address.quad_part;
		attr.dmdata_dl_delta = 0;
		attr.dmdata_qos_mode = 0;
		attr.dmdata_qos_level = 0;
		attr.dmdata_repeat = 1; /* always repeat */
		attr.dmdata_updated = 1;
		attr.dmdata_sw_data = NULL;

		block_sequence[*num_steps].params.set_dmdata_attributes_params.hubp = pipe_ctx->plane_res.hubp;
		block_sequence[*num_steps].params.set_dmdata_attributes_params.attr = attr;
		block_sequence[*num_steps].func = HUBP_SET_DMDATA_ATTRIBUTES;
		(*num_steps)++;
	}

	/* Track cursor lock state - separate locks for attribute and position updates */
	bool enable_cursor_offload = dc_dmub_srv_is_cursor_offload_enabled(dc);

	/* Cursor attribute updates - separate lock/iterate/unlock */
	if (dc->hwss.set_cursor_attribute && stream->update_flags.bits.cursor_attr) {
		struct pipe_ctx *cursor_pipe_to_program = NULL;

		for (i = 0; i < MAX_PIPES; i++) {
			current_pipe = &context->res_ctx.pipe_ctx[i];

			if (current_pipe->stream != stream)
				continue;

			if (!cursor_pipe_to_program) {
				cursor_pipe_to_program = current_pipe;

				if (enable_cursor_offload && dc->hwss.begin_cursor_offload_update) {
					hwss_add_begin_cursor_offload_update(&seq_state, dc, current_pipe);
				} else {
					hwss_add_cursor_lock(&seq_state, dc, current_pipe, true);
					if (current_pipe->next_odm_pipe)
						hwss_add_cursor_lock(&seq_state, dc,
								current_pipe->next_odm_pipe, true);
				}
			}

			block_sequence[*num_steps].params.hubp_set_cursor_attributes_params.hubp =
				current_pipe->plane_res.hubp;
			block_sequence[*num_steps].params.hubp_set_cursor_attributes_params.attributes =
				&current_pipe->stream->cursor_attributes;
			block_sequence[*num_steps].func = HUBP_SET_CURSOR_ATTRIBUTES;
			(*num_steps)++;

			block_sequence[*num_steps].params.dpp_set_cursor_attributes_params.dpp =
				current_pipe->plane_res.dpp;
			block_sequence[*num_steps].params.dpp_set_cursor_attributes_params.attributes =
				&current_pipe->stream->cursor_attributes;
			block_sequence[*num_steps].func = DPP_SET_CURSOR_ATTRIBUTES;
			(*num_steps)++;

			if (dc->ctx->dmub_srv)
				hwss_add_send_update_cursor_info_to_dmu(
					&(struct block_sequence_state){ block_sequence, num_steps },
					current_pipe);

			hwss_add_set_cursor_sdr_white_level(&seq_state, current_pipe);

			if (enable_cursor_offload && dc->hwss.update_cursor_offload_pipe) {
				hwss_add_update_cursor_offload_pipe(&seq_state, dc, current_pipe);
			}
		}

		/* Unlock cursor attributes after all pipes have been programmed */
		if (cursor_pipe_to_program) {
			if (enable_cursor_offload && dc->hwss.commit_cursor_offload_update) {
				hwss_add_commit_cursor_offload_update(&seq_state, dc, cursor_pipe_to_program);
			} else {
				hwss_add_cursor_lock(&seq_state, dc, cursor_pipe_to_program, false);
				if (cursor_pipe_to_program->next_odm_pipe)
					hwss_add_cursor_lock(&seq_state, dc,
							cursor_pipe_to_program->next_odm_pipe, false);
			}
		}
	}

	/* Cursor position updates */
	if (dc->hwseq && dc->hwseq->funcs.build_cursor_pos_update_params &&
			dc->hwss.set_cursor_position && stream->update_flags.bits.cursor_pos) {
		struct pipe_ctx *cursor_pipe_to_program = NULL;

		for (i = 0; i < MAX_PIPES; i++) {
			struct dc_cursor_position pos;
			struct dc_cursor_mi_param param;

			current_pipe = &context->res_ctx.pipe_ctx[i];

			if (current_pipe->stream != stream ||
					(!current_pipe->plane_res.mi && !current_pipe->plane_res.hubp) ||
					!current_pipe->plane_state ||
					(!current_pipe->plane_res.xfm && !current_pipe->plane_res.dpp) ||
					(!current_pipe->plane_res.ipp && !current_pipe->plane_res.dpp))
				continue;

			if (!cursor_pipe_to_program) {
				cursor_pipe_to_program = current_pipe;

				if (enable_cursor_offload && dc->hwss.begin_cursor_offload_update) {
					hwss_add_begin_cursor_offload_update(&seq_state, dc, current_pipe);
				} else {
					hwss_add_cursor_lock(&seq_state, dc, current_pipe, true);
				}
			}

			dc->hwseq->funcs.build_cursor_pos_update_params(current_pipe, &pos, &param);

			block_sequence[*num_steps].params.set_cursor_position_params.dc = dc;
			block_sequence[*num_steps].params.set_cursor_position_params.hubp = current_pipe->plane_res.hubp;
			block_sequence[*num_steps].params.set_cursor_position_params.dpp = current_pipe->plane_res.dpp;
			block_sequence[*num_steps].params.set_cursor_position_params.pos = pos;
			block_sequence[*num_steps].params.set_cursor_position_params.param = param;
			block_sequence[*num_steps].func = SET_CURSOR_POSITION;
			(*num_steps)++;

			if (enable_cursor_offload && dc->hwss.update_cursor_offload_pipe) {
				hwss_add_update_cursor_offload_pipe(&seq_state, dc, current_pipe);
			}

			if (dc->ctx->dmub_srv)
				hwss_add_send_update_cursor_info_to_dmu(
					&(struct block_sequence_state){ block_sequence, num_steps },
					current_pipe);
		}

		/* Unlock cursor position after all pipes have been programmed */
		if (cursor_pipe_to_program) {
			if (enable_cursor_offload && dc->hwss.commit_cursor_offload_update) {
				hwss_add_commit_cursor_offload_update(&seq_state, dc, cursor_pipe_to_program);
			} else {
				hwss_add_cursor_lock(&seq_state, dc, cursor_pipe_to_program, false);
			}
		}
	}

	current_pipe = pipe_ctx;
	while (current_pipe) {
		if (current_pipe->stream->update_flags.bits.dither) {
			resource_build_bit_depth_reduction_params(current_pipe->stream, &current_pipe->stream->bit_depth_params);
			block_sequence[*num_steps].params.opp_program_fmt_params.opp = current_pipe->stream_res.opp;
			block_sequence[*num_steps].params.opp_program_fmt_params.fmt_bit_depth = &current_pipe->stream->bit_depth_params;
			block_sequence[*num_steps].params.opp_program_fmt_params.clamping = &current_pipe->stream->clamping;
			block_sequence[*num_steps].func = OPP_PROGRAM_FMT;
			(*num_steps)++;
		}

		current_mpc_pipe = current_pipe;
		while (current_mpc_pipe) {
			if (current_mpc_pipe->plane_state) {
				if (dc->hwss.set_flip_control_gsl && dc_pipe_update_bits_is_any_set(&current_mpc_pipe->plane_state->update_bits)) {
					block_sequence[*num_steps].params.set_flip_control_gsl_params.hubp = current_mpc_pipe->plane_res.hubp;
					block_sequence[*num_steps].params.set_flip_control_gsl_params.flip_immediate = current_mpc_pipe->plane_state->flip_immediate;
					block_sequence[*num_steps].func = HUBP_SET_FLIP_CONTROL_GSL;
					(*num_steps)++;
				}
				if (dc->hwss.program_triplebuffer && dc->debug.enable_tri_buf && dc_pipe_update_bits_is_any_set(&current_mpc_pipe->plane_state->update_bits)) {
					hwss_add_hubp_program_triplebuffer(&seq_state,
							current_mpc_pipe->plane_res.hubp,
							current_mpc_pipe->plane_state->triplebuffer_flips);
				}
				if (dc->hwss.prepare_plane_addr_update && current_mpc_pipe->plane_state->update_bits.addr_update) {
					if (resource_is_pipe_type(current_mpc_pipe, OTG_MASTER) &&
							stream_status->mall_stream_config.type == SUBVP_MAIN) {
						block_sequence[*num_steps].params.subvp_save_surf_addr.dc_dmub_srv = dc->ctx->dmub_srv;
						block_sequence[*num_steps].params.subvp_save_surf_addr.addr = &current_mpc_pipe->plane_state->address;
						block_sequence[*num_steps].params.subvp_save_surf_addr.subvp_index = current_mpc_pipe->subvp_index;
						block_sequence[*num_steps].func = DMUB_SUBVP_SAVE_SURF_ADDR;
						(*num_steps)++;
					}

					hwss_add_hubp_update_plane_addr(&seq_state, dc, current_mpc_pipe);
				}

				if (current_mpc_pipe->plane_state->update_bits.lut_3d &&
						current_mpc_pipe->plane_state->cm.flags.bits.lut3d_dma_enable &&
						/* RMCM drives the 3DLUT without a shaper */
						(current_mpc_pipe->plane_state->cm.flags.bits.shaper_enable ||
							current_mpc_pipe->plane_state->cm.flags.bits.rmcm_enable) &&
						current_mpc_pipe->plane_state->cm.flags.bits.lut3d_enable &&
						current_mpc_pipe->plane_res.hubp->funcs->hubp_enable_3dlut_fl) {
					block_sequence[*num_steps].params.hubp_enable_3dlut_fl_params.hubp =
						current_mpc_pipe->plane_res.hubp;
					block_sequence[*num_steps].func = HUBP_ENABLE_3DLUT_FL;
					(*num_steps)++;
				}
				if (current_mpc_pipe->plane_state->update_bits.gamma_change) {
					struct set_input_transfer_func_params itf_params;

					hwss_resolve_set_input_transfer_func_params(dc, current_mpc_pipe,
							&itf_params);
					hwss_add_dpp_set_input_transfer_func(&seq_state, &itf_params);
				}

				if (current_mpc_pipe->plane_state->update_bits.hdr_mult) {
					struct fixed31_32 multiplier = current_mpc_pipe->plane_state->hdr_mult;
					uint32_t hw_mult = 0x1f000; // 1.0 default multiplier
					struct custom_float_format fmt;

					fmt.exponenta_bits = 6;
					fmt.mantissa_bits = 12;
					fmt.sign = true;

					if (!dc_fixpt_eq(multiplier, dc_fixpt_from_int(0)) && // check != 0
						convert_to_custom_float_format(multiplier, &fmt, &hw_mult)) {
						block_sequence[*num_steps].params.dpp_set_hdr_multiplier_params.dpp = current_mpc_pipe->plane_res.dpp;
						block_sequence[*num_steps].params.dpp_set_hdr_multiplier_params.hw_mult = hw_mult;
						block_sequence[*num_steps].func = DPP_SET_HDR_MULTIPLIER;
						(*num_steps)++;
					}
				}

				if (dc->hwss.program_gamut_remap &&
						(current_mpc_pipe->plane_state->update_bits.gamut_remap_change ||
						 current_mpc_pipe->stream->update_flags.bits.gamut_remap)) {
					struct program_gamut_remap_params *params = &block_sequence[*num_steps].params.program_gamut_remap_params;
					params->dpp = current_mpc_pipe->plane_res.dpp;
					params->mpc = dc->res_pool->mpc;
					params->xfm = current_mpc_pipe->plane_res.xfm;
					params->mpcc_id = current_mpc_pipe->plane_res.mpcc_inst;
					params->plane = current_mpc_pipe->plane_state;
					params->stream = current_mpc_pipe->stream;
					params->is_top_pipe = current_mpc_pipe->top_pipe == NULL;
					block_sequence[*num_steps].func = DPP_PROGRAM_GAMUT_REMAP;
					(*num_steps)++;
				}
				if (current_mpc_pipe->plane_state->update_bits.input_csc_change) {
					hwss_add_dpp_setup_dpp(&seq_state,
						current_mpc_pipe->plane_res.dpp,
						current_mpc_pipe->plane_state);
				}
				if (current_mpc_pipe->plane_state->update_bits.coeff_reduction_change) {
					hwss_add_dpp_program_bias_and_scale(&seq_state,
						current_mpc_pipe->plane_res.dpp,
						current_mpc_pipe->plane_state);
				}
				if (current_mpc_pipe->plane_state->update_bits.cm_hist_change) {
					block_sequence[*num_steps].params.control_cm_hist_params.dpp
						= current_mpc_pipe->plane_res.dpp;
					block_sequence[*num_steps].params.control_cm_hist_params.cm_hist_control
						= current_mpc_pipe->plane_state->cm_hist_control;
					block_sequence[*num_steps].params.control_cm_hist_params.color_space
						= current_mpc_pipe->plane_state->color_space;
					block_sequence[*num_steps].func = DPP_PROGRAM_CM_HIST;
					(*num_steps)++;
				}

				if (current_mpc_pipe->plane_res.dpp &&
						current_mpc_pipe->plane_res.dpp->funcs->set_cursor_matrix &&
						current_mpc_pipe->plane_state->update_bits.cursor_csc_color_matrix_change) {
					block_sequence[*num_steps].params.dpp_set_cursor_matrix_params.dpp = current_mpc_pipe->plane_res.dpp;
					block_sequence[*num_steps].params.dpp_set_cursor_matrix_params.color_space = current_mpc_pipe->plane_state->color_space;
					block_sequence[*num_steps].params.dpp_set_cursor_matrix_params.cursor_csc_color_matrix = &current_mpc_pipe->plane_state->cursor_csc_color_matrix;
					block_sequence[*num_steps].func = DPP_SET_CURSOR_MATRIX;
					(*num_steps)++;
				}
			}
			if (hws->funcs.set_output_transfer_func && current_mpc_pipe->stream->update_flags.bits.out_tf) {
				struct set_output_transfer_func_params *otf_params =
					&block_sequence[*num_steps].params.set_output_transfer_func_params;

				otf_params->dpp = current_mpc_pipe->plane_res.dpp;
				otf_params->xfm = current_mpc_pipe->plane_res.xfm;
				otf_params->mpc = dc->res_pool->mpc;
				otf_params->mpcc_id = current_mpc_pipe->plane_res.mpcc_inst;
				otf_params->is_top_pipe = resource_is_pipe_type(current_mpc_pipe, OPP_HEAD);
				otf_params->stream = current_mpc_pipe->stream;
				block_sequence[*num_steps].func = DPP_SET_OUTPUT_TRANSFER_FUNC;
				(*num_steps)++;
			}
			if (should_driver_program_visual_confirm(dc, context) &&
				dc->hwss.update_visual_confirm_color) {
				block_sequence[*num_steps].params.update_visual_confirm_params.mpc = dc->res_pool->mpc;
				block_sequence[*num_steps].params.update_visual_confirm_params.color = &current_mpc_pipe->visual_confirm_color;
				block_sequence[*num_steps].params.update_visual_confirm_params.mpcc_id = current_mpc_pipe->plane_res.mpcc_inst;
				block_sequence[*num_steps].func = MPC_UPDATE_VISUAL_CONFIRM;
				(*num_steps)++;
			}
			if (current_mpc_pipe->stream->update_flags.bits.out_csc) {
				block_sequence[*num_steps].params.power_on_mpc_mem_pwr_params.mpc = dc->res_pool->mpc;
				block_sequence[*num_steps].params.power_on_mpc_mem_pwr_params.mpcc_id = current_mpc_pipe->plane_res.mpcc_inst;
				block_sequence[*num_steps].params.power_on_mpc_mem_pwr_params.power_on = true;
				block_sequence[*num_steps].func = MPC_POWER_ON_MPC_MEM_PWR;
				(*num_steps)++;

				if (current_mpc_pipe->stream->csc_color_matrix.enable_adjustment == true) {
					block_sequence[*num_steps].params.set_output_csc_params.mpc = dc->res_pool->mpc;
					block_sequence[*num_steps].params.set_output_csc_params.opp_id = current_mpc_pipe->stream_res.opp->inst;
					block_sequence[*num_steps].params.set_output_csc_params.regval = current_mpc_pipe->stream->csc_color_matrix.matrix;
					block_sequence[*num_steps].params.set_output_csc_params.ocsc_mode = MPC_OUTPUT_CSC_COEF_A;
					block_sequence[*num_steps].func = MPC_SET_OUTPUT_CSC;
					(*num_steps)++;
				} else {
					block_sequence[*num_steps].params.set_ocsc_default_params.mpc = dc->res_pool->mpc;
					block_sequence[*num_steps].params.set_ocsc_default_params.opp_id = current_mpc_pipe->stream_res.opp->inst;
					block_sequence[*num_steps].params.set_ocsc_default_params.color_space = current_mpc_pipe->stream->output_color_space;
					block_sequence[*num_steps].params.set_ocsc_default_params.ocsc_mode = MPC_OUTPUT_CSC_COEF_A;
					block_sequence[*num_steps].func = MPC_SET_OCSC_DEFAULT;
					(*num_steps)++;
				}
			}
			current_mpc_pipe = current_mpc_pipe->bottom_pipe;
		}
		current_pipe = current_pipe->next_odm_pipe;
	}

	hwss_add_optc_pipe_control_lock(&seq_state, dc, pipe_ctx, false);
	if (is_dmub_lock_required)
		hwss_add_dmub_hw_control_lock_fast(&seq_state, dc, false);

	current_pipe = pipe_ctx;
	while (current_pipe) {
		current_mpc_pipe = current_pipe;

		while (current_mpc_pipe) {
			if (!current_mpc_pipe->bottom_pipe && !current_mpc_pipe->next_odm_pipe &&
					current_mpc_pipe->stream && current_mpc_pipe->plane_state &&
					current_mpc_pipe->plane_state->update_bits.addr_update &&
					!current_mpc_pipe->plane_state->skip_manual_trigger) {
				if (dc->hwss.program_cursor_offload_now)
					hwss_add_program_cursor_update_now(&seq_state, dc->ctx->dmub_srv,
							current_mpc_pipe->stream_res.tg->inst);

				hwss_add_optc_program_manual_trigger(&seq_state, current_mpc_pipe->stream_res.tg);
			}
			current_mpc_pipe = current_mpc_pipe->bottom_pipe;
		}
		current_pipe = current_pipe->next_odm_pipe;
	}
}

void hwss_execute_sequence(struct dc *dc,
		struct block_sequence block_sequence[MAX_HWSS_BLOCK_SEQUENCE_SIZE],
		int num_steps)
{
	int i;
	union block_sequence_params *params;
	struct dce_hwseq *hws = dc->hwseq;

	for (i = 0; i < num_steps; i++) {
		params = &(block_sequence[i].params);
		switch (block_sequence[i].func) {

		case TG_LOCK:
			dc->hwss.tg_lock(&params->tg_lock_params);
			break;
		case TG_3DLUT_WA_UNLOCK:
			if (dc->hwseq->funcs.perform_3dlut_wa_unlock)
				dc->hwseq->funcs.perform_3dlut_wa_unlock(
						params->tg_3dlut_wa_unlock_params.tg,
						params->tg_3dlut_wa_unlock_params.hubp);
			break;
		case HUBP_SET_FLIP_CONTROL_GSL:
			params->set_flip_control_gsl_params.hubp->funcs->hubp_set_flip_control_surface_gsl(
				params->set_flip_control_gsl_params.hubp,
				params->set_flip_control_gsl_params.flip_immediate);
			break;
		case HUBP_PROGRAM_TRIPLEBUFFER:
			hwss_program_triplebuffer(params);
			break;
		case HUBP_UPDATE_PLANE_ADDR:
			params->update_plane_addr_params.hubp->funcs->hubp_program_surface_flip_and_addr(
					params->update_plane_addr_params.hubp,
					&params->update_plane_addr_params.address,
					params->update_plane_addr_params.flip_immediate,
					params->update_plane_addr_params.dcc);
			break;
		case DPP_SET_INPUT_TRANSFER_FUNC:
			hwss_dpp_set_input_transfer_func(params);
			break;
		case DPP_PROGRAM_GAMUT_REMAP:
			if (dc->hwss.program_gamut_remap)
				dc->hwss.program_gamut_remap(&params->program_gamut_remap_params);
			break;
		case HUBP_ENABLE_3DLUT_FL:
			hwss_hubp_enable_3dlut_fl(params);
			break;
		case OTG_SETUP_VERTICAL_INTERRUPT:
			hwss_tg_setup_vertical_interrupt0(params);
			break;
		case HWSS_SETUP_PERIODIC_INTERRUPT:
			if (dc->hwss.setup_periodic_interrupt)
				dc->hwss.setup_periodic_interrupt(
						params->setup_periodic_interrupt_params.tg,
						params->setup_periodic_interrupt_params.start_line,
						params->setup_periodic_interrupt_params.end_line);
			break;
		case HWSS_UPDATE_INFO_FRAME:
			hwss_update_info_frame(dc, params);
			break;
		case HUBP_SET_DMDATA_ATTRIBUTES:
			hwss_set_dmdata_attributes(params);
			break;
		case DPP_SETUP_DPP:
			hwss_setup_dpp(params);
			break;
		case DPP_PROGRAM_BIAS_AND_SCALE:
			hwss_program_bias_and_scale(params);
			break;
		case OPTC_PROGRAM_MANUAL_TRIGGER:
			hwss_program_manual_trigger(params);
			break;
		case DPP_SET_OUTPUT_TRANSFER_FUNC:
			hws->funcs.set_output_transfer_func(&params->set_output_transfer_func_params);
			break;
		case DPP_PROGRAM_UPSP:
			hwss_program_upsp(params);
			break;
		case MPC_UPDATE_VISUAL_CONFIRM:
			if (params->update_visual_confirm_params.mpc->funcs->set_bg_color)
				params->update_visual_confirm_params.mpc->funcs->set_bg_color(
						params->update_visual_confirm_params.mpc,
						params->update_visual_confirm_params.color,
						params->update_visual_confirm_params.mpcc_id);
			break;
		case MPC_POWER_ON_MPC_MEM_PWR:
			hwss_power_on_mpc_mem_pwr(params);
			break;
		case MPC_SET_OUTPUT_CSC:
			hwss_set_output_csc(params);
			break;
		case MPC_SET_OCSC_DEFAULT:
			hwss_set_ocsc_default(params);
			break;
		case DMUB_SEND_DMCUB_CMD:
			hwss_send_dmcub_cmd(params);
			break;
		case LSDMA_SEND_PIO_COPY:
			hwss_lsdma_send_pio_copy(params);
			break;
		case DMUB_SUBVP_SAVE_SURF_ADDR:
			hwss_subvp_save_surf_addr(params);
			break;
		case HUBP_WAIT_FOR_DCC_META_PROP:
			dc->hwss.wait_for_dcc_meta_propagation(params->wait_for_dcc_meta_propagation_params.delay);
			break;
		case DMUB_HW_CONTROL_LOCK_FAST:
			hwss_dmub_hw_control_lock_fast(params);
			break;
		case HUBP_PROGRAM_SURFACE_CONFIG:
			hwss_program_surface_config(params);
			break;
		case HUBP_PROGRAM_MCACHE_ID:
			hwss_program_mcache_id_and_split_coordinate(params);
			break;
		case DPP_PROGRAM_CM_HIST:
			hwss_program_cm_hist(params);
			break;
		case PROGRAM_CURSOR_UPDATE_NOW:
			dc->hwss.program_cursor_offload_now(
				params->program_cursor_update_now_params.dmub_srv,
				params->program_cursor_update_now_params.otg_inst);
			break;
		case HUBP_WAIT_PIPE_READ_START:
			params->hubp_wait_pipe_read_start_params.hubp->funcs->hubp_wait_pipe_read_start(
				params->hubp_wait_pipe_read_start_params.hubp);
			break;
		case OPTC_SET_ODM_COMBINE:
			hwss_set_odm_combine(params);
			break;
		case OPTC_SET_ODM_BYPASS:
			hwss_set_odm_bypass(params);
			break;
		case OPP_PIPE_CLOCK_CONTROL:
			hwss_opp_pipe_clock_control(params);
			break;
		case OPP_PROGRAM_LEFT_EDGE_EXTRA_PIXEL:
			hwss_opp_program_left_edge_extra_pixel(params);
			break;
		case DCCG_SET_DTO_DSCCLK:
			hwss_dccg_set_dto_dscclk(params);
			break;
		case DSC_SET_CONFIG:
			hwss_dsc_set_config(params);
			break;
		case DSC_ENABLE:
			hwss_dsc_enable(params);
			break;
		case TG_SET_DSC_CONFIG:
			hwss_tg_set_dsc_config(params);
			break;
		case DSC_DISCONNECT:
			hwss_dsc_disconnect(params);
			break;
		case DSC_READ_STATE:
			hwss_dsc_read_state(params);
			break;
		case DSC_ENABLE_WITH_OPP:
			hwss_dsc_enable_with_opp(params);
			break;
		case TG_PROGRAM_GLOBAL_SYNC:
			hwss_tg_program_global_sync(params);
			break;
		case TG_WAIT_FOR_STATE:
			hwss_tg_wait_for_state(params);
			break;
		case TG_WAIT_FOR_POSITION:
			hwss_tg_wait_for_position(params);
			break;
		case HUBP_GET_OUTSTANDING_REQ:
			hwss_hubp_get_outstanding_req(params);
			break;
		case TG_SET_VTG_PARAMS:
			hwss_tg_set_vtg_params(params);
			break;
		case TG_SETUP_VERTICAL_INTERRUPT2:
			hwss_tg_setup_vertical_interrupt2(params);
			break;
		case DPP_SET_HDR_MULTIPLIER:
			hwss_dpp_set_hdr_multiplier(params);
			break;
		case HUBP_PROGRAM_DET_SIZE:
			hwss_program_det_size(params);
			break;
		case HUBP_PROGRAM_DET_SEGMENTS:
			hwss_program_det_segments(params);
			break;
		case OPP_SET_DYN_EXPANSION:
			hwss_opp_set_dyn_expansion(params);
			break;
		case OPP_PROGRAM_FMT:
			hwss_opp_program_fmt(params);
			break;
		case OPP_PROGRAM_BIT_DEPTH_REDUCTION:
			hwss_opp_program_bit_depth_reduction(params);
			break;
		case OPP_SET_DISP_PATTERN_GENERATOR:
			hwss_opp_set_disp_pattern_generator(params);
			break;
		case ABM_SET_PIPE:
			hwss_abm_set_pipe(params);
			break;
		case ABM_SET_LEVEL:
			hwss_abm_set_level(params);
			break;
		case ABM_SET_IMMEDIATE_DISABLE:
			hwss_abm_set_immediate_disable(params);
			break;
		case PANEL_CNTL_STORE_BACKLIGHT_LEVEL:
			hwss_panel_cntl_store_backlight_level(params);
			break;
		case MPC_REMOVE_MPCC:
			hwss_mpc_remove_mpcc(params);
			break;
		case DC_SET_OPTIMIZED_REQUIRED:
			dc->optimized_required = hwss_dc_set_optimized_required(params);
			break;
		case HUBP_DISCONNECT:
			hwss_hubp_disconnect(params);
			break;
		case HUBBUB_FORCE_PSTATE_CHANGE_CONTROL:
			hwss_hubbub_force_pstate_change_control(params);
			break;
		case TG_ENABLE_CRTC:
			hwss_tg_enable_crtc(params);
			break;
		case TG_SET_GSL:
			hwss_tg_set_gsl(params);
			break;
		case TG_SET_GSL_SOURCE_SELECT:
			hwss_tg_set_gsl_source_select(params);
			break;
		case HUBP_WAIT_FLIP_PENDING:
			hwss_hubp_wait_flip_pending(params->hubp_wait_flip_pending_params.hubp,
				params->hubp_wait_flip_pending_params.polling_interval_us);
			break;
		case TG_WAIT_DOUBLE_BUFFER_PENDING:
			hwss_tg_wait_double_buffer_pending(params);
			break;
		case UPDATE_FORCE_PSTATE:
			hwss_update_force_pstate(params);
			break;
		case HUBBUB_APPLY_DEDCN21_147_WA:
			hwss_hubbub_apply_dedcn21_147_wa(params);
			break;
		case MPC_SET_DWB_MUX:
			hwss_mpc_set_dwb_mux(params);
			break;
		case MPC_DISABLE_DWB_MUX:
			hwss_mpc_disable_dwb_mux(params);
			break;
		case MCIF_WB_CONFIG_BUF:
			hwss_mcif_wb_config_buf(params);
			break;
		case MCIF_WB_CONFIG_ARB:
			hwss_mcif_wb_config_arb(params);
			break;
		case MCIF_WB_ENABLE:
			hwss_mcif_wb_enable(params);
			break;
		case MCIF_WB_DISABLE:
			hwss_mcif_wb_disable(params);
			break;
		case DWBC_ENABLE:
			hwss_dwbc_enable(params);
			break;
		case DWBC_DISABLE:
			hwss_dwbc_disable(params);
			break;
		case DWBC_UPDATE:
			hwss_dwbc_update(params);
			break;
		case HUBP_UPDATE_MALL_SEL:
			hwss_hubp_update_mall_sel(params);
			break;
		case HUBP_PREPARE_SUBVP_BUFFERING:
			hwss_hubp_prepare_subvp_buffering(params);
			break;
		case HUBP_SET_BLANK_EN:
			hwss_hubp_set_blank_en(params);
			break;
		case HUBP_DISABLE_CONTROL:
			hwss_hubp_disable_control(params);
			break;
		case HUBBUB_SOFT_RESET:
			hwss_hubbub_soft_reset(params);
			break;
		case HUBBUB_PERFMON_RESET:
			hwss_hubbub_perfmon_reset(params);
			break;
		case HUBBUB_PERFMON_ARM_OUT_OF_ORDER_BW:
			hwss_hubbub_perfmon_arm_out_of_order_bw(params);
			break;
		case HUBBUB_PERFMON_START_OUT_OF_ORDER_BW:
			hwss_hubbub_perfmon_start_out_of_order_bw(params);
			break;
		case HUBBUB_PERFMON_START_IN_ORDER_BW:
			hwss_hubbub_perfmon_start_in_order_bw(params);
			break;
		case HUBBUB_PERFMON_START_MEMORY_LATENCIES:
			hwss_hubbub_perfmon_start_memory_latencies(params);
			break;
		case HUBBUB_PERFMON_START_URGENT_ASSERTION_COUNT:
			hwss_hubbub_perfmon_start_urgent_assertion_count(params);
			break;
		case HUBBUB_PERFMON_START_URGENT_REQUEST_COUNT:
			hwss_hubbub_perfmon_start_urgent_request_count(params);
			break;
		case HUBBUB_PERFMON_START_URGENT_RAMP_LATENCY:
			hwss_hubbub_perfmon_start_urgent_ramp_latency(params);
			break;
		case HUBBUB_PERFMON_START_PREFETCH_DATA_SIZE:
			hwss_hubbub_perfmon_start_prefetch_data_size(params);
			break;
		case HUBBUB_PERFMON_GET_OUT_OF_ORDER_BW:
			hwss_hubbub_perfmon_get_out_of_order_bw(params);
			break;
		case HUBBUB_PERFMON_GET_IN_ORDER_BW:
			hwss_hubbub_perfmon_get_in_order_bw(params);
			break;
		case HUBBUB_PERFMON_GET_MEMORY_LATENCIES:
			hwss_hubbub_perfmon_get_memory_latencies(params);
			break;
		case HUBBUB_PERFMON_GET_URGENT_ASSERTION_COUNT:
			hwss_hubbub_perfmon_get_urgent_assertion_count(params);
			break;
		case HUBBUB_PERFMON_GET_URGENT_REQUEST_COUNT:
			hwss_hubbub_perfmon_get_urgent_request_count(params);
			break;
		case HUBBUB_PERFMON_GET_PREFETCH_DATA_SIZE:
			hwss_hubbub_perfmon_get_prefetch_data_size(params);
			break;
		case HUBBUB_PERFMON_GET_URGENT_RAMP_LATENCY:
			hwss_hubbub_perfmon_get_urgent_ramp_latency(params);
			break;
		case HUBP_CLK_CNTL:
			hwss_hubp_clk_cntl(params);
			break;
		case HUBP_INIT:
			hwss_hubp_init(params);
			break;
		case HUBP_SET_VM_SYSTEM_APERTURE_SETTINGS:
			hwss_hubp_set_vm_system_aperture_settings(params);
			break;
		case HUBP_SET_FLIP_INT:
			hwss_hubp_set_flip_int(params);
			break;
		case DPP_DPPCLK_CONTROL:
			hwss_dpp_dppclk_control(params);
			break;
		case DISABLE_PHANTOM_CRTC:
			hwss_disable_phantom_crtc(params);
			break;
		case DSC_PG_STATUS:
			hwss_dsc_pg_status(params);
			break;
		case DSC_WAIT_DISCONNECT_PENDING_CLEAR:
			hwss_dsc_wait_disconnect_pending_clear(params);
			break;
		case DSC_DISABLE:
			hwss_dsc_disable(params);
			break;
		case DCCG_SET_REF_DSCCLK:
			hwss_dccg_set_ref_dscclk(params);
			break;
		case DPP_PG_CONTROL:
			hwss_dpp_pg_control(params);
			break;
		case HUBP_PG_CONTROL:
			hwss_hubp_pg_control(params);
			break;
		case HUBP_RESET:
			hwss_hubp_reset(params);
			break;
		case DPP_RESET:
			hwss_dpp_reset(params);
			break;
		case DPP_ROOT_CLOCK_CONTROL:
			hwss_dpp_root_clock_control(params);
			break;
		case DC_IP_REQUEST_STATUS:
			hwss_dc_ip_request_status(params);
			break;
		case DC_IP_REQUEST_CNTL:
			hwss_dc_ip_request_cntl(params);
			break;
		case DCCG_UPDATE_DPP_DTO:
			hwss_dccg_update_dpp_dto(params);
			break;
		case HUBP_VTG_SEL:
			hwss_hubp_vtg_sel(params);
			break;
		case HUBP_SETUP2:
			hwss_hubp_setup2(params);
			break;
		case HUBP_SETUP:
			hwss_hubp_setup(params);
			break;
		case HUBP_SET_UNBOUNDED_REQUESTING:
			hwss_hubp_set_unbounded_requesting(params);
			break;
		case HUBP_SETUP_INTERDEPENDENT2:
			hwss_hubp_setup_interdependent2(params);
			break;
		case HUBP_SETUP_INTERDEPENDENT:
			hwss_hubp_setup_interdependent(params);
			break;
		case DPP_SET_CURSOR_MATRIX:
			hwss_dpp_set_cursor_matrix(params);
			break;
		case MPC_UPDATE_BLENDING:
			hwss_mpc_update_blending(params);
			break;
		case MPC_ASSERT_IDLE_MPCC:
			hwss_mpc_assert_idle_mpcc(params);
			break;
		case MPC_INSERT_PLANE:
			hwss_mpc_insert_plane(params);
			break;
		case DPP_SET_SCALER:
			hwss_dpp_set_scaler(params);
			break;
		case HUBP_MEM_PROGRAM_VIEWPORT:
			hwss_hubp_mem_program_viewport(params);
			break;
		case HWSS_BEGIN_CURSOR_OFFLOAD_UPDATE:
			hwss_begin_cursor_offload_update(dc, params);
			break;
		case HWSS_COMMIT_CURSOR_OFFLOAD_UPDATE:
			hwss_commit_cursor_offload_update(dc, params);
			break;
		case HWSS_UPDATE_CURSOR_OFFLOAD_PIPE:
			hwss_update_cursor_offload_pipe(dc, params);
			break;
		case ABORT_CURSOR_OFFLOAD_UPDATE:
			hwss_abort_cursor_offload_update(dc, params);
			break;
		case DC_SEND_CURSOR_INFO_TO_DMU:
			hwss_send_cursor_info_to_dmu(params);
			break;
		case SET_CURSOR_ATTRIBUTE:
			hwss_set_cursor_attribute(params);
			break;
		case HUBP_SET_CURSOR_ATTRIBUTES:
			hwss_hubp_set_cursor_attributes(params);
			break;
		case DPP_SET_CURSOR_ATTRIBUTES:
			hwss_dpp_set_cursor_attributes(params);
			break;
		case SET_CURSOR_POSITION:
			hwss_set_cursor_position(params);
			break;
		case SET_CURSOR_SDR_WHITE_LEVEL:
			hwss_set_cursor_sdr_white_level(params);
			break;
		case PROGRAM_OUTPUT_CSC:
			hwss_program_output_csc(params);
			break;
		case HUBP_SET_BLANK:
			hwss_hubp_set_blank(params);
			break;
		case PHANTOM_HUBP_POST_ENABLE:
			hwss_phantom_hubp_post_enable(params);
			break;
		case STREAM_ENC_UPDATE_HDMI_INFO_PACKETS:
			hwss_stream_enc_update_hdmi_info_packets(params);
			break;
		case HPO_FRL_STREAM_ENC_UPDATE_HDMI_INFO_PACKETS:
			hwss_hpo_frl_stream_enc_update_hdmi_info_packets(params);
			break;
		case HPO_DP_STREAM_ENC_UPDATE_DP_INFO_PACKETS_SDP_LINE_NUM:
			hwss_hpo_dp_stream_enc_update_dp_info_packets_sdp_line_num(params);
			break;
		case HPO_DP_STREAM_ENC_UPDATE_DP_INFO_PACKETS:
			hwss_hpo_dp_stream_enc_update_dp_info_packets(params);
			break;
		case STREAM_ENC_UPDATE_DP_INFO_PACKETS_SDP_LINE_NUM:
			hwss_stream_enc_update_dp_info_packets_sdp_line_num(params);
			break;
		case STREAM_ENC_UPDATE_DP_INFO_PACKETS:
			hwss_stream_enc_update_dp_info_packets(params);
			break;
		case STREAM_ENC_DP_SET_DSC_CONFIG:
			hwss_stream_enc_dp_set_dsc_config(params);
			break;
		case HPO_DP_STREAM_ENC_DP_SET_DSC_PPS_INFO_PACKET:
			hwss_hpo_dp_stream_enc_dp_set_dsc_pps_info_packet(params);
			break;
		case STREAM_ENC_DP_SET_DSC_PPS_INFO_PACKET:
			hwss_stream_enc_dp_set_dsc_pps_info_packet(params);
			break;
		case HPO_FRL_STREAM_ENC_SET_DSC_CONFIG:
			hwss_hpo_frl_stream_enc_set_dsc_config(params);
			break;
		case DP_TRACE_SOURCE_SEQUENCE:
			hwss_dp_trace_source_sequence(params);
			break;
		case LINK_INCREASE_MST_PAYLOAD:
			hwss_link_increase_mst_payload(params);
			break;
		case LINK_REDUCE_MST_PAYLOAD:
			hwss_link_reduce_mst_payload(params);
			break;
		case DP_SET_TEST_PATTERN:
			hwss_dp_set_test_pattern(params);
			break;
		case LINK_SET_DPMS_OFF:
			hwss_link_set_dpms_off(params);
			break;
		case AUDIO_AZ_DISABLE:
			hwss_audio_az_disable(params);
			break;
		case PREPARE_BANDWIDTH:
			hwss_prepare_bandwidth(dc, params);
			break;
		case LINK_SET_DPMS_ON:
			hwss_link_set_dpms_on(params);
			break;
		case CLK_MGR_SET_MAX_MEMCLK:
			hwss_clk_mgr_set_max_memclk(params);
			break;
		case CLK_MGR_UPDATE_CLOCKS:
			hwss_clk_mgr_update_clocks(params);
			break;
		case HUBBUB_PROGRAM_WATERMARKS:
			dc->optimized_required |= hwss_hubbub_program_watermarks(params);
			break;
		case HUBBUB_PROGRAM_ARBITER:
			dc->optimized_required |= hwss_hubbub_program_arbiter(params);
			break;
		case HUBBUB_PROGRAM_COMPBUF_SEGMENTS:
			hwss_hubbub_program_compbuf_segments(params);
			break;
		case DMUB_FAMS2_UPDATE_CONFIG:
			hwss_dmub_fams2_update_config(params);
			break;
		case TG_DELAY_CURSOR_UNTIL_VUPDATE:
			hwss_tg_delay_cursor_until_vupdate(params);
			break;
		case MPC_CURSOR_LOCK:
			hwss_mpc_cursor_lock(params);
			break;
		case DMUB_HW_LOCK_MGR_CMD:
			hwss_dmub_hw_lock_mgr_cmd(params);
			break;
		default:
			ASSERT(false);
			break;
		}
	}
}

void hwss_add_optc_pipe_control_lock(struct block_sequence_state *seq_state,
		struct dc *dc,
		struct pipe_ctx *pipe_ctx,
		bool lock)
{
	struct pipe_control_lock_params params = { 0 };
	unsigned int hubp_idx;
	unsigned int polling_interval_us = 1;

	if (!dc->hwss.build_pipe_control_lock_sequence ||
			!dc->hwss.build_pipe_control_lock_sequence(dc, pipe_ctx, lock, &params))
		return;

	for (hubp_idx = 0; hubp_idx < MAX_PIPES; hubp_idx++)
		if (params.hubps_to_wait_for_flip[hubp_idx])
			hwss_add_hubp_wait_flip_pending(seq_state, params.hubps_to_wait_for_flip[hubp_idx],
				polling_interval_us);

	if (params.gsl_lock) {
		hwss_add_tg_set_gsl(seq_state, params.gsl.tg, params.gsl.gsl);
		hwss_add_tg_set_gsl_source_select(seq_state, params.gsl_source_select.tg,
			params.gsl_source_select.group_idx, params.gsl_source_select.gsl_ready_signal);
	}

	if (params.tg_3dlut_wa_unlock) {
		if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
			seq_state->steps[*seq_state->num_steps].params.tg_3dlut_wa_unlock_params =
					params.tg_3dlut_wa_unlock_params;
			seq_state->steps[*seq_state->num_steps].func = TG_3DLUT_WA_UNLOCK;
			(*seq_state->num_steps)++;
		}
	} else {
		if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
			seq_state->steps[*seq_state->num_steps].params.tg_lock_params = params.tg_lock;
			seq_state->steps[*seq_state->num_steps].func = TG_LOCK;
			(*seq_state->num_steps)++;
		}
	}
}

void hwss_pipe_control_lock(struct dc *dc,
		struct pipe_ctx *pipe_ctx,
		bool lock)
{
	struct pipe_control_lock_params params = { 0 };
	unsigned int hubp_idx;
	unsigned int polling_interval_us = 1;

	if (!dc->hwss.build_pipe_control_lock_sequence ||
			!dc->hwss.build_pipe_control_lock_sequence(dc, pipe_ctx, lock, &params))
		return;

	for (hubp_idx = 0; hubp_idx < MAX_PIPES; hubp_idx++)
		if (params.hubps_to_wait_for_flip[hubp_idx])
			hwss_hubp_wait_flip_pending(
					params.hubps_to_wait_for_flip[hubp_idx],
					polling_interval_us);

	if (params.gsl_lock) {
		if (params.gsl.tg->funcs->set_gsl)
			params.gsl.tg->funcs->set_gsl(params.gsl.tg, &params.gsl.gsl);
		if (params.gsl_source_select.tg->funcs->set_gsl_source_select)
			params.gsl_source_select.tg->funcs->set_gsl_source_select(
					params.gsl_source_select.tg,
					params.gsl_source_select.group_idx,
					params.gsl_source_select.gsl_ready_signal);
	}

	if (params.tg_3dlut_wa_unlock) {
		dc->hwseq->funcs.perform_3dlut_wa_unlock(
				params.tg_3dlut_wa_unlock_params.tg,
				params.tg_3dlut_wa_unlock_params.hubp);
		return;
	}

	if (dc->hwss.tg_lock)
		dc->hwss.tg_lock(&params.tg_lock);
}

/*
 * Helper function to add HUBP set flip control GSL to block sequence
 */
void hwss_add_hubp_set_flip_control_gsl(struct block_sequence_state *seq_state,
		struct hubp *hubp,
		bool flip_immediate)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].params.set_flip_control_gsl_params.hubp = hubp;
		seq_state->steps[*seq_state->num_steps].params.set_flip_control_gsl_params.flip_immediate = flip_immediate;
		seq_state->steps[*seq_state->num_steps].func = HUBP_SET_FLIP_CONTROL_GSL;
		(*seq_state->num_steps)++;
	}
}

/*
 * Helper function to add HUBP program triplebuffer to block sequence
 */
void hwss_add_hubp_program_triplebuffer(struct block_sequence_state *seq_state,
		struct hubp *hubp,
		bool enableTripleBuffer)
{
	if (!hubp || !hubp->funcs->hubp_enable_tripleBuffer)
		return;

	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].params.program_triplebuffer_params.hubp = hubp;
		seq_state->steps[*seq_state->num_steps].params.program_triplebuffer_params.enableTripleBuffer = enableTripleBuffer;
		seq_state->steps[*seq_state->num_steps].func = HUBP_PROGRAM_TRIPLEBUFFER;
		(*seq_state->num_steps)++;
	}
}

/*
 * Helper function to add HUBP update plane address to block sequence
 */
void hwss_add_hubp_update_plane_addr(struct block_sequence_state *seq_state,
		struct dc *dc,
		struct pipe_ctx *pipe_ctx)
{
	struct hubp *hubp = pipe_ctx->plane_res.hubp;

	if (!dc->hwss.prepare_plane_addr_update || !hubp || !hubp->funcs->hubp_program_surface_flip_and_addr)
		return;

	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		struct update_plane_addr_params *params =
			&seq_state->steps[*seq_state->num_steps].params.update_plane_addr_params;

		dc->hwss.prepare_plane_addr_update(dc, pipe_ctx,
				&params->address, &params->flip_immediate);
		params->hubp = hubp;
		params->dcc = pipe_ctx->plane_state ? pipe_ctx->plane_state->dcc.enable : false;
		seq_state->steps[*seq_state->num_steps].func = HUBP_UPDATE_PLANE_ADDR;
		(*seq_state->num_steps)++;
	}
}

/*
 * Helper function to add DPP set input transfer function to block sequence
 */
void hwss_add_dpp_set_input_transfer_func(struct block_sequence_state *seq_state,
		const struct set_input_transfer_func_params *params)
{
	if (!seq_state || !seq_state->steps || !seq_state->num_steps || !params || !params->hws ||
			!params->hws->funcs.set_input_transfer_func)
		return;

	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		struct block_sequence *step = &seq_state->steps[*seq_state->num_steps];

		step->params.set_input_transfer_func_params = *params;
		step->func = DPP_SET_INPUT_TRANSFER_FUNC;
		(*seq_state->num_steps)++;
	}
}

/*
 * Helper function to add DPP program gamut remap to block sequence
 */
void hwss_add_dpp_program_gamut_remap(struct block_sequence_state *seq_state,
		struct pipe_ctx *pipe_ctx)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		struct program_gamut_remap_params *params = &seq_state->steps[*seq_state->num_steps].params.program_gamut_remap_params;
		params->xfm = pipe_ctx->plane_res.xfm;
		params->dpp = pipe_ctx->plane_res.dpp;
		params->mpc = pipe_ctx->stream->ctx->dc->res_pool->mpc;
		params->mpcc_id = pipe_ctx->plane_res.mpcc_inst;
		params->plane = pipe_ctx->plane_state;
		params->stream = pipe_ctx->stream;
		params->is_top_pipe = pipe_ctx->top_pipe == NULL;
		seq_state->steps[*seq_state->num_steps].func = DPP_PROGRAM_GAMUT_REMAP;
		(*seq_state->num_steps)++;
	}
}

/*
 * Helper function to add DPP program bias and scale to block sequence
 */
void hwss_add_dpp_program_bias_and_scale(struct block_sequence_state *seq_state,
		struct dpp *dpp,
		struct dc_plane_state *plane_state)
{
	if (!plane_state)
		return;

	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = DPP_PROGRAM_BIAS_AND_SCALE;
		seq_state->steps[*seq_state->num_steps].params.program_bias_and_scale_params.dpp = dpp;
		seq_state->steps[*seq_state->num_steps].params.program_bias_and_scale_params.bias_and_scale =
			plane_state->bias_and_scale;
		(*seq_state->num_steps)++;
	}
}

/*
 * Helper function to add OPTC program manual trigger to block sequence
 */
void hwss_add_optc_program_manual_trigger(struct block_sequence_state *seq_state,
		struct timing_generator *tg)
{
	if (!tg)
		return;

	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].params.program_manual_trigger_params.tg = tg;
		seq_state->steps[*seq_state->num_steps].func = OPTC_PROGRAM_MANUAL_TRIGGER;
		(*seq_state->num_steps)++;
	}
}

/*
 * Helper function to add DPP set output transfer function to block sequence
 */
void hwss_add_dpp_set_output_transfer_func(struct block_sequence_state *seq_state,
		struct dc *dc, struct pipe_ctx *pipe_ctx)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].params.set_output_transfer_func_params =
		(struct set_output_transfer_func_params) {
			.xfm = pipe_ctx->plane_res.xfm,
			.dpp = pipe_ctx->plane_res.dpp,
			.mpc = dc->res_pool->mpc,
			.mpcc_id = pipe_ctx->plane_res.mpcc_inst,
			.is_top_pipe = resource_is_pipe_type(pipe_ctx, OPP_HEAD),
			.stream = pipe_ctx->stream,
		};
		seq_state->steps[*seq_state->num_steps].func = DPP_SET_OUTPUT_TRANSFER_FUNC;
		(*seq_state->num_steps)++;
	}
}

void hwss_set_output_transfer_func(struct dc *dc, struct pipe_ctx *pipe_ctx)
{
	if (dc->hwseq->funcs.set_output_transfer_func) {
		dc->hwseq->funcs.set_output_transfer_func(
			&(struct set_output_transfer_func_params) {
				.xfm = pipe_ctx->plane_res.xfm,
				.dpp = pipe_ctx->plane_res.dpp,
				.mpc = dc->res_pool->mpc,
				.mpcc_id = pipe_ctx->plane_res.mpcc_inst,
				.is_top_pipe = resource_is_pipe_type(pipe_ctx, OPP_HEAD),
				.stream = pipe_ctx->stream,
			}
		);
	}
}

/*
 * Helper function to add MPC update visual confirm to block sequence
 */
void hwss_add_mpc_update_visual_confirm(struct block_sequence_state *seq_state,
		struct dc *dc,
		struct pipe_ctx *pipe_ctx,
		int mpcc_id)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].params.update_visual_confirm_params.mpc = dc->res_pool->mpc;
		seq_state->steps[*seq_state->num_steps].params.update_visual_confirm_params.color = &pipe_ctx->visual_confirm_color;
		seq_state->steps[*seq_state->num_steps].params.update_visual_confirm_params.mpcc_id = mpcc_id;
		seq_state->steps[*seq_state->num_steps].func = MPC_UPDATE_VISUAL_CONFIRM;
		(*seq_state->num_steps)++;
	}
}

/*
 * Helper function to add MPC power on MPC mem PWR to block sequence
 */
void hwss_add_mpc_power_on_mpc_mem_pwr(struct block_sequence_state *seq_state,
		struct mpc *mpc,
		int mpcc_id,
		bool power_on)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].params.power_on_mpc_mem_pwr_params.mpc = mpc;
		seq_state->steps[*seq_state->num_steps].params.power_on_mpc_mem_pwr_params.mpcc_id = mpcc_id;
		seq_state->steps[*seq_state->num_steps].params.power_on_mpc_mem_pwr_params.power_on = power_on;
		seq_state->steps[*seq_state->num_steps].func = MPC_POWER_ON_MPC_MEM_PWR;
		(*seq_state->num_steps)++;
	}
}

/*
 * Helper function to add MPC set output CSC to block sequence
 */
void hwss_add_mpc_set_output_csc(struct block_sequence_state *seq_state,
		struct mpc *mpc,
		int opp_id,
		const uint16_t *regval,
		enum mpc_output_csc_mode ocsc_mode)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].params.set_output_csc_params.mpc = mpc;
		seq_state->steps[*seq_state->num_steps].params.set_output_csc_params.opp_id = opp_id;
		seq_state->steps[*seq_state->num_steps].params.set_output_csc_params.regval = regval;
		seq_state->steps[*seq_state->num_steps].params.set_output_csc_params.ocsc_mode = ocsc_mode;
		seq_state->steps[*seq_state->num_steps].func = MPC_SET_OUTPUT_CSC;
		(*seq_state->num_steps)++;
	}
}

/*
 * Helper function to add MPC set OCSC default to block sequence
 */
void hwss_add_mpc_set_ocsc_default(struct block_sequence_state *seq_state,
		struct mpc *mpc,
		int opp_id,
		enum dc_color_space colorspace,
		enum mpc_output_csc_mode ocsc_mode)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].params.set_ocsc_default_params.mpc = mpc;
		seq_state->steps[*seq_state->num_steps].params.set_ocsc_default_params.opp_id = opp_id;
		seq_state->steps[*seq_state->num_steps].params.set_ocsc_default_params.color_space = colorspace;
		seq_state->steps[*seq_state->num_steps].params.set_ocsc_default_params.ocsc_mode = ocsc_mode;
		seq_state->steps[*seq_state->num_steps].func = MPC_SET_OCSC_DEFAULT;
		(*seq_state->num_steps)++;
	}
}

/*
 * Helper function to add DMUB send DMCUB command to block sequence
 */
void hwss_add_dmub_send_dmcub_cmd(struct block_sequence_state *seq_state,
		struct dc_context *ctx,
		union dmub_rb_cmd *cmd,
		enum dm_dmub_wait_type wait_type)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].params.send_dmcub_cmd_params.ctx = ctx;
		seq_state->steps[*seq_state->num_steps].params.send_dmcub_cmd_params.cmd = cmd;
		seq_state->steps[*seq_state->num_steps].params.send_dmcub_cmd_params.wait_type = wait_type;
		seq_state->steps[*seq_state->num_steps].func = DMUB_SEND_DMCUB_CMD;
		(*seq_state->num_steps)++;
	}
}

/*
 * Helper function to add DMUB SubVP save surface address to block sequence
 */
void hwss_add_dmub_subvp_save_surf_addr(struct block_sequence_state *seq_state,
		struct dc_dmub_srv *dc_dmub_srv,
		struct dc_plane_address *addr,
		uint8_t subvp_index)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].params.subvp_save_surf_addr.dc_dmub_srv = dc_dmub_srv;
		seq_state->steps[*seq_state->num_steps].params.subvp_save_surf_addr.addr = addr;
		seq_state->steps[*seq_state->num_steps].params.subvp_save_surf_addr.subvp_index = subvp_index;
		seq_state->steps[*seq_state->num_steps].func = DMUB_SUBVP_SAVE_SURF_ADDR;
		(*seq_state->num_steps)++;
	}
}

/*
 * Helper function to add HUBP wait pipe read start to block sequence
 */
void hwss_add_hubp_wait_pipe_read_start(struct block_sequence_state *seq_state,
		struct hubp *hubp)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].params.hubp_wait_pipe_read_start_params.hubp = hubp;
		seq_state->steps[*seq_state->num_steps].func = HUBP_WAIT_PIPE_READ_START;
		(*seq_state->num_steps)++;
	}
}

/*
 * Helper function to add OPTC set ODM combine to block sequence
 */
void hwss_add_optc_set_odm_combine(struct block_sequence_state *seq_state,
		struct timing_generator *tg, int opp_inst[MAX_PIPES], int opp_head_count,
		int odm_slice_width, int last_odm_slice_width)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].params.set_odm_combine_params.tg = tg;
		memcpy(seq_state->steps[*seq_state->num_steps].params.set_odm_combine_params.opp_inst, opp_inst, sizeof(int) * MAX_PIPES);
		seq_state->steps[*seq_state->num_steps].params.set_odm_combine_params.opp_head_count = opp_head_count;
		seq_state->steps[*seq_state->num_steps].params.set_odm_combine_params.odm_slice_width = odm_slice_width;
		seq_state->steps[*seq_state->num_steps].params.set_odm_combine_params.last_odm_slice_width = last_odm_slice_width;
		seq_state->steps[*seq_state->num_steps].func = OPTC_SET_ODM_COMBINE;
		(*seq_state->num_steps)++;
	}
}

/*
 * Helper function to add OPTC set ODM bypass to block sequence
 */
void hwss_add_optc_set_odm_bypass(struct block_sequence_state *seq_state,
		struct timing_generator *tg, struct dc_crtc_timing *timing)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].params.set_odm_bypass_params.tg = tg;
		seq_state->steps[*seq_state->num_steps].params.set_odm_bypass_params.timing = timing;
		seq_state->steps[*seq_state->num_steps].func = OPTC_SET_ODM_BYPASS;
		(*seq_state->num_steps)++;
	}
}

void hwss_send_dmcub_cmd(union block_sequence_params *params)
{
	struct dc_context *ctx = params->send_dmcub_cmd_params.ctx;
	union dmub_rb_cmd *cmd = params->send_dmcub_cmd_params.cmd;
	enum dm_dmub_wait_type wait_type = params->send_dmcub_cmd_params.wait_type;

	dc_wake_and_execute_dmub_cmd(ctx, cmd, wait_type);
}

void hwss_lsdma_send_pio_copy(union block_sequence_params *params)
{
	struct dc_dmub_srv *dc_dmub_srv = params->lsdma_send_pio_copy_params.dc_dmub_srv;
	uint64_t src_addr = params->lsdma_send_pio_copy_params.src_addr;
	uint64_t dst_addr = params->lsdma_send_pio_copy_params.dst_addr;
	uint32_t byte_count = params->lsdma_send_pio_copy_params.byte_count;
	uint32_t overlap_disable = params->lsdma_send_pio_copy_params.overlap_disable;

	dmub_lsdma_send_pio_copy_command(dc_dmub_srv, src_addr, dst_addr, byte_count, overlap_disable);
}

/*
 * Helper function to add TG program global sync to block sequence
 */
void hwss_add_tg_program_global_sync(struct block_sequence_state *seq_state,
		struct timing_generator *tg,
		int vready_offset,
		unsigned int vstartup_lines,
		unsigned int vupdate_offset_pixels,
		unsigned int vupdate_vupdate_width_pixels,
		unsigned int pstate_keepout_start_lines)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].params.tg_program_global_sync_params.tg = tg;
		seq_state->steps[*seq_state->num_steps].params.tg_program_global_sync_params.vready_offset = vready_offset;
		seq_state->steps[*seq_state->num_steps].params.tg_program_global_sync_params.vstartup_lines = vstartup_lines;
		seq_state->steps[*seq_state->num_steps].params.tg_program_global_sync_params.vupdate_offset_pixels = vupdate_offset_pixels;
		seq_state->steps[*seq_state->num_steps].params.tg_program_global_sync_params.vupdate_vupdate_width_pixels = vupdate_vupdate_width_pixels;
		seq_state->steps[*seq_state->num_steps].params.tg_program_global_sync_params.pstate_keepout_start_lines = pstate_keepout_start_lines;
		seq_state->steps[*seq_state->num_steps].func = TG_PROGRAM_GLOBAL_SYNC;
		(*seq_state->num_steps)++;
	}
}

/*
 * Helper function to add TG wait for state to block sequence
 */
void hwss_add_tg_wait_for_state(struct block_sequence_state *seq_state,
		struct timing_generator *tg,
		enum crtc_state state)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].params.tg_wait_for_state_params.tg = tg;
		seq_state->steps[*seq_state->num_steps].params.tg_wait_for_state_params.state = state;
		seq_state->steps[*seq_state->num_steps].func = TG_WAIT_FOR_STATE;
		(*seq_state->num_steps)++;
	}
}

/*
 * Helper function to add TG wait for a vertical position (OTG line) to block sequence
 */
/*
 * Helper function to add a wait for an OTG line to block sequence. When
 * window_valid is set, line is the end of the window that starts at window_start,
 * and if the position has already left the window when the step runs, the window
 * is missed: *window_valid is cleared and the step does not wait out a whole frame.
 */
void hwss_add_tg_wait_for_position(struct block_sequence_state *seq_state,
		struct timing_generator *tg,
		unsigned int line,
		unsigned int window_start,
		bool *window_valid)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].params.tg_wait_for_position_params.tg = tg;
		seq_state->steps[*seq_state->num_steps].params.tg_wait_for_position_params.line = line;
		seq_state->steps[*seq_state->num_steps].params.tg_wait_for_position_params.window_start = window_start;
		seq_state->steps[*seq_state->num_steps].params.tg_wait_for_position_params.window_valid = window_valid;
		seq_state->steps[*seq_state->num_steps].func = TG_WAIT_FOR_POSITION;
		(*seq_state->num_steps)++;
	}
}

/*
 * Helper function to add a HUBP outstanding request sample to block sequence
 */
void hwss_add_hubp_get_outstanding_req(struct block_sequence_state *seq_state,
		struct hubp *hubp,
		uint32_t *status)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].params.hubp_get_outstanding_req_params.hubp = hubp;
		seq_state->steps[*seq_state->num_steps].params.hubp_get_outstanding_req_params.status = status;
		seq_state->steps[*seq_state->num_steps].func = HUBP_GET_OUTSTANDING_REQ;
		(*seq_state->num_steps)++;
	}
}

/*
 * Helper function to add TG set VTG params to block sequence
 */
void hwss_add_tg_set_vtg_params(struct block_sequence_state *seq_state,
		struct timing_generator *tg,
		struct dc_crtc_timing *dc_crtc_timing,
		bool program_fp2)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].params.tg_set_vtg_params_params.tg = tg;
		seq_state->steps[*seq_state->num_steps].params.tg_set_vtg_params_params.timing = dc_crtc_timing;
		seq_state->steps[*seq_state->num_steps].params.tg_set_vtg_params_params.program_fp2 = program_fp2;
		seq_state->steps[*seq_state->num_steps].func = TG_SET_VTG_PARAMS;
		(*seq_state->num_steps)++;
	}
}

/*
 * Helper function to add OTG setup vertical interrupt0 to block sequence
 */
void hwss_add_vertical_interrupt_setup(struct block_sequence_state *seq_state,
		struct timing_generator *tg, uint32_t start_line, uint32_t end_line)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].params.tg_setup_vertical_interrupt0_params.tg = tg;
		seq_state->steps[*seq_state->num_steps].params.tg_setup_vertical_interrupt0_params.start_line = start_line;
		seq_state->steps[*seq_state->num_steps].params.tg_setup_vertical_interrupt0_params.end_line = end_line;
		seq_state->steps[*seq_state->num_steps].func = OTG_SETUP_VERTICAL_INTERRUPT;
		(*seq_state->num_steps)++;
	}
}

/*
 * Helper function to add TG setup vertical interrupt2 to block sequence
 */
void hwss_add_tg_setup_vertical_interrupt2(struct block_sequence_state *seq_state,
		struct timing_generator *tg, int start_line)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].params.tg_setup_vertical_interrupt2_params.tg = tg;
		seq_state->steps[*seq_state->num_steps].params.tg_setup_vertical_interrupt2_params.start_line = start_line;
		seq_state->steps[*seq_state->num_steps].func = TG_SETUP_VERTICAL_INTERRUPT2;
		(*seq_state->num_steps)++;
	}
}

/*
 * Helper function to add DPP set HDR multiplier to block sequence
 */
void hwss_add_dpp_set_hdr_multiplier(struct block_sequence_state *seq_state,
		struct dpp *dpp, uint32_t hw_mult)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].params.dpp_set_hdr_multiplier_params.dpp = dpp;
		seq_state->steps[*seq_state->num_steps].params.dpp_set_hdr_multiplier_params.hw_mult = hw_mult;
		seq_state->steps[*seq_state->num_steps].func = DPP_SET_HDR_MULTIPLIER;
		(*seq_state->num_steps)++;
	}
}

/*
 * Helper function to add HUBP program DET size to block sequence
 */
void hwss_add_hubp_program_det_size(struct block_sequence_state *seq_state,
		struct hubbub *hubbub,
		unsigned int hubp_inst,
		unsigned int det_buffer_size_kb)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].params.program_det_size_params.hubbub = hubbub;
		seq_state->steps[*seq_state->num_steps].params.program_det_size_params.hubp_inst = hubp_inst;
		seq_state->steps[*seq_state->num_steps].params.program_det_size_params.det_buffer_size_kb = det_buffer_size_kb;
		seq_state->steps[*seq_state->num_steps].func = HUBP_PROGRAM_DET_SIZE;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hubp_program_mcache_id(struct block_sequence_state *seq_state,
		struct hubp *hubp,
		struct dml2_hubp_pipe_mcache_regs *mcache_regs)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].params.program_mcache_id_and_split_coordinate.hubp = hubp;
		seq_state->steps[*seq_state->num_steps].params.program_mcache_id_and_split_coordinate.mcache_regs = mcache_regs;
		seq_state->steps[*seq_state->num_steps].func = HUBP_PROGRAM_MCACHE_ID;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hubbub_force_pstate_change_control(struct block_sequence_state *seq_state,
		struct hubbub *hubbub,
		bool enable,
		bool allow)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		struct block_sequence *step = &seq_state->steps[*seq_state->num_steps];
		union block_sequence_params *step_params = &step->params;

		step_params->hubbub_force_pstate_change_control_params.hubbub = hubbub;
		step_params->hubbub_force_pstate_change_control_params.enable = enable;
		step_params->hubbub_force_pstate_change_control_params.allow = allow;
		step->func = HUBBUB_FORCE_PSTATE_CHANGE_CONTROL;
		(*seq_state->num_steps)++;
	}
}

/*
 * Helper function to add HUBP program DET segments to block sequence
 */
void hwss_add_hubp_program_det_segments(struct block_sequence_state *seq_state,
		struct hubbub *hubbub,
		unsigned int hubp_inst,
		unsigned int det_size)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].params.program_det_segments_params.hubbub = hubbub;
		seq_state->steps[*seq_state->num_steps].params.program_det_segments_params.hubp_inst = hubp_inst;
		seq_state->steps[*seq_state->num_steps].params.program_det_segments_params.det_size = det_size;
		seq_state->steps[*seq_state->num_steps].func = HUBP_PROGRAM_DET_SEGMENTS;
		(*seq_state->num_steps)++;
	}
}

/*
 * Helper function to add OPP set dynamic expansion to block sequence
 */
void hwss_add_opp_set_dyn_expansion(struct block_sequence_state *seq_state,
		struct output_pixel_processor *opp,
		enum dc_color_space color_space,
		enum dc_color_depth color_depth,
		enum signal_type signal)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].params.opp_set_dyn_expansion_params.opp = opp;
		seq_state->steps[*seq_state->num_steps].params.opp_set_dyn_expansion_params.color_space = color_space;
		seq_state->steps[*seq_state->num_steps].params.opp_set_dyn_expansion_params.color_depth = color_depth;
		seq_state->steps[*seq_state->num_steps].params.opp_set_dyn_expansion_params.signal = signal;
		seq_state->steps[*seq_state->num_steps].func = OPP_SET_DYN_EXPANSION;
		(*seq_state->num_steps)++;
	}
}

/*
 * Helper function to add OPP program FMT to block sequence
 */
void hwss_add_opp_program_fmt(struct block_sequence_state *seq_state,
		struct output_pixel_processor *opp,
		struct bit_depth_reduction_params *fmt_bit_depth,
		struct clamping_and_pixel_encoding_params *clamping)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].params.opp_program_fmt_params.opp = opp;
		seq_state->steps[*seq_state->num_steps].params.opp_program_fmt_params.fmt_bit_depth = fmt_bit_depth;
		seq_state->steps[*seq_state->num_steps].params.opp_program_fmt_params.clamping = clamping;
		seq_state->steps[*seq_state->num_steps].func = OPP_PROGRAM_FMT;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_opp_program_left_edge_extra_pixel(struct block_sequence_state *seq_state,
		struct output_pixel_processor *opp,
		enum dc_pixel_encoding pixel_encoding,
		bool is_otg_master)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = OPP_PROGRAM_LEFT_EDGE_EXTRA_PIXEL;
		seq_state->steps[*seq_state->num_steps].params.opp_program_left_edge_extra_pixel_params.opp = opp;
		seq_state->steps[*seq_state->num_steps].params.opp_program_left_edge_extra_pixel_params.pixel_encoding = pixel_encoding;
		seq_state->steps[*seq_state->num_steps].params.opp_program_left_edge_extra_pixel_params.is_otg_master = is_otg_master;
		(*seq_state->num_steps)++;
	}
}

bool hwss_should_skip_abm_immediate_disable(const struct pipe_ctx *pipe_ctx)
{
	const struct dc_stream_state *stream = pipe_ctx->stream;
	const struct dc_link *link = stream->link;

	// make a short term w/a for an issue that backlight ramping unexpectedly paused in the middle,
	// will decouple backlight from ABM and redefine DMUB interface, then this w/a could be removed
	return (stream->abm_level == 0 || stream->abm_level == ABM_LEVEL_IMMEDIATE_DISABLE) &&
			(link && !link->panel_config.cacp.cacp_supported);
}

bool hwss_prepare_abm_set_pipe(const struct pipe_ctx *pipe_ctx,
		struct set_abm_pipe_params *params)
{
	struct abm *abm = pipe_ctx->stream_res.abm;
	struct timing_generator *tg = pipe_ctx->stream_res.tg;
	struct panel_cntl *panel_cntl = NULL;

	memset(params, 0, sizeof(*params));

	if (!pipe_ctx->stream || !pipe_ctx->stream->link)
		return false;

	panel_cntl = pipe_ctx->stream->link->panel_cntl;

	if (!abm || !tg || !panel_cntl)
		return false;

	params->abm = abm;
	params->otg_inst = tg->inst;
	params->panel_inst = panel_cntl->inst;
	params->pwrseq_inst = panel_cntl->pwrseq_inst;
	params->abm_feature_support = dmub_abm_feature_support(abm, params->panel_inst);

	return true;
}

/*
 * Helper function to add ABM set pipe to block sequence
 */
bool hwss_add_abm_set_pipe(struct block_sequence_state *seq_state,
		struct pipe_ctx *pipe_ctx)
{
	struct set_abm_pipe_params prepared = {};

	if (!seq_state || !seq_state->steps || !seq_state->num_steps ||
			*seq_state->num_steps >= MAX_HWSS_BLOCK_SEQUENCE_SIZE || !pipe_ctx)
		return false;

	if (!hwss_prepare_abm_set_pipe(pipe_ctx, &prepared) ||
			!prepared.abm->funcs || !prepared.abm->funcs->set_pipe_ex)
		return false;

	seq_state->steps[*seq_state->num_steps].func = ABM_SET_PIPE;
	seq_state->steps[*seq_state->num_steps].params.set_abm_pipe_params = prepared;
	(*seq_state->num_steps)++;

	return true;
}

/*
 * Helper function to add ABM set level to block sequence
 */
void hwss_add_abm_set_level(struct block_sequence_state *seq_state,
		struct abm *abm,
		uint32_t abm_level)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].params.set_abm_level_params.abm = abm;
		seq_state->steps[*seq_state->num_steps].params.set_abm_level_params.abm_level = abm_level;
		seq_state->steps[*seq_state->num_steps].func = ABM_SET_LEVEL;
		(*seq_state->num_steps)++;
	}
}

/*
 * Helper function to add TG enable CRTC to block sequence
 */
void hwss_add_tg_enable_crtc(struct block_sequence_state *seq_state,
		struct timing_generator *tg)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].params.tg_enable_crtc_params.tg = tg;
		seq_state->steps[*seq_state->num_steps].func = TG_ENABLE_CRTC;
		(*seq_state->num_steps)++;
	}
}

/*
 * Helper function to add HUBP wait flip pending to block sequence
 */
void hwss_add_hubp_wait_flip_pending(struct block_sequence_state *seq_state,
		struct hubp *hubp,
		unsigned int polling_interval_us)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].params.hubp_wait_flip_pending_params.hubp = hubp;
		seq_state->steps[*seq_state->num_steps].params.hubp_wait_flip_pending_params.polling_interval_us = polling_interval_us;
		seq_state->steps[*seq_state->num_steps].func = HUBP_WAIT_FLIP_PENDING;
		(*seq_state->num_steps)++;
	}
}

/*
 * Helper function to add TG wait double buffer pending to block sequence
 */
void hwss_add_tg_wait_double_buffer_pending(struct block_sequence_state *seq_state,
		struct timing_generator *tg,
		unsigned int timeout_us,
		unsigned int polling_interval_us)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].params.tg_wait_double_buffer_pending_params.tg = tg;
		seq_state->steps[*seq_state->num_steps].params.tg_wait_double_buffer_pending_params.timeout_us = timeout_us;
		seq_state->steps[*seq_state->num_steps].params.tg_wait_double_buffer_pending_params.polling_interval_us = polling_interval_us;
		seq_state->steps[*seq_state->num_steps].func = TG_WAIT_DOUBLE_BUFFER_PENDING;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hubp_enable_3dlut_fl(struct block_sequence_state *seq_state,
		struct hubp *hubp)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].params.hubp_enable_3dlut_fl_params.hubp = hubp;
		seq_state->steps[*seq_state->num_steps].func = HUBP_ENABLE_3DLUT_FL;
		(*seq_state->num_steps)++;
	}
}

void hwss_program_triplebuffer(union block_sequence_params *params)
{
	struct hubp *hubp = params->program_triplebuffer_params.hubp;

	if (hubp && hubp->funcs->hubp_enable_tripleBuffer)
		hubp->funcs->hubp_enable_tripleBuffer(hubp,
				params->program_triplebuffer_params.enableTripleBuffer);
}

void hwss_program_manual_trigger(union block_sequence_params *params)
{
	struct timing_generator *tg = params->program_manual_trigger_params.tg;

	if (tg && tg->funcs->program_manual_trigger)
		tg->funcs->program_manual_trigger(tg);
}

void hwss_setup_dpp(union block_sequence_params *params)
{
	struct setup_dpp_params *p = &params->setup_dpp_params;

	if (p->dpp && p->dpp->funcs->dpp_setup) {
		p->dpp->funcs->dpp_setup(p->dpp,
				p->format,
				EXPANSION_MODE_ZERO,
				p->input_csc_color_matrix,
				p->color_space,
				NULL,
				p->upsp_mode);
	}
}

void hwss_program_bias_and_scale(union block_sequence_params *params)
{
	struct program_bias_and_scale_params *p = &params->program_bias_and_scale_params;

	//TODO :for CNVC set scale and bias registers if necessary
	if (p->dpp && p->dpp->funcs->dpp_program_bias_and_scale)
		p->dpp->funcs->dpp_program_bias_and_scale(p->dpp, &p->bias_and_scale);
}

void hwss_program_upsp(union block_sequence_params *params)
{
	struct dpp *dpp = params->program_upsp_params.dpp;
	const struct dscl_prog_data *dscl_prog_data = params->program_upsp_params.dscl_prog_data;

	if (dpp && dscl_prog_data && dpp->funcs->dpp_program_upsp)
		dpp->funcs->dpp_program_upsp(dpp, dscl_prog_data);
}

void hwss_power_on_mpc_mem_pwr(union block_sequence_params *params)
{
	struct mpc *mpc = params->power_on_mpc_mem_pwr_params.mpc;
	int mpcc_id = params->power_on_mpc_mem_pwr_params.mpcc_id;
	bool power_on = params->power_on_mpc_mem_pwr_params.power_on;

	if (mpc->funcs->power_on_mpc_mem_pwr)
		mpc->funcs->power_on_mpc_mem_pwr(mpc, mpcc_id, power_on);
}

void hwss_set_output_csc(union block_sequence_params *params)
{
	struct mpc *mpc = params->set_output_csc_params.mpc;
	int opp_id = params->set_output_csc_params.opp_id;
	const uint16_t *matrix = params->set_output_csc_params.regval;
	enum mpc_output_csc_mode ocsc_mode = params->set_output_csc_params.ocsc_mode;

	if (mpc->funcs->set_output_csc != NULL)
		mpc->funcs->set_output_csc(mpc,
				opp_id,
				matrix,
				ocsc_mode);
}

void hwss_set_ocsc_default(union block_sequence_params *params)
{
	struct mpc *mpc = params->set_ocsc_default_params.mpc;
	int opp_id = params->set_ocsc_default_params.opp_id;
	enum dc_color_space colorspace = params->set_ocsc_default_params.color_space;
	enum mpc_output_csc_mode ocsc_mode = params->set_ocsc_default_params.ocsc_mode;

	if (mpc->funcs->set_ocsc_default != NULL)
		mpc->funcs->set_ocsc_default(mpc,
				opp_id,
				colorspace,
				ocsc_mode);
}

void hwss_subvp_save_surf_addr(union block_sequence_params *params)
{
	struct dc_dmub_srv *dc_dmub_srv = params->subvp_save_surf_addr.dc_dmub_srv;
	const struct dc_plane_address *addr = params->subvp_save_surf_addr.addr;
	uint8_t subvp_index = params->subvp_save_surf_addr.subvp_index;

	dc_dmub_srv_subvp_save_surf_addr(dc_dmub_srv, addr, subvp_index);
}

void hwss_program_surface_config(union block_sequence_params *params)
{
	struct hubp *hubp = params->program_surface_config_params.hubp;
	enum surface_pixel_format format = params->program_surface_config_params.format;
	struct dc_tiling_info *tiling_info = params->program_surface_config_params.tiling_info;
	struct plane_size size = params->program_surface_config_params.plane_size;
	enum dc_rotation_angle rotation = params->program_surface_config_params.rotation;
	struct dc_plane_dcc_param *dcc = params->program_surface_config_params.dcc;
	bool horizontal_mirror = params->program_surface_config_params.horizontal_mirror;
	int compat_level = params->program_surface_config_params.compat_level;

	hubp->funcs->hubp_program_surface_config(
		hubp,
		format,
		tiling_info,
		&size,
		rotation,
		dcc,
		horizontal_mirror,
		compat_level);

	hubp->power_gated = false;
}

void hwss_program_mcache_id_and_split_coordinate(union block_sequence_params *params)
{
	struct hubp *hubp = params->program_mcache_id_and_split_coordinate.hubp;
	struct dml2_hubp_pipe_mcache_regs *mcache_regs = params->program_mcache_id_and_split_coordinate.mcache_regs;

	hubp->funcs->hubp_program_mcache_id_and_split_coordinate(hubp, mcache_regs);

}

void hwss_program_cm_hist(union block_sequence_params *params)
{
	struct dpp *dpp = params->control_cm_hist_params.dpp;

	if (dpp && dpp->funcs->dpp_cm_hist_control)
		dpp->funcs->dpp_cm_hist_control(dpp,
			params->control_cm_hist_params.cm_hist_control,
			params->control_cm_hist_params.color_space);
}

void get_surface_tile_visual_confirm_color(
		struct pipe_ctx *pipe_ctx,
		struct tg_color *color)
{
	uint32_t color_value = MAX_TG_COLOR_VALUE;
	/* Determine the overscan color based on the bottom-most plane's context */
	struct pipe_ctx *bottom_pipe_ctx  = pipe_ctx;

	while (bottom_pipe_ctx->bottom_pipe != NULL)
		bottom_pipe_ctx = bottom_pipe_ctx->bottom_pipe;

	switch (bottom_pipe_ctx->plane_state->tiling_info.gfx9.swizzle) {
	case DC_SW_LINEAR:
		/* LINEAR Surface - set border color to red */
		color->color_r_cr = (uint16_t)color_value;
		break;
	default:
		break;
	}
}

/**
 * hwss_wait_for_all_blank_complete - wait for all active OPPs to finish pending blank
 * pattern updates
 *
 * @dc: [in] dc reference
 * @context: [in] hardware context in use
 */
void hwss_wait_for_all_blank_complete(struct dc *dc,
		struct dc_state *context)
{
	struct pipe_ctx *opp_head;
	struct dce_hwseq *hws = dc->hwseq;
	int i;

	if (!hws->funcs.wait_for_blank_complete)
		return;

	for (i = 0; i < MAX_PIPES; i++) {
		opp_head = &context->res_ctx.pipe_ctx[i];

		if (!resource_is_pipe_type(opp_head, OPP_HEAD) ||
				dc_state_get_pipe_subvp_type(context, opp_head) == SUBVP_PHANTOM)
			continue;

		hws->funcs.wait_for_blank_complete(opp_head->stream_res.opp);
	}
}

void hwss_wait_for_odm_update_pending_complete(struct dc *dc, struct dc_state *context)
{
	struct pipe_ctx *otg_master;
	struct timing_generator *tg;
	int i;

	for (i = 0; i < MAX_PIPES; i++) {
		otg_master = &context->res_ctx.pipe_ctx[i];
		if (!resource_is_pipe_type(otg_master, OTG_MASTER) ||
				dc_state_get_pipe_subvp_type(context, otg_master) == SUBVP_PHANTOM)
			continue;
		tg = otg_master->stream_res.tg;
		if (tg->funcs->wait_odm_doublebuffer_pending_clear)
			tg->funcs->wait_odm_doublebuffer_pending_clear(tg);
		if (tg->funcs->wait_otg_disable)
			tg->funcs->wait_otg_disable(tg);
	}

	/* ODM update may require to reprogram blank pattern for each OPP */
	hwss_wait_for_all_blank_complete(dc, context);
}

/**
 * hwss_restart_otg_for_dp_test_link_retrain - restart the OTGs of a link retrained
 * by a DP test request, with the stream's planes left attached
 *
 * Disables the OTGs, programs the pixel clock and audio if requested, restores
 * the ODM combine configuration cleared by disable_crtc, then re-enables the
 * OTGs. The caller must have already turned DPMS off and updated the stream and
 * link resources in @context for the new link settings.
 *
 * @dc: [in] dc reference
 * @context: [in] hardware context in use
 * @otg_masters: [in] OTG master pipes of the streams being retrained
 * @otg_master_count: [in] number of entries in @otg_masters
 * @program_pix_clk: [in] program pixel clock and audio, needed when the link encoding changes
 * @audio_output: [in] audio output per OTG master, used if @program_pix_clk
 */
void hwss_restart_otg_for_dp_test_link_retrain(struct dc *dc,
		struct dc_state *context,
		struct pipe_ctx **otg_masters,
		uint8_t otg_master_count,
		bool program_pix_clk,
		struct audio_output *audio_output)
{
	int i;

	// TODO: Confirm with HW docs if disable/re-enable is actually required here
	for (i = 0; i < otg_master_count; i++)
		otg_masters[i]->stream_res.tg->funcs->disable_crtc(otg_masters[i]->stream_res.tg);

	if (program_pix_clk) {
		for (i = 0; i < otg_master_count; i++) {
			struct pipe_ctx *pipe = otg_masters[i];
			struct audio *audio = pipe->stream_res.audio;

			if (pipe->stream_res.pix_clk_params.controller_id != CONTROLLER_ID_UNDEFINED)
				pipe->clock_source->funcs->program_pix_clk(
						pipe->clock_source,
						&pipe->stream_res.pix_clk_params,
						dc->link_srv->dp_get_encoding_format(&pipe->link_config.dp_link_settings),
						&pipe->pll_settings);

			if (audio != NULL) {
				const struct link_hwss *link_hwss = get_link_hwss(
						pipe->stream->link, &pipe->link_res);

				link_hwss->setup_audio_output(pipe, &audio_output[i], audio->inst);

				audio->funcs->az_configure(
						audio,
						pipe->stream->signal,
						&audio_output[i].crtc_info,
						&pipe->stream->audio_info,
						&audio_output[i].dp_link_info);

				if (dc->config.disable_hbr_audio_dp2 &&
						audio->funcs->az_disable_hbr_audio &&
						dc->link_srv->dp_is_128b_132b_signal(pipe))
					audio->funcs->az_disable_hbr_audio(audio);
			}
		}
	}

	for (i = 0; i < otg_master_count; i++) {
		struct pipe_ctx *pipe = otg_masters[i];

		/* disable_crtc cleared the ODM segment config */
		if (pipe->next_odm_pipe) {
			struct pipe_ctx *opp_heads[MAX_PIPES];
			int opp_inst[MAX_PIPES] = {0};
			int opp_head_count = resource_get_opp_heads_for_otg_master(pipe, &context->res_ctx, opp_heads);
			int j;

			for (j = 0; j < opp_head_count; j++)
				opp_inst[j] = opp_heads[j]->stream_res.opp->inst;

			pipe->stream_res.tg->funcs->set_odm_combine(pipe->stream_res.tg, opp_inst, opp_head_count,
					resource_get_odm_slice_dst_width(pipe, false),
					resource_get_odm_slice_dst_width(pipe, true));
		}

		pipe->stream_res.tg->funcs->enable_crtc(pipe->stream_res.tg);
	}
}

void hwss_reset_unused_det(struct dc *dc, struct dc_state *context)
{
	struct hubbub *hubbub = dc->res_pool->hubbub;
	unsigned int i, j;

	if (!hubbub || !hubbub->funcs->program_det_segments)
		return;

	for (i = 0; i < dc->res_pool->pipe_count; i++) {
		struct hubp *hubp = dc->res_pool->hubps[i];
		bool hubp_in_use = false;

		if (!hubp)
			continue;

		for (j = 0; j < dc->res_pool->pipe_count; j++) {
			const struct pipe_ctx *pipe = &context->res_ctx.pipe_ctx[j];

			/* A plane-less pipe renders from the DPG, its HUBP (assigned with the stream) needs no DET */
			if (pipe->plane_state && pipe->plane_res.hubp &&
					pipe->plane_res.hubp->inst == hubp->inst) {
				hubp_in_use = true;
				break;
			}
		}

		if (!hubp_in_use)
			hubbub->funcs->program_det_segments(hubbub, hubp->inst, 0);
	}
}

void hwss_wait_for_no_pipes_pending(struct dc *dc, struct dc_state *context)
{
	int i;

	for (i = 0; i < MAX_PIPES; i++) {
		int count = 0;
		struct pipe_ctx *pipe = &context->res_ctx.pipe_ctx[i];

		if (!pipe->plane_state || dc_state_get_pipe_subvp_type(context, pipe) == SUBVP_PHANTOM)
			continue;

		/* Timeout 100 ms */
		while (count < 100000) {
			/* Must set to false to start with, due to OR in update function */
			pipe->plane_state->status.is_flip_pending = false;
			dc->hwss.update_pending_status(pipe);
			if (!pipe->plane_state->status.is_flip_pending)
				break;
			udelay(1);
			count++;
		}
		ASSERT(!pipe->plane_state->status.is_flip_pending);
	}
}

void hwss_wait_for_outstanding_hw_updates(struct dc *dc, struct dc_state *dc_context)
{
/*
 * This function calls HWSS to wait for any potentially double buffered
 * operations to complete. It should be invoked as a pre-amble prior
 * to full update programming before asserting any HW locks.
 */
	unsigned int pipe_idx;
	int opp_inst;
	int opp_count = dc->res_pool->res_cap->num_opp;
	struct hubp *hubp;
	int mpcc_inst;
	const struct pipe_ctx *pipe_ctx;

	for (pipe_idx = 0; pipe_idx < dc->res_pool->pipe_count; pipe_idx++) {
		pipe_ctx = &dc_context->res_ctx.pipe_ctx[pipe_idx];

		if (!pipe_ctx->stream)
			continue;

		/* For full update we must wait for all double buffer updates, not just DRR updates. This
		 * is particularly important for minimal transitions. Only check for OTG_MASTER pipes,
		 * as non-OTG Master pipes share the same OTG as
		 */
		if (resource_is_pipe_type(pipe_ctx, OTG_MASTER) && dc->hwss.wait_for_all_pending_updates) {
			dc->hwss.wait_for_all_pending_updates(pipe_ctx);
		}

		hubp = pipe_ctx->plane_res.hubp;
		if (!hubp)
			continue;

		mpcc_inst = hubp->inst;
		// MPCC inst is equal to pipe index in practice
		for (opp_inst = 0; opp_inst < opp_count; opp_inst++) {
			if ((dc->res_pool->opps[opp_inst] != NULL) &&
				(dc->res_pool->opps[opp_inst]->mpcc_disconnect_pending[mpcc_inst])) {
				dc->res_pool->mpc->funcs->wait_for_idle(dc->res_pool->mpc, mpcc_inst);
				dc->res_pool->opps[opp_inst]->mpcc_disconnect_pending[mpcc_inst] = false;
				break;
			}
		}
	}
	hwss_wait_for_odm_update_pending_complete(dc, dc_context);
}

void hwss_process_outstanding_hw_updates(struct dc *dc, struct dc_state *dc_context)
{
	/* wait for outstanding updates */
	hwss_wait_for_outstanding_hw_updates(dc, dc_context);

	/* perform outstanding post update programming */
	if (dc->hwss.program_outstanding_updates)
		dc->hwss.program_outstanding_updates(dc, dc_context);
}

void hwss_set_odm_combine(union block_sequence_params *params)
{
	struct timing_generator *tg = params->set_odm_combine_params.tg;
	int *opp_inst = params->set_odm_combine_params.opp_inst;
	int opp_head_count = params->set_odm_combine_params.opp_head_count;
	int odm_slice_width = params->set_odm_combine_params.odm_slice_width;
	int last_odm_slice_width = params->set_odm_combine_params.last_odm_slice_width;

	if (tg && tg->funcs->set_odm_combine)
		tg->funcs->set_odm_combine(tg, opp_inst, opp_head_count,
				odm_slice_width, last_odm_slice_width);
}

void hwss_set_odm_bypass(union block_sequence_params *params)
{
	struct timing_generator *tg = params->set_odm_bypass_params.tg;
	const struct dc_crtc_timing *timing = params->set_odm_bypass_params.timing;

	if (tg && tg->funcs->set_odm_bypass)
		tg->funcs->set_odm_bypass(tg, timing);
}

void hwss_opp_pipe_clock_control(union block_sequence_params *params)
{
	struct output_pixel_processor *opp = params->opp_pipe_clock_control_params.opp;
	bool enable = params->opp_pipe_clock_control_params.enable;

	if (opp && opp->funcs->opp_pipe_clock_control)
		opp->funcs->opp_pipe_clock_control(opp, enable);
}

void hwss_opp_program_left_edge_extra_pixel(union block_sequence_params *params)
{
	struct output_pixel_processor *opp = params->opp_program_left_edge_extra_pixel_params.opp;
	enum dc_pixel_encoding pixel_encoding = params->opp_program_left_edge_extra_pixel_params.pixel_encoding;
	bool is_otg_master = params->opp_program_left_edge_extra_pixel_params.is_otg_master;

	if (opp && opp->funcs->opp_program_left_edge_extra_pixel)
		opp->funcs->opp_program_left_edge_extra_pixel(opp, pixel_encoding, is_otg_master);
}

void hwss_dccg_set_dto_dscclk(union block_sequence_params *params)
{
	struct dccg *dccg = params->dccg_set_dto_dscclk_params.dccg;
	int inst = params->dccg_set_dto_dscclk_params.inst;
	int num_slices_h = params->dccg_set_dto_dscclk_params.num_slices_h;

	if (dccg && dccg->funcs->set_dto_dscclk)
		dccg->funcs->set_dto_dscclk(dccg, inst, num_slices_h);
}

void hwss_dsc_set_config(union block_sequence_params *params)
{
	struct display_stream_compressor *dsc;

	if (!params)
		return;

	dsc = params->dsc_set_config_params.dsc;

	if (dsc && dsc->funcs && dsc->funcs->dsc_set_config)
		dsc->funcs->dsc_set_config(dsc);
}

void hwss_dsc_enable(union block_sequence_params *params)
{
	struct display_stream_compressor *dsc = params->dsc_enable_params.dsc;
	int opp_inst = params->dsc_enable_params.opp_inst;

	if (dsc && dsc->funcs->dsc_enable)
		dsc->funcs->dsc_enable(dsc, opp_inst);
}

void hwss_tg_set_dsc_config(union block_sequence_params *params)
{
	struct timing_generator *tg;

	if (!params)
		return;

	tg = params->tg_set_dsc_config_params.tg;

	if (tg && tg->funcs && tg->funcs->set_dsc_config)
		tg->funcs->set_dsc_config(tg,
			params->tg_set_dsc_config_params.dsc_mode,
			params->tg_set_dsc_config_params.bytes_per_pixel,
			params->tg_set_dsc_config_params.slice_width);
}

void hwss_dsc_disconnect(union block_sequence_params *params)
{
	struct display_stream_compressor *dsc = params->dsc_disconnect_params.dsc;

	if (dsc && dsc->funcs->dsc_disconnect)
		dsc->funcs->dsc_disconnect(dsc);
}

void hwss_dsc_read_state(union block_sequence_params *params)
{
	struct display_stream_compressor *dsc = params->dsc_read_state_params.dsc;
	struct dcn_dsc_state *dsc_state = params->dsc_read_state_params.dsc_state;

	if (dsc && dsc->funcs->dsc_read_state)
		dsc->funcs->dsc_read_state(dsc, dsc_state);
}

void hwss_dsc_enable_with_opp(union block_sequence_params *params)
{
	struct display_stream_compressor *dsc = params->dsc_enable_with_opp_params.dsc;

	if (dsc && dsc->funcs->dsc_enable)
		dsc->funcs->dsc_enable(dsc, params->dsc_enable_with_opp_params.opp_inst);
}

void hwss_tg_program_global_sync(union block_sequence_params *params)
{
	struct timing_generator *tg = params->tg_program_global_sync_params.tg;
	int vready_offset = params->tg_program_global_sync_params.vready_offset;
	unsigned int vstartup_lines = params->tg_program_global_sync_params.vstartup_lines;
	unsigned int vupdate_offset_pixels = params->tg_program_global_sync_params.vupdate_offset_pixels;
	unsigned int vupdate_vupdate_width_pixels = params->tg_program_global_sync_params.vupdate_vupdate_width_pixels;
	unsigned int pstate_keepout_start_lines = params->tg_program_global_sync_params.pstate_keepout_start_lines;

	if (tg->funcs->program_global_sync) {
		tg->funcs->program_global_sync(tg, vready_offset, vstartup_lines,
			vupdate_offset_pixels, vupdate_vupdate_width_pixels, pstate_keepout_start_lines);
	}
}

void hwss_tg_wait_for_state(union block_sequence_params *params)
{
	struct timing_generator *tg = params->tg_wait_for_state_params.tg;
	enum crtc_state state = params->tg_wait_for_state_params.state;

	if (tg->funcs->wait_for_state)
		tg->funcs->wait_for_state(tg, state);
}

/*
 * Poll the TG vertical position until it reaches the target OTG line, at its
 * next occurrence approached from below. The OTG vertical counter is 0-based
 * and wraps at v_total, with active starting at OTG_V_BLANK_END (not 0), so the
 * vblank region can straddle the wrap. The initial position decides the phases,
 * and is not sampled again to change that decision:
 *   below target_line - skip phase 1, only phase 2 is needed,
 *   at or above it    - phase 1 first, which waits out the wrap.
 * and then the phases:
 *   phase 1 - advance until the counter is below target_line,
 *   phase 2 - advance until the counter reaches target_line.
 * With a window, the initial position must be inside the window, so being at or
 * above the end line is only valid for a window that crosses the wrap.
 * target_line must be in [1, v_total-1], 0 and v_total are degenerate and will
 * simply run out the guard. Each phase is bounded so a stalled or non-moving TG
 * can never hang the block sequence.
 */
void hwss_tg_wait_for_position(union block_sequence_params *params)
{
	struct timing_generator *tg = params->tg_wait_for_position_params.tg;
	unsigned int target_line = params->tg_wait_for_position_params.line;
	struct crtc_position position = {0};
	unsigned int initial_line;
	unsigned int guard;

	if (!tg->funcs->get_position)
		return;

	tg->funcs->get_position(tg, &position);
	initial_line = position.vertical_count;

	/*
	 * Arming takes longer than a line. If the position already left the window,
	 * the end line would only be reached a whole frame later, so report the window
	 * as missed instead. A window with start at or after end crosses the wrap.
	 */
	if (params->tg_wait_for_position_params.window_valid) {
		unsigned int start_line = params->tg_wait_for_position_params.window_start;
		bool in_window;

		if (start_line < target_line)
			in_window = initial_line >= start_line
					&& initial_line < target_line;
		else
			in_window = initial_line >= start_line
					|| initial_line < target_line;

		if (!in_window) {
			*params->tg_wait_for_position_params.window_valid = false;
			return;
		}
	}

	/* phase 1: only if the initial position is at or above the target, wait out the wrap */
	if (initial_line >= target_line) {
		guard = 100000; /* 100000 * 1us = 100ms cap */
		do {
			tg->funcs->get_position(tg, &position);
			if (position.vertical_count < target_line)
				break;
			udelay(1);
		} while (--guard);
	}

	/* phase 2: climb to the target */
	guard = 100000;
	do {
		tg->funcs->get_position(tg, &position);
		if (position.vertical_count >= target_line)
			break;
		udelay(1);
	} while (--guard);
}

/*
 * Get the HUBP outstanding request status once and OR it into the caller's
 * sink, so a sink cleared before a window accumulates everything seen in it.
 */
void hwss_hubp_get_outstanding_req(union block_sequence_params *params)
{
	struct hubp *hubp = params->hubp_get_outstanding_req_params.hubp;
	uint32_t *status = params->hubp_get_outstanding_req_params.status;

	if (hubp && status && hubp->funcs->hubp_get_outstanding_req_status)
		*status |= hubp->funcs->hubp_get_outstanding_req_status(hubp);
}

void hwss_tg_set_vtg_params(union block_sequence_params *params)
{
	struct timing_generator *tg = params->tg_set_vtg_params_params.tg;
	struct dc_crtc_timing *timing = params->tg_set_vtg_params_params.timing;
	bool program_fp2 = params->tg_set_vtg_params_params.program_fp2;

	if (tg->funcs->set_vtg_params)
		tg->funcs->set_vtg_params(tg, timing, program_fp2);
}

void hwss_hubp_enable_3dlut_fl(union block_sequence_params *params)
{
	struct hubp *hubp = params->hubp_enable_3dlut_fl_params.hubp;

	if (hubp->funcs->hubp_enable_3dlut_fl)
		hubp->funcs->hubp_enable_3dlut_fl(hubp, true);
}

void hwss_update_info_frame(struct dc *dc, union block_sequence_params *params)
{
	struct pipe_ctx *pipe_ctx = params->update_info_frame_params.pipe_ctx;

	if (dc->hwss.update_info_frame)
		dc->hwss.update_info_frame(pipe_ctx);
}

void hwss_setup_periodic_interrupt(struct dc *dc, struct pipe_ctx *pipe_ctx)
{
	uint32_t start_line = 0;
	uint32_t end_line = 0;

	if (dc->hwss.setup_periodic_interrupt) {
		calc_vline_position(dc, pipe_ctx, &start_line, &end_line);
		dc->hwss.setup_periodic_interrupt(
				pipe_ctx->stream_res.tg,
				start_line,
				end_line);
	}
}

void hwss_tg_setup_vertical_interrupt0(union block_sequence_params *params)
{
	struct timing_generator *tg = params->tg_setup_vertical_interrupt0_params.tg;
	uint32_t start_line = params->tg_setup_vertical_interrupt0_params.start_line;
	uint32_t end_line = params->tg_setup_vertical_interrupt0_params.end_line;

	if (tg->funcs->setup_vertical_interrupt0)
		tg->funcs->setup_vertical_interrupt0(tg, start_line, end_line);
}

void hwss_tg_setup_vertical_interrupt2(union block_sequence_params *params)
{
	struct timing_generator *tg = params->tg_setup_vertical_interrupt2_params.tg;
	int start_line = params->tg_setup_vertical_interrupt2_params.start_line;

	if (tg->funcs->setup_vertical_interrupt2)
		tg->funcs->setup_vertical_interrupt2(tg, start_line);
}

void hwss_dpp_set_hdr_multiplier(union block_sequence_params *params)
{
	struct dpp *dpp = params->dpp_set_hdr_multiplier_params.dpp;
	uint32_t hw_mult = params->dpp_set_hdr_multiplier_params.hw_mult;

	if (dpp->funcs->dpp_set_hdr_multiplier)
		dpp->funcs->dpp_set_hdr_multiplier(dpp, hw_mult);
}

void hwss_program_det_size(union block_sequence_params *params)
{
	struct hubbub *hubbub = params->program_det_size_params.hubbub;
	unsigned int hubp_inst = params->program_det_size_params.hubp_inst;
	unsigned int det_buffer_size_kb = params->program_det_size_params.det_buffer_size_kb;

	if (hubbub->funcs->program_det_size)
		hubbub->funcs->program_det_size(hubbub, hubp_inst, det_buffer_size_kb);
}

void hwss_program_det_segments(union block_sequence_params *params)
{
	struct hubbub *hubbub = params->program_det_segments_params.hubbub;
	unsigned int hubp_inst = params->program_det_segments_params.hubp_inst;
	unsigned int det_size = params->program_det_segments_params.det_size;

	if (hubbub->funcs->program_det_segments)
		hubbub->funcs->program_det_segments(hubbub, hubp_inst, det_size);
}

void hwss_opp_set_dyn_expansion(union block_sequence_params *params)
{
	struct output_pixel_processor *opp = params->opp_set_dyn_expansion_params.opp;
	enum dc_color_space color_space = params->opp_set_dyn_expansion_params.color_space;
	enum dc_color_depth color_depth = params->opp_set_dyn_expansion_params.color_depth;
	enum signal_type signal = params->opp_set_dyn_expansion_params.signal;

	if (opp->funcs->opp_set_dyn_expansion)
		opp->funcs->opp_set_dyn_expansion(opp, color_space, color_depth, signal);
}

void hwss_opp_program_fmt(union block_sequence_params *params)
{
	struct output_pixel_processor *opp = params->opp_program_fmt_params.opp;
	struct bit_depth_reduction_params *fmt_bit_depth = params->opp_program_fmt_params.fmt_bit_depth;
	struct clamping_and_pixel_encoding_params *clamping = params->opp_program_fmt_params.clamping;

	if (opp->funcs->opp_program_fmt)
		opp->funcs->opp_program_fmt(opp, fmt_bit_depth, clamping);
}

void hwss_opp_program_bit_depth_reduction(union block_sequence_params *params)
{
	struct output_pixel_processor *opp = params->opp_program_bit_depth_reduction_params.opp;

	if (opp && opp->funcs->opp_program_bit_depth_reduction)
		opp->funcs->opp_program_bit_depth_reduction(opp,
			&params->opp_program_bit_depth_reduction_params.bit_depth_params);
}

void hwss_opp_set_disp_pattern_generator(union block_sequence_params *params)
{
	struct output_pixel_processor *opp = params->opp_set_disp_pattern_generator_params.opp;
	enum controller_dp_test_pattern test_pattern = params->opp_set_disp_pattern_generator_params.test_pattern;
	enum controller_dp_color_space color_space = params->opp_set_disp_pattern_generator_params.color_space;
	enum dc_color_depth color_depth = params->opp_set_disp_pattern_generator_params.color_depth;
	struct tg_color *solid_color = params->opp_set_disp_pattern_generator_params.use_solid_color ?
		&params->opp_set_disp_pattern_generator_params.solid_color : NULL;
	int width = params->opp_set_disp_pattern_generator_params.width;
	int height = params->opp_set_disp_pattern_generator_params.height;
	int offset = params->opp_set_disp_pattern_generator_params.offset;
	bool disable_dyn_exp =
		params->opp_set_disp_pattern_generator_params.disable_dyn_exp_for_test_pattern;

	if (opp && opp->funcs->opp_set_disp_pattern_generator) {
		opp->funcs->opp_set_disp_pattern_generator(opp, test_pattern, color_space,
			color_depth, solid_color, width, height, offset, disable_dyn_exp);
	}
}

void hwss_abm_set_pipe(union block_sequence_params *params)
{
	struct set_abm_pipe_params *p = &params->set_abm_pipe_params;

	p->abm->funcs->set_pipe_ex(p->abm, p->otg_inst, SET_ABM_PIPE_NORMAL, p->panel_inst,
			p->pwrseq_inst, p->abm_feature_support);
}

void hwss_abm_set_level(union block_sequence_params *params)
{
	struct abm *abm = params->set_abm_level_params.abm;
	unsigned int abm_level = params->set_abm_level_params.abm_level;

	if (abm->funcs->set_abm_level)
		abm->funcs->set_abm_level(abm, abm_level);
}

void hwss_abm_set_immediate_disable(union block_sequence_params *params)
{
	struct set_abm_pipe_params *p = &params->set_abm_immediate_disable_params;

	p->abm->funcs->set_pipe_ex(p->abm, p->otg_inst, SET_ABM_PIPE_IMMEDIATELY_DISABLE,
			p->panel_inst, p->pwrseq_inst, p->abm_feature_support);
}

void hwss_panel_cntl_store_backlight_level(union block_sequence_params *params)
{
	struct panel_cntl *panel_cntl = params->panel_cntl_store_backlight_level_params.panel_cntl;

	panel_cntl->funcs->store_backlight_level(panel_cntl);
}

void hwss_mpc_remove_mpcc(union block_sequence_params *params)
{
	struct mpc *mpc = params->mpc_remove_mpcc_params.mpc;
	struct mpc_tree *mpc_tree_params = params->mpc_remove_mpcc_params.mpc_tree_params;
	struct mpcc *mpcc_to_remove = params->mpc_remove_mpcc_params.mpcc_to_remove;

	mpc->funcs->remove_mpcc(mpc, mpc_tree_params, mpcc_to_remove);
}

bool hwss_dc_set_optimized_required(union block_sequence_params *params)
{
	if (!params)
		return false;

	return params->dc_set_optimized_required_params.optimized_required;
}

void hwss_hubp_disconnect(union block_sequence_params *params)
{
	struct hubp *hubp = params->hubp_disconnect_params.hubp;

	if (hubp->funcs->hubp_disconnect)
		hubp->funcs->hubp_disconnect(hubp);
}

void hwss_hubbub_force_pstate_change_control(union block_sequence_params *params)
{
	struct hubbub *hubbub = params->hubbub_force_pstate_change_control_params.hubbub;
	bool enable = params->hubbub_force_pstate_change_control_params.enable;
	bool allow = params->hubbub_force_pstate_change_control_params.allow;

	if (hubbub->funcs->force_pstate_change_control) {
		hubbub->funcs->force_pstate_change_control(hubbub, enable, allow);
		/* Add delay when enabling pstate change control */
		if (enable)
			udelay(500);
	}
}

void hwss_tg_enable_crtc(union block_sequence_params *params)
{
	struct timing_generator *tg = params->tg_enable_crtc_params.tg;

	if (tg->funcs->enable_crtc)
		tg->funcs->enable_crtc(tg);
}

void hwss_tg_set_gsl(union block_sequence_params *params)
{
	struct timing_generator *tg = params->tg_set_gsl_params.tg;
	struct gsl_params *gsl = &params->tg_set_gsl_params.gsl;

	if (tg->funcs->set_gsl)
		tg->funcs->set_gsl(tg, gsl);
}

void hwss_tg_set_gsl_source_select(union block_sequence_params *params)
{
	struct timing_generator *tg = params->tg_set_gsl_source_select_params.tg;
	int group_idx = params->tg_set_gsl_source_select_params.group_idx;
	uint32_t gsl_ready_signal = params->tg_set_gsl_source_select_params.gsl_ready_signal;

	if (tg->funcs->set_gsl_source_select)
		tg->funcs->set_gsl_source_select(tg, group_idx, gsl_ready_signal);
}

void hwss_hubp_wait_flip_pending(struct hubp *hubp, unsigned int polling_interval_us)
{
	const unsigned int timeout_us = 100000U;
	unsigned int j = 0;

	for (j = 0; j < timeout_us / polling_interval_us
		&& hubp->funcs->hubp_is_flip_pending(hubp); j++)
		udelay(polling_interval_us);
}

void hwss_tg_wait_double_buffer_pending(union block_sequence_params *params)
{
	struct timing_generator *tg = params->tg_wait_double_buffer_pending_params.tg;
	unsigned int timeout_us = params->tg_wait_double_buffer_pending_params.timeout_us;
	unsigned int polling_interval_us = params->tg_wait_double_buffer_pending_params.polling_interval_us;
	unsigned int j = 0;

	if (tg->funcs->get_optc_double_buffer_pending) {
		for (j = 0; j < timeout_us / polling_interval_us
			&& tg->funcs->get_optc_double_buffer_pending(tg); j++)
			udelay(polling_interval_us);
	}
}

void hwss_update_force_pstate(union block_sequence_params *params)
{
	struct dc *dc = params->update_force_pstate_params.dc;
	struct dc_state *context = params->update_force_pstate_params.context;
	struct dce_hwseq *hwseq = dc->hwseq;

	if (hwseq->funcs.update_force_pstate)
		hwseq->funcs.update_force_pstate(dc, context);
}

void hwss_hubbub_apply_dedcn21_147_wa(union block_sequence_params *params)
{
	struct hubbub *hubbub = params->hubbub_apply_dedcn21_147_wa_params.hubbub;

	hubbub->funcs->apply_DEDCN21_147_wa(hubbub);
}

void hwss_mpc_set_dwb_mux(union block_sequence_params *params)
{
	struct mpc *mpc = params->mpc_set_dwb_mux_params.mpc;
	int dwb_id = params->mpc_set_dwb_mux_params.dwb_id;
	int mpcc_id = params->mpc_set_dwb_mux_params.mpcc_id;

	if (mpc->funcs->set_dwb_mux)
		mpc->funcs->set_dwb_mux(mpc, dwb_id, mpcc_id);
}

void hwss_mpc_disable_dwb_mux(union block_sequence_params *params)
{
	struct mpc *mpc = params->mpc_disable_dwb_mux_params.mpc;
	unsigned int dwb_id = params->mpc_disable_dwb_mux_params.dwb_id;

	if (mpc->funcs->disable_dwb_mux)
		mpc->funcs->disable_dwb_mux(mpc, dwb_id);
}

void hwss_mcif_wb_config_buf(union block_sequence_params *params)
{
	struct mcif_wb *mcif_wb = params->mcif_wb_config_buf_params.mcif_wb;
	struct mcif_buf_params *mcif_buf_params = params->mcif_wb_config_buf_params.mcif_buf_params;
	unsigned int dest_height = params->mcif_wb_config_buf_params.dest_height;

	if (mcif_wb->funcs->config_mcif_buf)
		mcif_wb->funcs->config_mcif_buf(mcif_wb, mcif_buf_params, dest_height);
}

void hwss_mcif_wb_config_arb(union block_sequence_params *params)
{
	struct mcif_wb *mcif_wb = params->mcif_wb_config_arb_params.mcif_wb;
	struct mcif_arb_params *mcif_arb_params = params->mcif_wb_config_arb_params.mcif_arb_params;

	if (mcif_wb->funcs->config_mcif_arb)
		mcif_wb->funcs->config_mcif_arb(mcif_wb, mcif_arb_params);
}

void hwss_mcif_wb_enable(union block_sequence_params *params)
{
	struct mcif_wb *mcif_wb = params->mcif_wb_enable_params.mcif_wb;

	if (mcif_wb->funcs->enable_mcif)
		mcif_wb->funcs->enable_mcif(mcif_wb);
}

void hwss_mcif_wb_disable(union block_sequence_params *params)
{
	struct mcif_wb *mcif_wb = params->mcif_wb_disable_params.mcif_wb;

	if (mcif_wb->funcs->disable_mcif)
		mcif_wb->funcs->disable_mcif(mcif_wb);
}

void hwss_dwbc_enable(union block_sequence_params *params)
{
	struct dwbc *dwb = params->dwbc_enable_params.dwb;
	struct dc_dwb_params *dwb_params = params->dwbc_enable_params.dwb_params;

	if (dwb->funcs->enable)
		dwb->funcs->enable(dwb, dwb_params);
}

void hwss_dwbc_disable(union block_sequence_params *params)
{
	struct dwbc *dwb = params->dwbc_disable_params.dwb;

	if (dwb->funcs->disable)
		dwb->funcs->disable(dwb);
}

void hwss_dwbc_update(union block_sequence_params *params)
{
	struct dwbc *dwb = params->dwbc_update_params.dwb;
	struct dc_dwb_params *dwb_params = params->dwbc_update_params.dwb_params;

	if (dwb->funcs->update)
		dwb->funcs->update(dwb, dwb_params);
}

void hwss_hubp_update_mall_sel(union block_sequence_params *params)
{
	struct hubp *hubp = params->hubp_update_mall_sel_params.hubp;
	uint32_t mall_sel = params->hubp_update_mall_sel_params.mall_sel;
	bool cache_cursor = params->hubp_update_mall_sel_params.cache_cursor;

	if (hubp && hubp->funcs->hubp_update_mall_sel)
		hubp->funcs->hubp_update_mall_sel(hubp, mall_sel, cache_cursor);
}

void hwss_hubp_prepare_subvp_buffering(union block_sequence_params *params)
{
	struct hubp *hubp = params->hubp_prepare_subvp_buffering_params.hubp;
	bool enable = params->hubp_prepare_subvp_buffering_params.enable;

	if (hubp && hubp->funcs->hubp_prepare_subvp_buffering)
		hubp->funcs->hubp_prepare_subvp_buffering(hubp, enable);
}

void hwss_hubp_set_blank_en(union block_sequence_params *params)
{
	struct hubp *hubp = params->hubp_set_blank_en_params.hubp;
	bool enable = params->hubp_set_blank_en_params.enable;

	if (hubp && hubp->funcs->set_hubp_blank_en)
		hubp->funcs->set_hubp_blank_en(hubp, enable);
}

void hwss_hubp_disable_control(union block_sequence_params *params)
{
	struct hubp *hubp = params->hubp_disable_control_params.hubp;
	bool disable = params->hubp_disable_control_params.disable;

	if (hubp && hubp->funcs->hubp_disable_control)
		hubp->funcs->hubp_disable_control(hubp, disable);
}

void hwss_hubbub_soft_reset(union block_sequence_params *params)
{
	struct hubbub *hubbub = params->hubbub_soft_reset_params.hubbub;
	bool reset = params->hubbub_soft_reset_params.reset;

	if (hubbub->funcs->soft_reset)
		hubbub->funcs->soft_reset(hubbub, reset);
}

void hwss_hubbub_perfmon_reset(union block_sequence_params *params)
{
	struct hubbub *hubbub = params->hubbub_perfmon_reset_params.hubbub;

	if (hubbub && hubbub->funcs->perfmon.reset)
		hubbub->funcs->perfmon.reset(hubbub);
}

void hwss_hubbub_perfmon_arm_out_of_order_bw(union block_sequence_params *params)
{
	struct hubbub *hubbub = params->hubbub_perfmon_arm_out_of_order_bw_params.hubbub;

	if (hubbub && hubbub->funcs->perfmon.arm_measuring_out_of_order_bandwidth)
		hubbub->funcs->perfmon.arm_measuring_out_of_order_bandwidth(hubbub);
}

void hwss_hubbub_perfmon_start_out_of_order_bw(union block_sequence_params *params)
{
	struct hubbub *hubbub = params->hubbub_perfmon_start_out_of_order_bw_params.hubbub;

	if (hubbub && hubbub->funcs->perfmon.start_measuring_out_of_order_bandwidth)
		hubbub->funcs->perfmon.start_measuring_out_of_order_bandwidth(hubbub);
}

void hwss_hubbub_perfmon_start_in_order_bw(union block_sequence_params *params)
{
	struct hubbub *hubbub = params->hubbub_perfmon_start_in_order_bw_params.hubbub;

	if (hubbub && hubbub->funcs->perfmon.start_measuring_in_order_bandwidth)
		hubbub->funcs->perfmon.start_measuring_in_order_bandwidth(hubbub);
}

void hwss_hubbub_perfmon_start_memory_latencies(union block_sequence_params *params)
{
	struct hubbub *hubbub = params->hubbub_perfmon_start_memory_latencies_params.hubbub;

	if (hubbub && hubbub->funcs->perfmon.start_measuring_memory_latencies)
		hubbub->funcs->perfmon.start_measuring_memory_latencies(hubbub);
}

void hwss_hubbub_perfmon_start_urgent_assertion_count(union block_sequence_params *params)
{
	struct hubbub *hubbub = params->hubbub_perfmon_start_urgent_assertion_count_params.hubbub;

	if (hubbub && hubbub->funcs->perfmon.start_measuring_urgent_assertion_count)
		hubbub->funcs->perfmon.start_measuring_urgent_assertion_count(hubbub);
}

void hwss_hubbub_perfmon_start_urgent_request_count(union block_sequence_params *params)
{
	struct hubbub *hubbub = params->hubbub_perfmon_start_urgent_request_count_params.hubbub;

	if (hubbub && hubbub->funcs->perfmon.start_measuring_urgent_request_count)
		hubbub->funcs->perfmon.start_measuring_urgent_request_count(hubbub);
}

void hwss_hubbub_perfmon_start_urgent_ramp_latency(union block_sequence_params *params)
{
	struct hubbub *hubbub = params->hubbub_perfmon_start_urgent_ramp_latency_params.hubbub;

	if (hubbub && hubbub->funcs->perfmon.start_measuring_urgent_ramp_latency)
		hubbub->funcs->perfmon.start_measuring_urgent_ramp_latency(
				hubbub,
				&params->hubbub_perfmon_start_urgent_ramp_latency_params.latency_params);
}

void hwss_hubbub_perfmon_start_prefetch_data_size(union block_sequence_params *params)
{
	struct hubbub *hubbub = params->hubbub_perfmon_start_prefetch_data_size_params.hubbub;

	if (hubbub && hubbub->funcs->perfmon.start_measuring_prefetch_data_size)
		hubbub->funcs->perfmon.start_measuring_prefetch_data_size(hubbub);
}

void hwss_hubbub_perfmon_get_out_of_order_bw(union block_sequence_params *params)
{
	struct hubbub *hubbub = params->hubbub_perfmon_get_out_of_order_bw_params.hubbub;
	uint32_t refclk_mhz  = params->hubbub_perfmon_get_out_of_order_bw_params.refclk_mhz;
	uint32_t *mbps       = params->hubbub_perfmon_get_out_of_order_bw_params.bandwidth_mbps;
	uint32_t *duration   = params->hubbub_perfmon_get_out_of_order_bw_params.duration_ns;

	if (hubbub && hubbub->funcs->perfmon.get_out_of_order_bandwidth_mbps && mbps)
		*mbps = hubbub->funcs->perfmon.get_out_of_order_bandwidth_mbps(
				hubbub, refclk_mhz, duration);
}

void hwss_hubbub_perfmon_get_in_order_bw(union block_sequence_params *params)
{
	struct hubbub *hubbub     = params->hubbub_perfmon_get_in_order_bw_params.hubbub;
	uint32_t refclk_mhz       = params->hubbub_perfmon_get_in_order_bw_params.refclk_mhz;
	uint32_t min_duration_ns  = params->hubbub_perfmon_get_in_order_bw_params.min_duration_ns;
	uint32_t *mbps            = params->hubbub_perfmon_get_in_order_bw_params.bandwidth_mbps;
	uint32_t *duration        = params->hubbub_perfmon_get_in_order_bw_params.duration_ns;

	if (hubbub && hubbub->funcs->perfmon.get_in_order_bandwidth_mbps && mbps)
		*mbps = hubbub->funcs->perfmon.get_in_order_bandwidth_mbps(
				hubbub, refclk_mhz, min_duration_ns, duration);
}

void hwss_hubbub_perfmon_get_memory_latencies(union block_sequence_params *params)
{
	struct hubbub *hubbub = params->hubbub_perfmon_get_memory_latencies_params.hubbub;
	uint32_t refclk_mhz  = params->hubbub_perfmon_get_memory_latencies_params.refclk_mhz;
	struct dc_probe_latencies *result = params->hubbub_perfmon_get_memory_latencies_params.result;

	if (hubbub && hubbub->funcs->perfmon.get_memory_latencies_ns && result)
		hubbub->funcs->perfmon.get_memory_latencies_ns(
				hubbub, refclk_mhz, &result->min_latency_ns, &result->max_latency_ns, &result->avg_latency_ns);
}

void hwss_hubbub_perfmon_get_urgent_assertion_count(union block_sequence_params *params)
{
	struct hubbub *hubbub   = params->hubbub_perfmon_get_urgent_assertion_count_params.hubbub;
	uint32_t refclk_mhz    = params->hubbub_perfmon_get_urgent_assertion_count_params.refclk_mhz;
	uint32_t *count         = params->hubbub_perfmon_get_urgent_assertion_count_params.assertion_count;
	uint32_t *deassertion_count = params->hubbub_perfmon_get_urgent_assertion_count_params.deassertion_count;

	if (hubbub && hubbub->funcs->perfmon.get_urgent_assertion_count)
		hubbub->funcs->perfmon.get_urgent_assertion_count(
				hubbub, refclk_mhz, count, deassertion_count, NULL);
}

void hwss_hubbub_perfmon_get_urgent_request_count(union block_sequence_params *params)
{
	struct hubbub *hubbub = params->hubbub_perfmon_get_urgent_request_count_params.hubbub;
	uint32_t *count       = params->hubbub_perfmon_get_urgent_request_count_params.request_count;

	if (hubbub && count && hubbub->funcs->perfmon.get_urgent_request_count)
		*count = hubbub->funcs->perfmon.get_urgent_request_count(hubbub);
}

void hwss_hubbub_perfmon_get_prefetch_data_size(union block_sequence_params *params)
{
	struct hubbub *hubbub     = params->hubbub_perfmon_get_prefetch_data_size_params.hubbub;
	uint32_t *prefetch_size   = params->hubbub_perfmon_get_prefetch_data_size_params.prefetch_data_size;

	if (hubbub && hubbub->funcs->perfmon.get_prefetch_data_size && prefetch_size)
		*prefetch_size = hubbub->funcs->perfmon.get_prefetch_data_size(hubbub);
}

void hwss_hubbub_perfmon_get_urgent_ramp_latency(union block_sequence_params *params)
{
	struct hubbub *hubbub = params->hubbub_perfmon_get_urgent_ramp_latency_params.hubbub;
	uint32_t refclk_mhz  = params->hubbub_perfmon_get_urgent_ramp_latency_params.refclk_mhz;
	uint32_t *latency_ns = params->hubbub_perfmon_get_urgent_ramp_latency_params.latency_ns;

	if (hubbub && hubbub->funcs->perfmon.get_urgent_ramp_latency_ns && latency_ns)
		*latency_ns = hubbub->funcs->perfmon.get_urgent_ramp_latency_ns(
				hubbub, refclk_mhz);
}

void hwss_hubp_clk_cntl(union block_sequence_params *params)
{
	struct hubp *hubp = params->hubp_clk_cntl_params.hubp;
	bool enable = params->hubp_clk_cntl_params.enable;

	if (hubp && hubp->funcs->hubp_clk_cntl) {
		hubp->funcs->hubp_clk_cntl(hubp, enable);
		hubp->power_gated = !enable;
	}
}

void hwss_hubp_init(union block_sequence_params *params)
{
	struct hubp *hubp = params->hubp_init_params.hubp;

	if (hubp && hubp->funcs->hubp_init)
		hubp->funcs->hubp_init(hubp);
}

void hwss_hubp_set_vm_system_aperture_settings(union block_sequence_params *params)
{
	struct hubp *hubp = params->hubp_set_vm_system_aperture_settings_params.hubp;
	struct vm_system_aperture_param apt;

	apt.sys_default = params->hubp_set_vm_system_aperture_settings_params.sys_default;
	apt.sys_high = params->hubp_set_vm_system_aperture_settings_params.sys_high;
	apt.sys_low = params->hubp_set_vm_system_aperture_settings_params.sys_low;

	if (hubp && hubp->funcs->hubp_set_vm_system_aperture_settings)
		hubp->funcs->hubp_set_vm_system_aperture_settings(hubp, &apt);
}

void hwss_hubp_set_flip_int(union block_sequence_params *params)
{
	struct hubp *hubp = params->hubp_set_flip_int_params.hubp;

	if (hubp && hubp->funcs->hubp_set_flip_int)
		hubp->funcs->hubp_set_flip_int(hubp);
}

void hwss_dpp_dppclk_control(union block_sequence_params *params)
{
	struct dpp *dpp = params->dpp_dppclk_control_params.dpp;
	bool dppclk_div = params->dpp_dppclk_control_params.dppclk_div;
	bool enable = params->dpp_dppclk_control_params.enable;

	if (dpp && dpp->funcs->dpp_dppclk_control)
		dpp->funcs->dpp_dppclk_control(dpp, dppclk_div, enable);
}

void hwss_disable_phantom_crtc(union block_sequence_params *params)
{
	struct timing_generator *tg = params->disable_phantom_crtc_params.tg;

	if (tg && tg->funcs->disable_phantom_crtc)
		tg->funcs->disable_phantom_crtc(tg);
}

void hwss_dsc_pg_status(union block_sequence_params *params)
{
	struct dce_hwseq *hws = params->dsc_pg_status_params.hws;
	struct display_stream_compressor *dsc = params->dsc_pg_status_params.dsc;

	dsc->pg_ungated = hws->funcs.dsc_pg_status(hws, dsc->inst);
}

void hwss_dsc_wait_disconnect_pending_clear(union block_sequence_params *params)
{
	struct display_stream_compressor *dsc = params->dsc_wait_disconnect_pending_clear_params.dsc;

	if (dsc->pg_ungated)
		dsc->funcs->dsc_wait_disconnect_pending_clear(dsc);
}

void hwss_dsc_disable(union block_sequence_params *params)
{
	struct display_stream_compressor *dsc = params->dsc_disable_params.dsc;

	if (dsc->pg_ungated)
		dsc->funcs->dsc_disable(dsc);
}

void hwss_dccg_set_ref_dscclk(union block_sequence_params *params)
{
	struct dccg *dccg = params->dccg_set_ref_dscclk_params.dccg;
	const struct display_stream_compressor *dsc = params->dccg_set_ref_dscclk_params.dsc;

	if (dsc->pg_ungated)
		dccg->funcs->set_ref_dscclk(dccg, dsc->inst);
}

void hwss_dpp_pg_control(union block_sequence_params *params)
{
	struct dce_hwseq *hws = params->dpp_pg_control_params.hws;
	struct dpp *dpp = params->dpp_pg_control_params.dpp;
	bool power_on = params->dpp_pg_control_params.power_on;
	bool disable_power_gate = params->dpp_pg_control_params.disable_power_gate;

	hws->funcs.dpp_pg_control(hws, dpp, power_on, disable_power_gate);
}

void hwss_hubp_pg_control(union block_sequence_params *params)
{
	struct dce_hwseq *hws = params->hubp_pg_control_params.hws;
	unsigned int hubp_inst = params->hubp_pg_control_params.hubp_inst;
	bool power_on = params->hubp_pg_control_params.power_on;
	bool disable_power_gate = params->hubp_pg_control_params.disable_power_gate;
	bool ignore_pg = params->hubp_pg_control_params.ignore_pg;

	hws->funcs.hubp_pg_control(hws, hubp_inst, power_on, disable_power_gate, ignore_pg);
}

void hwss_hubp_reset(union block_sequence_params *params)
{
	struct hubp *hubp = params->hubp_reset_params.hubp;

	if (hubp && hubp->funcs->hubp_reset)
		hubp->funcs->hubp_reset(hubp);
}

void hwss_dpp_reset(union block_sequence_params *params)
{
	struct dpp *dpp = params->dpp_reset_params.dpp;

	if (dpp && dpp->funcs->dpp_reset)
		dpp->funcs->dpp_reset(dpp);
}

void hwss_dpp_root_clock_control(union block_sequence_params *params)
{
	struct dccg *dccg = params->dpp_root_clock_control_params.dccg;
	unsigned int dpp_inst = params->dpp_root_clock_control_params.dpp_inst;
	bool clock_on = params->dpp_root_clock_control_params.clock_on;
	bool root_clock_optimization_dpp = params->dpp_root_clock_control_params.root_clock_optimization_dpp;

	dccg->funcs->dpp_root_clock_control(dccg, dpp_inst, clock_on, root_clock_optimization_dpp);
}

void hwss_dc_ip_request_status(union block_sequence_params *params)
{
	struct dce_hwseq *hws = params->dc_ip_request_status_params.hws;

	hws->funcs.dc_ip_request_status(hws);
}

void hwss_dc_ip_request_cntl(union block_sequence_params *params)
{
	struct dce_hwseq *hws = params->dc_ip_request_cntl_params.hws;
	bool enable = params->dc_ip_request_cntl_params.enable;

	hws->funcs.dc_ip_request_cntl(hws, enable);
}

void hwss_dccg_update_dpp_dto(union block_sequence_params *params)
{
	struct dccg *dccg = params->dccg_update_dpp_dto_params.dccg;
	int dpp_inst = params->dccg_update_dpp_dto_params.dpp_inst;
	int dppclk_khz = params->dccg_update_dpp_dto_params.dppclk_khz;

	if (dccg && dccg->funcs->update_dpp_dto)
		dccg->funcs->update_dpp_dto(dccg, dpp_inst, dppclk_khz);
}

void hwss_hubp_vtg_sel(union block_sequence_params *params)
{
	struct hubp *hubp = params->hubp_vtg_sel_params.hubp;
	uint32_t otg_inst = params->hubp_vtg_sel_params.otg_inst;

	if (hubp && hubp->funcs->hubp_vtg_sel)
		hubp->funcs->hubp_vtg_sel(hubp, otg_inst);
}

void hwss_hubp_setup2(union block_sequence_params *params)
{
	struct hubp *hubp = params->hubp_setup2_params.hubp;
	struct dml2_dchub_per_pipe_register_set *hubp_regs = params->hubp_setup2_params.hubp_regs;
	union dml2_global_sync_programming *global_sync = params->hubp_setup2_params.global_sync;
	struct dc_crtc_timing *timing = params->hubp_setup2_params.timing;

	if (hubp && hubp->funcs->hubp_setup2)
		hubp->funcs->hubp_setup2(hubp, hubp_regs, global_sync, timing);
}

void hwss_hubp_setup(union block_sequence_params *params)
{
	struct hubp *hubp = params->hubp_setup_params.hubp;
	struct _vcs_dpi_display_dlg_regs_st *dlg_regs = params->hubp_setup_params.dlg_regs;
	struct _vcs_dpi_display_ttu_regs_st *ttu_regs = params->hubp_setup_params.ttu_regs;
	struct _vcs_dpi_display_rq_regs_st *rq_regs = params->hubp_setup_params.rq_regs;
	struct _vcs_dpi_display_pipe_dest_params_st *pipe_dest = params->hubp_setup_params.pipe_dest;

	if (hubp && hubp->funcs->hubp_setup)
		hubp->funcs->hubp_setup(hubp, dlg_regs, ttu_regs, rq_regs, pipe_dest);
}

void hwss_hubp_set_unbounded_requesting(union block_sequence_params *params)
{
	struct hubp *hubp = params->hubp_set_unbounded_requesting_params.hubp;
	bool unbounded_req = params->hubp_set_unbounded_requesting_params.unbounded_req;

	if (hubp && hubp->funcs->set_unbounded_requesting)
		hubp->funcs->set_unbounded_requesting(hubp, unbounded_req);
}

void hwss_hubp_setup_interdependent2(union block_sequence_params *params)
{
	struct hubp *hubp = params->hubp_setup_interdependent2_params.hubp;
	struct dml2_dchub_per_pipe_register_set *hubp_regs = params->hubp_setup_interdependent2_params.hubp_regs;

	if (hubp && hubp->funcs->hubp_setup_interdependent2)
		hubp->funcs->hubp_setup_interdependent2(hubp, hubp_regs);
}

void hwss_hubp_setup_interdependent(union block_sequence_params *params)
{
	struct hubp *hubp = params->hubp_setup_interdependent_params.hubp;
	struct _vcs_dpi_display_dlg_regs_st *dlg_regs = params->hubp_setup_interdependent_params.dlg_regs;
	struct _vcs_dpi_display_ttu_regs_st *ttu_regs = params->hubp_setup_interdependent_params.ttu_regs;

	if (hubp && hubp->funcs->hubp_setup_interdependent)
		hubp->funcs->hubp_setup_interdependent(hubp, dlg_regs, ttu_regs);
}

void hwss_dpp_set_cursor_matrix(union block_sequence_params *params)
{
	struct dpp *dpp = params->dpp_set_cursor_matrix_params.dpp;
	enum dc_color_space color_space = params->dpp_set_cursor_matrix_params.color_space;
	struct dc_csc_transform *cursor_csc_color_matrix = params->dpp_set_cursor_matrix_params.cursor_csc_color_matrix;

	if (dpp && dpp->funcs->set_cursor_matrix)
		dpp->funcs->set_cursor_matrix(dpp, color_space, *cursor_csc_color_matrix);
}

void hwss_mpc_update_blending(union block_sequence_params *params)
{
	struct mpc *mpc = params->mpc_update_blending_params.mpc;
	struct mpcc_blnd_cfg *blnd_cfg = &params->mpc_update_blending_params.blnd_cfg;
	int mpcc_id = params->mpc_update_blending_params.mpcc_id;

	if (mpc && mpc->funcs->update_blending)
		mpc->funcs->update_blending(mpc, blnd_cfg, mpcc_id);
}

void hwss_mpc_assert_idle_mpcc(union block_sequence_params *params)
{
	struct mpc *mpc = params->mpc_assert_idle_mpcc_params.mpc;
	int mpcc_id = params->mpc_assert_idle_mpcc_params.mpcc_id;

	if (mpc && mpc->funcs->wait_for_idle)
		mpc->funcs->wait_for_idle(mpc, mpcc_id);
}

void hwss_mpc_insert_plane(union block_sequence_params *params)
{
	struct mpc *mpc = params->mpc_insert_plane_params.mpc;
	struct mpc_tree *tree = params->mpc_insert_plane_params.mpc_tree_params;
	struct mpcc_blnd_cfg *blnd_cfg = &params->mpc_insert_plane_params.blnd_cfg;
	struct mpcc_sm_cfg *sm_cfg = params->mpc_insert_plane_params.sm_cfg;
	struct mpcc *insert_above_mpcc = params->mpc_insert_plane_params.insert_above_mpcc;
	int mpcc_id = params->mpc_insert_plane_params.mpcc_id;
	int dpp_id = params->mpc_insert_plane_params.dpp_id;

	if (mpc && mpc->funcs->insert_plane)
		mpc->funcs->insert_plane(mpc, tree, blnd_cfg, sm_cfg, insert_above_mpcc,
			dpp_id, mpcc_id);
}

void hwss_dpp_set_scaler(union block_sequence_params *params)
{
	struct dpp *dpp = params->dpp_set_scaler_params.dpp;
	const struct scaler_data *scl_data = params->dpp_set_scaler_params.scl_data;

	if (dpp && dpp->funcs->dpp_set_scaler)
		dpp->funcs->dpp_set_scaler(dpp, scl_data);
}

void hwss_hubp_mem_program_viewport(union block_sequence_params *params)
{
	struct hubp *hubp = params->hubp_mem_program_viewport_params.hubp;
	const struct rect *viewport = params->hubp_mem_program_viewport_params.viewport;
	const struct rect *viewport_c = params->hubp_mem_program_viewport_params.viewport_c;

	if (hubp && hubp->funcs->mem_program_viewport)
		hubp->funcs->mem_program_viewport(hubp, viewport, viewport_c);
}

/**
 * hwss_tg_delay_cursor_until_vupdate() - Delay cursor update if too close to VUPDATE.
 *
 * Software keepout workaround to prevent cursor update locking from stalling
 * out cursor updates indefinitely or from old values from being retained in
 * the case where the viewport changes in the same frame as the cursor.
 *
 * The idea is to calculate the remaining time from VPOS to VUPDATE. If it's
 * too close to VUPDATE, then stall out until VUPDATE finishes.
 *
 * TODO: Optimize cursor programming to be once per frame before VUPDATE
 *       to avoid the need for this workaround.
 *
 * @params: TG, stream timing and VUPDATE window captured when building
 */
void hwss_tg_delay_cursor_until_vupdate(union block_sequence_params *params)
{
	const struct tg_delay_cursor_until_vupdate_params *p =
			&params->tg_delay_cursor_until_vupdate_params;
	struct crtc_position position;
	uint32_t vupdate_end = p->vupdate_end;
	unsigned int lines_to_vupdate, us_to_vupdate, vpos;
	unsigned int us_per_line, us_vupdate;

	p->tg->funcs->get_position(p->tg, &position);
	vpos = position.vertical_count;

	if (vpos <= p->vupdate_start) {
		/* VPOS is in VACTIVE or back porch. */
		lines_to_vupdate = p->vupdate_start - vpos;
	} else {
		lines_to_vupdate = p->v_total - vpos + p->vupdate_start;
	}

	/* Calculate time until VUPDATE in microseconds. */
	us_per_line = p->h_total * 10000u / p->pix_clk_100hz;
	us_to_vupdate = lines_to_vupdate * us_per_line;

	/* Stall out until the cursor update completes. */
	if (vupdate_end < p->vupdate_start)
		vupdate_end += p->v_total;

	/* Position is in the range of vupdate start and end*/
	if (lines_to_vupdate > p->v_total - vupdate_end + p->vupdate_start)
		us_to_vupdate = 0;

	/* 70 us is a conservative estimate of cursor update time*/
	if (us_to_vupdate > 70)
		return;

	us_vupdate = (vupdate_end - p->vupdate_start + 1) * us_per_line;
	udelay(us_to_vupdate + us_vupdate);
}

void hwss_mpc_cursor_lock(union block_sequence_params *params)
{
	struct mpc_cursor_lock_params *p = &params->mpc_cursor_lock_params;

	p->mpc->funcs->cursor_lock(p->mpc, p->opp_inst, p->lock);
}

void hwss_dmub_hw_lock_mgr_cmd(union block_sequence_params *params)
{
	struct dmub_hw_lock_mgr_cmd_params *p = &params->dmub_hw_lock_mgr_cmd_params;

	dmub_hw_lock_mgr_cmd(p->dmub_srv, p->lock, &p->hw_locks, &p->inst_flags);
}

void hwss_begin_cursor_offload_update(struct dc *dc, union block_sequence_params *params)
{
	if (dc->hwss.begin_cursor_offload_update)
		dc->hwss.begin_cursor_offload_update(
			params->begin_cursor_offload_update_params.dmub,
			params->begin_cursor_offload_update_params.dpp,
			params->begin_cursor_offload_update_params.hubp,
			params->begin_cursor_offload_update_params.pipe_count,
			params->begin_cursor_offload_update_params.stream_idx);
}

void hwss_commit_cursor_offload_update(struct dc *dc, union block_sequence_params *params)
{
	if (dc->hwss.commit_cursor_offload_update)
		dc->hwss.commit_cursor_offload_update(
			params->commit_cursor_offload_update_params.dmub,
			params->commit_cursor_offload_update_params.dpp,
			params->commit_cursor_offload_update_params.hubp,
			params->commit_cursor_offload_update_params.pipe_count,
			params->commit_cursor_offload_update_params.stream_idx);
}

void hwss_update_cursor_offload_pipe(struct dc *dc, union block_sequence_params *params)
{
	if (dc->hwss.update_cursor_offload_pipe)
		dc->hwss.update_cursor_offload_pipe(
			params->update_cursor_offload_pipe_params.dmub,
			params->update_cursor_offload_pipe_params.stream_idx,
			params->update_cursor_offload_pipe_params.pipe_idx,
			params->update_cursor_offload_pipe_params.dpp,
			params->update_cursor_offload_pipe_params.hubp);
}

void hwss_abort_cursor_offload_update(struct dc *dc, union block_sequence_params *params)
{
	if (dc->hwss.abort_cursor_offload_update)
		dc->hwss.abort_cursor_offload_update(
			params->abort_cursor_offload_update_params.dmub,
			params->abort_cursor_offload_update_params.dpp,
			params->abort_cursor_offload_update_params.hubp,
			params->abort_cursor_offload_update_params.pipe_count,
			params->abort_cursor_offload_update_params.stream_idx);
}

void hwss_send_cursor_info_to_dmu(union block_sequence_params *params)
{
	dc_send_update_cursor_info_to_dmu(
		params->send_cursor_info_to_dmu_params.ctx,
		params->send_cursor_info_to_dmu_params.pipe_idx,
		params->send_cursor_info_to_dmu_params.hubp,
		params->send_cursor_info_to_dmu_params.dpp,
		params->send_cursor_info_to_dmu_params.otg_inst,
		params->send_cursor_info_to_dmu_params.panel_inst);
}

void hwss_set_cursor_attribute(union block_sequence_params *params)
{
	struct dc *dc = params->set_cursor_attribute_params.dc;
	struct pipe_ctx *pipe_ctx = params->set_cursor_attribute_params.pipe_ctx;

	if (dc && dc->hwss.set_cursor_attribute)
		dc->hwss.set_cursor_attribute(pipe_ctx);
}

void hwss_hubp_set_cursor_attributes(union block_sequence_params *params)
{
	struct hubp *hubp = params->hubp_set_cursor_attributes_params.hubp;
	const struct dc_cursor_attributes *attributes = params->hubp_set_cursor_attributes_params.attributes;

	if (hubp && hubp->funcs->set_cursor_attributes)
		hubp->funcs->set_cursor_attributes(hubp, attributes);
}

void hwss_dpp_set_cursor_attributes(union block_sequence_params *params)
{
	struct dpp *dpp = params->dpp_set_cursor_attributes_params.dpp;
	struct dc_cursor_attributes *attributes = params->dpp_set_cursor_attributes_params.attributes;

	if (dpp && dpp->funcs->set_cursor_attributes)
		dpp->funcs->set_cursor_attributes(dpp, attributes);
}

void hwss_set_cursor_position(union block_sequence_params *params)
{
	struct dc *dc = params->set_cursor_position_params.dc;
	struct hubp *hubp = params->set_cursor_position_params.hubp;
	struct dpp *dpp = params->set_cursor_position_params.dpp;
	const struct dc_cursor_position *pos = &params->set_cursor_position_params.pos;
	const struct dc_cursor_mi_param *param = &params->set_cursor_position_params.param;

	/* DCN path: SW logic ran in the builder; just invoke the BLCs */
	if (dc && dc->hwss.set_cursor_position)
		dc->hwss.set_cursor_position(hubp, dpp, pos, param);
}

void hwss_program_cursor_position(struct dc *dc, struct pipe_ctx *pipe_ctx)
{
	if (dc->hwseq && dc->hwseq->funcs.build_cursor_pos_update_params && dc->hwss.set_cursor_position) {
		struct dc_cursor_position pos;
		struct dc_cursor_mi_param param;

		dc->hwseq->funcs.build_cursor_pos_update_params(pipe_ctx, &pos, &param);
		dc->hwss.set_cursor_position(pipe_ctx->plane_res.hubp,
				pipe_ctx->plane_res.dpp, &pos, &param);
	} else if (dc->hwss.set_cursor_position_legacy) {
		dc->hwss.set_cursor_position_legacy(pipe_ctx);
	}
}

void hwss_set_cursor_sdr_white_level(union block_sequence_params *params)
{
	struct dpp *dpp = params->set_cursor_sdr_white_level_params.dpp;

	if (dpp->funcs->set_optional_cursor_attributes)
		dpp->funcs->set_optional_cursor_attributes(dpp, &params->set_cursor_sdr_white_level_params.attr);
}

void hwss_program_gamut_remap(struct pipe_ctx *pipe_ctx)
{
	struct dc *dc = pipe_ctx->stream->ctx->dc;

	if (dc->hwss.program_gamut_remap)
		dc->hwss.program_gamut_remap(&(struct program_gamut_remap_params) {
			.xfm = pipe_ctx->plane_res.xfm,
			.dpp = pipe_ctx->plane_res.dpp,
			.mpc = dc->res_pool->mpc,
			.mpcc_id = pipe_ctx->plane_res.mpcc_inst,
			.stream = pipe_ctx->stream,
			.plane = pipe_ctx->plane_state,
			.is_top_pipe = pipe_ctx->top_pipe == NULL,
		});
}

void hwss_program_output_csc(union block_sequence_params *params)
{
	struct dc *dc = params->program_output_csc_params.dc;
	struct pipe_ctx *pipe_ctx = params->program_output_csc_params.pipe_ctx;
	enum dc_color_space colorspace = params->program_output_csc_params.colorspace;
	uint16_t *matrix = params->program_output_csc_params.matrix;
	int opp_id = params->program_output_csc_params.opp_id;

	if (dc && dc->hwss.program_output_csc)
		dc->hwss.program_output_csc(dc, pipe_ctx, colorspace, matrix, opp_id);
}

void hwss_hubp_set_blank(union block_sequence_params *params)
{
	struct hubp *hubp = params->hubp_set_blank_params.hubp;
	bool blank = params->hubp_set_blank_params.blank;

	if (hubp && hubp->funcs->set_blank)
		hubp->funcs->set_blank(hubp, blank);
}

void hwss_phantom_hubp_post_enable(union block_sequence_params *params)
{
	struct hubp *hubp = params->phantom_hubp_post_enable_params.hubp;

	if (hubp && hubp->funcs->phantom_hubp_post_enable)
		hubp->funcs->phantom_hubp_post_enable(hubp);
}

void hwss_stream_enc_update_hdmi_info_packets(union block_sequence_params *params)
{
	if (params->stream_enc_update_hdmi_info_packets_params.pipe_ctx->stream_res.stream_enc &&
	    params->stream_enc_update_hdmi_info_packets_params.pipe_ctx->stream_res.stream_enc->funcs->update_hdmi_info_packets)
		params->stream_enc_update_hdmi_info_packets_params.pipe_ctx->stream_res.stream_enc->funcs->update_hdmi_info_packets(
			params->stream_enc_update_hdmi_info_packets_params.pipe_ctx->stream_res.stream_enc,
			&params->stream_enc_update_hdmi_info_packets_params.pipe_ctx->stream_res.encoder_info_frame);
}

void hwss_hpo_frl_stream_enc_update_hdmi_info_packets(union block_sequence_params *params)
{
	if (params->hpo_frl_stream_enc_update_hdmi_info_packets_params.pipe_ctx->stream_res.hpo_frl_stream_enc &&
	    params->hpo_frl_stream_enc_update_hdmi_info_packets_params.pipe_ctx->stream_res.hpo_frl_stream_enc->funcs->update_hdmi_info_packets)
		params->hpo_frl_stream_enc_update_hdmi_info_packets_params.pipe_ctx->stream_res.hpo_frl_stream_enc->funcs->update_hdmi_info_packets(
			params->hpo_frl_stream_enc_update_hdmi_info_packets_params.pipe_ctx->stream_res.hpo_frl_stream_enc,
			&params->hpo_frl_stream_enc_update_hdmi_info_packets_params.pipe_ctx->stream_res.encoder_info_frame);
}

void hwss_hpo_dp_stream_enc_update_dp_info_packets_sdp_line_num(union block_sequence_params *params)
{
	if (params->hpo_dp_stream_enc_update_dp_info_packets_sdp_line_num_params.pipe_ctx->stream_res.hpo_dp_stream_enc &&
	    params->hpo_dp_stream_enc_update_dp_info_packets_sdp_line_num_params.pipe_ctx->stream_res.hpo_dp_stream_enc->funcs->update_dp_info_packets_sdp_line_num)
		params->hpo_dp_stream_enc_update_dp_info_packets_sdp_line_num_params.pipe_ctx->stream_res.hpo_dp_stream_enc->funcs->update_dp_info_packets_sdp_line_num(
			params->hpo_dp_stream_enc_update_dp_info_packets_sdp_line_num_params.pipe_ctx->stream_res.hpo_dp_stream_enc,
			&params->hpo_dp_stream_enc_update_dp_info_packets_sdp_line_num_params.pipe_ctx->stream_res.encoder_info_frame);
}

void hwss_hpo_dp_stream_enc_update_dp_info_packets(union block_sequence_params *params)
{
	if (params->hpo_dp_stream_enc_update_dp_info_packets_params.pipe_ctx->stream_res.hpo_dp_stream_enc &&
	    params->hpo_dp_stream_enc_update_dp_info_packets_params.pipe_ctx->stream_res.hpo_dp_stream_enc->funcs->update_dp_info_packets)
		params->hpo_dp_stream_enc_update_dp_info_packets_params.pipe_ctx->stream_res.hpo_dp_stream_enc->funcs->update_dp_info_packets(
			params->hpo_dp_stream_enc_update_dp_info_packets_params.pipe_ctx->stream_res.hpo_dp_stream_enc,
			&params->hpo_dp_stream_enc_update_dp_info_packets_params.pipe_ctx->stream_res.encoder_info_frame);
}

void hwss_stream_enc_update_dp_info_packets_sdp_line_num(union block_sequence_params *params)
{
	if (params->stream_enc_update_dp_info_packets_sdp_line_num_params.pipe_ctx->stream_res.stream_enc &&
	    params->stream_enc_update_dp_info_packets_sdp_line_num_params.pipe_ctx->stream_res.stream_enc->funcs->update_dp_info_packets_sdp_line_num)
		params->stream_enc_update_dp_info_packets_sdp_line_num_params.pipe_ctx->stream_res.stream_enc->funcs->update_dp_info_packets_sdp_line_num(
			params->stream_enc_update_dp_info_packets_sdp_line_num_params.pipe_ctx->stream_res.stream_enc,
			&params->stream_enc_update_dp_info_packets_sdp_line_num_params.pipe_ctx->stream_res.encoder_info_frame);
}

void hwss_stream_enc_update_dp_info_packets(union block_sequence_params *params)
{
	if (params->stream_enc_update_dp_info_packets_params.pipe_ctx->stream_res.stream_enc &&
	    params->stream_enc_update_dp_info_packets_params.pipe_ctx->stream_res.stream_enc->funcs->update_dp_info_packets)
		params->stream_enc_update_dp_info_packets_params.pipe_ctx->stream_res.stream_enc->funcs->update_dp_info_packets(
			params->stream_enc_update_dp_info_packets_params.pipe_ctx->stream_res.stream_enc,
			&params->stream_enc_update_dp_info_packets_params.pipe_ctx->stream_res.encoder_info_frame);
}

void hwss_stream_enc_dp_set_dsc_config(union block_sequence_params *params)
{
	struct stream_encoder *stream_enc;

	if (!params)
		return;

	stream_enc = params->stream_enc_dp_set_dsc_config_params.stream_enc;

	if (stream_enc && stream_enc->funcs && stream_enc->funcs->dp_set_dsc_config)
		stream_enc->funcs->dp_set_dsc_config(stream_enc,
			params->stream_enc_dp_set_dsc_config_params.dsc_mode,
			params->stream_enc_dp_set_dsc_config_params.bytes_per_pixel,
			params->stream_enc_dp_set_dsc_config_params.slice_width);
}

void hwss_hpo_dp_stream_enc_dp_set_dsc_pps_info_packet(union block_sequence_params *params)
{
	if (params->hpo_dp_stream_enc_dp_set_dsc_pps_info_packet_params.hpo_dp_stream_enc &&
	    params->hpo_dp_stream_enc_dp_set_dsc_pps_info_packet_params.hpo_dp_stream_enc->funcs->dp_set_dsc_pps_info_packet)
		params->hpo_dp_stream_enc_dp_set_dsc_pps_info_packet_params.hpo_dp_stream_enc->funcs->dp_set_dsc_pps_info_packet(
			params->hpo_dp_stream_enc_dp_set_dsc_pps_info_packet_params.hpo_dp_stream_enc,
			params->hpo_dp_stream_enc_dp_set_dsc_pps_info_packet_params.immediate_update,
			params->hpo_dp_stream_enc_dp_set_dsc_pps_info_packet_params.dsc_packed_pps,
			params->hpo_dp_stream_enc_dp_set_dsc_pps_info_packet_params.pps_sdp_stream);
}

void hwss_stream_enc_dp_set_dsc_pps_info_packet(union block_sequence_params *params)
{
	if (params->stream_enc_dp_set_dsc_pps_info_packet_params.stream_enc &&
	    params->stream_enc_dp_set_dsc_pps_info_packet_params.stream_enc->funcs->dp_set_dsc_pps_info_packet)
		params->stream_enc_dp_set_dsc_pps_info_packet_params.stream_enc->funcs->dp_set_dsc_pps_info_packet(
			params->stream_enc_dp_set_dsc_pps_info_packet_params.stream_enc,
			params->stream_enc_dp_set_dsc_pps_info_packet_params.immediate_update,
			params->stream_enc_dp_set_dsc_pps_info_packet_params.dsc_packed_pps,
			params->stream_enc_dp_set_dsc_pps_info_packet_params.pps_sdp_stream);
}

void hwss_hpo_frl_stream_enc_set_dsc_config(union block_sequence_params *params)
{
	if (params->hpo_frl_stream_enc_set_dsc_config_params.hpo_frl_stream_enc &&
	    params->hpo_frl_stream_enc_set_dsc_config_params.hpo_frl_stream_enc->funcs->hdmi_frl_set_dsc_config)
		params->hpo_frl_stream_enc_set_dsc_config_params.hpo_frl_stream_enc->funcs->hdmi_frl_set_dsc_config(
			params->hpo_frl_stream_enc_set_dsc_config_params.hpo_frl_stream_enc,
			(struct dc_crtc_timing *)params->hpo_frl_stream_enc_set_dsc_config_params.timing,
			params->hpo_frl_stream_enc_set_dsc_config_params.dsc_packed_pps);
}

void hwss_set_dmdata_attributes(union block_sequence_params *params)
{
	struct hubp *hubp = params->set_dmdata_attributes_params.hubp;

	if (!hubp || !hubp->funcs->dmdata_set_attributes)
		return;

	hubp->funcs->dmdata_set_attributes(hubp,
		&params->set_dmdata_attributes_params.attr);
}

void hwss_dp_trace_source_sequence(union block_sequence_params *params)
{
	struct dc_link *link = params->dp_trace_source_sequence_params.link;
	enum dpcd_source_sequence source = params->dp_trace_source_sequence_params.source;

	if (link && link->dc && link->dc->link_srv && link->dc->link_srv->dp_trace_source_sequence)
		link->dc->link_srv->dp_trace_source_sequence(link, source);
}

void hwss_link_increase_mst_payload(union block_sequence_params *params)
{
	struct pipe_ctx *pipe_ctx = params->link_increase_mst_payload_params.pipe_ctx;
	uint32_t mst_stream_bw = params->link_increase_mst_payload_params.mst_stream_bw;

	if (pipe_ctx && pipe_ctx->stream && pipe_ctx->stream->link &&
		pipe_ctx->stream->link->dc && pipe_ctx->stream->link->dc->link_srv &&
		pipe_ctx->stream->link->dc->link_srv->increase_mst_payload)
		pipe_ctx->stream->link->dc->link_srv->increase_mst_payload(pipe_ctx, mst_stream_bw);
}

void hwss_link_reduce_mst_payload(union block_sequence_params *params)
{
	struct pipe_ctx *pipe_ctx = params->link_reduce_mst_payload_params.pipe_ctx;
	uint32_t mst_stream_bw = params->link_reduce_mst_payload_params.mst_stream_bw;

	if (pipe_ctx && pipe_ctx->stream && pipe_ctx->stream->link &&
		pipe_ctx->stream->link->dc && pipe_ctx->stream->link->dc->link_srv &&
		pipe_ctx->stream->link->dc->link_srv->reduce_mst_payload)
		pipe_ctx->stream->link->dc->link_srv->reduce_mst_payload(pipe_ctx, mst_stream_bw);
}

void hwss_dp_set_test_pattern(union block_sequence_params *params)
{
	struct dc_link *link = params->dp_set_test_pattern_params.link;
	enum dp_test_pattern test_pattern = params->dp_set_test_pattern_params.test_pattern;
	enum dp_test_pattern_color_space test_pattern_color_space =
	params->dp_set_test_pattern_params.test_pattern_color_space;
	const struct link_training_settings *p_link_settings =
	params->dp_set_test_pattern_params.p_link_settings;
	const unsigned char *p_custom_pattern = params->dp_set_test_pattern_params.p_custom_pattern;
	unsigned int cust_pattern_size = params->dp_set_test_pattern_params.cust_pattern_size;

	if (link && link->dc && link->dc->link_srv && link->dc->link_srv->dp_set_test_pattern)
		link->dc->link_srv->dp_set_test_pattern(link, test_pattern, test_pattern_color_space,
			p_link_settings, p_custom_pattern, cust_pattern_size);
}

void hwss_link_set_dpms_off(union block_sequence_params *params)
{
	struct pipe_ctx *pipe_ctx = params->link_set_dpms_off_params.pipe_ctx;

	if (pipe_ctx && pipe_ctx->stream && pipe_ctx->stream->link &&
	    pipe_ctx->stream->link->dc && pipe_ctx->stream->link->dc->link_srv &&
	    pipe_ctx->stream->link->dc->link_srv->set_dpms_off)
		pipe_ctx->stream->link->dc->link_srv->set_dpms_off(pipe_ctx);
}

void hwss_audio_az_disable(union block_sequence_params *params)
{
	struct audio *audio = params->audio_az_disable_params.audio;

	if (audio && audio->funcs && audio->funcs->az_disable)
		audio->funcs->az_disable(audio);
}

void hwss_set_input_transfer_func(struct dc *dc, struct pipe_ctx *pipe_ctx)
{
	if (dc->hwseq->funcs.set_input_transfer_func) {
		struct set_input_transfer_func_params params;

		hwss_resolve_set_input_transfer_func_params(dc, pipe_ctx, &params);
		dc->hwseq->funcs.set_input_transfer_func(&params);
	}
}

void hwss_dpp_set_input_transfer_func(union block_sequence_params *params)
{
	struct set_input_transfer_func_params *itf_params = &params->set_input_transfer_func_params;

	itf_params->hws->funcs.set_input_transfer_func(itf_params);
}

void hwss_prepare_bandwidth(struct dc *dc, union block_sequence_params *params)
{
	if (dc && dc->hwss.prepare_bandwidth)
		dc->hwss.prepare_bandwidth(dc,
			params->prepare_bandwidth_params.context);
}

void hwss_link_set_dpms_on(union block_sequence_params *params)
{
	struct dc_state *state = params->link_set_dpms_on_params.state;
	struct pipe_ctx *pipe_ctx = params->link_set_dpms_on_params.pipe_ctx;

	if (pipe_ctx && pipe_ctx->stream && pipe_ctx->stream->link &&
	    pipe_ctx->stream->link->dc && pipe_ctx->stream->link->dc->link_srv &&
	    pipe_ctx->stream->link->dc->link_srv->set_dpms_on)
		pipe_ctx->stream->link->dc->link_srv->set_dpms_on(state, pipe_ctx);
}

/*
 * Clock manager executor functions
 */
void hwss_clk_mgr_set_max_memclk(union block_sequence_params *params)
{
	struct clk_mgr *clk_mgr = params->clk_mgr_set_max_memclk_params.clk_mgr;
	unsigned int memclk_mhz = params->clk_mgr_set_max_memclk_params.memclk_mhz;

	if (clk_mgr && clk_mgr->funcs && clk_mgr->funcs->set_max_memclk)
		clk_mgr->funcs->set_max_memclk(clk_mgr, memclk_mhz);
}

void hwss_clk_mgr_update_clocks(union block_sequence_params *params)
{
	struct clk_mgr *clk_mgr = params->clk_mgr_update_clocks_params.clk_mgr;

	if (clk_mgr && clk_mgr->funcs && clk_mgr->funcs->execute_clk_mgr_block_sequence)
		clk_mgr->funcs->execute_clk_mgr_block_sequence(clk_mgr);
}

/*
 * Hubbub executor functions
 */
bool hwss_hubbub_program_watermarks(union block_sequence_params *params)
{
	struct hubbub_program_watermarks_params *wm;
	bool pending;

	if (!params)
		return false;

	wm = &params->hubbub_program_watermarks_params;
	if (!wm->hubbub || !wm->hubbub->funcs || !wm->hubbub->funcs->program_watermarks ||
			!wm->watermarks)
		return false;

	pending = wm->hubbub->funcs->program_watermarks(wm->hubbub, wm->watermarks,
		wm->refclk_mhz, wm->policy, wm->safe_to_lower);

	return !wm->safe_to_lower && pending;
}

bool hwss_hubbub_program_arbiter(union block_sequence_params *params)
{
	struct hubbub_program_arbiter_params *arb;
	bool pending;

	if (!params)
		return false;

	arb = &params->hubbub_program_arbiter_params;
	if (!arb->hubbub || !arb->hubbub->funcs || !arb->hubbub->funcs->program_arbiter)
		return false;

	pending = arb->hubbub->funcs->program_arbiter(arb->hubbub, arb->pstate_stall_threshold,
		arb->allow_sdpif_rate_limit_when_cstate_req, arb->safe_to_lower);

	return !arb->safe_to_lower && pending;
}

void hwss_hubbub_program_compbuf_segments(union block_sequence_params *params)
{
	struct hubbub *hubbub = params->hubbub_program_compbuf_segments_params.hubbub;
	unsigned int compbuf_size = params->hubbub_program_compbuf_segments_params.compbuf_size;
	bool safe_to_lower = params->hubbub_program_compbuf_segments_params.safe_to_lower;

	if (hubbub && hubbub->funcs && hubbub->funcs->program_compbuf_segments)
		hubbub->funcs->program_compbuf_segments(hubbub, compbuf_size, safe_to_lower);
}

void hwss_add_dccg_set_dto_dscclk(struct block_sequence_state *seq_state,
		struct dccg *dccg, int inst, int num_slices_h)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = DCCG_SET_DTO_DSCCLK;
		seq_state->steps[*seq_state->num_steps].params.dccg_set_dto_dscclk_params.dccg = dccg;
		seq_state->steps[*seq_state->num_steps].params.dccg_set_dto_dscclk_params.inst = inst;
		seq_state->steps[*seq_state->num_steps].params.dccg_set_dto_dscclk_params.num_slices_h = num_slices_h;
		(*seq_state->num_steps)++;
	}
}

bool hwss_prepare_dsc_config_for_pipe(
		struct pipe_ctx *pipe_ctx, int opp_cnt, uint32_t dsc_padding,
		struct dsc_optc_config *dsc_optc_cfg)
{
	struct dsc_config dsc_cfg = {};
	struct dsc_optc_config optc = {};
	struct display_stream_compressor *dsc;
	struct pipe_ctx *top_pipe = pipe_ctx;
	struct dc_stream_state *stream;
	bool is_config_ok;

	if (dsc_optc_cfg)
		memset(dsc_optc_cfg, 0, sizeof(*dsc_optc_cfg));

	if (!pipe_ctx || !pipe_ctx->stream || !pipe_ctx->stream_res.dsc ||
			opp_cnt <= 0 || opp_cnt > MAX_PIPES)
		return false;

	dsc = pipe_ctx->stream_res.dsc;

	if (!dsc->funcs || !dsc->funcs->dsc_prepare_config || !dsc->funcs->dsc_set_config)
		return false;

	stream = pipe_ctx->stream;

	if (!stream->timing.dsc_cfg.num_slices_h ||
			stream->timing.dsc_cfg.num_slices_h % opp_cnt)
		return false;

	while (top_pipe->prev_odm_pipe)
		top_pipe = top_pipe->prev_odm_pipe;

	dsc_cfg.pic_width =
		(stream->timing.h_addressable + top_pipe->dsc_padding_params.dsc_hactive_padding +
		 stream->timing.h_border_left + stream->timing.h_border_right) / opp_cnt;
	dsc_cfg.pic_height = stream->timing.v_addressable +
		stream->timing.v_border_top + stream->timing.v_border_bottom;
	dsc_cfg.pixel_encoding = stream->timing.pixel_encoding;
	dsc_cfg.color_depth = stream->timing.display_color_depth;
	dsc_cfg.is_odm = top_pipe->next_odm_pipe ? true : false;
	dsc_cfg.dc_dsc_cfg = stream->timing.dsc_cfg;
	dsc_cfg.dc_dsc_cfg.num_slices_h /= opp_cnt;
	dsc_cfg.dsc_padding = dsc_padding;

	is_config_ok = dsc->funcs->dsc_prepare_config(dsc, &dsc_cfg, &optc);
	ASSERT(is_config_ok);
	if (!is_config_ok)
		return false;
	if (dsc_optc_cfg)
		*dsc_optc_cfg = optc;
	return true;
}

void hwss_add_mpc_remove_mpcc(struct block_sequence_state *seq_state,
		struct mpc *mpc, struct mpc_tree *mpc_tree_params, struct mpcc *mpcc_to_remove)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = MPC_REMOVE_MPCC;
		seq_state->steps[*seq_state->num_steps].params.mpc_remove_mpcc_params.mpc = mpc;
		seq_state->steps[*seq_state->num_steps].params.mpc_remove_mpcc_params.mpc_tree_params = mpc_tree_params;
		seq_state->steps[*seq_state->num_steps].params.mpc_remove_mpcc_params.mpcc_to_remove = mpcc_to_remove;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hubp_disconnect(struct block_sequence_state *seq_state,
		struct hubp *hubp)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HUBP_DISCONNECT;
		seq_state->steps[*seq_state->num_steps].params.hubp_disconnect_params.hubp = hubp;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_dsc_enable_with_opp(struct block_sequence_state *seq_state,
		struct pipe_ctx *pipe_ctx)
{
	if (!pipe_ctx || !pipe_ctx->stream_res.dsc || !pipe_ctx->stream_res.opp)
		return;

	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = DSC_ENABLE_WITH_OPP;
		seq_state->steps[*seq_state->num_steps].params.dsc_enable_with_opp_params.dsc =
			pipe_ctx->stream_res.dsc;
		seq_state->steps[*seq_state->num_steps].params.dsc_enable_with_opp_params.opp_inst =
			pipe_ctx->stream_res.opp->inst;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_tg_set_dsc_config(struct block_sequence_state *seq_state,
		struct timing_generator *tg, const struct dsc_optc_config *dsc_optc_cfg, bool enable)
{
	if (!seq_state || !seq_state->steps || !seq_state->num_steps ||
			!tg || !tg->funcs || !tg->funcs->set_dsc_config || (enable && !dsc_optc_cfg))
		return;

	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		struct tg_set_dsc_config_params *p =
			&seq_state->steps[*seq_state->num_steps].params.tg_set_dsc_config_params;

		seq_state->steps[*seq_state->num_steps].func = TG_SET_DSC_CONFIG;
		p->tg = tg;
		p->dsc_mode = OPTC_DSC_DISABLED;
		p->bytes_per_pixel = 0;
		p->slice_width = 0;

		if (enable && dsc_optc_cfg) {
			p->dsc_mode = dsc_optc_cfg->is_pixel_format_444 ?
				OPTC_DSC_ENABLED_444 : OPTC_DSC_ENABLED_NATIVE_SUBSAMPLED;
			p->bytes_per_pixel = dsc_optc_cfg->bytes_per_pixel;
			p->slice_width = dsc_optc_cfg->slice_width;
		}
		(*seq_state->num_steps)++;
	}
}

void hwss_add_dsc_disconnect(struct block_sequence_state *seq_state,
		struct display_stream_compressor *dsc)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = DSC_DISCONNECT;
		seq_state->steps[*seq_state->num_steps].params.dsc_disconnect_params.dsc = dsc;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_dc_set_optimized_required(struct block_sequence_state *seq_state,
		bool optimized_required)
{
	if (!seq_state || !seq_state->steps || !seq_state->num_steps) {
		ASSERT(false);
		return;
	}

	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = DC_SET_OPTIMIZED_REQUIRED;
		seq_state->steps[*seq_state->num_steps].params.dc_set_optimized_required_params.optimized_required = optimized_required;
		(*seq_state->num_steps)++;
	}
}

bool hwss_add_abm_set_immediate_disable(struct block_sequence_state *seq_state,
		struct pipe_ctx *pipe_ctx)
{
	struct set_abm_pipe_params prepared = {};

	if (!seq_state || !seq_state->steps || !seq_state->num_steps ||
			*seq_state->num_steps >= MAX_HWSS_BLOCK_SEQUENCE_SIZE || !pipe_ctx)
		return false;

	if (!hwss_prepare_abm_set_pipe(pipe_ctx, &prepared) ||
			!prepared.abm->funcs || !prepared.abm->funcs->set_pipe_ex)
		return false;

	if (hwss_should_skip_abm_immediate_disable(pipe_ctx))
		return false;

	seq_state->steps[*seq_state->num_steps].func = ABM_SET_IMMEDIATE_DISABLE;
	seq_state->steps[*seq_state->num_steps].params.set_abm_immediate_disable_params = prepared;
	(*seq_state->num_steps)++;

	return true;
}

bool hwss_add_panel_cntl_store_backlight_level(struct block_sequence_state *seq_state,
		struct panel_cntl *panel_cntl)
{
	if (!seq_state || !seq_state->steps || !seq_state->num_steps ||
			*seq_state->num_steps >= MAX_HWSS_BLOCK_SEQUENCE_SIZE || !panel_cntl)
		return false;

	if (!panel_cntl->funcs || !panel_cntl->funcs->store_backlight_level)
		return false;

	seq_state->steps[*seq_state->num_steps].func = PANEL_CNTL_STORE_BACKLIGHT_LEVEL;
	seq_state->steps[*seq_state->num_steps]
			.params.panel_cntl_store_backlight_level_params.panel_cntl = panel_cntl;
	(*seq_state->num_steps)++;

	return true;
}

bool hwss_add_abm_immediate_disable_and_store_backlight(
		struct block_sequence_state *seq_state, struct pipe_ctx *pipe_ctx)
{
	struct panel_cntl *panel_cntl;

	if (!seq_state || !seq_state->num_steps || !pipe_ctx || !pipe_ctx->stream ||
			!pipe_ctx->stream->link)
		return false;

	panel_cntl = pipe_ctx->stream->link->panel_cntl;

	if (*seq_state->num_steps + 2 > MAX_HWSS_BLOCK_SEQUENCE_SIZE || !panel_cntl ||
			!panel_cntl->funcs || !panel_cntl->funcs->store_backlight_level)
		return false;

	if (!hwss_add_abm_set_immediate_disable(seq_state, pipe_ctx))
		return false;

	return hwss_add_panel_cntl_store_backlight_level(seq_state, panel_cntl);
}

void hwss_add_opp_set_disp_pattern_generator(struct block_sequence_state *seq_state,
		struct output_pixel_processor *opp,
		enum controller_dp_test_pattern test_pattern,
		enum controller_dp_color_space color_space,
		enum dc_color_depth color_depth,
		struct tg_color solid_color,
		bool use_solid_color,
		int width,
		int height,
		int offset,
		bool disable_dyn_exp_for_test_pattern)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		struct block_sequence *step = &seq_state->steps[*seq_state->num_steps];
		union block_sequence_params *step_params = &step->params;
		struct opp_set_disp_pattern_generator_params *pattern_params =
			&step_params->opp_set_disp_pattern_generator_params;

		step->func = OPP_SET_DISP_PATTERN_GENERATOR;
		pattern_params->opp = opp;
		pattern_params->test_pattern = test_pattern;
		pattern_params->color_space = color_space;
		pattern_params->color_depth = color_depth;
		pattern_params->solid_color = solid_color;
		pattern_params->use_solid_color = use_solid_color;
		pattern_params->width = width;
		pattern_params->height = height;
		pattern_params->offset = offset;
		pattern_params->disable_dyn_exp_for_test_pattern =
				disable_dyn_exp_for_test_pattern;
		(*seq_state->num_steps)++;
	}
}

/*
 * Helper function to add MPC update blending to block sequence
 */
void hwss_add_mpc_update_blending(struct block_sequence_state *seq_state,
		struct mpc *mpc,
		struct mpcc_blnd_cfg blnd_cfg,
		int mpcc_id)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = MPC_UPDATE_BLENDING;
		seq_state->steps[*seq_state->num_steps].params.mpc_update_blending_params.mpc = mpc;
		seq_state->steps[*seq_state->num_steps].params.mpc_update_blending_params.blnd_cfg = blnd_cfg;
		seq_state->steps[*seq_state->num_steps].params.mpc_update_blending_params.mpcc_id = mpcc_id;
		(*seq_state->num_steps)++;
	}
}

/*
 * Helper function to add MPC insert plane to block sequence
 */
void hwss_add_mpc_insert_plane(struct block_sequence_state *seq_state,
		struct mpc *mpc,
		struct mpc_tree *mpc_tree_params,
		struct mpcc_blnd_cfg blnd_cfg,
		struct mpcc_sm_cfg *sm_cfg,
		struct mpcc *insert_above_mpcc,
		int dpp_id,
		int mpcc_id)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = MPC_INSERT_PLANE;
		seq_state->steps[*seq_state->num_steps].params.mpc_insert_plane_params.mpc = mpc;
		seq_state->steps[*seq_state->num_steps].params.mpc_insert_plane_params.mpc_tree_params = mpc_tree_params;
		seq_state->steps[*seq_state->num_steps].params.mpc_insert_plane_params.blnd_cfg = blnd_cfg;
		seq_state->steps[*seq_state->num_steps].params.mpc_insert_plane_params.sm_cfg = sm_cfg;
		seq_state->steps[*seq_state->num_steps].params.mpc_insert_plane_params.insert_above_mpcc = insert_above_mpcc;
		seq_state->steps[*seq_state->num_steps].params.mpc_insert_plane_params.dpp_id = dpp_id;
		seq_state->steps[*seq_state->num_steps].params.mpc_insert_plane_params.mpcc_id = mpcc_id;
		(*seq_state->num_steps)++;
	}
}

/*
 * Helper function to add MPC assert idle MPCC to block sequence
 */
void hwss_add_mpc_assert_idle_mpcc(struct block_sequence_state *seq_state,
		struct mpc *mpc,
		int mpcc_id)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = MPC_ASSERT_IDLE_MPCC;
		seq_state->steps[*seq_state->num_steps].params.mpc_assert_idle_mpcc_params.mpc = mpc;
		seq_state->steps[*seq_state->num_steps].params.mpc_assert_idle_mpcc_params.mpcc_id = mpcc_id;
		(*seq_state->num_steps)++;
	}
}

/*
 * Helper function to add HUBP set blank to block sequence
 */
void hwss_add_hubp_set_blank(struct block_sequence_state *seq_state,
		struct hubp *hubp,
		bool blank)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HUBP_SET_BLANK;
		seq_state->steps[*seq_state->num_steps].params.hubp_set_blank_params.hubp = hubp;
		seq_state->steps[*seq_state->num_steps].params.hubp_set_blank_params.blank = blank;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_opp_program_bit_depth_reduction(struct block_sequence_state *seq_state,
		struct output_pixel_processor *opp,
		bool use_default_params,
		struct pipe_ctx *pipe_ctx)
{
	struct opp_program_bit_depth_reduction_params *bdr_params;

	if (!opp)
		return;

	if (*seq_state->num_steps >= MAX_HWSS_BLOCK_SEQUENCE_SIZE)
		return;

	bdr_params = &seq_state->steps[*seq_state->num_steps].params.opp_program_bit_depth_reduction_params;
	memset(bdr_params, 0, sizeof(*bdr_params));
	bdr_params->opp = opp;

	if (!use_default_params && pipe_ctx)
		resource_build_bit_depth_reduction_params(pipe_ctx->stream, &bdr_params->bit_depth_params);

	seq_state->steps[*seq_state->num_steps].func = OPP_PROGRAM_BIT_DEPTH_REDUCTION;
	(*seq_state->num_steps)++;
}

void hwss_add_dpp_program_cm_hist(struct block_sequence_state *seq_state,
		struct dpp *dpp,
		struct cm_hist_control cm_hist_control,
		enum dc_color_space color_space)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = DPP_PROGRAM_CM_HIST;
		seq_state->steps[*seq_state->num_steps].params.control_cm_hist_params.dpp = dpp;
		seq_state->steps[*seq_state->num_steps].params.control_cm_hist_params.cm_hist_control = cm_hist_control;
		seq_state->steps[*seq_state->num_steps].params.control_cm_hist_params.color_space = color_space;
		(*seq_state->num_steps)++;
	}
}

bool hwss_add_dc_ip_request_status(struct block_sequence_state *seq_state,
		struct dce_hwseq *hws)
{
	if (!seq_state || !seq_state->steps || !seq_state->num_steps ||
			!hws || !hws->funcs.dc_ip_request_status)
		return false;

	if (*seq_state->num_steps >= MAX_HWSS_BLOCK_SEQUENCE_SIZE)
		return false;

	seq_state->steps[*seq_state->num_steps].func = DC_IP_REQUEST_STATUS;
	seq_state->steps[*seq_state->num_steps].params.dc_ip_request_status_params.hws = hws;
	(*seq_state->num_steps)++;

	return true;
}

void hwss_add_dc_ip_request_cntl(struct block_sequence_state *seq_state,
		struct dc *dc,
		bool enable)
{
	if (!seq_state || !seq_state->steps || !seq_state->num_steps || !dc ||
			!dc->hwseq || !dc->hwseq->funcs.dc_ip_request_cntl)
		return;

	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = DC_IP_REQUEST_CNTL;
		seq_state->steps[*seq_state->num_steps].params.dc_ip_request_cntl_params.hws = dc->hwseq;
		seq_state->steps[*seq_state->num_steps].params.dc_ip_request_cntl_params.enable = enable;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_dwbc_update(struct block_sequence_state *seq_state,
		struct dwbc *dwb,
		struct dc_dwb_params *dwb_params)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = DWBC_UPDATE;
		seq_state->steps[*seq_state->num_steps].params.dwbc_update_params.dwb = dwb;
		seq_state->steps[*seq_state->num_steps].params.dwbc_update_params.dwb_params = dwb_params;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_mcif_wb_config_buf(struct block_sequence_state *seq_state,
		struct mcif_wb *mcif_wb,
		struct mcif_buf_params *mcif_buf_params,
		unsigned int dest_height)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = MCIF_WB_CONFIG_BUF;
		seq_state->steps[*seq_state->num_steps].params.mcif_wb_config_buf_params.mcif_wb = mcif_wb;
		seq_state->steps[*seq_state->num_steps].params.mcif_wb_config_buf_params.mcif_buf_params = mcif_buf_params;
		seq_state->steps[*seq_state->num_steps].params.mcif_wb_config_buf_params.dest_height = dest_height;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_mcif_wb_config_arb(struct block_sequence_state *seq_state,
		struct mcif_wb *mcif_wb,
		struct mcif_arb_params *mcif_arb_params)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = MCIF_WB_CONFIG_ARB;
		seq_state->steps[*seq_state->num_steps].params.mcif_wb_config_arb_params.mcif_wb = mcif_wb;
		seq_state->steps[*seq_state->num_steps].params.mcif_wb_config_arb_params.mcif_arb_params = mcif_arb_params;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_mcif_wb_enable(struct block_sequence_state *seq_state,
		struct mcif_wb *mcif_wb)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = MCIF_WB_ENABLE;
		seq_state->steps[*seq_state->num_steps].params.mcif_wb_enable_params.mcif_wb = mcif_wb;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_mcif_wb_disable(struct block_sequence_state *seq_state,
		struct mcif_wb *mcif_wb)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = MCIF_WB_DISABLE;
		seq_state->steps[*seq_state->num_steps].params.mcif_wb_disable_params.mcif_wb = mcif_wb;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_mpc_set_dwb_mux(struct block_sequence_state *seq_state,
		struct mpc *mpc,
		int dwb_id,
		int mpcc_id)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = MPC_SET_DWB_MUX;
		seq_state->steps[*seq_state->num_steps].params.mpc_set_dwb_mux_params.mpc = mpc;
		seq_state->steps[*seq_state->num_steps].params.mpc_set_dwb_mux_params.dwb_id = dwb_id;
		seq_state->steps[*seq_state->num_steps].params.mpc_set_dwb_mux_params.mpcc_id = mpcc_id;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_mpc_disable_dwb_mux(struct block_sequence_state *seq_state,
		struct mpc *mpc,
		unsigned int dwb_id)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = MPC_DISABLE_DWB_MUX;
		seq_state->steps[*seq_state->num_steps].params.mpc_disable_dwb_mux_params.mpc = mpc;
		seq_state->steps[*seq_state->num_steps].params.mpc_disable_dwb_mux_params.dwb_id = dwb_id;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_dwbc_enable(struct block_sequence_state *seq_state,
		struct dwbc *dwb,
		struct dc_dwb_params *dwb_params)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = DWBC_ENABLE;
		seq_state->steps[*seq_state->num_steps].params.dwbc_enable_params.dwb = dwb;
		seq_state->steps[*seq_state->num_steps].params.dwbc_enable_params.dwb_params = dwb_params;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_dwbc_disable(struct block_sequence_state *seq_state,
		struct dwbc *dwb)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = DWBC_DISABLE;
		seq_state->steps[*seq_state->num_steps].params.dwbc_disable_params.dwb = dwb;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_tg_set_gsl(struct block_sequence_state *seq_state,
		struct timing_generator *tg,
		struct gsl_params gsl)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = TG_SET_GSL;
		seq_state->steps[*seq_state->num_steps].params.tg_set_gsl_params.tg = tg;
		seq_state->steps[*seq_state->num_steps].params.tg_set_gsl_params.gsl = gsl;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_tg_set_gsl_source_select(struct block_sequence_state *seq_state,
		struct timing_generator *tg,
		int group_idx,
		uint32_t gsl_ready_signal)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = TG_SET_GSL_SOURCE_SELECT;
		seq_state->steps[*seq_state->num_steps].params.tg_set_gsl_source_select_params.tg = tg;
		seq_state->steps[*seq_state->num_steps].params.tg_set_gsl_source_select_params.group_idx = group_idx;
		seq_state->steps[*seq_state->num_steps].params.tg_set_gsl_source_select_params.gsl_ready_signal = gsl_ready_signal;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hubp_update_mall_sel(struct block_sequence_state *seq_state,
		struct hubp *hubp,
		uint32_t mall_sel,
		bool cache_cursor)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HUBP_UPDATE_MALL_SEL;
		seq_state->steps[*seq_state->num_steps].params.hubp_update_mall_sel_params.hubp = hubp;
		seq_state->steps[*seq_state->num_steps].params.hubp_update_mall_sel_params.mall_sel = mall_sel;
		seq_state->steps[*seq_state->num_steps].params.hubp_update_mall_sel_params.cache_cursor = cache_cursor;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hubp_prepare_subvp_buffering(struct block_sequence_state *seq_state,
		struct hubp *hubp,
		bool enable)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HUBP_PREPARE_SUBVP_BUFFERING;
		seq_state->steps[*seq_state->num_steps].params.hubp_prepare_subvp_buffering_params.hubp = hubp;
		seq_state->steps[*seq_state->num_steps].params.hubp_prepare_subvp_buffering_params.enable = enable;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hubp_set_blank_en(struct block_sequence_state *seq_state,
		struct hubp *hubp,
		bool enable)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HUBP_SET_BLANK_EN;
		seq_state->steps[*seq_state->num_steps].params.hubp_set_blank_en_params.hubp = hubp;
		seq_state->steps[*seq_state->num_steps].params.hubp_set_blank_en_params.enable = enable;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hubp_disable_control(struct block_sequence_state *seq_state,
		struct hubp *hubp,
		bool disable)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HUBP_DISABLE_CONTROL;
		seq_state->steps[*seq_state->num_steps].params.hubp_disable_control_params.hubp = hubp;
		seq_state->steps[*seq_state->num_steps].params.hubp_disable_control_params.disable = disable;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hubbub_soft_reset(struct block_sequence_state *seq_state,
		struct hubbub *hubbub,
		bool reset)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HUBBUB_SOFT_RESET;
		seq_state->steps[*seq_state->num_steps].params.hubbub_soft_reset_params.hubbub = hubbub;
		seq_state->steps[*seq_state->num_steps].params.hubbub_soft_reset_params.reset = reset;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hubbub_perfmon_reset(struct block_sequence_state *seq_state,
		struct hubbub *hubbub)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HUBBUB_PERFMON_RESET;
		seq_state->steps[*seq_state->num_steps].params.hubbub_perfmon_reset_params.hubbub = hubbub;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hubbub_perfmon_arm_out_of_order_bw(struct block_sequence_state *seq_state,
		struct hubbub *hubbub)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HUBBUB_PERFMON_ARM_OUT_OF_ORDER_BW;
		seq_state->steps[*seq_state->num_steps].params.hubbub_perfmon_arm_out_of_order_bw_params.hubbub = hubbub;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_lsdma_send_pio_copy(struct block_sequence_state *seq_state,
		struct dc_dmub_srv *dc_dmub_srv, uint64_t src_addr, uint64_t dst_addr,
		uint32_t byte_count, uint32_t overlap_disable)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = LSDMA_SEND_PIO_COPY;
		seq_state->steps[*seq_state->num_steps].params.lsdma_send_pio_copy_params.dc_dmub_srv = dc_dmub_srv;
		seq_state->steps[*seq_state->num_steps].params.lsdma_send_pio_copy_params.src_addr = src_addr;
		seq_state->steps[*seq_state->num_steps].params.lsdma_send_pio_copy_params.dst_addr = dst_addr;
		seq_state->steps[*seq_state->num_steps].params.lsdma_send_pio_copy_params.byte_count = byte_count;
		seq_state->steps[*seq_state->num_steps].params.lsdma_send_pio_copy_params.overlap_disable = overlap_disable;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hubbub_perfmon_start_out_of_order_bw(struct block_sequence_state *seq_state,
		struct hubbub *hubbub)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HUBBUB_PERFMON_START_OUT_OF_ORDER_BW;
		seq_state->steps[*seq_state->num_steps].params.hubbub_perfmon_start_out_of_order_bw_params.hubbub = hubbub;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hubbub_perfmon_start_in_order_bw(struct block_sequence_state *seq_state,
		struct hubbub *hubbub)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HUBBUB_PERFMON_START_IN_ORDER_BW;
		seq_state->steps[*seq_state->num_steps].params.hubbub_perfmon_start_in_order_bw_params.hubbub = hubbub;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hubbub_perfmon_start_memory_latencies(struct block_sequence_state *seq_state,
		struct hubbub *hubbub)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HUBBUB_PERFMON_START_MEMORY_LATENCIES;
		seq_state->steps[*seq_state->num_steps].params.hubbub_perfmon_start_memory_latencies_params.hubbub = hubbub;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hubbub_perfmon_start_urgent_assertion_count(struct block_sequence_state *seq_state,
		struct hubbub *hubbub)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HUBBUB_PERFMON_START_URGENT_ASSERTION_COUNT;
		seq_state->steps[*seq_state->num_steps].params.hubbub_perfmon_start_urgent_assertion_count_params.hubbub = hubbub;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hubbub_perfmon_start_urgent_request_count(struct block_sequence_state *seq_state,
		struct hubbub *hubbub)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HUBBUB_PERFMON_START_URGENT_REQUEST_COUNT;
		seq_state->steps[*seq_state->num_steps].params.hubbub_perfmon_start_urgent_request_count_params.hubbub = hubbub;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hubbub_perfmon_start_urgent_ramp_latency(struct block_sequence_state *seq_state,
		struct hubbub *hubbub,
		const struct hubbub_urgent_latency_params *latency_params)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HUBBUB_PERFMON_START_URGENT_RAMP_LATENCY;
		seq_state->steps[*seq_state->num_steps].params.hubbub_perfmon_start_urgent_ramp_latency_params.hubbub = hubbub;
		seq_state->steps[*seq_state->num_steps].params.hubbub_perfmon_start_urgent_ramp_latency_params.latency_params =
				*latency_params;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hubbub_perfmon_start_prefetch_data_size(struct block_sequence_state *seq_state,
		struct hubbub *hubbub)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HUBBUB_PERFMON_START_PREFETCH_DATA_SIZE;
		seq_state->steps[*seq_state->num_steps].params.hubbub_perfmon_start_prefetch_data_size_params.hubbub = hubbub;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hubbub_perfmon_get_out_of_order_bw(struct block_sequence_state *seq_state,
		struct hubbub *hubbub, uint32_t refclk_mhz,
		uint32_t *bandwidth_mbps, uint32_t *duration_ns)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HUBBUB_PERFMON_GET_OUT_OF_ORDER_BW;
		seq_state->steps[*seq_state->num_steps].params.hubbub_perfmon_get_out_of_order_bw_params.hubbub = hubbub;
		seq_state->steps[*seq_state->num_steps].params.hubbub_perfmon_get_out_of_order_bw_params.refclk_mhz = refclk_mhz;
		seq_state->steps[*seq_state->num_steps].params.hubbub_perfmon_get_out_of_order_bw_params.bandwidth_mbps = bandwidth_mbps;
		seq_state->steps[*seq_state->num_steps].params.hubbub_perfmon_get_out_of_order_bw_params.duration_ns = duration_ns;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hubbub_perfmon_get_in_order_bw(struct block_sequence_state *seq_state,
		struct hubbub *hubbub, uint32_t refclk_mhz, uint32_t min_duration_ns,
		uint32_t *bandwidth_mbps, uint32_t *duration_ns)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HUBBUB_PERFMON_GET_IN_ORDER_BW;
		seq_state->steps[*seq_state->num_steps].params.hubbub_perfmon_get_in_order_bw_params.hubbub = hubbub;
		seq_state->steps[*seq_state->num_steps].params.hubbub_perfmon_get_in_order_bw_params.refclk_mhz = refclk_mhz;
		seq_state->steps[*seq_state->num_steps].params.hubbub_perfmon_get_in_order_bw_params.min_duration_ns = min_duration_ns;
		seq_state->steps[*seq_state->num_steps].params.hubbub_perfmon_get_in_order_bw_params.bandwidth_mbps = bandwidth_mbps;
		seq_state->steps[*seq_state->num_steps].params.hubbub_perfmon_get_in_order_bw_params.duration_ns = duration_ns;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hubbub_perfmon_get_memory_latencies(struct block_sequence_state *seq_state,
		struct hubbub *hubbub, uint32_t refclk_mhz,
		struct dc_probe_latencies *result)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HUBBUB_PERFMON_GET_MEMORY_LATENCIES;
		seq_state->steps[*seq_state->num_steps].params.hubbub_perfmon_get_memory_latencies_params.hubbub = hubbub;
		seq_state->steps[*seq_state->num_steps].params.hubbub_perfmon_get_memory_latencies_params.refclk_mhz = refclk_mhz;
		seq_state->steps[*seq_state->num_steps].params.hubbub_perfmon_get_memory_latencies_params.result = result;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hubbub_perfmon_get_urgent_assertion_count(struct block_sequence_state *seq_state,
		struct hubbub *hubbub, uint32_t refclk_mhz,
		uint32_t *assertion_count, uint32_t *deassertion_count)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HUBBUB_PERFMON_GET_URGENT_ASSERTION_COUNT;
		seq_state->steps[*seq_state->num_steps].params.hubbub_perfmon_get_urgent_assertion_count_params.hubbub = hubbub;
		seq_state->steps[*seq_state->num_steps].params.hubbub_perfmon_get_urgent_assertion_count_params.refclk_mhz = refclk_mhz;
		seq_state->steps[*seq_state->num_steps].params.hubbub_perfmon_get_urgent_assertion_count_params.assertion_count = assertion_count;
		seq_state->steps[*seq_state->num_steps].params.hubbub_perfmon_get_urgent_assertion_count_params.deassertion_count = deassertion_count;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hubbub_perfmon_get_urgent_request_count(struct block_sequence_state *seq_state,
		struct hubbub *hubbub, uint32_t *request_count)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HUBBUB_PERFMON_GET_URGENT_REQUEST_COUNT;
		seq_state->steps[*seq_state->num_steps].params.hubbub_perfmon_get_urgent_request_count_params.hubbub = hubbub;
		seq_state->steps[*seq_state->num_steps].params.hubbub_perfmon_get_urgent_request_count_params.request_count = request_count;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hubbub_perfmon_get_prefetch_data_size(struct block_sequence_state *seq_state,
		struct hubbub *hubbub, uint32_t *prefetch_data_size)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HUBBUB_PERFMON_GET_PREFETCH_DATA_SIZE;
		seq_state->steps[*seq_state->num_steps].params.hubbub_perfmon_get_prefetch_data_size_params.hubbub = hubbub;
		seq_state->steps[*seq_state->num_steps].params.hubbub_perfmon_get_prefetch_data_size_params.prefetch_data_size = prefetch_data_size;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hubbub_perfmon_get_urgent_ramp_latency(struct block_sequence_state *seq_state,
		struct hubbub *hubbub, uint32_t refclk_mhz,
		uint32_t *latency_ns)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HUBBUB_PERFMON_GET_URGENT_RAMP_LATENCY;
		seq_state->steps[*seq_state->num_steps].params.hubbub_perfmon_get_urgent_ramp_latency_params.hubbub = hubbub;
		seq_state->steps[*seq_state->num_steps].params.hubbub_perfmon_get_urgent_ramp_latency_params.refclk_mhz = refclk_mhz;
		seq_state->steps[*seq_state->num_steps].params.hubbub_perfmon_get_urgent_ramp_latency_params.latency_ns = latency_ns;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hubp_clk_cntl(struct block_sequence_state *seq_state,
		struct hubp *hubp,
		bool enable)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HUBP_CLK_CNTL;
		seq_state->steps[*seq_state->num_steps].params.hubp_clk_cntl_params.hubp = hubp;
		seq_state->steps[*seq_state->num_steps].params.hubp_clk_cntl_params.enable = enable;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_dpp_dppclk_control(struct block_sequence_state *seq_state,
		struct dpp *dpp,
		bool dppclk_div,
		bool enable)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = DPP_DPPCLK_CONTROL;
		seq_state->steps[*seq_state->num_steps].params.dpp_dppclk_control_params.dpp = dpp;
		seq_state->steps[*seq_state->num_steps].params.dpp_dppclk_control_params.dppclk_div = dppclk_div;
		seq_state->steps[*seq_state->num_steps].params.dpp_dppclk_control_params.enable = enable;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_disable_phantom_crtc(struct block_sequence_state *seq_state,
		struct timing_generator *tg)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = DISABLE_PHANTOM_CRTC;
		seq_state->steps[*seq_state->num_steps].params.disable_phantom_crtc_params.tg = tg;
		(*seq_state->num_steps)++;
	}
}

bool hwss_add_dsc_pg_status(struct block_sequence_state *seq_state,
		struct dce_hwseq *hws,
		struct display_stream_compressor *dsc)
{
	if (!seq_state || !seq_state->steps || !seq_state->num_steps ||
	    !hws || !hws->funcs.dsc_pg_status || !dsc)
		return false;

	if (*seq_state->num_steps >= MAX_HWSS_BLOCK_SEQUENCE_SIZE)
		return false;

	seq_state->steps[*seq_state->num_steps].func = DSC_PG_STATUS;
	seq_state->steps[*seq_state->num_steps].params.dsc_pg_status_params.hws = hws;
	seq_state->steps[*seq_state->num_steps].params.dsc_pg_status_params.dsc = dsc;
	(*seq_state->num_steps)++;

	return true;
}

void hwss_add_dsc_wait_disconnect_pending_clear(struct block_sequence_state *seq_state,
		struct display_stream_compressor *dsc)
{
	if (!seq_state || !seq_state->steps || !seq_state->num_steps ||
	    !dsc || !dsc->funcs || !dsc->funcs->dsc_wait_disconnect_pending_clear)
		return;

	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = DSC_WAIT_DISCONNECT_PENDING_CLEAR;
		seq_state->steps[*seq_state->num_steps].params.dsc_wait_disconnect_pending_clear_params.dsc = dsc;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_dsc_disable(struct block_sequence_state *seq_state,
		struct display_stream_compressor *dsc)
{
	if (!seq_state || !seq_state->steps || !seq_state->num_steps ||
	    !dsc || !dsc->funcs || !dsc->funcs->dsc_disable)
		return;

	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = DSC_DISABLE;
		seq_state->steps[*seq_state->num_steps].params.dsc_disable_params.dsc = dsc;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_dccg_set_ref_dscclk(struct block_sequence_state *seq_state,
		struct dccg *dccg,
		const struct display_stream_compressor *dsc)
{
	if (!seq_state || !seq_state->steps || !seq_state->num_steps ||
	    !dccg || !dccg->funcs || !dccg->funcs->set_ref_dscclk || !dsc)
		return;

	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = DCCG_SET_REF_DSCCLK;
		seq_state->steps[*seq_state->num_steps].params.dccg_set_ref_dscclk_params.dccg = dccg;
		seq_state->steps[*seq_state->num_steps].params.dccg_set_ref_dscclk_params.dsc = dsc;
		(*seq_state->num_steps)++;
	}
}

bool hwss_is_dpp_root_clock_control_allowed(struct dce_hwseq *hws, bool clock_on)
{
	bool root_clock_optimization_dpp;

	if (!hws || !hws->ctx || !hws->ctx->dc)
		return false;

	root_clock_optimization_dpp = hws->ctx->dc->debug.root_clock_optimization.bits.dpp;

	if (hws->funcs.is_dpp_root_clock_control_supported)
		return hws->funcs.is_dpp_root_clock_control_supported(
				root_clock_optimization_dpp, clock_on);

	/* Without ASIC policy only gating depends on the optimization */
	return root_clock_optimization_dpp || clock_on;
}

void hwss_add_dpp_root_clock_control(struct block_sequence_state *seq_state,
		struct dce_hwseq *hws,
		unsigned int dpp_inst,
		bool clock_on)
{
	struct dc *dc;
	struct dccg *dccg;

	if (!seq_state || !seq_state->steps || !seq_state->num_steps ||
			*seq_state->num_steps >= MAX_HWSS_BLOCK_SEQUENCE_SIZE)
		return;

	if (!hws || !hws->funcs.dpp_root_clock_control || !hws->ctx || !hws->ctx->dc)
		return;

	dc = hws->ctx->dc;

	if (!dc->res_pool || !dc->res_pool->dccg)
		return;

	dccg = dc->res_pool->dccg;

	if (!dccg->funcs || !dccg->funcs->dpp_root_clock_control ||
			dpp_inst >= ARRAY_SIZE(dccg->dpp_clock_gated))
		return;

	if (!hwss_is_dpp_root_clock_control_allowed(hws, clock_on))
		return;

	seq_state->steps[*seq_state->num_steps].func = DPP_ROOT_CLOCK_CONTROL;
	seq_state->steps[*seq_state->num_steps].params.dpp_root_clock_control_params.dccg = dccg;
	seq_state->steps[*seq_state->num_steps].params.dpp_root_clock_control_params.dpp_inst = dpp_inst;
	seq_state->steps[*seq_state->num_steps].params.dpp_root_clock_control_params.clock_on = clock_on;
	seq_state->steps[*seq_state->num_steps].params.dpp_root_clock_control_params.root_clock_optimization_dpp =
			dc->debug.root_clock_optimization.bits.dpp;
	(*seq_state->num_steps)++;
}

void hwss_add_dpp_pg_control(struct block_sequence_state *seq_state,
		struct dce_hwseq *hws,
		struct dpp *dpp,
		bool power_on,
		bool disable_power_gate)
{
	if (!seq_state || !seq_state->steps || !seq_state->num_steps || !hws ||
			!hws->funcs.dpp_pg_control || !dpp)
		return;

	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = DPP_PG_CONTROL;
		seq_state->steps[*seq_state->num_steps].params.dpp_pg_control_params.hws = hws;
		seq_state->steps[*seq_state->num_steps].params.dpp_pg_control_params.dpp = dpp;
		seq_state->steps[*seq_state->num_steps].params.dpp_pg_control_params.power_on = power_on;
		seq_state->steps[*seq_state->num_steps].params.dpp_pg_control_params.disable_power_gate =
				disable_power_gate;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hubp_pg_control(struct block_sequence_state *seq_state,
		struct dce_hwseq *hws,
		unsigned int hubp_inst,
		bool power_on,
		bool disable_power_gate,
		bool ignore_pg)
{
	if (!seq_state || !seq_state->steps || !seq_state->num_steps || !hws ||
			!hws->funcs.hubp_pg_control)
		return;

	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HUBP_PG_CONTROL;
		seq_state->steps[*seq_state->num_steps].params.hubp_pg_control_params.hws = hws;
		seq_state->steps[*seq_state->num_steps].params.hubp_pg_control_params.hubp_inst = hubp_inst;
		seq_state->steps[*seq_state->num_steps].params.hubp_pg_control_params.power_on = power_on;
		seq_state->steps[*seq_state->num_steps].params.hubp_pg_control_params.disable_power_gate =
				disable_power_gate;
		seq_state->steps[*seq_state->num_steps].params.hubp_pg_control_params.ignore_pg = ignore_pg;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hubp_init(struct block_sequence_state *seq_state,
		struct hubp *hubp)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HUBP_INIT;
		seq_state->steps[*seq_state->num_steps].params.hubp_init_params.hubp = hubp;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hubp_reset(struct block_sequence_state *seq_state,
		struct hubp *hubp)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HUBP_RESET;
		seq_state->steps[*seq_state->num_steps].params.hubp_reset_params.hubp = hubp;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_dpp_reset(struct block_sequence_state *seq_state,
		struct dpp *dpp)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = DPP_RESET;
		seq_state->steps[*seq_state->num_steps].params.dpp_reset_params.dpp = dpp;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_opp_pipe_clock_control(struct block_sequence_state *seq_state,
		struct output_pixel_processor *opp,
		bool enable)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = OPP_PIPE_CLOCK_CONTROL;
		seq_state->steps[*seq_state->num_steps].params.opp_pipe_clock_control_params.opp = opp;
		seq_state->steps[*seq_state->num_steps].params.opp_pipe_clock_control_params.enable = enable;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hubp_set_vm_system_aperture_settings(struct block_sequence_state *seq_state,
		struct hubp *hubp,
		uint64_t sys_default,
		uint64_t sys_low,
		uint64_t sys_high)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HUBP_SET_VM_SYSTEM_APERTURE_SETTINGS;
		seq_state->steps[*seq_state->num_steps].params.hubp_set_vm_system_aperture_settings_params.hubp = hubp;
		seq_state->steps[*seq_state->num_steps].params.hubp_set_vm_system_aperture_settings_params.sys_default.quad_part = sys_default;
		seq_state->steps[*seq_state->num_steps].params.hubp_set_vm_system_aperture_settings_params.sys_low.quad_part = sys_low;
		seq_state->steps[*seq_state->num_steps].params.hubp_set_vm_system_aperture_settings_params.sys_high.quad_part = sys_high;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hubp_set_flip_int(struct block_sequence_state *seq_state,
		struct hubp *hubp)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HUBP_SET_FLIP_INT;
		seq_state->steps[*seq_state->num_steps].params.hubp_set_flip_int_params.hubp = hubp;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_dccg_update_dpp_dto(struct block_sequence_state *seq_state,
		struct dccg *dccg,
		int dpp_inst,
		int dppclk_khz)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = DCCG_UPDATE_DPP_DTO;
		seq_state->steps[*seq_state->num_steps].params.dccg_update_dpp_dto_params.dccg = dccg;
		seq_state->steps[*seq_state->num_steps].params.dccg_update_dpp_dto_params.dpp_inst = dpp_inst;
		seq_state->steps[*seq_state->num_steps].params.dccg_update_dpp_dto_params.dppclk_khz = dppclk_khz;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hubp_vtg_sel(struct block_sequence_state *seq_state,
		struct hubp *hubp,
		uint32_t otg_inst)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HUBP_VTG_SEL;
		seq_state->steps[*seq_state->num_steps].params.hubp_vtg_sel_params.hubp = hubp;
		seq_state->steps[*seq_state->num_steps].params.hubp_vtg_sel_params.otg_inst = otg_inst;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hubp_setup2(struct block_sequence_state *seq_state,
		struct hubp *hubp,
		struct dml2_dchub_per_pipe_register_set *hubp_regs,
		union dml2_global_sync_programming *global_sync,
		struct dc_crtc_timing *timing)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HUBP_SETUP2;
		seq_state->steps[*seq_state->num_steps].params.hubp_setup2_params.hubp = hubp;
		seq_state->steps[*seq_state->num_steps].params.hubp_setup2_params.hubp_regs = hubp_regs;
		seq_state->steps[*seq_state->num_steps].params.hubp_setup2_params.global_sync = global_sync;
		seq_state->steps[*seq_state->num_steps].params.hubp_setup2_params.timing = timing;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hubp_setup(struct block_sequence_state *seq_state,
		struct hubp *hubp,
		struct _vcs_dpi_display_dlg_regs_st *dlg_regs,
		struct _vcs_dpi_display_ttu_regs_st *ttu_regs,
		struct _vcs_dpi_display_rq_regs_st *rq_regs,
		struct _vcs_dpi_display_pipe_dest_params_st *pipe_dest)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HUBP_SETUP;
		seq_state->steps[*seq_state->num_steps].params.hubp_setup_params.hubp = hubp;
		seq_state->steps[*seq_state->num_steps].params.hubp_setup_params.dlg_regs = dlg_regs;
		seq_state->steps[*seq_state->num_steps].params.hubp_setup_params.ttu_regs = ttu_regs;
		seq_state->steps[*seq_state->num_steps].params.hubp_setup_params.rq_regs = rq_regs;
		seq_state->steps[*seq_state->num_steps].params.hubp_setup_params.pipe_dest = pipe_dest;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hubp_set_unbounded_requesting(struct block_sequence_state *seq_state,
		struct hubp *hubp,
		bool unbounded_req)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HUBP_SET_UNBOUNDED_REQUESTING;
		seq_state->steps[*seq_state->num_steps].params.hubp_set_unbounded_requesting_params.hubp = hubp;
		seq_state->steps[*seq_state->num_steps].params.hubp_set_unbounded_requesting_params.unbounded_req = unbounded_req;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hubp_setup_interdependent2(struct block_sequence_state *seq_state,
		struct hubp *hubp,
		struct dml2_dchub_per_pipe_register_set *hubp_regs)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HUBP_SETUP_INTERDEPENDENT2;
		seq_state->steps[*seq_state->num_steps].params.hubp_setup_interdependent2_params.hubp = hubp;
		seq_state->steps[*seq_state->num_steps].params.hubp_setup_interdependent2_params.hubp_regs = hubp_regs;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hubp_setup_interdependent(struct block_sequence_state *seq_state,
		struct hubp *hubp,
		struct _vcs_dpi_display_dlg_regs_st *dlg_regs,
		struct _vcs_dpi_display_ttu_regs_st *ttu_regs)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HUBP_SETUP_INTERDEPENDENT;
		seq_state->steps[*seq_state->num_steps].params.hubp_setup_interdependent_params.hubp = hubp;
		seq_state->steps[*seq_state->num_steps].params.hubp_setup_interdependent_params.dlg_regs = dlg_regs;
		seq_state->steps[*seq_state->num_steps].params.hubp_setup_interdependent_params.ttu_regs = ttu_regs;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hubp_program_surface_config(struct block_sequence_state *seq_state,
		struct hubp *hubp,
		enum surface_pixel_format format,
		struct dc_tiling_info *tiling_info,
		struct plane_size plane_size,
		enum dc_rotation_angle rotation,
		struct dc_plane_dcc_param *dcc,
		bool horizontal_mirror,
		int compat_level)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HUBP_PROGRAM_SURFACE_CONFIG;
		seq_state->steps[*seq_state->num_steps].params.program_surface_config_params.hubp = hubp;
		seq_state->steps[*seq_state->num_steps].params.program_surface_config_params.format = format;
		seq_state->steps[*seq_state->num_steps].params.program_surface_config_params.tiling_info = tiling_info;
		seq_state->steps[*seq_state->num_steps].params.program_surface_config_params.plane_size = plane_size;
		seq_state->steps[*seq_state->num_steps].params.program_surface_config_params.rotation = rotation;
		seq_state->steps[*seq_state->num_steps].params.program_surface_config_params.dcc = dcc;
		seq_state->steps[*seq_state->num_steps].params.program_surface_config_params.horizontal_mirror = horizontal_mirror;
		seq_state->steps[*seq_state->num_steps].params.program_surface_config_params.compat_level = compat_level;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_dpp_setup_dpp(struct block_sequence_state *seq_state,
		struct dpp *dpp,
		struct dc_plane_state *plane_state)
{
	if (!plane_state)
		return;

	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		struct setup_dpp_params *p =
			&seq_state->steps[*seq_state->num_steps].params.setup_dpp_params;

		seq_state->steps[*seq_state->num_steps].func = DPP_SETUP_DPP;
		p->dpp = dpp;
		p->format = plane_state->format;
		p->input_csc_color_matrix = plane_state->input_csc_color_matrix;
		p->color_space = plane_state->color_space;
		p->upsp_mode = resource_is_upsp_required((bool)plane_state->ctx->dc->caps.color.dpp.upsp_pre_scaler, plane_state->format, plane_state->scaling_linearity);
		(*seq_state->num_steps)++;
	}
}

void hwss_add_dpp_set_cursor_matrix(struct block_sequence_state *seq_state,
		struct dpp *dpp,
		enum dc_color_space color_space,
		struct dc_csc_transform *cursor_csc_color_matrix)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = DPP_SET_CURSOR_MATRIX;
		seq_state->steps[*seq_state->num_steps].params.dpp_set_cursor_matrix_params.dpp = dpp;
		seq_state->steps[*seq_state->num_steps].params.dpp_set_cursor_matrix_params.color_space = color_space;
		seq_state->steps[*seq_state->num_steps].params.dpp_set_cursor_matrix_params.cursor_csc_color_matrix = cursor_csc_color_matrix;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_dpp_set_scaler(struct block_sequence_state *seq_state,
		struct dpp *dpp,
		const struct scaler_data *scl_data)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = DPP_SET_SCALER;
		seq_state->steps[*seq_state->num_steps].params.dpp_set_scaler_params.dpp = dpp;
		seq_state->steps[*seq_state->num_steps].params.dpp_set_scaler_params.scl_data = scl_data;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_dpp_program_upsp(struct block_sequence_state *seq_state,
		struct dpp *dpp,
		const struct dscl_prog_data *dscl_prog_data)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = DPP_PROGRAM_UPSP;
		seq_state->steps[*seq_state->num_steps].params.program_upsp_params.dpp = dpp;
		seq_state->steps[*seq_state->num_steps].params.program_upsp_params.dscl_prog_data = dscl_prog_data;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hubp_mem_program_viewport(struct block_sequence_state *seq_state,
		struct hubp *hubp,
		const struct rect *viewport,
		const struct rect *viewport_c)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HUBP_MEM_PROGRAM_VIEWPORT;
		seq_state->steps[*seq_state->num_steps].params.hubp_mem_program_viewport_params.hubp = hubp;
		seq_state->steps[*seq_state->num_steps].params.hubp_mem_program_viewport_params.viewport = viewport;
		seq_state->steps[*seq_state->num_steps].params.hubp_mem_program_viewport_params.viewport_c = viewport_c;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_set_cursor_attribute(struct block_sequence_state *seq_state,
		struct dc *dc,
		struct pipe_ctx *pipe_ctx)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = SET_CURSOR_ATTRIBUTE;
		seq_state->steps[*seq_state->num_steps].params.set_cursor_attribute_params.dc = dc;
		seq_state->steps[*seq_state->num_steps].params.set_cursor_attribute_params.pipe_ctx = pipe_ctx;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hubp_set_cursor_attributes(struct block_sequence_state *seq_state,
		struct hubp *hubp,
		const struct dc_cursor_attributes *attributes)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HUBP_SET_CURSOR_ATTRIBUTES;
		seq_state->steps[*seq_state->num_steps].params.hubp_set_cursor_attributes_params.hubp = hubp;
		seq_state->steps[*seq_state->num_steps].params.hubp_set_cursor_attributes_params.attributes = attributes;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_dpp_set_cursor_attributes(struct block_sequence_state *seq_state,
		struct dpp *dpp,
		struct dc_cursor_attributes *attributes)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = DPP_SET_CURSOR_ATTRIBUTES;
		seq_state->steps[*seq_state->num_steps].params.dpp_set_cursor_attributes_params.dpp = dpp;
		seq_state->steps[*seq_state->num_steps].params.dpp_set_cursor_attributes_params.attributes = attributes;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_set_cursor_position(struct block_sequence_state *seq_state,
		struct dc *dc,
		struct pipe_ctx *pipe_ctx)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE &&
			dc->hwseq && dc->hwseq->funcs.build_cursor_pos_update_params &&
			dc->hwss.set_cursor_position) {
		struct dc_cursor_position pos;
		struct dc_cursor_mi_param param;

		dc->hwseq->funcs.build_cursor_pos_update_params(pipe_ctx, &pos, &param);

		seq_state->steps[*seq_state->num_steps].func = SET_CURSOR_POSITION;
		seq_state->steps[*seq_state->num_steps].params.set_cursor_position_params.dc = dc;
		seq_state->steps[*seq_state->num_steps].params.set_cursor_position_params.hubp = pipe_ctx->plane_res.hubp;
		seq_state->steps[*seq_state->num_steps].params.set_cursor_position_params.dpp = pipe_ctx->plane_res.dpp;
		seq_state->steps[*seq_state->num_steps].params.set_cursor_position_params.pos = pos;
		seq_state->steps[*seq_state->num_steps].params.set_cursor_position_params.param = param;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_set_cursor_sdr_white_level(struct block_sequence_state *seq_state,
		struct pipe_ctx *pipe_ctx)
{
	struct dpp *dpp = pipe_ctx->plane_res.dpp;
	struct dpp_cursor_attributes attr;

	if (dpp && dpp->funcs->set_optional_cursor_attributes)
		if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
			attr = calc_sdr_cursor_attributes(pipe_ctx);
			seq_state->steps[*seq_state->num_steps].func = SET_CURSOR_SDR_WHITE_LEVEL;
			seq_state->steps[*seq_state->num_steps].params.set_cursor_sdr_white_level_params.dpp = dpp;
			seq_state->steps[*seq_state->num_steps].params.set_cursor_sdr_white_level_params.attr = attr;
			(*seq_state->num_steps)++;
		}
}

void hwss_add_program_output_csc(struct block_sequence_state *seq_state,
		struct dc *dc,
		struct pipe_ctx *pipe_ctx,
		enum dc_color_space colorspace,
		uint16_t *matrix,
		int opp_id)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = PROGRAM_OUTPUT_CSC;
		seq_state->steps[*seq_state->num_steps].params.program_output_csc_params.dc = dc;
		seq_state->steps[*seq_state->num_steps].params.program_output_csc_params.pipe_ctx = pipe_ctx;
		seq_state->steps[*seq_state->num_steps].params.program_output_csc_params.colorspace = colorspace;
		seq_state->steps[*seq_state->num_steps].params.program_output_csc_params.matrix = matrix;
		seq_state->steps[*seq_state->num_steps].params.program_output_csc_params.opp_id = opp_id;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_phantom_hubp_post_enable(struct block_sequence_state *seq_state,
		struct hubp *hubp)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = PHANTOM_HUBP_POST_ENABLE;
		seq_state->steps[*seq_state->num_steps].params.phantom_hubp_post_enable_params.hubp = hubp;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_update_force_pstate(struct block_sequence_state *seq_state,
		struct dc *dc,
		struct dc_state *context)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = UPDATE_FORCE_PSTATE;
		seq_state->steps[*seq_state->num_steps].params.update_force_pstate_params.dc = dc;
		seq_state->steps[*seq_state->num_steps].params.update_force_pstate_params.context = context;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hubbub_apply_dedcn21_147_wa(struct block_sequence_state *seq_state,
		struct hubbub *hubbub)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HUBBUB_APPLY_DEDCN21_147_WA;
		seq_state->steps[*seq_state->num_steps].params.hubbub_apply_dedcn21_147_wa_params.hubbub = hubbub;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_cursor_lock(struct block_sequence_state *seq_state,
		struct dc *dc,
		struct pipe_ctx *pipe_ctx,
		bool lock)
{
	struct cursor_lock_sequence_params params = { 0 };

	/* cursor lock is per MPCC tree, so only need to lock one pipe per stream */
	if (!pipe_ctx || pipe_ctx->top_pipe)
		return;

	if (!dc->hwss.build_cursor_lock_sequence) {
		/* DCE binds cursor_lock to hwss_pipe_control_lock. */
		if (dc->hwss.cursor_lock)
			hwss_add_optc_pipe_control_lock(seq_state, dc, pipe_ctx, lock);
		return;
	}

	if (!dc->hwss.build_cursor_lock_sequence(dc, pipe_ctx, lock, &params))
		return;

	if (params.delay_until_vupdate)
		hwss_add_tg_delay_cursor_until_vupdate(seq_state, &params.delay);

	if (params.use_dmub_inbox1)
		hwss_add_dmub_hw_lock_mgr_cmd(seq_state, &params.dmub_lock);
	else
		hwss_add_mpc_cursor_lock(seq_state, &params.mpc_lock);
}

void hwss_add_tg_delay_cursor_until_vupdate(struct block_sequence_state *seq_state,
		const struct tg_delay_cursor_until_vupdate_params *params)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = TG_DELAY_CURSOR_UNTIL_VUPDATE;
		seq_state->steps[*seq_state->num_steps].params.tg_delay_cursor_until_vupdate_params = *params;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_mpc_cursor_lock(struct block_sequence_state *seq_state,
		const struct mpc_cursor_lock_params *params)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = MPC_CURSOR_LOCK;
		seq_state->steps[*seq_state->num_steps].params.mpc_cursor_lock_params = *params;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_dmub_hw_lock_mgr_cmd(struct block_sequence_state *seq_state,
		const struct dmub_hw_lock_mgr_cmd_params *params)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = DMUB_HW_LOCK_MGR_CMD;
		seq_state->steps[*seq_state->num_steps].params.dmub_hw_lock_mgr_cmd_params = *params;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_send_update_cursor_info_to_dmu(struct block_sequence_state *seq_state,
		struct pipe_ctx *pipe_ctx)
{
	unsigned int panel_inst = 0;

	if (!dc_dmub_should_update_cursor_data(pipe_ctx))
		return;

	dc_get_edp_link_panel_inst(pipe_ctx->stream->ctx->dc,
			pipe_ctx->stream->link, &panel_inst);

	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		struct send_cursor_info_to_dmu_params *p =
			&seq_state->steps[*seq_state->num_steps].params.send_cursor_info_to_dmu_params;

		seq_state->steps[*seq_state->num_steps].func = DC_SEND_CURSOR_INFO_TO_DMU;
		p->ctx = pipe_ctx->stream->ctx;
		p->pipe_idx = pipe_ctx->pipe_idx;
		p->hubp = pipe_ctx->plane_res.hubp;
		p->dpp = pipe_ctx->plane_res.dpp;
		p->otg_inst = (uint8_t)pipe_ctx->stream_res.tg->inst;
		p->panel_inst = (uint8_t)panel_inst;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_update_cursor_offload_pipe(struct block_sequence_state *seq_state,
		struct dc *dc,
		struct pipe_ctx *pipe_ctx)
{
	const struct pipe_ctx *top_pipe;

	if (!dc->hwss.update_cursor_offload_pipe)
		return;

	top_pipe = resource_get_otg_master(pipe_ctx);
	if (!top_pipe)
		return;

	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HWSS_UPDATE_CURSOR_OFFLOAD_PIPE;
		seq_state->steps[*seq_state->num_steps].params.update_cursor_offload_pipe_params.dmub =
			dc->ctx->dmub_srv->dmub;
		seq_state->steps[*seq_state->num_steps].params.update_cursor_offload_pipe_params.stream_idx =
			top_pipe->pipe_idx;
		seq_state->steps[*seq_state->num_steps].params.update_cursor_offload_pipe_params.pipe_idx =
			pipe_ctx->pipe_idx;
		seq_state->steps[*seq_state->num_steps].params.update_cursor_offload_pipe_params.dpp =
			pipe_ctx->plane_res.dpp;
		seq_state->steps[*seq_state->num_steps].params.update_cursor_offload_pipe_params.hubp =
			pipe_ctx->plane_res.hubp;
		(*seq_state->num_steps)++;
	}
}

uint8_t hwss_build_cursor_offload_pipe_list(struct pipe_ctx *pipe_ctx,
		struct dpp **dpp,
		struct hubp **hubp)
{
	struct pipe_ctx *otg_master = resource_get_otg_master(pipe_ctx);
	struct pipe_ctx *odm_pipe;
	struct pipe_ctx *mpc_pipe;
	uint8_t count = 0;

	if (!otg_master)
		return 0;

	for (odm_pipe = otg_master; odm_pipe != NULL; odm_pipe = odm_pipe->next_odm_pipe) {
		for (mpc_pipe = odm_pipe; mpc_pipe != NULL; mpc_pipe = mpc_pipe->bottom_pipe) {
			if (count >= MAX_PIPES)
				return count;
			dpp[count] = mpc_pipe->plane_res.dpp;
			hubp[count] = mpc_pipe->plane_res.hubp;
			count++;
		}
	}

	return count;
}

void hwss_add_commit_cursor_offload_update(struct block_sequence_state *seq_state,
		struct dc *dc,
		struct pipe_ctx *pipe_ctx)
{
	const struct pipe_ctx *top_pipe = resource_get_otg_master(pipe_ctx);
	struct commit_cursor_offload_update_params *p;

	if (!top_pipe)
		return;

	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HWSS_COMMIT_CURSOR_OFFLOAD_UPDATE;
		p = &seq_state->steps[*seq_state->num_steps].params.commit_cursor_offload_update_params;
		p->dmub = dc->ctx->dmub_srv->dmub;
		p->stream_idx = top_pipe->pipe_idx;
		p->pipe_count = hwss_build_cursor_offload_pipe_list(pipe_ctx, p->dpp, p->hubp);
		(*seq_state->num_steps)++;
	}
}

void hwss_add_begin_cursor_offload_update(struct block_sequence_state *seq_state,
		struct dc *dc,
		struct pipe_ctx *pipe_ctx)
{
	const struct pipe_ctx *top_pipe = resource_get_otg_master(pipe_ctx);
	struct begin_cursor_offload_update_params *p;

	if (!top_pipe)
		return;

	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HWSS_BEGIN_CURSOR_OFFLOAD_UPDATE;
		p = &seq_state->steps[*seq_state->num_steps].params.begin_cursor_offload_update_params;
		p->dmub = dc->ctx->dmub_srv->dmub;
		p->stream_idx = top_pipe->pipe_idx;
		p->pipe_count = hwss_build_cursor_offload_pipe_list(pipe_ctx, p->dpp, p->hubp);
		(*seq_state->num_steps)++;
	}
}

void hwss_add_abort_cursor_offload_update(struct block_sequence_state *seq_state,
		struct dc *dc,
		struct pipe_ctx *pipe_ctx)
{
	const struct pipe_ctx *top_pipe = resource_get_otg_master(pipe_ctx);
	struct abort_cursor_offload_update_params *p;

	if (!top_pipe)
		return;

	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = ABORT_CURSOR_OFFLOAD_UPDATE;
		p = &seq_state->steps[*seq_state->num_steps].params.abort_cursor_offload_update_params;
		p->dmub = dc->ctx->dmub_srv->dmub;
		p->stream_idx = top_pipe->pipe_idx;
		p->pipe_count = hwss_build_cursor_offload_pipe_list(pipe_ctx, p->dpp, p->hubp);
		(*seq_state->num_steps)++;
	}
}

void hwss_add_program_cursor_update_now(struct block_sequence_state *seq_state,
		struct dc_dmub_srv *dmub_srv,
		uint32_t otg_inst)
{
	struct program_cursor_update_now_params *p;

	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = PROGRAM_CURSOR_UPDATE_NOW;
		p = &seq_state->steps[*seq_state->num_steps].params.program_cursor_update_now_params;
		p->dmub_srv = dmub_srv;
		p->otg_inst = otg_inst;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_stream_enc_update_hdmi_info_packets(struct block_sequence_state *seq_state,
		struct pipe_ctx *pipe_ctx)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = STREAM_ENC_UPDATE_HDMI_INFO_PACKETS;
		seq_state->steps[*seq_state->num_steps].params.stream_enc_update_hdmi_info_packets_params.pipe_ctx = pipe_ctx;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hpo_frl_stream_enc_update_hdmi_info_packets(struct block_sequence_state *seq_state,
		struct pipe_ctx *pipe_ctx)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HPO_FRL_STREAM_ENC_UPDATE_HDMI_INFO_PACKETS;
		seq_state->steps[*seq_state->num_steps].params.hpo_frl_stream_enc_update_hdmi_info_packets_params.pipe_ctx = pipe_ctx;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hpo_dp_stream_enc_update_dp_info_packets_sdp_line_num(struct block_sequence_state *seq_state,
		struct pipe_ctx *pipe_ctx)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HPO_DP_STREAM_ENC_UPDATE_DP_INFO_PACKETS_SDP_LINE_NUM;
		seq_state->steps[*seq_state->num_steps].params.hpo_dp_stream_enc_update_dp_info_packets_sdp_line_num_params.pipe_ctx = pipe_ctx;
		(*seq_state->num_steps)++;
	}
}

/*
 * Clock manager helper functions
 */
void hwss_add_hpo_dp_stream_enc_update_dp_info_packets(struct block_sequence_state *seq_state,
		struct pipe_ctx *pipe_ctx)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HPO_DP_STREAM_ENC_UPDATE_DP_INFO_PACKETS;
		seq_state->steps[*seq_state->num_steps].params.hpo_dp_stream_enc_update_dp_info_packets_params.pipe_ctx = pipe_ctx;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_clk_mgr_set_max_memclk(struct block_sequence_state *seq_state,
		struct clk_mgr *clk_mgr,
		unsigned int memclk_mhz)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = CLK_MGR_SET_MAX_MEMCLK;
		seq_state->steps[*seq_state->num_steps].params.clk_mgr_set_max_memclk_params.clk_mgr = clk_mgr;
		seq_state->steps[*seq_state->num_steps].params.clk_mgr_set_max_memclk_params.memclk_mhz = memclk_mhz;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_clk_mgr_update_clocks(struct block_sequence_state *seq_state,
		struct clk_mgr *clk_mgr)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = CLK_MGR_UPDATE_CLOCKS;
		seq_state->steps[*seq_state->num_steps].params.clk_mgr_update_clocks_params.clk_mgr = clk_mgr;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_stream_enc_update_dp_info_packets_sdp_line_num(struct block_sequence_state *seq_state,
		struct pipe_ctx *pipe_ctx)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = STREAM_ENC_UPDATE_DP_INFO_PACKETS_SDP_LINE_NUM;
		seq_state->steps[*seq_state->num_steps].params.stream_enc_update_dp_info_packets_sdp_line_num_params.pipe_ctx = pipe_ctx;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_stream_enc_update_dp_info_packets(struct block_sequence_state *seq_state,
		struct pipe_ctx *pipe_ctx)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = STREAM_ENC_UPDATE_DP_INFO_PACKETS;
		seq_state->steps[*seq_state->num_steps].params.stream_enc_update_dp_info_packets_params.pipe_ctx = pipe_ctx;
		(*seq_state->num_steps)++;
	}
}

bool hwss_add_dsc_set_config(struct block_sequence_state *seq_state,
		struct display_stream_compressor *dsc)
{
	if (!seq_state || !seq_state->steps || !seq_state->num_steps ||
			*seq_state->num_steps >= MAX_HWSS_BLOCK_SEQUENCE_SIZE ||
			!dsc || !dsc->funcs || !dsc->funcs->dsc_set_config)
		return false;
	seq_state->steps[*seq_state->num_steps].func = DSC_SET_CONFIG;
	seq_state->steps[*seq_state->num_steps].params.dsc_set_config_params.dsc = dsc;
	(*seq_state->num_steps)++;
	return true;
}

bool hwss_add_dsc_sequence_for_pipe(struct block_sequence_state *seq_state,
		struct pipe_ctx *pipe_ctx, int opp_cnt, uint32_t dsc_padding,
		struct dsc_optc_config *dsc_optc_cfg)
{
	if (dsc_optc_cfg)
		memset(dsc_optc_cfg, 0, sizeof(*dsc_optc_cfg));
	if (!seq_state || !seq_state->steps || !seq_state->num_steps ||
			*seq_state->num_steps > MAX_HWSS_BLOCK_SEQUENCE_SIZE - 2 ||
			!pipe_ctx || !pipe_ctx->stream_res.opp || !pipe_ctx->stream_res.dsc ||
			!pipe_ctx->stream_res.dsc->funcs || !pipe_ctx->stream_res.dsc->funcs->dsc_enable)
		return false;

	if (!hwss_prepare_dsc_config_for_pipe(pipe_ctx, opp_cnt, dsc_padding, dsc_optc_cfg))
		return false;

	if (!hwss_add_dsc_set_config(seq_state, pipe_ctx->stream_res.dsc))
		return false;

	hwss_add_dsc_enable_with_opp(seq_state, pipe_ctx);
	return true;
}

bool hwss_add_dsc_sequence_for_stream(struct block_sequence_state *seq_state,
		struct pipe_ctx *pipe_ctx, uint32_t dsc_padding,
		struct dsc_optc_config *dsc_optc_cfg)
{
	struct pipe_ctx *top_pipe = pipe_ctx;
	struct pipe_ctx *odm_pipe;
	struct dc_stream_state *stream;
	struct display_stream_compressor *dsc;
	struct dccg *dccg = NULL;
	struct dsc_optc_config optc = {};
	int opp_cnt = 0;
	int num_slices_h;
	unsigned int initial_steps;
	unsigned int required_steps;
	bool should_use_dto_dscclk = false;

	if (dsc_optc_cfg)
		memset(dsc_optc_cfg, 0, sizeof(*dsc_optc_cfg));

	if (!seq_state || !seq_state->steps || !seq_state->num_steps || !top_pipe ||
			*seq_state->num_steps > MAX_HWSS_BLOCK_SEQUENCE_SIZE)
		return false;

	while (top_pipe->prev_odm_pipe)
		top_pipe = top_pipe->prev_odm_pipe;

	if (!top_pipe->stream || !top_pipe->stream->timing.flags.DSC ||
			!top_pipe->stream_res.tg || !top_pipe->stream_res.tg->funcs ||
			!top_pipe->stream_res.tg->funcs->set_dsc_config)
		return false;

	dsc = top_pipe->stream_res.dsc;
	stream = top_pipe->stream;

	/* In some timing-sensitive sequences, the stream may be reset before
	 * powered on (DPMS on). This will cause DSC disablement to be skipped.
	 * Thus, we should skip the DSC sequence if the stream is powered off.
	 * DSC should be programmed at some later point when the stream is powered on.
	 */
	if (stream->dpms_off)
		return false;

	if (stream->ctx && stream->ctx->dc && stream->ctx->dc->res_pool)
		dccg = stream->ctx->dc->res_pool->dccg;

	for (odm_pipe = top_pipe; odm_pipe; odm_pipe = odm_pipe->next_odm_pipe) {
		struct display_stream_compressor *odm_dsc = odm_pipe->stream_res.dsc;

		if (++opp_cnt > MAX_PIPES || odm_pipe->stream != stream ||
				!odm_pipe->stream_res.opp || !odm_dsc || !odm_dsc->funcs ||
				!odm_dsc->funcs->dsc_prepare_config || !odm_dsc->funcs->dsc_set_config ||
				!odm_dsc->funcs->dsc_enable)
			return false;
	}

	if (!stream->timing.dsc_cfg.num_slices_h || stream->timing.dsc_cfg.num_slices_h % opp_cnt)
		return false;
	num_slices_h = stream->timing.dsc_cfg.num_slices_h / opp_cnt;

	if (dccg && dccg->funcs && dccg->funcs->set_dto_dscclk &&
			stream->timing.pix_clk_100hz > 480000)
		should_use_dto_dscclk = true;

	initial_steps = *seq_state->num_steps;
	required_steps = opp_cnt * (should_use_dto_dscclk ? 3 : 2) + 1;
	if (required_steps > MAX_HWSS_BLOCK_SEQUENCE_SIZE - initial_steps)
		return false;

	/* Step 1: Set DTO DSCCLK for master DSC if needed */
	if (should_use_dto_dscclk)
		hwss_add_dccg_set_dto_dscclk(seq_state, dccg, dsc->inst, num_slices_h);

	/* Step 2: Configure and enable master DSC + OPP */
	if (!hwss_add_dsc_sequence_for_pipe(seq_state, top_pipe, opp_cnt, dsc_padding, &optc))
		goto fail;

	/* Step 3: Configure and enable ODM DSC blocks + OPP */
	for (odm_pipe = top_pipe->next_odm_pipe; odm_pipe; odm_pipe = odm_pipe->next_odm_pipe) {
		struct display_stream_compressor *odm_dsc = odm_pipe->stream_res.dsc;

		if (should_use_dto_dscclk)
			hwss_add_dccg_set_dto_dscclk(seq_state, dccg, odm_dsc->inst, num_slices_h);

		if (!hwss_add_dsc_sequence_for_pipe(seq_state, odm_pipe, opp_cnt, dsc_padding, NULL))
			goto fail;
	}

	/* Step 4: Configure DSC in timing generator (OPTC) */
	hwss_add_tg_set_dsc_config(seq_state, top_pipe->stream_res.tg, &optc, true);

	if (dsc_optc_cfg)
		*dsc_optc_cfg = optc;

	return true;

fail:
	*seq_state->num_steps = initial_steps;
	return false;
}

void hwss_add_stream_enc_dp_set_dsc_config(struct block_sequence_state *seq_state,
		struct stream_encoder *stream_enc,
		const struct dsc_optc_config *dsc_optc_cfg)
{
	if (!seq_state || !seq_state->steps || !seq_state->num_steps ||
			!stream_enc || !stream_enc->funcs || !stream_enc->funcs->dp_set_dsc_config)
		return;

	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		struct stream_enc_dp_set_dsc_config_params *p =
			&seq_state->steps[*seq_state->num_steps].params.stream_enc_dp_set_dsc_config_params;

		seq_state->steps[*seq_state->num_steps].func = STREAM_ENC_DP_SET_DSC_CONFIG;
		p->stream_enc = stream_enc;
		p->dsc_mode = OPTC_DSC_DISABLED;
		p->bytes_per_pixel = 0;
		p->slice_width = 0;

		if (dsc_optc_cfg) {
			p->dsc_mode = dsc_optc_cfg->is_pixel_format_444 ?
				OPTC_DSC_ENABLED_444 : OPTC_DSC_ENABLED_NATIVE_SUBSAMPLED;
			p->bytes_per_pixel = dsc_optc_cfg->bytes_per_pixel;
			p->slice_width = dsc_optc_cfg->slice_width;
		}
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hpo_dp_stream_enc_dp_set_dsc_pps_info_packet(struct block_sequence_state *seq_state,
		struct hpo_dp_stream_encoder *hpo_dp_stream_enc,
		bool immediate_update,
		uint8_t *dsc_packed_pps,
		bool pps_sdp_stream)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HPO_DP_STREAM_ENC_DP_SET_DSC_PPS_INFO_PACKET;
		seq_state->steps[*seq_state->num_steps].params.hpo_dp_stream_enc_dp_set_dsc_pps_info_packet_params.hpo_dp_stream_enc = hpo_dp_stream_enc;
		seq_state->steps[*seq_state->num_steps].params.hpo_dp_stream_enc_dp_set_dsc_pps_info_packet_params.immediate_update = immediate_update;
		seq_state->steps[*seq_state->num_steps].params.hpo_dp_stream_enc_dp_set_dsc_pps_info_packet_params.dsc_packed_pps = dsc_packed_pps;
		seq_state->steps[*seq_state->num_steps].params.hpo_dp_stream_enc_dp_set_dsc_pps_info_packet_params.pps_sdp_stream = pps_sdp_stream;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_stream_enc_dp_set_dsc_pps_info_packet(struct block_sequence_state *seq_state,
		struct stream_encoder *stream_enc,
		bool immediate_update,
		uint8_t *dsc_packed_pps,
		bool pps_sdp_stream)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = STREAM_ENC_DP_SET_DSC_PPS_INFO_PACKET;
		seq_state->steps[*seq_state->num_steps].params.stream_enc_dp_set_dsc_pps_info_packet_params.stream_enc = stream_enc;
		seq_state->steps[*seq_state->num_steps].params.stream_enc_dp_set_dsc_pps_info_packet_params.immediate_update = immediate_update;
		seq_state->steps[*seq_state->num_steps].params.stream_enc_dp_set_dsc_pps_info_packet_params.dsc_packed_pps = dsc_packed_pps;
		seq_state->steps[*seq_state->num_steps].params.stream_enc_dp_set_dsc_pps_info_packet_params.pps_sdp_stream = pps_sdp_stream;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_hpo_frl_stream_enc_set_dsc_config(struct block_sequence_state *seq_state,
		struct hpo_frl_stream_encoder *hpo_frl_stream_enc,
		const struct dc_crtc_timing *timing,
		uint8_t *dsc_packed_pps)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HPO_FRL_STREAM_ENC_SET_DSC_CONFIG;
		seq_state->steps[*seq_state->num_steps].params.hpo_frl_stream_enc_set_dsc_config_params.hpo_frl_stream_enc = hpo_frl_stream_enc;
		seq_state->steps[*seq_state->num_steps].params.hpo_frl_stream_enc_set_dsc_config_params.timing = timing;
		seq_state->steps[*seq_state->num_steps].params.hpo_frl_stream_enc_set_dsc_config_params.dsc_packed_pps = dsc_packed_pps;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_setup_periodic_interrupt(struct block_sequence_state *seq_state,
		struct dc *dc,
		struct pipe_ctx *pipe_ctx)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		uint32_t start_line = 0;
		uint32_t end_line = 0;

		calc_vline_position(dc, pipe_ctx, &start_line, &end_line);
		seq_state->steps[*seq_state->num_steps].func = HWSS_SETUP_PERIODIC_INTERRUPT;
		seq_state->steps[*seq_state->num_steps].params.setup_periodic_interrupt_params.tg =
				pipe_ctx->stream_res.tg;
		seq_state->steps[*seq_state->num_steps].params.setup_periodic_interrupt_params.start_line =
				start_line;
		seq_state->steps[*seq_state->num_steps].params.setup_periodic_interrupt_params.end_line =
				end_line;
		(*seq_state->num_steps)++;
	}
}
/*
 * Hubbub helper functions
 */
struct hubbub_program_watermarks_params hwss_prepare_hubbub_program_watermarks(
		const struct dc *dc,
		struct hubbub *hubbub,
		union dcn_watermark_set *watermarks,
		unsigned int refclk_mhz,
		bool safe_to_lower)
{
	struct hubbub_program_watermarks_params prepared = {};

	prepared.hubbub = hubbub;
	prepared.watermarks = watermarks;
	prepared.refclk_mhz = refclk_mhz;
	prepared.policy.urgent_watermark_override = dc->debug.urgent_watermark_override;
	prepared.policy.disable_stutter = dc->debug.disable_stutter;
	prepared.policy.disable_stutter_for_program = dc->debug.disable_stutter_for_wm_program;
	prepared.policy.force_usr_allow = dc->debug.force_usr_allow;
	prepared.safe_to_lower = safe_to_lower;

	return prepared;
}

void hwss_add_hubbub_program_watermarks(struct block_sequence_state *seq_state,
		const struct dc *dc,
		struct hubbub *hubbub,
		union dcn_watermark_set *watermarks,
		unsigned int refclk_mhz,
		bool safe_to_lower)
{
	if (!seq_state || !seq_state->steps || !seq_state->num_steps || !dc || !watermarks ||
			!hubbub || !hubbub->funcs || !hubbub->funcs->program_watermarks) {
		ASSERT(false);
		return;
	}

	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HUBBUB_PROGRAM_WATERMARKS;
		seq_state->steps[*seq_state->num_steps].params.hubbub_program_watermarks_params =
			hwss_prepare_hubbub_program_watermarks(dc, hubbub, watermarks,
					refclk_mhz, safe_to_lower);
		(*seq_state->num_steps)++;
	}
}

void hwss_add_dp_trace_source_sequence(struct block_sequence_state *seq_state,
		struct dc_link *link,
		enum dpcd_source_sequence source)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = DP_TRACE_SOURCE_SEQUENCE;
		seq_state->steps[*seq_state->num_steps].params.dp_trace_source_sequence_params.link = link;
		seq_state->steps[*seq_state->num_steps].params.dp_trace_source_sequence_params.source = source;
		(*seq_state->num_steps)++;
	}
}

struct hubbub_program_arbiter_params hwss_prepare_hubbub_program_arbiter(
		struct hubbub *hubbub,
		const struct dml2_display_arb_regs *arb_regs,
		bool safe_to_lower)
{
	struct hubbub_program_arbiter_params prepared = {};

	prepared.hubbub = hubbub;
	prepared.pstate_stall_threshold = arb_regs->pstate_stall_threshold;
	prepared.allow_sdpif_rate_limit_when_cstate_req =
			arb_regs->allow_sdpif_rate_limit_when_cstate_req != 0;
	prepared.safe_to_lower = safe_to_lower;

	return prepared;
}

void hwss_add_hubbub_program_arbiter(struct block_sequence_state *seq_state,
		struct hubbub *hubbub,
		const struct dml2_display_arb_regs *arb_regs,
		bool safe_to_lower)
{
	if (!seq_state || !seq_state->steps || !seq_state->num_steps || !arb_regs ||
			!hubbub || !hubbub->funcs || !hubbub->funcs->program_arbiter) {
		ASSERT(false);
		return;
	}

	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HUBBUB_PROGRAM_ARBITER;
		seq_state->steps[*seq_state->num_steps].params.hubbub_program_arbiter_params =
			hwss_prepare_hubbub_program_arbiter(hubbub, arb_regs, safe_to_lower);
		(*seq_state->num_steps)++;
	}
}

void hwss_add_set_dmdata_attributes(struct block_sequence_state *seq_state,
		struct pipe_ctx *pipe_ctx)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		struct dc_dmdata_attributes *attr =
			&seq_state->steps[*seq_state->num_steps].params.set_dmdata_attributes_params.attr;

		memset(attr, 0, sizeof(*attr));
		attr->dmdata_mode = DMDATA_HW_MODE;
		attr->dmdata_size = dc_is_hdmi_signal(pipe_ctx->stream->signal) ? 32 : 36;
		attr->address.quad_part = pipe_ctx->stream->dmdata_address.quad_part;
		attr->dmdata_repeat = 1; /* always repeat */
		attr->dmdata_updated = 1;

		seq_state->steps[*seq_state->num_steps].func = HUBP_SET_DMDATA_ATTRIBUTES;
		seq_state->steps[*seq_state->num_steps].params.set_dmdata_attributes_params.hubp =
			pipe_ctx->plane_res.hubp;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_link_increase_mst_payload(struct block_sequence_state *seq_state,
		struct pipe_ctx *pipe_ctx,
		uint32_t mst_stream_bw)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = LINK_INCREASE_MST_PAYLOAD;
		seq_state->steps[*seq_state->num_steps].params.link_increase_mst_payload_params.pipe_ctx = pipe_ctx;
		seq_state->steps[*seq_state->num_steps].params.link_increase_mst_payload_params.mst_stream_bw = mst_stream_bw;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_link_reduce_mst_payload(struct block_sequence_state *seq_state,
		struct pipe_ctx *pipe_ctx,
		uint32_t mst_stream_bw)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = LINK_REDUCE_MST_PAYLOAD;
		seq_state->steps[*seq_state->num_steps].params.link_reduce_mst_payload_params.pipe_ctx = pipe_ctx;
		seq_state->steps[*seq_state->num_steps].params.link_reduce_mst_payload_params.mst_stream_bw = mst_stream_bw;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_dp_set_test_pattern(struct block_sequence_state *seq_state,
		struct dc_link *link,
		enum dp_test_pattern test_pattern,
		enum dp_test_pattern_color_space test_pattern_color_space,
		const struct link_training_settings *p_link_settings,
		const unsigned char *p_custom_pattern,
		unsigned int cust_pattern_size)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = DP_SET_TEST_PATTERN;
		seq_state->steps[*seq_state->num_steps].params.dp_set_test_pattern_params.link = link;
		seq_state->steps[*seq_state->num_steps].params.dp_set_test_pattern_params.test_pattern = test_pattern;
		seq_state->steps[*seq_state->num_steps].params.dp_set_test_pattern_params.test_pattern_color_space = test_pattern_color_space;
		seq_state->steps[*seq_state->num_steps].params.dp_set_test_pattern_params.p_link_settings = p_link_settings;
		seq_state->steps[*seq_state->num_steps].params.dp_set_test_pattern_params.p_custom_pattern = p_custom_pattern;
		seq_state->steps[*seq_state->num_steps].params.dp_set_test_pattern_params.cust_pattern_size = cust_pattern_size;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_link_set_dpms_off(struct block_sequence_state *seq_state,
		struct pipe_ctx *pipe_ctx)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = LINK_SET_DPMS_OFF;
		seq_state->steps[*seq_state->num_steps].params.link_set_dpms_off_params.pipe_ctx = pipe_ctx;
		(*seq_state->num_steps)++;
	}
}

bool hwss_add_audio_az_disable(struct block_sequence_state *seq_state,
		struct audio *audio)
{
	if (!seq_state || !seq_state->steps || !seq_state->num_steps ||
	    !audio || !audio->funcs || !audio->funcs->az_disable)
		return false;

	if (*seq_state->num_steps >= MAX_HWSS_BLOCK_SEQUENCE_SIZE)
		return false;

	seq_state->steps[*seq_state->num_steps].func = AUDIO_AZ_DISABLE;
	seq_state->steps[*seq_state->num_steps].params.audio_az_disable_params.audio = audio;
	(*seq_state->num_steps)++;

	return true;
}

void hwss_add_hubbub_program_compbuf_segments(struct block_sequence_state *seq_state,
		struct hubbub *hubbub,
		unsigned int compbuf_size,
		bool safe_to_lower)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = HUBBUB_PROGRAM_COMPBUF_SEGMENTS;
		seq_state->steps[*seq_state->num_steps].params.hubbub_program_compbuf_segments_params.hubbub = hubbub;
		seq_state->steps[*seq_state->num_steps].params.hubbub_program_compbuf_segments_params.compbuf_size = compbuf_size;
		seq_state->steps[*seq_state->num_steps].params.hubbub_program_compbuf_segments_params.safe_to_lower = safe_to_lower;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_prepare_bandwidth(struct block_sequence_state *seq_state,
		struct dc *dc,
		struct dc_state *context)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = PREPARE_BANDWIDTH;
		seq_state->steps[*seq_state->num_steps].params.prepare_bandwidth_params.dc = dc;
		seq_state->steps[*seq_state->num_steps].params.prepare_bandwidth_params.context = context;
		(*seq_state->num_steps)++;
	}
}

void hwss_add_link_set_dpms_on(struct block_sequence_state *seq_state,
		struct dc_state *state,
		struct pipe_ctx *pipe_ctx)
{
	if (*seq_state->num_steps < MAX_HWSS_BLOCK_SEQUENCE_SIZE) {
		seq_state->steps[*seq_state->num_steps].func = LINK_SET_DPMS_ON;
		seq_state->steps[*seq_state->num_steps].params.link_set_dpms_on_params.state = state;
		seq_state->steps[*seq_state->num_steps].params.link_set_dpms_on_params.pipe_ctx = pipe_ctx;
		(*seq_state->num_steps)++;
	}
}


void get_refresh_rate_confirm_color(struct pipe_ctx *pipe_ctx, struct tg_color *color)
{
	uint32_t color_value = MAX_TG_COLOR_VALUE;
	unsigned int refresh_rate = 0;
	uint32_t scaling_factor = 0;
	if (pipe_ctx && pipe_ctx->stream && color) {
		refresh_rate = (pipe_ctx->stream->timing.pix_clk_100hz * 100) / (pipe_ctx->stream->adjust.v_total_max * pipe_ctx->stream->timing.h_total);

		uint32_t min_refresh_rate = pipe_ctx->stream->timing.min_refresh_in_uhz / 1000000;
		uint32_t max_refresh_rate = pipe_ctx->stream->timing.max_refresh_in_uhz / 1000000;

		if (max_refresh_rate - min_refresh_rate)
			scaling_factor = MAX_TG_COLOR_VALUE * (refresh_rate - min_refresh_rate) / (max_refresh_rate - min_refresh_rate);

		pipe_ctx->visual_confirm_color.color_r_cr = (uint16_t)color_value;
		pipe_ctx->visual_confirm_color.color_g_y = (uint16_t)scaling_factor;
		pipe_ctx->visual_confirm_color.color_b_cb = (uint16_t)color_value;
	}
}

void hwss_hubp_wait_for_dcc_meta_prop(struct dc *dc, struct pipe_ctx *top_pipe_to_program)
{
	if (dc->hwss.wait_for_dcc_meta_propagation) {
		uint32_t delay = get_dcc_meta_propagation_delay(dc, top_pipe_to_program);
		dc->hwss.wait_for_dcc_meta_propagation(delay);
	}
}
