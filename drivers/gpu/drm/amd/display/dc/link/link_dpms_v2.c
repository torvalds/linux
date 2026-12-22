/*
 * Copyright 2026 Advanced Micro Devices, Inc.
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

#include "dc/link/link_dpms_v2.h"

#include "dc/inc/core_types.h"
#include "dc/inc/hw/vpg.h"
#include "dc/inc/link_tx.h"
#include "dc/link/link_dpms_v1.h"
#include "dc/link/protocols/link_ddc.h"
#include "dc/link/protocols/link_dp_capability.h"
#include "dc/link/protocols/link_edp_panel_control.h"

// Define required by logging framewok
#define DC_LOGGER dc_logger

// TODO: This should be moved to dc_update_state_prepare
static void link_dpms_ctx_init(struct link_dpms_ctx *dpms_ctx,
			       struct pipe_ctx *pipe_ctx)
{
	dpms_ctx->link_config = pipe_ctx->link_config;

	// TODO: Implement
	dpms_ctx->stream_descriptor = (struct link_dpms_stream_descriptor){
		.dummy = 0,
	};
}

static bool
link_legacy_set_dpms_off_step_check_skipped(struct pipe_ctx *pipe_ctx)
{
	struct dc_stream_state *stream = pipe_ctx->stream;
	struct dc_link *link = stream->link;
	struct dal_logger *DC_LOGGER = stream->ctx->logger;

	ASSERT(link_dpms_impl_is_master_pipe_for_link(link, pipe_ctx));

	if (dc_is_virtual_signal(stream->signal))
		/* No real hardware to program for virtual signals. */
		return true;

	if (stream->sink && stream->sink->sink_signal != SIGNAL_TYPE_VIRTUAL &&
	    stream->sink->sink_signal != SIGNAL_TYPE_NONE)
		DC_LOG_DC(
			"%s pipe_ctx dispname=%s signal=%x link=%d sink_count=%d\n",
			__func__, stream->sink->edid_caps.display_name,
			stream->signal, link->link_index, link->sink_count);

	return false;
}

static void
link_legacy_set_dpms_off_step_wait_for_unlocked(struct pipe_ctx *pipe_ctx)
{
	link_wait_for_unlocked(pipe_ctx->stream->link);
}

static void link_legacy_set_dpms_off_step_set_avmute(struct pipe_ctx *pipe_ctx)
{
	struct dc_stream_state *stream = pipe_ctx->stream;

	if (stream->sink && !stream->sink->edid_caps.panel_patch.skip_avmute &&
	    dc_is_hdmi_signal(stream->signal))
		link_dpms_impl_set_avmute(pipe_ctx, true);
}

static void
link_legacy_set_dpms_off_step_disable_audio_stream(struct pipe_ctx *pipe_ctx)
{
	pipe_ctx->stream->ctx->dc->hwss.disable_audio_stream(pipe_ctx);
}

static void link_legacy_set_dpms_off_step_update_psp_stream_config(
	struct pipe_ctx *pipe_ctx)
{
	link_dpms_impl_update_psp_stream_config(pipe_ctx, true);
}

static void
link_legacy_set_dpms_off_step_blank_stream(struct pipe_ctx *pipe_ctx)
{
	pipe_ctx->stream->ctx->dc->hwss.blank_stream(pipe_ctx);
}

static void link_legacy_set_dpms_off_step_deallocate_usb4_bandwidth(
	struct pipe_ctx *pipe_ctx)
{
	if (pipe_ctx->stream->sink &&
	    pipe_ctx->link_config.dp_tunnel_settings.should_use_dp_bw_allocation)
		link_dpms_impl_deallocate_usb4_bandwidth(pipe_ctx->stream);
}

static void
link_legacy_set_dpms_off_step_update_payloads(struct pipe_ctx *pipe_ctx)
{
	struct dc_stream_state *stream = pipe_ctx->stream;

	if (stream->signal == SIGNAL_TYPE_DISPLAY_PORT_MST)
		link_dpms_impl_deallocate_mst_payload(pipe_ctx);
	else if (dc_is_dp_sst_signal(stream->signal) &&
		 dp_is_128b_132b_signal(pipe_ctx))
		link_dpms_impl_update_sst_payload(pipe_ctx, false);
}

static void
link_legacy_set_dpms_off_step_configure_hdmi(struct pipe_ctx *pipe_ctx)
{
	if (!dc_is_hdmi_signal(pipe_ctx->stream->signal))
		return;

	const uint32_t mhz_multiplier = 1000;
	const uint32_t vbios_hdmi_freq = 165 * mhz_multiplier;

	struct dc_stream_state *stream = pipe_ctx->stream;
	struct dc_link *link = stream->link;
	struct ext_hdmi_settings settings = { 0 };
	const enum engine_id eng_id = pipe_ctx->stream_res.stream_enc->id;
	const struct integrated_info *info =
		stream->ctx->dc_bios->integrated_info;

	write_scdc_data(link->ddc, vbios_hdmi_freq, false);

	switch (link->chip_caps & AMD_EXT_DISPLAY_PATH_CAPS__EXT_CHIP_MASK) {
	case AMD_EXT_DISPLAY_PATH_CAPS__HDMI20_TISN65DP159RSBT:
		if (link_dpms_impl_get_ext_hdmi_settings(info, eng_id,
							 &settings))
			link_dpms_impl_write_i2c_retimer_setting(
				link, false, false, &settings);
		else
			link_dpms_impl_write_i2c_default_retimer_setting(
				link, false, false);
		break;
	case AMD_EXT_DISPLAY_PATH_CAPS__HDMI20_PI3EQX1204:
		link_dpms_impl_write_i2c_redriver_setting(link, false);
		break;
	}
}

static void
link_legacy_set_dpms_off_step_disable_link_and_stream(struct pipe_ctx *pipe_ctx)
{
	struct dc_stream_state *stream = pipe_ctx->stream;
	struct dc_link *link = stream->link;
	const struct hw_sequencer_funcs *hwss = &link->ctx->dc->hwss;

	if (stream->signal == SIGNAL_TYPE_DISPLAY_PORT &&
	    !dp_is_128b_132b_signal(pipe_ctx)) {
		/* In DP1.x SST mode, our encoder will go to TPS1
		 * when link is on but stream is off.
		 * Disabling link before stream will avoid exposing TPS1 pattern
		 * during the disable sequence as it will confuse some receivers
		 * state machine.
		 * In DP2 or MST mode, our encoder will stay video active
		 */
		link_dpms_impl_disable_link(link, &pipe_ctx->link_res,
					    stream->signal);
		hwss->disable_stream(pipe_ctx);
	} else {
		hwss->disable_stream(pipe_ctx);
		link_dpms_impl_disable_link(link, &pipe_ctx->link_res,
					    stream->signal);
	}
}

static void
link_legacy_set_dpms_off_step_set_edp_panel_assr(struct pipe_ctx *pipe_ctx)
{
	struct dc_link *link = pipe_ctx->stream->link;
	enum dp_panel_mode panel_mode_dp = dp_get_panel_mode(link);

	edp_set_panel_assr(link, pipe_ctx, &panel_mode_dp, false);
}

static void link_legacy_set_dpms_off_step_set_dsc(struct pipe_ctx *pipe_ctx)
{
	struct dc_stream_state *stream = pipe_ctx->stream;

	if (!stream->timing.flags.DSC)
		return;

	if (dc_is_dp_signal(stream->signal))
		link_set_dsc_enable(pipe_ctx, false);
	else if (dc_is_hdmi_frl_signal(stream->signal))
		link_set_dsc_on_stream(pipe_ctx, false);
}

static void link_legacy_set_dpms_off_step_set_out_mux(struct pipe_ctx *pipe_ctx)
{
	if (!dp_is_128b_132b_signal(pipe_ctx))
		return;

	const struct timing_generator_funcs *funcs =
		pipe_ctx->stream_res.tg->funcs;

	if (funcs->set_out_mux)
		funcs->set_out_mux(pipe_ctx->stream_res.tg, OUT_MUX_DIO);
}

static void
link_legacy_set_dpms_off_step_vpg_powerdown(struct pipe_ctx *pipe_ctx)
{
	struct vpg *vpg = link_dpms_impl_get_vpg(pipe_ctx);

	if (vpg && vpg->funcs->vpg_powerdown)
		vpg->funcs->vpg_powerdown(vpg);
}

static void
link_legacy_set_dpms_off_step_panel_mode_workaround(struct pipe_ctx *pipe_ctx)
{
	struct dc_stream_state *stream = pipe_ctx->stream;
	struct dc_link *link = stream->link;

	if (link->connector_signal != SIGNAL_TYPE_EDP ||
	    !link->ctx->dc->debug.psp_disabled_wa)
		return;

	enum dp_panel_mode panel_mode = dp_get_panel_mode(link);

	link->panel_mode = panel_mode;
}

enum dc_status link_set_dpms_off_v2(struct pipe_ctx *pipe_ctx)
{
	struct dc_link *link = pipe_ctx->stream->link;
	struct link_dpms_ctx *dpms_ctx = link->dpms_ctx;

	link_dpms_ctx_init(dpms_ctx, pipe_ctx);

	if (link_legacy_set_dpms_off_step_check_skipped(pipe_ctx))
		return DC_DPMS_SKIPPED_HANDSHAKE;

	link_legacy_set_dpms_off_step_wait_for_unlocked(pipe_ctx);
	link_legacy_set_dpms_off_step_set_avmute(pipe_ctx);
	link_legacy_set_dpms_off_step_disable_audio_stream(pipe_ctx);
	link_legacy_set_dpms_off_step_update_psp_stream_config(pipe_ctx);
	link_legacy_set_dpms_off_step_blank_stream(pipe_ctx);
	link_legacy_set_dpms_off_step_deallocate_usb4_bandwidth(pipe_ctx);
	link_legacy_set_dpms_off_step_update_payloads(pipe_ctx);
	link_legacy_set_dpms_off_step_configure_hdmi(pipe_ctx);
	link_legacy_set_dpms_off_step_disable_link_and_stream(pipe_ctx);
	link_legacy_set_dpms_off_step_set_edp_panel_assr(pipe_ctx);
	link_legacy_set_dpms_off_step_set_dsc(pipe_ctx);
	link_legacy_set_dpms_off_step_set_out_mux(pipe_ctx);
	link_legacy_set_dpms_off_step_vpg_powerdown(pipe_ctx);
	link_legacy_set_dpms_off_step_panel_mode_workaround(pipe_ctx);

	return DC_DPMS_SUCCESS;
}

enum dc_status link_set_dpms_on_v2(struct dc_state *state,
				   struct pipe_ctx *pipe_ctx)
{
	struct dc_link *link = pipe_ctx->stream->link;

	link_dpms_ctx_init(link->dpms_ctx, pipe_ctx);

	// TODO: Implement
	(void)state;
	ASSERT(false);
	return DC_ERROR_UNEXPECTED;
}
