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

#ifndef __DC_HW_SEQUENCER_H__
#define __DC_HW_SEQUENCER_H__
#include "dc_types.h"
#include "inc/clock_source.h"
#include "inc/hw/timing_generator.h"
#include "inc/hw/opp.h"
#include "inc/hw/dccg.h"
#include "inc/hw/link_encoder.h"
#include "inc/core_status.h"
#include "inc/hw/hw_shared.h"
#include "inc/hw/dchubbub.h"
#include "inc/hw/abm.h"
#include "dsc/dsc.h"
#include "link_service_types.h"
#include "dmub/inc/dmub_cmd.h"
#include "dc_dmub_srv.h"
#include "pmfw_messenger/pmfw_messenger.h"

struct pipe_ctx;
struct dc_state;
struct dc_stream_status;
struct dc_writeback_info;
struct dchub_init_data;
struct dc_static_screen_params;
struct resource_pool;
struct dc_phy_addr_space_config;
struct dc_virtual_addr_space_config;
struct dpp;
struct rmcm;
struct dce_hwseq;
struct link_resource;
struct dc_dmub_cmd;
struct pg_block_update;
struct drr_params;
struct dc_underflow_debug_data;
struct dsc_optc_config;
struct dscl_prog_data;
struct vm_system_aperture_param;
struct stream_encoder;
struct hpo_dp_stream_encoder;
struct hpo_frl_stream_encoder;
struct link_training_settings;
struct dc_link;
struct dc_crtc_timing;
struct dmub_srv_hw_params;
struct audio_output;

struct tg_lock_params {
	struct dc *dc;
	struct timing_generator *tg;
	bool lock;
	bool use_dmub_inbox1;
	bool triplebuffer_flips;
};

struct tg_3dlut_wa_unlock_params {
	struct timing_generator *tg;
	struct hubp *hubp;
};

struct set_flip_control_gsl_params {
	struct hubp *hubp;
	bool flip_immediate;
};

struct program_triplebuffer_params {
	struct hubp *hubp;
	bool enableTripleBuffer;
};

struct update_plane_addr_params {
	struct hubp *hubp;
	struct dc_plane_address address;
	bool flip_immediate;
	bool dcc;
};

struct set_input_transfer_func_params {
	struct dce_hwseq *hws;
	struct dpp *dpp;
	struct hubp *hubp;
	struct hubp *primary_hubp;
	struct mpc *mpc;
	struct rmcm *rmcm;
	/* Borrowed res_pool->rmcm array, valid for the driver lifetime */
	struct rmcm **rmcm_pool;
	int rmcm_count;
	int mpcc_id;
	struct input_pixel_processor *ipp;
	enum surface_pixel_format format;
	enum dc_scaling_linearity scaling_linearity;
	bool always_use_regamma;
	bool blend_enable;
	bool shaper_enable;
	bool lut3d_enable;
	bool lut3d_dma_enable;
	bool rmcm_enable;
	/* Borrowed from the plane state, must stay valid until the step executes */
	const struct dc_transfer_func *in_transfer_func;
	const struct dc_gamma *gamma_correction;
	const struct dc_plane_cm *cm;
};

/* Arguments of the set_mcm_luts hook, built from set_input_transfer_func_params. */
struct set_mcm_luts_params {
	struct dpp *dpp;
	struct hubp *hubp;
	struct hubp *primary_hubp;
	struct mpc *mpc;
	int mpcc_id;
	bool blend_enable;
	bool shaper_enable;
	bool lut3d_enable;
	bool lut3d_dma_enable;
	bool rmcm_enable;
	const struct dc_plane_cm *cm;
};

/* Arguments of the set_rmcm_luts hook, built from set_input_transfer_func_params. */
struct set_rmcm_luts_params {
	struct dpp *dpp;
	struct hubp *hubp;
	struct rmcm *rmcm;
	struct rmcm **rmcm_pool;
	int rmcm_count;
	int mpcc_id;
	bool shaper_enable;
	bool lut3d_enable;
	bool lut3d_dma_enable;
	const struct dc_plane_cm *cm;
};

struct program_gamut_remap_params {
	struct transform *xfm;
	struct dpp *dpp;
	struct mpc *mpc;
	int mpcc_id;
	const struct dc_stream_state *stream;
	const struct dc_plane_state *plane;
	bool is_top_pipe;
};

struct hubp_enable_3dlut_fl_params {
	struct hubp *hubp;
};

struct tg_setup_vertical_interrupt0_params {
	struct timing_generator *tg;
	uint32_t start_line;
	uint32_t end_line;
};

struct update_info_frame_params {
	struct dc *dc;
	struct pipe_ctx *pipe_ctx;
};

struct program_manual_trigger_params {
	struct timing_generator *tg;
};

struct send_dmcub_cmd_params {
	struct dc_context *ctx;
	union dmub_rb_cmd *cmd;
	enum dm_dmub_wait_type wait_type;
	bool continue_on_error;
};

struct send_dmcub_cmd2_params {
	struct dc_context *ctx;
	union dmub_rb_cmd cmd;
	enum dm_dmub_wait_type wait_type;
	bool continue_on_error;
};

struct dmub_gpint_params {
	unsigned int command_code;
	unsigned int param;
	unsigned int *response;
};

struct psp_reload_dmub_fw_params {
	struct dmub_srv *dmub;
	const struct dmub_srv_hw_params *hw_params;
};

struct hwseq_reg_control_params {
	struct dce_hwseq *hws;
	bool enable;
};

struct dc_init_call_params {
	struct dc *dc;
	bool enable;
};

struct dccg_get_ref_freq_params {
	struct dccg *dccg;
	unsigned int xtalin_khz;
	unsigned int *out_xtalin_khz;
	unsigned int *out_dccg_ref_khz;
};

struct hubbub_get_dchub_ref_freq_params {
	struct hubbub *hubbub;
	unsigned int dccg_ref_khz;
	unsigned int *out_dchub_ref_khz;
};

struct link_enc_hw_init_params {
	struct link_encoder *link_enc;
};

struct link_enc_is_dig_enabled_params {
	struct link_encoder *link_enc;
	bool *out_dig_enabled;
};

struct link_enc_fec_is_active_params {
	struct link_encoder *link_enc;
	bool *out_fec_active;
};

struct clk_mgr_get_dispclk_from_dentist_params {
	struct clk_mgr *clk_mgr;
	int *out_dispclk_khz;
};

struct edp_control_params {
	struct dc_link *link;
	bool enable;
};

struct bios_get_i2c_info_params {
	struct dc_bios *dcb;
	struct graphics_object_id link_id;
	struct graphics_object_i2c_info *out_info;
	enum bp_result *out_result;
};

struct hubbub_allow_self_refresh_control_params {
	struct hubbub *hubbub;
	bool allow;
};

struct audio_hw_init_params {
	struct audio *audio;
};

struct panel_cntl_hw_init_params {
	struct panel_cntl *panel_cntl;
	uint32_t *out_backlight;
	uint32_t *out_user_level;
};

struct gpio_ddc_open_params {
	struct gpio_service *gpio_service;
	uint32_t clk_a_register_index;
	uint32_t clk_a_mask;
	struct gpio_ddc_hw_info hw_info;
};

struct abm_init_params {
	struct abm *abm;
	uint32_t backlight;
	uint32_t user_level;
};

struct dio_set_mem_power_params {
	struct dio *dio;
	bool enable;
};

struct dccg_set_root_clock_gating_params {
	struct dccg *dccg;
	bool allow;
};

struct hubbub_init_watermarks_params {
	struct hubbub *hubbub;
};

struct hubbub_init_crb_params {
	struct hubbub *hubbub;
};

struct hubbub_init_params {
	struct hubbub *hubbub;
};

struct hubbub_global_timer_enable_params {
	struct hubbub *hubbub;
	bool enable;
	uint32_t refdiv;
};

struct mpc_init_params {
	struct mpc *mpc;
};

struct fpga_set_clk_params {
	struct dc_context *ctx;
	int freq_khz;
};

struct hubbub_set_request_limit_params {
	struct hubbub *hubbub;
	unsigned int num_chans;
	unsigned int words_per_umc;
};

struct clk_mgr_initialize_min_clocks_params {
	struct clk_mgr *clk_mgr;
	struct dc_state *context;
	int dcfclk_deep_sleep_khz;
	int dcfclk_khz;
	int socclk_khz;
	int dramclk_khz;
	int dppclk_khz;
	int dispclk_khz;
	int ref_dtbclk_khz;
	bool fclk_p_state_change_support;
	bool p_state_change_support;
};

struct clk_mgr_notify_wm_ranges_params {
	struct clk_mgr *clk_mgr;
};

struct bios_is_accelerated_mode_params {
	struct dc_bios *dcb;
	bool *out_accelerated_mode;
};

struct clk_mgr_update_clocks_for_state_params {
	struct clk_mgr *clk_mgr;
	struct dc_state *context;
	bool safe_to_lower;
	/* Clears context's p_state_change_support for this call only. */
	bool disallow_p_state_change;
};

struct tg_enable_optc_clock_params {
	struct timing_generator *tg;
	bool enable;
};

struct tg_program_timing_params {
	struct timing_generator *tg;
	const struct dc_crtc_timing *timing;
	int vready_offset;
	int vstartup_start;
	int vupdate_offset;
	int vupdate_width;
	int pstate_keepout;
	enum signal_type signal;
	bool use_vbios;
};

struct tg_set_h_timing_div_manual_mode_params {
	struct timing_generator *tg;
	bool manual_mode;
};

struct tg_set_drr_params {
	struct timing_generator *tg;
	struct drr_params drr;
};

struct tg_set_static_screen_control_params {
	struct timing_generator *tg;
	uint32_t event_triggers;
	uint32_t num_frames;
};

struct tg_set_out_mux_params {
	struct timing_generator *tg;
	enum otg_out_mux_dest dest;
};

struct tg_set_early_control_params {
	struct timing_generator *tg;
	uint32_t early_cntl;
};

struct tg_disable_crtc_params {
	struct timing_generator *tg;
};

struct tg_wait_odm_doublebuffer_pending_clear_params {
	struct timing_generator *tg;
};

struct tg_enable_reset_trigger_params {
	struct timing_generator *tg;
	int source_tg_inst;
};

struct tg_wait_for_reset_trigger_params {
	struct timing_generator *tg;
	unsigned int frames;
	bool continue_on_error;
};

struct tg_disable_reset_trigger_params {
	struct timing_generator *tg;
};

struct opp_program_dpg_dimensions_params {
	struct output_pixel_processor *opp;
	uint32_t width;
	uint32_t height;
};

struct tg_program_stereo_params {
	struct timing_generator *tg;
	const struct dc_crtc_timing *timing;
	struct crtc_stereo_flags flags;
};

struct opp_program_stereo_params {
	struct output_pixel_processor *opp;
	bool enable;
	const struct dc_crtc_timing *timing;
};

struct opp_wait_for_blank_complete_params {
	struct output_pixel_processor *opp;
	unsigned int polling_interval_us;
	unsigned int timeout_us;
	bool continue_on_error;
};

struct dccg_set_pixel_rate_div_params {
	struct dccg *dccg;
	uint32_t otg_inst;
	enum pixel_rate_div k1;
	enum pixel_rate_div k2;
};

struct dccg_disable_symclk_se_params {
	struct dccg *dccg;
	uint32_t stream_enc_inst;
	uint32_t link_enc_inst;
};

struct dccg_enable_symclk_se_params {
	struct dccg *dccg;
	uint32_t stream_enc_inst;
	uint32_t link_enc_inst;
};

struct dccg_set_dtbclk_p_src_params {
	struct dccg *dccg;
	enum streamclk_source src;
	uint32_t otg_inst;
};

struct clk_src_program_pix_clk_params {
	struct clock_source *clock_source;
	struct pixel_clk_params *pix_clk_params;
	enum dp_link_encoding encoding;
	struct pll_settings *pll_settings;
};

struct clk_src_power_down_params {
	struct clock_source *clock_source;
	bool continue_on_error;
};

struct link_enc_connect_dig_be_to_fe_params {
	struct link_encoder *link_enc;
	enum engine_id engine;
	bool connect;
};

struct link_enc_enable_dp_output_params {
	struct link_encoder *link_enc;
	const struct dc_link_settings *link_settings;
	enum clock_source_id clock_source;
};

struct link_enc_disable_output_params {
	struct link_encoder *link_enc;
	enum signal_type signal;
};

struct bios_set_scratch_critical_state_params {
	struct dc_bios *dcb;
	bool state;
};

struct tg_wait_for_all_pending_updates_params {
	struct timing_generator *tg;
	bool include_pipe_update;
	unsigned int polling_interval_us;
	unsigned int timeout_us;
};

struct dc_udelay_params {
	unsigned int us;
};

struct hubbub_force_wm_propagate_to_pipes_params {
	struct hubbub *hubbub;
};

struct mpc_set_gamut_remap_bypass_params {
	struct mpc *mpc;
	int mpcc_id;
	enum mpcc_gamut_remap_id block_id;
};

struct mpc_set_movable_cm_location_params {
	struct mpc *mpc;
	enum mpcc_movable_cm_location location;
	int mpcc_id;
};

struct mpc_program_lut_mode_params {
	struct mpc *mpc;
	enum MCM_LUT_ID id;
	bool enable;
	bool lut_bank_a;
	enum dc_cm_lut_size size;
	int mpcc_id;
};

struct mpc_set_output_gamma_params {
	struct mpc *mpc;
	int mpcc_id;
	const struct pwl_params *params;
};

struct dpp_set_pre_degam_params {
	struct dpp *dpp;
	const struct dc_transfer_func *in_transfer_func;
};

struct dpp_program_gamcor_lut_params {
	struct dpp *dpp;
	const struct pwl_params *params;
};

struct hubp_program_3dlut_fl_config_params {
	struct hubp *hubp;
	const struct dc_3dlut_dma *config;
};

struct hubp_set_3dlut_fl_params {
	struct hubp *hubp;
	bool enable;
};

struct lsdma_send_pio_copy_params {
	struct dc_dmub_srv *dc_dmub_srv;
	uint64_t src_addr;
	uint64_t dst_addr;
	uint32_t byte_count;
	uint32_t overlap_disable;
};

struct setup_dpp_params {
	struct dpp *dpp;
	enum surface_pixel_format format;
	struct dc_csc_transform input_csc_color_matrix;
	enum dc_color_space color_space;
	enum upsp_mode upsp_mode;
};

struct program_bias_and_scale_params {
	struct dpp *dpp;
	struct dc_bias_and_scale bias_and_scale;
};

struct set_output_transfer_func_params {
	struct transform *xfm;
	struct dpp *dpp;
	struct mpc *mpc;
	int mpcc_id;
	bool is_top_pipe;
	const struct dc_stream_state *stream;
};
struct program_upsp_params {
	struct dpp *dpp;
	const struct dscl_prog_data *dscl_prog_data;
};

struct update_visual_confirm_params {
	struct mpc *mpc;
	struct tg_color *color;
	int mpcc_id;
};

struct power_on_mpc_mem_pwr_params {
	struct mpc *mpc;
	int mpcc_id;
	bool power_on;
};

struct set_output_csc_params {
	struct mpc *mpc;
	int opp_id;
	const uint16_t *regval;
	enum mpc_output_csc_mode ocsc_mode;
};

struct set_ocsc_default_params {
	struct mpc *mpc;
	int opp_id;
	enum dc_color_space color_space;
	enum mpc_output_csc_mode ocsc_mode;
};

struct subvp_save_surf_addr {
	struct dc_dmub_srv *dc_dmub_srv;
	const struct dc_plane_address *addr;
	uint8_t subvp_index;
};

struct wait_for_dcc_meta_propagation_params {
	uint32_t delay;
};

struct dmub_hw_control_lock_fast_params {
	struct dc_dmub_srv *dmub_srv;
	union dmub_inbox0_cmd_lock_hw command;
};

struct dmub_fams2_update_config_params {
	struct dc_dmub_srv *dmub_srv;
	struct dc_dmub_fams2_config_data data;
};

struct program_surface_config_params {
	struct hubp *hubp;
	enum surface_pixel_format format;
	struct dc_tiling_info *tiling_info;
	struct plane_size plane_size;
	enum dc_rotation_angle rotation;
	struct dc_plane_dcc_param *dcc;
	bool horizontal_mirror;
	int compat_level;
};

struct program_mcache_id_and_split_coordinate {
	struct hubp *hubp;
	struct dml2_hubp_pipe_mcache_regs *mcache_regs;
};

struct control_cm_hist_params {
	struct dpp *dpp;
	struct cm_hist_control cm_hist_control;
	enum dc_color_space color_space;
};

struct program_cursor_update_now_params {
	struct dc_dmub_srv *dmub_srv;
	uint32_t otg_inst;
};

struct hubp_wait_pipe_read_start_params {
	struct hubp *hubp;
};

struct set_odm_combine_params {
	struct timing_generator *tg;
	int opp_inst[MAX_PIPES];
	int opp_head_count;
	int odm_slice_width;
	int last_odm_slice_width;
};

struct set_odm_bypass_params {
	struct timing_generator *tg;
	const struct dc_crtc_timing *timing;
};

struct opp_pipe_clock_control_params {
	struct output_pixel_processor *opp;
	bool enable;
};

struct opp_program_left_edge_extra_pixel_params {
	struct output_pixel_processor *opp;
	enum dc_pixel_encoding pixel_encoding;
	bool is_otg_master;
};

struct dccg_set_dto_dscclk_params {
	struct dccg *dccg;
	int inst;
	int num_slices_h;
};

struct dsc_set_config_params {
	struct display_stream_compressor *dsc;
};

struct dsc_enable_params {
	struct display_stream_compressor *dsc;
	int opp_inst;
};

struct tg_set_dsc_config_params {
	struct timing_generator *tg;
	enum optc_dsc_mode dsc_mode;
	uint32_t bytes_per_pixel;
	uint32_t slice_width;
};

struct dsc_disconnect_params {
	struct display_stream_compressor *dsc;
};

struct dsc_read_state_params {
	struct display_stream_compressor *dsc;
	struct dcn_dsc_state *dsc_state;
};

struct dsc_enable_with_opp_params {
	struct display_stream_compressor *dsc;
	int opp_inst;
};

struct tg_program_global_sync_params {
	struct timing_generator *tg;
	int vready_offset;
	unsigned int vstartup_lines;
	unsigned int vupdate_offset_pixels;
	unsigned int vupdate_vupdate_width_pixels;
	unsigned int pstate_keepout_start_lines;
};

struct tg_wait_for_state_params {
	struct timing_generator *tg;
	enum crtc_state state;
};

struct tg_wait_for_position_params {
	struct timing_generator *tg;
	unsigned int line;
	unsigned int window_start; /* start line of the window that line ends, used with window_valid */
	bool *window_valid;        /* optional, cleared when line was already passed on entry */
};

struct hubp_get_outstanding_req_params {
	struct hubp *hubp;
	uint32_t *status;
};

struct tg_set_vtg_params_params {
	struct timing_generator *tg;
	struct dc_crtc_timing *timing;
	bool program_fp2;
};

struct tg_set_gsl_params {
	struct timing_generator *tg;
	struct gsl_params gsl;
};

struct tg_set_gsl_source_select_params {
	struct timing_generator *tg;
	int group_idx;
	uint32_t gsl_ready_signal;
};

struct pipe_control_lock_params {
	bool lock;
	struct hubp *hubps_to_wait_for_flip[MAX_PIPES];
	bool gsl_lock;
	struct tg_set_gsl_params gsl;
	struct tg_set_gsl_source_select_params gsl_source_select;
	struct tg_lock_params tg_lock;
	bool tg_3dlut_wa_unlock;
	struct tg_3dlut_wa_unlock_params tg_3dlut_wa_unlock_params;
};

struct tg_setup_vertical_interrupt2_params {
	struct timing_generator *tg;
	int start_line;
};

struct dpp_set_hdr_multiplier_params {
	struct dpp *dpp;
	uint32_t hw_mult;
};

struct program_det_size_params {
	struct hubbub *hubbub;
	unsigned int hubp_inst;
	unsigned int det_buffer_size_kb;
};

struct program_det_segments_params {
	struct hubbub *hubbub;
	unsigned int hubp_inst;
	unsigned int det_size;
};

struct opp_set_dyn_expansion_params {
	struct output_pixel_processor *opp;
	enum dc_color_space color_space;
	enum dc_color_depth color_depth;
	enum signal_type signal;
};

struct opp_program_fmt_params {
	struct output_pixel_processor *opp;
	struct bit_depth_reduction_params *fmt_bit_depth;
	struct clamping_and_pixel_encoding_params *clamping;
};

struct opp_program_bit_depth_reduction_params {
	struct output_pixel_processor *opp;
	struct bit_depth_reduction_params bit_depth_params;
};

struct opp_set_disp_pattern_generator_params {
	struct output_pixel_processor *opp;
	enum controller_dp_test_pattern test_pattern;
	enum controller_dp_color_space color_space;
	enum dc_color_depth color_depth;
	struct tg_color solid_color;
	bool use_solid_color;
	int width;
	int height;
	int offset;
	bool disable_dyn_exp_for_test_pattern;
};

/* Params of both ABM_SET_PIPE and ABM_SET_IMMEDIATE_DISABLE. */
struct set_abm_pipe_params {
	struct abm *abm;
	unsigned int otg_inst;
	unsigned int panel_inst;
	unsigned int pwrseq_inst;
	enum abm_feature_support abm_feature_support; /* resolved at build time */
};

struct set_abm_level_params {
	struct abm *abm;
	unsigned int abm_level;
};

struct panel_cntl_store_backlight_level_params {
	struct panel_cntl *panel_cntl;
};

struct mpc_update_blending_params {
	struct mpc *mpc;
	struct mpcc_blnd_cfg blnd_cfg;
	int mpcc_id;
};

struct mpc_assert_idle_mpcc_params {
	struct mpc *mpc;
	int mpcc_id;
};

struct mpc_insert_plane_params {
	struct mpc *mpc;
	struct mpc_tree *mpc_tree_params;
	struct mpcc_blnd_cfg blnd_cfg;
	struct mpcc_sm_cfg *sm_cfg;
	struct mpcc *insert_above_mpcc;
	int dpp_id;
	int mpcc_id;
};

struct mpc_remove_mpcc_params {
	struct mpc *mpc;
	struct mpc_tree *mpc_tree_params;
	struct mpcc *mpcc_to_remove;
};

struct dc_set_optimized_required_params {
	bool optimized_required;
};

struct hubp_disconnect_params {
	struct hubp *hubp;
};

struct hubbub_force_pstate_change_control_params {
	struct hubbub *hubbub;
	bool enable;
	bool allow;
};

struct tg_enable_crtc_params {
	struct timing_generator *tg;
};

struct hubp_wait_flip_pending_params {
	struct hubp *hubp;
	unsigned int polling_interval_us;
};

struct tg_wait_double_buffer_pending_params {
	struct timing_generator *tg;
	unsigned int timeout_us;
	unsigned int polling_interval_us;
};

struct update_force_pstate_params {
	struct dc *dc;
	struct dc_state *context;
};

struct hubbub_apply_dedcn21_147_wa_params {
	struct hubbub *hubbub;
};

struct mpc_set_dwb_mux_params {
	struct mpc *mpc;
	int dwb_id;
	int mpcc_id;
};

struct mpc_disable_dwb_mux_params {
	struct mpc *mpc;
	unsigned int dwb_id;
};

struct mcif_wb_config_buf_params {
	struct mcif_wb *mcif_wb;
	struct mcif_buf_params *mcif_buf_params;
	unsigned int dest_height;
};

struct mcif_wb_config_arb_params {
	struct mcif_wb *mcif_wb;
	struct mcif_arb_params *mcif_arb_params;
};

struct mcif_wb_enable_params {
	struct mcif_wb *mcif_wb;
};

struct mcif_wb_disable_params {
	struct mcif_wb *mcif_wb;
};

struct dwbc_enable_params {
	struct dwbc *dwb;
	struct dc_dwb_params *dwb_params;
};

struct dwbc_disable_params {
	struct dwbc *dwb;
};

struct dwbc_update_params {
	struct dwbc *dwb;
	struct dc_dwb_params *dwb_params;
};

struct hubp_update_mall_sel_params {
	struct hubp *hubp;
	uint32_t mall_sel;
	bool cache_cursor;
};

struct hubp_prepare_subvp_buffering_params {
	struct hubp *hubp;
	bool enable;
};

struct hubp_set_blank_en_params {
	struct hubp *hubp;
	bool enable;
};

struct hubp_disable_control_params {
	struct hubp *hubp;
	bool disable;
};

struct hubbub_soft_reset_params {
	struct hubbub *hubbub;
	bool reset;
};

struct hubbub_perfmon_reset_params {
	struct hubbub *hubbub;
};

struct hubbub_perfmon_arm_out_of_order_bw_params {
	struct hubbub *hubbub;
};

struct hubbub_perfmon_start_out_of_order_bw_params {
	struct hubbub *hubbub;
};

struct hubbub_perfmon_start_in_order_bw_params {
	struct hubbub *hubbub;
};

struct hubbub_perfmon_start_memory_latencies_params {
	struct hubbub *hubbub;
};

struct hubbub_perfmon_start_urgent_assertion_count_params {
	struct hubbub *hubbub;
};

struct hubbub_perfmon_start_urgent_request_count_params {
	struct hubbub *hubbub;
};

struct hubbub_perfmon_start_urgent_ramp_latency_params {
	struct hubbub *hubbub;
	struct hubbub_urgent_latency_params latency_params;
};

struct hubbub_perfmon_start_prefetch_data_size_params {
	struct hubbub *hubbub;
};

struct hubbub_perfmon_get_out_of_order_bw_params {
	struct hubbub *hubbub;
	uint32_t       refclk_mhz;
	uint32_t      *bandwidth_mbps;
	uint32_t      *duration_ns;
};

struct hubbub_perfmon_get_in_order_bw_params {
	struct hubbub *hubbub;
	uint32_t       refclk_mhz;
	uint32_t       min_duration_ns;
	uint32_t      *bandwidth_mbps;
	uint32_t      *duration_ns;
};

struct hubbub_perfmon_get_memory_latencies_params {
	struct hubbub                        *hubbub;
	uint32_t                              refclk_mhz;
	struct dc_probe_latencies            *result;
};

struct hubbub_perfmon_get_urgent_assertion_count_params {
	struct hubbub *hubbub;
	uint32_t       refclk_mhz;
	uint32_t      *assertion_count;
	uint32_t      *deassertion_count;
};

struct hubbub_perfmon_get_urgent_request_count_params {
	struct hubbub *hubbub;
	uint32_t      *request_count;
};

struct hubbub_perfmon_get_prefetch_data_size_params {
	struct hubbub *hubbub;
	uint32_t      *prefetch_data_size;
};

struct hubbub_perfmon_get_urgent_ramp_latency_params {
	struct hubbub *hubbub;
	uint32_t       refclk_mhz;
	uint32_t      *latency_ns;
};

struct hubp_clk_cntl_params {
	struct hubp *hubp;
	bool enable;
};

struct hubp_init_params {
	struct hubp *hubp;
};

struct hubp_set_vm_system_aperture_settings_params {
	struct hubp *hubp;
	//struct vm_system_aperture_param apt;
	PHYSICAL_ADDRESS_LOC sys_default;
	PHYSICAL_ADDRESS_LOC sys_low;
	PHYSICAL_ADDRESS_LOC sys_high;
};

struct hubp_set_flip_int_params {
	struct hubp *hubp;
};

struct dpp_dppclk_control_params {
	struct dpp *dpp;
	bool dppclk_div;
	bool enable;
};

struct disable_phantom_crtc_params {
	struct timing_generator *tg;
};

struct dpp_pg_control_params {
	struct dce_hwseq *hws;
	struct dpp *dpp;
	bool power_on;
	bool disable_power_gate;
};

struct hubp_pg_control_params {
	struct dce_hwseq *hws;
	unsigned int hubp_inst;
	bool power_on;
	bool disable_power_gate;
	bool ignore_pg;
};

struct hubp_reset_params {
	struct hubp *hubp;
};

struct dpp_reset_params {
	struct dpp *dpp;
};

struct dpp_root_clock_control_params {
	struct dccg *dccg;
	unsigned int dpp_inst;
	bool clock_on;
	bool root_clock_optimization_dpp;
};

struct dc_ip_request_status_params {
	struct dce_hwseq *hws;
};

struct dc_ip_request_cntl_params {
	struct dce_hwseq *hws;
	bool enable;
};

struct dsc_pg_status_params {
	struct dce_hwseq *hws;
	struct display_stream_compressor *dsc;
};

struct dsc_wait_disconnect_pending_clear_params {
	struct display_stream_compressor *dsc;
};

struct dsc_disable_params {
	struct display_stream_compressor *dsc;
};

struct dccg_set_ref_dscclk_params {
	struct dccg *dccg;
	const struct display_stream_compressor *dsc;
};

struct dccg_update_dpp_dto_params {
	struct dccg *dccg;
	int dpp_inst;
	int dppclk_khz;
};

struct hubp_vtg_sel_params {
	struct hubp *hubp;
	uint32_t otg_inst;
};

struct hubp_setup2_params {
	struct hubp *hubp;
	struct dml2_dchub_per_pipe_register_set *hubp_regs;
	union dml2_global_sync_programming *global_sync;
	struct dc_crtc_timing *timing;
};

struct hubp_setup_params {
	struct hubp *hubp;
	struct _vcs_dpi_display_dlg_regs_st *dlg_regs;
	struct _vcs_dpi_display_ttu_regs_st *ttu_regs;
	struct _vcs_dpi_display_rq_regs_st *rq_regs;
	struct _vcs_dpi_display_pipe_dest_params_st *pipe_dest;
};

struct hubp_set_unbounded_requesting_params {
	struct hubp *hubp;
	bool unbounded_req;
};

struct hubp_setup_interdependent2_params {
	struct hubp *hubp;
	struct dml2_dchub_per_pipe_register_set *hubp_regs;
};

struct hubp_setup_interdependent_params {
	struct hubp *hubp;
	struct _vcs_dpi_display_dlg_regs_st *dlg_regs;
	struct _vcs_dpi_display_ttu_regs_st *ttu_regs;
};

struct dpp_set_cursor_matrix_params {
	struct dpp *dpp;
	enum dc_color_space color_space;
	struct dc_csc_transform *cursor_csc_color_matrix;
};

struct dpp_set_scaler_params {
	struct dpp *dpp;
	const struct scaler_data *scl_data;
};

struct hubp_mem_program_viewport_params {
	struct hubp *hubp;
	const struct rect *viewport;
	const struct rect *viewport_c;
};

struct tg_delay_cursor_until_vupdate_params {
	struct timing_generator *tg;
	uint32_t h_total;
	uint32_t v_total;
	uint32_t pix_clk_100hz;
	uint32_t vupdate_start;
	uint32_t vupdate_end;
};

struct mpc_cursor_lock_params {
	struct mpc *mpc;
	int opp_inst;
	bool lock;
};

struct dmub_hw_lock_mgr_cmd_params {
	struct dc_dmub_srv *dmub_srv;
	bool lock;
	union dmub_hw_lock_flags hw_locks;
	struct dmub_hw_lock_inst_flags inst_flags;
};

struct cursor_lock_sequence_params {
	bool delay_until_vupdate;
	struct tg_delay_cursor_until_vupdate_params delay;
	bool use_dmub_inbox1;
	struct dmub_hw_lock_mgr_cmd_params dmub_lock;
	struct mpc_cursor_lock_params mpc_lock;
};

struct setup_periodic_interrupt_params {
	struct timing_generator *tg;
	uint32_t start_line;
	uint32_t end_line;
};

struct send_cursor_info_to_dmu_params {
	const struct dc_context *ctx;
	uint8_t pipe_idx;
	struct hubp *hubp;
	struct dpp *dpp;
	uint8_t otg_inst;
	uint8_t panel_inst;
};

struct set_cursor_attribute_params {
	struct dc *dc;
	struct pipe_ctx *pipe_ctx;
};

struct hubp_set_cursor_attributes_params {
	struct hubp *hubp;
	const struct dc_cursor_attributes *attributes;
};

struct dpp_set_cursor_attributes_params {
	struct dpp *dpp;
	struct dc_cursor_attributes *attributes;
};

struct set_cursor_position_params {
	struct dc *dc;
	struct hubp *hubp;
	struct dpp *dpp;
	struct dc_cursor_position pos;
	struct dc_cursor_mi_param param;
};

struct set_cursor_sdr_white_level_params {
	struct dpp *dpp;
	struct dpp_cursor_attributes attr;
};

struct program_output_csc_params {
	struct dc *dc;
	struct pipe_ctx *pipe_ctx;
	enum dc_color_space colorspace;
	uint16_t *matrix;
	int opp_id;
};

struct hubp_set_blank_params {
	struct hubp *hubp;
	bool blank;
};

struct phantom_hubp_post_enable_params {
	struct hubp *hubp;
};

struct begin_cursor_offload_update_params {
	struct dmub_srv *dmub;
	struct dpp *dpp[MAX_PIPES];
	struct hubp *hubp[MAX_PIPES];
	uint8_t pipe_count;
	uint32_t stream_idx;
};

struct update_cursor_offload_pipe_params {
	struct dmub_srv *dmub;
	const struct dpp *dpp;
	const struct hubp *hubp;
	uint32_t stream_idx;
	uint8_t pipe_idx;
};

struct commit_cursor_offload_update_params {
	struct dmub_srv *dmub;
	struct dpp *dpp[MAX_PIPES];
	struct hubp *hubp[MAX_PIPES];
	uint8_t pipe_count;
	uint32_t stream_idx;
};

struct abort_cursor_offload_update_params {
	struct dmub_srv *dmub;
	struct dpp *dpp[MAX_PIPES];
	struct hubp *hubp[MAX_PIPES];
	uint8_t pipe_count;
	uint32_t stream_idx;
};

struct stream_enc_update_hdmi_info_packets_params {
	struct pipe_ctx *pipe_ctx;
};

struct hpo_frl_stream_enc_update_hdmi_info_packets_params {
	struct pipe_ctx *pipe_ctx;
};

struct hpo_dp_stream_enc_update_dp_info_packets_sdp_line_num_params {
	struct pipe_ctx *pipe_ctx;
};

struct hpo_dp_stream_enc_update_dp_info_packets_params {
	struct pipe_ctx *pipe_ctx;
};

struct stream_enc_update_dp_info_packets_sdp_line_num_params {
	struct pipe_ctx *pipe_ctx;
};

struct stream_enc_update_dp_info_packets_params {
	struct pipe_ctx *pipe_ctx;
};

struct stream_enc_dp_set_dsc_config_params {
	struct stream_encoder *stream_enc;
	enum optc_dsc_mode dsc_mode;
	uint32_t bytes_per_pixel;
	uint32_t slice_width;
};

struct hpo_dp_stream_enc_dp_set_dsc_pps_info_packet_params {
	struct hpo_dp_stream_encoder *hpo_dp_stream_enc;
	bool immediate_update;
	uint8_t *dsc_packed_pps;
	bool pps_sdp_stream;
};

struct stream_enc_dp_set_dsc_pps_info_packet_params {
	struct stream_encoder *stream_enc;
	bool immediate_update;
	uint8_t *dsc_packed_pps;
	bool pps_sdp_stream;
};

struct hpo_frl_stream_enc_set_dsc_config_params {
	struct hpo_frl_stream_encoder *hpo_frl_stream_enc;
	const struct dc_crtc_timing *timing;
	uint8_t *dsc_packed_pps;
};

struct dp_trace_source_sequence_params {
	struct dc_link *link;
	enum dpcd_source_sequence source;
};

struct set_dmdata_attributes_params {
	struct hubp *hubp;
	struct dc_dmdata_attributes attr;
};

struct link_increase_mst_payload_params {
	struct pipe_ctx *pipe_ctx;
	uint32_t mst_stream_bw;
};

struct link_reduce_mst_payload_params {
	struct pipe_ctx *pipe_ctx;
	uint32_t mst_stream_bw;
};

struct dp_set_test_pattern_params {
	struct dc_link *link;
	enum dp_test_pattern test_pattern;
	enum dp_test_pattern_color_space test_pattern_color_space;
	const struct link_training_settings *p_link_settings;
	const unsigned char *p_custom_pattern;
	unsigned int cust_pattern_size;
};

struct link_set_dpms_off_params {
	struct pipe_ctx *pipe_ctx;
};

struct audio_az_disable_params {
	struct audio *audio;
};

struct clk_mgr_set_max_memclk_params {
	struct clk_mgr *clk_mgr;
	unsigned int memclk_mhz;
};

struct clk_mgr_update_clocks_params {
	struct clk_mgr *clk_mgr;
};

struct legacy_clk_mgr_init_clocks_params {
	struct clk_mgr *clk_mgr;
};

struct legacy_clk_mgr_is_dc_mode_present_params {
	struct clk_mgr *clk_mgr;
	bool *out_dcmode_power_limits_present;
};

struct dccg_initialize_clocks_params {
	struct dccg *dccg;
};

struct pmfw_send_and_wait_params {
	struct pmfw_message message;
	struct pmfw_response response;
	bool continue_on_error;
};

struct hubbub_program_watermarks_params {
	struct hubbub *hubbub;
	/* Workaround: watermarks by value would add ~160 B to every step (~158 KiB per dc_state).
	 * TODO: pass by value once block_sequence storage moves from dc_state to dc-owned scratch.
	 * The pointed-to watermarks must not change between build and execution.
	 */
	union dcn_watermark_set *watermarks;
	unsigned int refclk_mhz;
	struct hubbub_watermark_policy policy;
	bool safe_to_lower;
};

struct hubbub_program_arbiter_params {
	struct hubbub *hubbub;
	uint32_t pstate_stall_threshold;
	bool allow_sdpif_rate_limit_when_cstate_req;
	bool safe_to_lower;
};

struct hubbub_program_compbuf_segments_params {
	struct hubbub *hubbub;
	unsigned int compbuf_size;
	bool safe_to_lower;
};

struct prepare_bandwidth_params {
	struct dc *dc;
	struct dc_state *context;
};

struct link_set_dpms_on_params {
	struct dc_state *state;
	struct pipe_ctx *pipe_ctx;
};

union block_sequence_params {
	struct update_plane_addr_params update_plane_addr_params;
	struct tg_lock_params tg_lock_params;
	struct tg_3dlut_wa_unlock_params tg_3dlut_wa_unlock_params;
	struct set_flip_control_gsl_params set_flip_control_gsl_params;
	struct program_triplebuffer_params program_triplebuffer_params;
	struct set_input_transfer_func_params set_input_transfer_func_params;
	struct program_gamut_remap_params program_gamut_remap_params;
	struct hubp_enable_3dlut_fl_params hubp_enable_3dlut_fl_params;
	struct tg_setup_vertical_interrupt0_params tg_setup_vertical_interrupt0_params;
	struct update_info_frame_params update_info_frame_params;
	struct program_manual_trigger_params program_manual_trigger_params;
	struct send_dmcub_cmd_params send_dmcub_cmd_params;
	struct send_dmcub_cmd2_params send_dmcub_cmd2_params;
	struct lsdma_send_pio_copy_params lsdma_send_pio_copy_params;
	struct setup_dpp_params setup_dpp_params;
	struct program_bias_and_scale_params program_bias_and_scale_params;
	struct set_output_transfer_func_params set_output_transfer_func_params;
	struct program_upsp_params program_upsp_params;
	struct update_visual_confirm_params update_visual_confirm_params;
	struct power_on_mpc_mem_pwr_params power_on_mpc_mem_pwr_params;
	struct set_output_csc_params set_output_csc_params;
	struct set_ocsc_default_params set_ocsc_default_params;
	struct subvp_save_surf_addr subvp_save_surf_addr;
	struct wait_for_dcc_meta_propagation_params wait_for_dcc_meta_propagation_params;
	struct dmub_hw_control_lock_fast_params dmub_hw_control_lock_fast_params;
	struct dmub_fams2_update_config_params dmub_fams2_update_config_params;
	struct program_surface_config_params program_surface_config_params;
	struct program_mcache_id_and_split_coordinate program_mcache_id_and_split_coordinate;
	struct control_cm_hist_params control_cm_hist_params;
	struct program_cursor_update_now_params program_cursor_update_now_params;
	struct hubp_wait_pipe_read_start_params hubp_wait_pipe_read_start_params;
	struct set_odm_combine_params set_odm_combine_params;
	struct set_odm_bypass_params set_odm_bypass_params;
	struct opp_pipe_clock_control_params opp_pipe_clock_control_params;
	struct opp_program_left_edge_extra_pixel_params opp_program_left_edge_extra_pixel_params;
	struct dccg_set_dto_dscclk_params dccg_set_dto_dscclk_params;
	struct dsc_set_config_params dsc_set_config_params;
	struct dsc_enable_params dsc_enable_params;
	struct tg_set_dsc_config_params tg_set_dsc_config_params;
	struct dsc_disconnect_params dsc_disconnect_params;
	struct dsc_read_state_params dsc_read_state_params;
	struct dsc_enable_with_opp_params dsc_enable_with_opp_params;
	struct tg_program_global_sync_params tg_program_global_sync_params;
	struct tg_wait_for_state_params tg_wait_for_state_params;
	struct tg_wait_for_position_params tg_wait_for_position_params;
	struct hubp_get_outstanding_req_params hubp_get_outstanding_req_params;
	struct tg_set_vtg_params_params tg_set_vtg_params_params;
	struct tg_setup_vertical_interrupt2_params tg_setup_vertical_interrupt2_params;
	struct dpp_set_hdr_multiplier_params dpp_set_hdr_multiplier_params;
	struct tg_set_gsl_params tg_set_gsl_params;
	struct tg_set_gsl_source_select_params tg_set_gsl_source_select_params;
	struct program_det_size_params program_det_size_params;
	struct program_det_segments_params program_det_segments_params;
	struct opp_set_dyn_expansion_params opp_set_dyn_expansion_params;
	struct opp_program_fmt_params opp_program_fmt_params;
	struct opp_program_bit_depth_reduction_params opp_program_bit_depth_reduction_params;
	struct opp_set_disp_pattern_generator_params opp_set_disp_pattern_generator_params;
	struct set_abm_pipe_params set_abm_pipe_params;
	struct set_abm_level_params set_abm_level_params;
	struct set_abm_pipe_params set_abm_immediate_disable_params;
	struct panel_cntl_store_backlight_level_params
			panel_cntl_store_backlight_level_params;
	struct mpc_remove_mpcc_params mpc_remove_mpcc_params;
	struct dc_set_optimized_required_params dc_set_optimized_required_params;
	struct hubp_disconnect_params hubp_disconnect_params;
	struct hubbub_force_pstate_change_control_params hubbub_force_pstate_change_control_params;
	struct tg_enable_crtc_params tg_enable_crtc_params;
	struct hubp_wait_flip_pending_params hubp_wait_flip_pending_params;
	struct tg_wait_double_buffer_pending_params tg_wait_double_buffer_pending_params;
	struct update_force_pstate_params update_force_pstate_params;
	struct hubbub_apply_dedcn21_147_wa_params hubbub_apply_dedcn21_147_wa_params;
	struct mpc_set_dwb_mux_params mpc_set_dwb_mux_params;
	struct mpc_disable_dwb_mux_params mpc_disable_dwb_mux_params;
	struct mcif_wb_config_buf_params mcif_wb_config_buf_params;
	struct mcif_wb_config_arb_params mcif_wb_config_arb_params;
	struct mcif_wb_enable_params mcif_wb_enable_params;
	struct mcif_wb_disable_params mcif_wb_disable_params;
	struct dwbc_enable_params dwbc_enable_params;
	struct dwbc_disable_params dwbc_disable_params;
	struct dwbc_update_params dwbc_update_params;
	struct hubp_update_mall_sel_params hubp_update_mall_sel_params;
	struct hubp_prepare_subvp_buffering_params hubp_prepare_subvp_buffering_params;
	struct hubp_set_blank_en_params hubp_set_blank_en_params;
	struct hubp_disable_control_params hubp_disable_control_params;
	struct hubbub_soft_reset_params hubbub_soft_reset_params;
	struct hubbub_perfmon_reset_params hubbub_perfmon_reset_params;
	struct hubbub_perfmon_arm_out_of_order_bw_params hubbub_perfmon_arm_out_of_order_bw_params;
	struct hubbub_perfmon_start_out_of_order_bw_params hubbub_perfmon_start_out_of_order_bw_params;
	struct hubbub_perfmon_start_in_order_bw_params hubbub_perfmon_start_in_order_bw_params;
	struct hubbub_perfmon_start_memory_latencies_params hubbub_perfmon_start_memory_latencies_params;
	struct hubbub_perfmon_start_urgent_assertion_count_params hubbub_perfmon_start_urgent_assertion_count_params;
	struct hubbub_perfmon_start_urgent_request_count_params hubbub_perfmon_start_urgent_request_count_params;
	struct hubbub_perfmon_start_urgent_ramp_latency_params hubbub_perfmon_start_urgent_ramp_latency_params;
	struct hubbub_perfmon_start_prefetch_data_size_params hubbub_perfmon_start_prefetch_data_size_params;
	struct hubbub_perfmon_get_out_of_order_bw_params hubbub_perfmon_get_out_of_order_bw_params;
	struct hubbub_perfmon_get_in_order_bw_params hubbub_perfmon_get_in_order_bw_params;
	struct hubbub_perfmon_get_memory_latencies_params hubbub_perfmon_get_memory_latencies_params;
	struct hubbub_perfmon_get_urgent_assertion_count_params hubbub_perfmon_get_urgent_assertion_count_params;
	struct hubbub_perfmon_get_urgent_request_count_params hubbub_perfmon_get_urgent_request_count_params;
	struct hubbub_perfmon_get_prefetch_data_size_params hubbub_perfmon_get_prefetch_data_size_params;
	struct hubbub_perfmon_get_urgent_ramp_latency_params hubbub_perfmon_get_urgent_ramp_latency_params;
	struct hubp_clk_cntl_params hubp_clk_cntl_params;
	struct hubp_init_params hubp_init_params;
	struct hubp_set_vm_system_aperture_settings_params hubp_set_vm_system_aperture_settings_params;
	struct hubp_set_flip_int_params hubp_set_flip_int_params;
	struct dpp_dppclk_control_params dpp_dppclk_control_params;
	struct disable_phantom_crtc_params disable_phantom_crtc_params;
	struct dpp_pg_control_params dpp_pg_control_params;
	struct hubp_pg_control_params hubp_pg_control_params;
	struct hubp_reset_params hubp_reset_params;
	struct dpp_reset_params dpp_reset_params;
	struct dpp_root_clock_control_params dpp_root_clock_control_params;
	struct dc_ip_request_status_params dc_ip_request_status_params;
	struct dc_ip_request_cntl_params dc_ip_request_cntl_params;
	struct dsc_pg_status_params dsc_pg_status_params;
	struct dsc_wait_disconnect_pending_clear_params dsc_wait_disconnect_pending_clear_params;
	struct dsc_disable_params dsc_disable_params;
	struct dccg_set_ref_dscclk_params dccg_set_ref_dscclk_params;
	struct dccg_update_dpp_dto_params dccg_update_dpp_dto_params;
	struct hubp_vtg_sel_params hubp_vtg_sel_params;
	struct hubp_setup2_params hubp_setup2_params;
	struct hubp_setup_params hubp_setup_params;
	struct hubp_set_unbounded_requesting_params hubp_set_unbounded_requesting_params;
	struct hubp_setup_interdependent2_params hubp_setup_interdependent2_params;
	struct hubp_setup_interdependent_params hubp_setup_interdependent_params;
	struct dpp_set_cursor_matrix_params dpp_set_cursor_matrix_params;
	struct mpc_update_blending_params mpc_update_blending_params;
	struct mpc_assert_idle_mpcc_params mpc_assert_idle_mpcc_params;
	struct mpc_insert_plane_params mpc_insert_plane_params;
	struct dpp_set_scaler_params dpp_set_scaler_params;
	struct hubp_mem_program_viewport_params hubp_mem_program_viewport_params;
	struct abort_cursor_offload_update_params abort_cursor_offload_update_params;
	struct tg_delay_cursor_until_vupdate_params tg_delay_cursor_until_vupdate_params;
	struct mpc_cursor_lock_params mpc_cursor_lock_params;
	struct dmub_hw_lock_mgr_cmd_params dmub_hw_lock_mgr_cmd_params;
	struct setup_periodic_interrupt_params setup_periodic_interrupt_params;
	struct send_cursor_info_to_dmu_params send_cursor_info_to_dmu_params;
	struct set_cursor_attribute_params set_cursor_attribute_params;
	struct hubp_set_cursor_attributes_params hubp_set_cursor_attributes_params;
	struct dpp_set_cursor_attributes_params dpp_set_cursor_attributes_params;
	struct set_cursor_position_params set_cursor_position_params;
	struct set_cursor_sdr_white_level_params set_cursor_sdr_white_level_params;
	struct program_output_csc_params program_output_csc_params;
	struct hubp_set_blank_params hubp_set_blank_params;
	struct phantom_hubp_post_enable_params phantom_hubp_post_enable_params;
	struct begin_cursor_offload_update_params begin_cursor_offload_update_params;
	struct update_cursor_offload_pipe_params update_cursor_offload_pipe_params;
	struct commit_cursor_offload_update_params commit_cursor_offload_update_params;
	struct stream_enc_update_hdmi_info_packets_params stream_enc_update_hdmi_info_packets_params;
	struct hpo_frl_stream_enc_update_hdmi_info_packets_params hpo_frl_stream_enc_update_hdmi_info_packets_params;
	struct hpo_dp_stream_enc_update_dp_info_packets_sdp_line_num_params hpo_dp_stream_enc_update_dp_info_packets_sdp_line_num_params;
	struct hpo_dp_stream_enc_update_dp_info_packets_params hpo_dp_stream_enc_update_dp_info_packets_params;
	struct stream_enc_update_dp_info_packets_sdp_line_num_params stream_enc_update_dp_info_packets_sdp_line_num_params;
	struct stream_enc_update_dp_info_packets_params stream_enc_update_dp_info_packets_params;
	struct stream_enc_dp_set_dsc_config_params stream_enc_dp_set_dsc_config_params;
	struct hpo_dp_stream_enc_dp_set_dsc_pps_info_packet_params hpo_dp_stream_enc_dp_set_dsc_pps_info_packet_params;
	struct stream_enc_dp_set_dsc_pps_info_packet_params stream_enc_dp_set_dsc_pps_info_packet_params;
	struct hpo_frl_stream_enc_set_dsc_config_params hpo_frl_stream_enc_set_dsc_config_params;
	struct dp_trace_source_sequence_params dp_trace_source_sequence_params;
	struct set_dmdata_attributes_params set_dmdata_attributes_params;
	struct link_increase_mst_payload_params link_increase_mst_payload_params;
	struct link_reduce_mst_payload_params link_reduce_mst_payload_params;
	struct dp_set_test_pattern_params dp_set_test_pattern_params;
	struct link_set_dpms_off_params link_set_dpms_off_params;
	struct audio_az_disable_params audio_az_disable_params;
	struct prepare_bandwidth_params prepare_bandwidth_params;
	struct link_set_dpms_on_params link_set_dpms_on_params;
	struct clk_mgr_set_max_memclk_params clk_mgr_set_max_memclk_params;
	struct clk_mgr_update_clocks_params clk_mgr_update_clocks_params;
	struct legacy_clk_mgr_init_clocks_params
			legacy_clk_mgr_init_clocks_params;
	struct legacy_clk_mgr_is_dc_mode_present_params
			legacy_clk_mgr_is_dc_mode_present_params;
	struct dccg_initialize_clocks_params dccg_initialize_clocks_params;
	struct dmub_gpint_params dmub_gpint_params;
	struct psp_reload_dmub_fw_params psp_reload_dmub_fw_params;
	struct hwseq_reg_control_params hwseq_reg_control_params;
	struct dc_init_call_params dc_init_call_params;
	struct dccg_get_ref_freq_params dccg_get_ref_freq_params;
	struct hubbub_get_dchub_ref_freq_params hubbub_get_dchub_ref_freq_params;
	struct link_enc_hw_init_params link_enc_hw_init_params;
	struct link_enc_is_dig_enabled_params link_enc_is_dig_enabled_params;
	struct link_enc_fec_is_active_params link_enc_fec_is_active_params;
	struct clk_mgr_get_dispclk_from_dentist_params
			clk_mgr_get_dispclk_from_dentist_params;
	struct edp_control_params edp_control_params;
	struct bios_get_i2c_info_params bios_get_i2c_info_params;
	struct hubbub_allow_self_refresh_control_params
			hubbub_allow_self_refresh_control_params;
	struct audio_hw_init_params audio_hw_init_params;
	struct panel_cntl_hw_init_params panel_cntl_hw_init_params;
	struct gpio_ddc_open_params gpio_ddc_open_params;
	struct abm_init_params abm_init_params;
	struct dio_set_mem_power_params dio_set_mem_power_params;
	struct dccg_set_root_clock_gating_params
			dccg_set_root_clock_gating_params;
	struct hubbub_init_watermarks_params hubbub_init_watermarks_params;
	struct hubbub_init_crb_params hubbub_init_crb_params;
	struct hubbub_init_params hubbub_init_params;
	struct hubbub_global_timer_enable_params hubbub_global_timer_enable_params;
	struct mpc_init_params mpc_init_params;
	struct fpga_set_clk_params fpga_set_clk_params;
	struct hubbub_set_request_limit_params hubbub_set_request_limit_params;
	struct clk_mgr_initialize_min_clocks_params
			clk_mgr_initialize_min_clocks_params;
	struct clk_mgr_notify_wm_ranges_params clk_mgr_notify_wm_ranges_params;
	struct bios_is_accelerated_mode_params bios_is_accelerated_mode_params;
	struct clk_mgr_update_clocks_for_state_params
			clk_mgr_update_clocks_for_state_params;
	struct tg_enable_optc_clock_params tg_enable_optc_clock_params;
	struct tg_program_timing_params tg_program_timing_params;
	struct tg_set_h_timing_div_manual_mode_params
			tg_set_h_timing_div_manual_mode_params;
	struct tg_set_drr_params tg_set_drr_params;
	struct tg_set_static_screen_control_params
			tg_set_static_screen_control_params;
	struct tg_set_out_mux_params tg_set_out_mux_params;
	struct tg_set_early_control_params tg_set_early_control_params;
	struct tg_disable_crtc_params tg_disable_crtc_params;
	struct tg_wait_odm_doublebuffer_pending_clear_params
			tg_wait_odm_doublebuffer_pending_clear_params;
	struct tg_enable_reset_trigger_params tg_enable_reset_trigger_params;
	struct tg_wait_for_reset_trigger_params
			tg_wait_for_reset_trigger_params;
	struct tg_disable_reset_trigger_params tg_disable_reset_trigger_params;
	struct opp_program_dpg_dimensions_params
			opp_program_dpg_dimensions_params;
	struct tg_program_stereo_params tg_program_stereo_params;
	struct opp_program_stereo_params opp_program_stereo_params;
	struct opp_wait_for_blank_complete_params
			opp_wait_for_blank_complete_params;
	struct dccg_set_pixel_rate_div_params dccg_set_pixel_rate_div_params;
	struct dccg_disable_symclk_se_params dccg_disable_symclk_se_params;
	struct dccg_enable_symclk_se_params dccg_enable_symclk_se_params;
	struct dccg_set_dtbclk_p_src_params dccg_set_dtbclk_p_src_params;
	struct clk_src_program_pix_clk_params clk_src_program_pix_clk_params;
	struct clk_src_power_down_params clk_src_power_down_params;
	struct link_enc_connect_dig_be_to_fe_params
			link_enc_connect_dig_be_to_fe_params;
	struct link_enc_enable_dp_output_params
			link_enc_enable_dp_output_params;
	struct link_enc_disable_output_params link_enc_disable_output_params;
	struct bios_set_scratch_critical_state_params
			bios_set_scratch_critical_state_params;
	struct hubbub_program_watermarks_params hubbub_program_watermarks_params;
	struct hubbub_program_arbiter_params hubbub_program_arbiter_params;
	struct hubbub_program_compbuf_segments_params hubbub_program_compbuf_segments_params;
	struct tg_wait_for_all_pending_updates_params
			tg_wait_for_all_pending_updates_params;
	struct dc_udelay_params dc_udelay_params;
	struct hubbub_force_wm_propagate_to_pipes_params
			hubbub_force_wm_propagate_to_pipes_params;
	struct mpc_set_gamut_remap_bypass_params
			mpc_set_gamut_remap_bypass_params;
	struct mpc_set_movable_cm_location_params
			mpc_set_movable_cm_location_params;
	struct mpc_program_lut_mode_params mpc_program_lut_mode_params;
	struct mpc_set_output_gamma_params mpc_set_output_gamma_params;
	struct dpp_set_pre_degam_params dpp_set_pre_degam_params;
	struct dpp_program_gamcor_lut_params dpp_program_gamcor_lut_params;
	struct hubp_program_3dlut_fl_config_params
			hubp_program_3dlut_fl_config_params;
	struct hubp_set_3dlut_fl_params hubp_set_3dlut_fl_params;
	struct pmfw_send_and_wait_params pmfw_send_and_wait_params;
};

enum block_sequence_func {
	DMUB_SUBVP_PIPE_CONTROL_LOCK_FAST = 0, /* not used */
	TG_LOCK,
	TG_3DLUT_WA_UNLOCK,
	HUBP_SET_FLIP_CONTROL_GSL,
	HUBP_PROGRAM_TRIPLEBUFFER,
	HUBP_UPDATE_PLANE_ADDR,
	DPP_SET_INPUT_TRANSFER_FUNC,
	DPP_PROGRAM_GAMUT_REMAP,
	HUBP_ENABLE_3DLUT_FL,
	OTG_SETUP_VERTICAL_INTERRUPT,
	HWSS_SETUP_PERIODIC_INTERRUPT,
	HWSS_UPDATE_INFO_FRAME,
	HUBP_SET_DMDATA_ATTRIBUTES,
	OPTC_PROGRAM_MANUAL_TRIGGER,
	DMUB_SEND_DMCUB_CMD,
	LSDMA_SEND_PIO_COPY,
	DPP_SETUP_DPP,
	DPP_PROGRAM_BIAS_AND_SCALE,
	DPP_SET_OUTPUT_TRANSFER_FUNC,
	DPP_SET_HDR_MULTIPLIER,
	DPP_PROGRAM_UPSP,
	MPC_UPDATE_VISUAL_CONFIRM,
	MPC_POWER_ON_MPC_MEM_PWR,
	MPC_SET_OUTPUT_CSC,
	MPC_SET_OCSC_DEFAULT,
	DMUB_SUBVP_SAVE_SURF_ADDR,
	HUBP_WAIT_FOR_DCC_META_PROP,
	DMUB_HW_CONTROL_LOCK_FAST,
	HUBP_PROGRAM_SURFACE_CONFIG,
	HUBP_PROGRAM_MCACHE_ID,
	DPP_PROGRAM_CM_HIST,
	PROGRAM_CURSOR_UPDATE_NOW,
	HUBP_WAIT_PIPE_READ_START,
	OPTC_SET_ODM_COMBINE,
	OPTC_SET_ODM_BYPASS,
	OPP_PIPE_CLOCK_CONTROL,
	OPP_PROGRAM_LEFT_EDGE_EXTRA_PIXEL,
	DCCG_SET_DTO_DSCCLK,
	DSC_SET_CONFIG,
	DSC_ENABLE,
	TG_SET_DSC_CONFIG,
	DSC_DISCONNECT,
	DSC_READ_STATE,
	DSC_ENABLE_WITH_OPP,
	TG_PROGRAM_GLOBAL_SYNC,
	TG_WAIT_FOR_STATE,
	TG_WAIT_FOR_POSITION,
	HUBP_GET_OUTSTANDING_REQ,
	TG_SET_VTG_PARAMS,
	TG_SETUP_VERTICAL_INTERRUPT2,
	HUBP_PROGRAM_DET_SIZE,
	HUBP_PROGRAM_DET_SEGMENTS,
	OPP_SET_DYN_EXPANSION,
	OPP_PROGRAM_FMT,
	OPP_PROGRAM_BIT_DEPTH_REDUCTION,
	OPP_SET_DISP_PATTERN_GENERATOR,
	ABM_SET_PIPE,
	ABM_SET_LEVEL,
	ABM_SET_IMMEDIATE_DISABLE,
	MPC_REMOVE_MPCC,
	DC_SET_OPTIMIZED_REQUIRED,
	HUBP_DISCONNECT,
	HUBBUB_FORCE_PSTATE_CHANGE_CONTROL,
	TG_ENABLE_CRTC,
	TG_SET_GSL,
	TG_SET_GSL_SOURCE_SELECT,
	HUBP_WAIT_FLIP_PENDING,
	TG_WAIT_DOUBLE_BUFFER_PENDING,
	UPDATE_FORCE_PSTATE,
	HUBBUB_APPLY_DEDCN21_147_WA,
	MPC_SET_DWB_MUX,
	MPC_DISABLE_DWB_MUX,
	MCIF_WB_CONFIG_BUF,
	MCIF_WB_CONFIG_ARB,
	MCIF_WB_ENABLE,
	MCIF_WB_DISABLE,
	DWBC_ENABLE,
	DWBC_DISABLE,
	DWBC_UPDATE,
	HUBP_UPDATE_MALL_SEL,
	HUBP_PREPARE_SUBVP_BUFFERING,
	HUBP_SET_BLANK_EN,
	HUBP_DISABLE_CONTROL,
	HUBBUB_SOFT_RESET,
	HUBP_CLK_CNTL,
	HUBP_INIT,
	HUBP_SET_VM_SYSTEM_APERTURE_SETTINGS,
	HUBP_SET_FLIP_INT,
	DPP_DPPCLK_CONTROL,
	DISABLE_PHANTOM_CRTC,
	DSC_PG_STATUS,
	DSC_WAIT_DISCONNECT_PENDING_CLEAR,
	DSC_DISABLE,
	DCCG_SET_REF_DSCCLK,
	DPP_PG_CONTROL,
	HUBP_PG_CONTROL,
	HUBP_RESET,
	DPP_RESET,
	DPP_ROOT_CLOCK_CONTROL,
	DC_IP_REQUEST_STATUS,
	DC_IP_REQUEST_CNTL,
	DCCG_UPDATE_DPP_DTO,
	HUBP_VTG_SEL,
	HUBP_SETUP2,
	HUBP_SETUP,
	HUBP_SET_UNBOUNDED_REQUESTING,
	HUBP_SETUP_INTERDEPENDENT2,
	HUBP_SETUP_INTERDEPENDENT,
	DPP_SET_CURSOR_MATRIX,
	MPC_UPDATE_BLENDING,
	MPC_ASSERT_IDLE_MPCC,
	MPC_INSERT_PLANE,
	DPP_SET_SCALER,
	HUBP_MEM_PROGRAM_VIEWPORT,
	ABORT_CURSOR_OFFLOAD_UPDATE,
	HWSS_BEGIN_CURSOR_OFFLOAD_UPDATE,
	HWSS_COMMIT_CURSOR_OFFLOAD_UPDATE,
	HWSS_UPDATE_CURSOR_OFFLOAD_PIPE,
	DC_SEND_CURSOR_INFO_TO_DMU,
	SET_CURSOR_ATTRIBUTE,
	HUBP_SET_CURSOR_ATTRIBUTES,
	DPP_SET_CURSOR_ATTRIBUTES,
	SET_CURSOR_POSITION,
	SET_CURSOR_SDR_WHITE_LEVEL,
	PROGRAM_OUTPUT_CSC,
	HUBP_SET_LEGACY_TILING_COMPAT_LEVEL,
	HUBP_SET_BLANK,
	PHANTOM_HUBP_POST_ENABLE,
	STREAM_ENC_UPDATE_HDMI_INFO_PACKETS,
	HPO_FRL_STREAM_ENC_UPDATE_HDMI_INFO_PACKETS,
	HPO_DP_STREAM_ENC_UPDATE_DP_INFO_PACKETS_SDP_LINE_NUM,
	HPO_DP_STREAM_ENC_UPDATE_DP_INFO_PACKETS,
	STREAM_ENC_UPDATE_DP_INFO_PACKETS_SDP_LINE_NUM,
	STREAM_ENC_UPDATE_DP_INFO_PACKETS,
	STREAM_ENC_DP_SET_DSC_CONFIG,
	HPO_DP_STREAM_ENC_DP_SET_DSC_PPS_INFO_PACKET,
	STREAM_ENC_DP_SET_DSC_PPS_INFO_PACKET,
	HPO_FRL_STREAM_ENC_SET_DSC_CONFIG,
	LINK_INCREASE_MST_PAYLOAD,
	LINK_REDUCE_MST_PAYLOAD,
	DP_TRACE_SOURCE_SEQUENCE,
	DP_SET_TEST_PATTERN,
	LINK_SET_DPMS_OFF,
	AUDIO_AZ_DISABLE,
	PREPARE_BANDWIDTH,
	LINK_SET_DPMS_ON,
	CLK_MGR_SET_MAX_MEMCLK,
	CLK_MGR_UPDATE_CLOCKS,
	HUBBUB_PROGRAM_WATERMARKS,
	HUBBUB_PROGRAM_ARBITER,
	HUBBUB_PROGRAM_COMPBUF_SEGMENTS,
	HUBBUB_PERFMON_RESET,
	HUBBUB_PERFMON_ARM_OUT_OF_ORDER_BW,
	HUBBUB_PERFMON_START_OUT_OF_ORDER_BW,
	HUBBUB_PERFMON_START_IN_ORDER_BW,
	HUBBUB_PERFMON_START_MEMORY_LATENCIES,
	HUBBUB_PERFMON_START_URGENT_ASSERTION_COUNT,
	HUBBUB_PERFMON_START_URGENT_REQUEST_COUNT,
	HUBBUB_PERFMON_START_URGENT_RAMP_LATENCY,
	HUBBUB_PERFMON_START_PREFETCH_DATA_SIZE,
	HUBBUB_PERFMON_GET_OUT_OF_ORDER_BW,
	HUBBUB_PERFMON_GET_IN_ORDER_BW,
	HUBBUB_PERFMON_GET_MEMORY_LATENCIES,
	HUBBUB_PERFMON_GET_URGENT_ASSERTION_COUNT,
	HUBBUB_PERFMON_GET_URGENT_REQUEST_COUNT,
	HUBBUB_PERFMON_GET_PREFETCH_DATA_SIZE,
	HUBBUB_PERFMON_GET_URGENT_RAMP_LATENCY,
	LEGACY_CLK_MGR_INIT_CLOCKS,
	LEGACY_CLK_MGR_IS_DC_MODE_PRESENT,
	DCCG_INITIALIZE_CLOCKS,
	DMUB_GPINT_SEND_AND_WAIT,
	DMUB_HALT_FW,
	PSP_RELOAD_DMUB_FW,
	OPTC_SET_ODM_MEM_POWER,
	MMHUBBUB_SET_MEM_POWER,
	DCCG_GET_REF_FREQ,
	HUBBUB_GET_DCHUB_REF_FREQ,
	DIO_LINK_ENC_HW_INIT,
	DIO_LINK_ENC_IS_DIG_ENABLED,
	DIO_LINK_ENC_FEC_IS_ACTIVE,
	BIOS_GET_I2C_INFO,
	PG_SET_PLANE_POWER_GATING,
	LINK_BLANK_ALL_DP_DISPLAYS,
	HWSS_ENABLE_ACCELERATED_MODE,
	HWSEQ_INIT_PIPES,
	HUBBUB_ALLOW_SELF_REFRESH_CONTROL,
	CLK_MGR_GET_DISPCLK_FROM_DENTIST,
	LEGACY_CLK_MGR_INITIALIZE_MIN_CLOCKS,
	DMUB_SET_IDLE_OPTIMIZATION,
	EDP_BACKLIGHT_CONTROL,
	HWSEQ_POWER_DOWN,
	EDP_POWER_CONTROL,
	AUDIO_HW_INIT,
	PANEL_CNTL_HW_INIT,
	GPIO_DDC_OPEN,
	ABM_INIT,
	DIO_AFMT_SET_MEM_POWER,
	DCCG_SET_ROOT_CLOCK_GATING,
	DCCG_SET_DCFCLK_GATING,
	HPO_SET_HW_CONTROL,
	HUBBUB_INIT_WATERMARKS,
	LEGACY_CLK_MGR_NOTIFY_WM_RANGES,
	HUBBUB_INIT_CRB,
	HUBBUB_SET_REQUEST_LIMIT,
	BIOS_IS_ACCELERATED_MODE,
	DMUB_FAMS2_UPDATE_CONFIG,
	CLK_MGR_UPDATE_CLOCKS_FOR_STATE,
	TG_ENABLE_OPTC_CLOCK,
	TG_PROGRAM_TIMING,
	TG_SET_H_TIMING_DIV_MANUAL_MODE,
	TG_SET_DRR,
	TG_SET_STATIC_SCREEN_CONTROL,
	TG_SET_OUT_MUX,
	TG_SET_EARLY_CONTROL,
	TG_DISABLE_CRTC,
	TG_WAIT_ODM_DOUBLEBUFFER_PENDING_CLEAR,
	TG_PROGRAM_STEREO,
	OPP_PROGRAM_STEREO,
	OPP_WAIT_FOR_BLANK_COMPLETE,
	DCCG_SET_PIXEL_RATE_DIV,
	DCCG_DISABLE_SYMCLK_SE,
	DCCG_ENABLE_SYMCLK_SE,
	DCCG_SET_DTBCLK_P_SRC,
	CLK_SRC_PROGRAM_PIX_CLK,
	CLK_SRC_POWER_DOWN,
	DIO_LINK_ENC_CONNECT_DIG_BE_TO_FE,
	DIO_LINK_ENC_ENABLE_DP_OUTPUT,
	DIO_LINK_ENC_DISABLE_OUTPUT,
	BIOS_SET_SCRATCH_CRITICAL_STATE,
	TG_WAIT_FOR_ALL_PENDING_UPDATES,
	DC_UDELAY,
	HUBBUB_FORCE_WM_PROPAGATE_TO_PIPES,
	MPC_SET_GAMUT_REMAP_BYPASS,
	MPC_SET_MOVABLE_CM_LOCATION,
	MPC_PROGRAM_LUT_MODE,
	MPC_SET_OUTPUT_GAMMA,
	DPP_SET_PRE_DEGAM,
	DPP_PROGRAM_GAMCOR_LUT,
	HUBP_PROGRAM_3DLUT_FL_CONFIG,
	HUBP_SET_3DLUT_FL,
	PMFW_SEND_MESSAGE_AND_WAIT,
	DMUB_SEND_DMCUB_CMD2,
	PANEL_CNTL_STORE_BACKLIGHT_LEVEL,
	TG_DELAY_CURSOR_UNTIL_VUPDATE,
	MPC_CURSOR_LOCK,
	DMUB_HW_LOCK_MGR_CMD,
	HUBBUB_INIT,
	HUBBUB_GLOBAL_TIMER_ENABLE,
	MPC_INIT,
	FPGA_SET_DTBCLK,
	FPGA_SET_DPREFCLK,
	FPGA_SET_REFCLK,
	TG_ENABLE_RESET_TRIGGER,
	TG_WAIT_FOR_RESET_TRIGGER,
	TG_DISABLE_RESET_TRIGGER,
	OPP_PROGRAM_DPG_DIMENSIONS,
	/* This must be the last value in this enum, add new ones above */
	HWSS_BLOCK_SEQUENCE_FUNC_COUNT
};

struct block_sequence {
	union block_sequence_params params;
	enum block_sequence_func func;
};

struct block_sequence_state {
	struct block_sequence *steps;
	unsigned int *num_steps;
};

#define MAX_HWSS_BLOCK_SEQUENCE_SIZE (HWSS_BLOCK_SEQUENCE_FUNC_COUNT * MAX_PIPES)

struct hw_sequencer_funcs {
	void (*hardware_release)(struct dc *dc);
	/* Embedded Display Related */
	void (*edp_power_control)(struct dc_link *link, bool enable);
	void (*edp_wait_for_hpd_ready)(struct dc_link *link, bool power_up);
	void (*edp_wait_for_T12)(struct dc_link *link);

	/* Pipe Programming Related */
	void (*init_hw)(struct dc *dc);
	void (*power_down_on_boot)(struct dc *dc);
	void (*enable_accelerated_mode)(struct dc *dc,
			struct dc_state *context);
	enum dc_status (*apply_ctx_to_hw)(struct dc *dc,
			struct dc_state *context);
	void (*disable_plane)(struct dc *dc, struct dc_state *state, struct pipe_ctx *pipe_ctx);
	void (*disable_plane_sequence)(struct dc *dc, struct dc_state *state, struct pipe_ctx *pipe_ctx,
		struct block_sequence_state *seq_state);
	void (*disable_pixel_data)(struct dc *dc, struct pipe_ctx *pipe_ctx, bool blank);
	void (*apply_ctx_for_surface)(struct dc *dc,
			const struct dc_stream_state *stream,
			int num_planes, struct dc_state *context);
	void (*program_front_end_for_ctx)(struct dc *dc,
			struct dc_state *context);
	void (*wait_for_pending_cleared)(struct dc *dc,
			struct dc_state *context);
	void (*post_unlock_program_front_end)(struct dc *dc,
			struct dc_state *context);
	void (*update_plane_addr)(const struct dc *dc,
			struct pipe_ctx *pipe_ctx);
	void (*prepare_plane_addr_update)(const struct dc *dc,
			struct pipe_ctx *pipe_ctx,
			struct dc_plane_address *addr_to_program,
			bool *flip_immediate);
	void (*update_dchub)(struct dce_hwseq *hws,
			struct dchub_init_data *dh_data);
	void (*wait_for_mpcc_disconnect)(struct dc *dc,
			struct resource_pool *res_pool,
			struct pipe_ctx *pipe_ctx);
	void (*wait_for_mpcc_disconnect_sequence)(struct dc *dc,
			struct resource_pool *res_pool,
			struct pipe_ctx *pipe_ctx,
			struct block_sequence_state *seq_state);
	void (*edp_backlight_control)(
			struct dc_link *link,
			bool enable);
	void (*program_triplebuffer)(struct hubp *hubp, bool enableTripleBuffer);
	void (*update_pending_status)(struct pipe_ctx *pipe_ctx);
	void (*update_dsc_pg)(struct dc *dc, struct dc_state *context, bool safe_to_disable);
	void (*clear_surface_dcc_and_tiling)(struct pipe_ctx *pipe_ctx, struct dc_plane_state *plane_state, bool clear_tiling);

	/* Pipe Lock Related */
	bool (*build_pipe_control_lock_sequence)(struct dc *dc,
			struct pipe_ctx *pipe, bool lock,
			struct pipe_control_lock_params *params);
	bool (*build_cursor_lock_sequence)(struct dc *dc,
			struct pipe_ctx *pipe, bool lock,
			struct cursor_lock_sequence_params *params);
	void (*tg_lock)(struct tg_lock_params *params);
	void (*interdependent_update_lock)(struct dc *dc,
			struct dc_state *context, bool lock);
	void (*set_flip_control_gsl)(struct pipe_ctx *pipe_ctx,
			bool flip_immediate);
	void (*cursor_lock)(struct dc *dc, struct pipe_ctx *pipe, bool lock);

	/* Timing Related */
	void (*get_position)(struct pipe_ctx **pipe_ctx, int num_pipes,
			struct crtc_position *position);
	int (*get_vupdate_offset_from_vsync)(struct pipe_ctx *pipe_ctx);
	void (*calc_vupdate_position)(
			struct dc *dc,
			struct pipe_ctx *pipe_ctx,
			uint32_t *start_line,
			uint32_t *end_line);
	void (*enable_per_frame_crtc_position_reset)(struct dc *dc,
			int group_size, struct pipe_ctx *grouped_pipes[]);
	void (*enable_timing_synchronization)(struct dc *dc,
			struct dc_state *state,
			int group_index, int group_size,
			struct pipe_ctx *grouped_pipes[]);
	void (*enable_vblanks_synchronization)(struct dc *dc,
			int group_index, int group_size,
			struct pipe_ctx *grouped_pipes[]);
	void (*setup_periodic_interrupt)(struct timing_generator *tg,
			uint32_t start_line,
			uint32_t end_line);
	void (*set_drr)(struct pipe_ctx **pipe_ctx, int num_pipes,
			struct dc_crtc_timing_adjust adjust);
	void (*set_static_screen_control)(struct pipe_ctx **pipe_ctx,
			int num_pipes,
			const struct dc_static_screen_params *events);

	/* Stream Related */
	void (*enable_stream)(struct pipe_ctx *pipe_ctx);
	void (*disable_stream)(struct pipe_ctx *pipe_ctx);
	void (*blank_stream)(struct pipe_ctx *pipe_ctx);
	void (*unblank_stream)(struct pipe_ctx *pipe_ctx,
			struct dc_link_settings *link_settings);

	/* Bandwidth Related */
	void (*prepare_bandwidth)(struct dc *dc, struct dc_state *context);
	void (*prepare_bandwidth_sequence)(struct dc *dc,
			struct dc_state *context,
			struct block_sequence_state *seq_state);
	bool (*update_bandwidth)(struct dc *dc, struct dc_state *context);
	void (*optimize_bandwidth)(struct dc *dc, struct dc_state *context);
	void (*optimize_bandwidth_sequence)(struct dc *dc,
			struct dc_state *context,
			struct block_sequence_state *seq_state);

	/* Infopacket Related */
	void (*set_avmute)(struct pipe_ctx *pipe_ctx, bool enable);
	void (*send_immediate_sdp_message)(
			struct pipe_ctx *pipe_ctx,
			const uint8_t *custom_sdp_message,
			unsigned int sdp_message_size);
	void (*update_info_frame)(struct pipe_ctx *pipe_ctx);
	void (*set_dmdata_attributes)(struct pipe_ctx *pipe);
	void (*program_dmdata_engine)(struct pipe_ctx *pipe_ctx);
	bool (*dmdata_status_done)(struct pipe_ctx *pipe_ctx);

	/* Cursor Related */
	void (*set_cursor_position)(struct hubp *hubp, struct dpp *dpp,
			const struct dc_cursor_position *pos,
			const struct dc_cursor_mi_param *param);
	/* Fallback for DCE */
	void (*set_cursor_position_legacy)(struct pipe_ctx *pipe);
	void (*set_cursor_attribute)(struct pipe_ctx *pipe);
	void (*set_cursor_sdr_white_level)(struct pipe_ctx *pipe);
	void (*abort_cursor_offload_update)(struct dmub_srv *dmub, struct dpp **dpp,
			struct hubp **hubp, uint8_t pipe_count, uint32_t stream_idx);
	void (*begin_cursor_offload_update)(struct dmub_srv *dmub, struct dpp **dpp,
			struct hubp **hubp, uint8_t pipe_count, uint32_t stream_idx);
	void (*commit_cursor_offload_update)(struct dmub_srv *dmub, struct dpp **dpp,
			struct hubp **hubp, uint8_t pipe_count, uint32_t stream_idx);
	void (*update_cursor_offload_pipe)(struct dmub_srv *dmub,
			uint32_t stream_idx,
			uint8_t pipe_idx,
			const struct dpp *dpp,
			const struct hubp *hubp);
	void (*notify_cursor_offload_drr_update)(struct dc *dc, struct dc_state *context,
						 const struct dc_stream_state *stream);
	void (*program_cursor_offload_now)(struct dc_dmub_srv *dc_dmub_srv, uint32_t otg_inst);

	/* Colour Related */
	void (*program_gamut_remap)(struct program_gamut_remap_params *params);
	void (*program_output_csc)(struct dc *dc, struct pipe_ctx *pipe_ctx,
			enum dc_color_space colorspace,
			uint16_t *matrix, int opp_id);
	void (*trigger_3dlut_dma_load)(struct pipe_ctx *pipe_ctx);

	/* VM Related */
	int (*init_sys_ctx)(struct dce_hwseq *hws,
			struct dc *dc,
			struct dc_phy_addr_space_config *pa_config);
	void (*init_vm_ctx)(struct dce_hwseq *hws,
			struct dc *dc,
			struct dc_virtual_addr_space_config *va_config,
			int vmid);

	/* Writeback Related */
	void (*update_writeback)(struct dc *dc,
			struct dc_writeback_info *wb_info,
			struct dc_state *context);
	void (*enable_writeback)(struct dc *dc,
			struct dc_writeback_info *wb_info,
			struct dc_state *context);
	void (*disable_writeback)(struct dc *dc,
			unsigned int dwb_pipe_inst);

	/* Clock Related */
	enum dc_status (*set_clock)(struct dc *dc,
			enum dc_clock_type clock_type,
			uint32_t clk_khz, uint32_t stepping);
	void (*get_clock)(struct dc *dc, enum dc_clock_type clock_type,
			struct dc_clock_config *clock_cfg);
	void (*optimize_pwr_state)(const struct dc *dc,
			struct dc_state *context);
	void (*exit_optimized_pwr_state)(const struct dc *dc,
			struct dc_state *context);
	void (*calculate_pix_rate_divider)(struct dc *dc,
			struct dc_state *context,
			const struct dc_stream_state *stream);

	/* Audio Related */
	void (*enable_audio_stream)(struct pipe_ctx *pipe_ctx);
	void (*disable_audio_stream)(struct pipe_ctx *pipe_ctx);

	/* Stereo 3D Related */
	void (*setup_stereo)(struct pipe_ctx *pipe_ctx, struct dc *dc);

	/* HW State Logging Related */
	void (*log_hw_state)(struct dc *dc, struct dc_log_buffer_ctx *log_ctx);
	void (*log_color_state)(struct dc *dc,
				struct dc_log_buffer_ctx *log_ctx);
	void (*get_hw_state)(struct dc *dc, char *pBuf,
			unsigned int bufSize, unsigned int mask);
	void (*clear_status_bits)(struct dc *dc, unsigned int mask);

	bool (*set_backlight_level)(struct pipe_ctx *pipe_ctx,
		struct set_backlight_level_params *params);

	void (*set_abm_immediate_disable)(struct pipe_ctx *pipe_ctx);

	void (*set_pipe)(struct pipe_ctx *pipe_ctx);

	void (*enable_dp_link_output)(struct dc_link *link,
			const struct link_resource *link_res,
			enum signal_type signal,
			enum clock_source_id clock_source,
			const struct dc_link_settings *link_settings);
	void (*enable_tmds_link_output)(struct dc_link *link,
			const struct link_resource *link_res,
			enum signal_type signal,
			enum clock_source_id clock_source,
			enum dc_color_depth color_depth,
			uint32_t pixel_clock);
	void (*enable_lvds_link_output)(struct dc_link *link,
			const struct link_resource *link_res,
			enum clock_source_id clock_source,
			uint32_t pixel_clock);
	void (*enable_analog_link_output)(struct dc_link *link,
			uint32_t pixel_clock);
	void (*disable_link_output)(struct dc_link *link,
			const struct link_resource *link_res,
			enum signal_type signal);
	bool (*dac_load_detect)(struct dc_link *link);
	void (*prepare_ddc)(struct dc_link *link);

	void (*get_dcc_en_bits)(struct dc *dc, int *dcc_en_bits);

	enum dc_status (*setup_hdmi_frl_link)(
			struct dc_link *link,
			int hpo_inst,
			enum clock_source_id frl_phy_clock_source_id);

	unsigned int (*get_max_dispclk_mhz)(struct dc *dc,
			struct dc_state *context);

	/* Idle Optimization Related */
	bool (*apply_idle_power_optimizations)(struct dc *dc, bool enable);

	bool (*does_plane_fit_in_mall)(struct dc *dc,
			unsigned int pitch,
			unsigned int height,
			enum surface_pixel_format format,
			struct dc_cursor_attributes *cursor_attr);
	void (*commit_subvp_config)(struct dc *dc, struct dc_state *context);
	void (*enable_phantom_streams)(struct dc *dc, struct dc_state *context);
	void (*disable_phantom_streams)(struct dc *dc, struct dc_state *context);
	void (*subvp_pipe_control_lock)(struct dc *dc,
			struct dc_state *context,
			bool lock,
			bool should_lock_all_pipes,
			struct pipe_ctx *top_pipe_to_program,
			bool subvp_prev_use);
	bool (*is_subvp_hw_lock_supported)(const struct dc *dc);

	void (*z10_restore)(const struct dc *dc);
	void (*z10_save_init)(struct dc *dc);
	bool (*is_abm_supported)(struct dc *dc,
			struct dc_state *context, struct dc_stream_state *stream);

	void (*set_disp_pattern_generator)(const struct dc *dc,
			struct pipe_ctx *pipe_ctx,
			enum controller_dp_test_pattern test_pattern,
			enum controller_dp_color_space color_space,
			enum dc_color_depth color_depth,
			const struct tg_color *solid_color,
			int width, int height, int offset);
	void (*blank_phantom)(struct dc *dc,
			struct timing_generator *tg,
			int width,
			int height);
	void (*update_visual_confirm_color)(struct dc *dc,
			struct pipe_ctx *pipe_ctx,
			int mpcc_id);
	void (*update_phantom_vp_position)(struct dc *dc,
			struct dc_state *context,
			struct pipe_ctx *phantom_pipe);
	void (*apply_update_flags_for_phantom)(struct pipe_ctx *phantom_pipe);

	void (*calc_blocks_to_gate)(struct dc *dc, struct dc_state *context,
		struct pg_block_update *update_state);
	void (*calc_blocks_to_ungate)(struct dc *dc, struct dc_state *context,
		struct pg_block_update *update_state);
	void (*hw_block_power_up)(struct dc *dc,
		struct pg_block_update *update_state);
	void (*hw_block_power_down)(struct dc *dc,
		struct pg_block_update *update_state);
	void (*root_clock_control)(struct dc *dc,
		struct pg_block_update *update_state, bool power_on);
	bool (*is_pipe_topology_transition_seamless)(struct dc *dc,
			const struct dc_state *cur_ctx,
			const struct dc_state *new_ctx);
	void (*wait_for_dcc_meta_propagation)(uint32_t delay);
	bool (*dmub_hw_control_lock)(struct dc *dc,
			struct dc_state *context,
			bool lock);
	bool (*fams2_build_update_config)(struct dc *dc,
			struct dc_state *context,
			bool enable,
			struct dc_dmub_fams2_config_data *data);
	bool (*is_dmub_hw_lock_supported)(const struct dc *dc);
	void (*set_long_vtotal)(struct pipe_ctx **pipe_ctx, int num_pipes, uint32_t v_total_min, uint32_t v_total_max);
	void (*program_outstanding_updates)(struct dc *dc,
			struct dc_state *context);
	void (*setup_hpo_hw_control)(const struct dce_hwseq *hws, bool enable);
	void (*wait_for_all_pending_updates)(const struct pipe_ctx *pipe_ctx);
	void (*detect_pipe_changes)(struct dc_state *old_state,
			struct dc_state *new_state,
			struct pipe_ctx *old_pipe,
			struct pipe_ctx *new_pipe);
	void (*enable_plane)(struct dc *dc,
			struct pipe_ctx *pipe_ctx,
			struct dc_state *context);
	void (*enable_plane_sequence)(struct dc *dc,
			struct pipe_ctx *pipe_ctx,
			struct dc_state *context,
			struct block_sequence_state *seq_state);
	void (*update_dchubp_dpp)(struct dc *dc,
			struct pipe_ctx *pipe_ctx,
			struct dc_state *context);
	void (*update_dchubp_dpp_sequence)(struct dc *dc,
			struct pipe_ctx *pipe_ctx,
			struct dc_state *context,
			struct block_sequence_state *seq_state);
	void (*post_unlock_reset_opp)(struct dc *dc,
			struct pipe_ctx *opp_head);
	void (*post_unlock_reset_opp_sequence)(
			struct dc *dc,
			struct pipe_ctx *opp_head,
			struct block_sequence_state *seq_state);
	void (*get_underflow_debug_data)(const struct dc *dc,
			struct timing_generator *tg,
			struct dc_underflow_debug_data *out_data);

	/**
	 * program_perfmon - Program/transition perfmon probes for a commit.
	 * @dc:      DC structure
	 * @context: target state; probes, probe_count, and probe_status are
	 *           read from and written to this object
	 *
	 * Invoked during the execute phase of dc_update_state. The hook resolves
	 * each probe's transition by diffing @context against dc->current_state
	 * and latches MEASURED results into @context->probe_status.
	 */
	void (*program_perfmon)(struct dc *dc, struct dc_state *context);

};

void color_space_to_black_color(
	const struct dc *dc,
	enum dc_color_space colorspace,
	struct tg_color *black_color);

bool hwss_wait_for_blank_complete(
		struct timing_generator *tg);

const uint16_t *find_color_matrix(
		enum dc_color_space color_space,
		uint32_t *array_size);

void get_surface_tile_visual_confirm_color(
		struct pipe_ctx *pipe_ctx,
		struct tg_color *color);
void get_surface_visual_confirm_color(
		const struct pipe_ctx *pipe_ctx,
		struct tg_color *color);

void get_hdr_visual_confirm_color(
		struct pipe_ctx *pipe_ctx,
		struct tg_color *color);
void get_mpctree_visual_confirm_color(
		struct pipe_ctx *pipe_ctx,
		struct tg_color *color);
void get_smartmux_visual_confirm_color(
	struct dc *dc,
	struct tg_color *color);
void get_vabc_visual_confirm_color(
	struct pipe_ctx *pipe_ctx,
	struct tg_color *color);
void get_subvp_visual_confirm_color(
	struct pipe_ctx *pipe_ctx,
	struct tg_color *color);
void get_fams2_visual_confirm_color(
	struct dc *dc,
	struct dc_state *context,
	struct pipe_ctx *pipe_ctx,
	struct tg_color *color);

/* False for modes whose confirm color DMCUB programs, so the driver leaves
 * MPCC_BG alone instead of stomping it. Pass the state being programmed.
 */
bool should_driver_program_visual_confirm(
	const struct dc *dc,
	const struct dc_state *context);

void get_mclk_switch_visual_confirm_color(
		struct pipe_ctx *pipe_ctx,
		struct tg_color *color);

void get_cursor_visual_confirm_color(
		struct pipe_ctx *pipe_ctx,
		struct tg_color *color);

void get_dcc_visual_confirm_color(
	struct dc *dc,
	struct pipe_ctx *pipe_ctx,
	struct tg_color *color);

void get_refresh_rate_confirm_color(
		struct pipe_ctx *pipe_ctx,
		struct tg_color *color);

void set_p_state_switch_method(
		struct dc *dc,
		struct dc_state *context,
		struct pipe_ctx *pipe_ctx);

void set_drr_and_clear_adjust_pending(
		struct pipe_ctx *pipe_ctx,
		struct dc_stream_state *stream,
		struct drr_params *params);

struct dpp_cursor_attributes calc_sdr_cursor_attributes(struct pipe_ctx *pipe_ctx);

void hwss_execute_sequence(struct dc *dc,
		struct block_sequence block_sequence[MAX_HWSS_BLOCK_SEQUENCE_SIZE],
		int num_steps);

void hwss_build_fast_sequence(struct dc *dc,
		struct dc_dmub_cmd *dc_dmub_cmd,
		unsigned int dmub_cmd_count,
		struct block_sequence block_sequence[MAX_HWSS_BLOCK_SEQUENCE_SIZE],
		unsigned int *num_steps,
		struct pipe_ctx *pipe_ctx,
		struct dc_stream_status *stream_status,
		struct dc_state *context);

void hwss_build_full_sequence(struct dc *dc,
	struct block_sequence block_sequence[MAX_HWSS_BLOCK_SEQUENCE_SIZE],
	unsigned int *num_steps,
	struct dc_state *context, bool program_phantom_pipe);

void hwss_build_post_unlock_full_sequence(struct dc *dc,
	struct block_sequence block_sequence[MAX_HWSS_BLOCK_SEQUENCE_SIZE],
	unsigned int *num_steps,
	struct dc_state *context);

void hwss_wait_for_all_blank_complete(struct dc *dc,
		struct dc_state *context);

void hwss_wait_for_odm_update_pending_complete(struct dc *dc,
		struct dc_state *context);

void hwss_restart_otg_for_dp_test_link_retrain(struct dc *dc,
		struct dc_state *context,
		struct pipe_ctx **otg_masters,
		uint8_t otg_master_count,
		bool program_pix_clk,
		struct audio_output *audio_output);

void hwss_wait_for_no_pipes_pending(struct dc *dc,
		struct dc_state *context);

void hwss_reset_unused_det(struct dc *dc,
		struct dc_state *context);

void hwss_wait_for_outstanding_hw_updates(struct dc *dc,
		struct dc_state *dc_context);

void hwss_process_outstanding_hw_updates(struct dc *dc,
		struct dc_state *dc_context);

void hwss_send_dmcub_cmd(union block_sequence_params *params);
void hwss_lsdma_send_pio_copy(union block_sequence_params *params);

void hwss_program_triplebuffer(union block_sequence_params *params);

void hwss_program_manual_trigger(union block_sequence_params *params);

void hwss_setup_dpp(union block_sequence_params *params);

void hwss_program_bias_and_scale(union block_sequence_params *params);

void hwss_program_upsp(union block_sequence_params *params);

void hwss_power_on_mpc_mem_pwr(union block_sequence_params *params);

void hwss_set_output_csc(union block_sequence_params *params);

void hwss_set_ocsc_default(union block_sequence_params *params);

void hwss_subvp_save_surf_addr(union block_sequence_params *params);

void hwss_program_surface_config(union block_sequence_params *params);

void hwss_program_mcache_id_and_split_coordinate(union block_sequence_params *params);

void hwss_program_cm_hist(union block_sequence_params *params);

void hwss_set_odm_combine(union block_sequence_params *params);

void hwss_set_odm_bypass(union block_sequence_params *params);

void hwss_opp_pipe_clock_control(union block_sequence_params *params);

void hwss_opp_program_left_edge_extra_pixel(union block_sequence_params *params);

void hwss_dccg_set_dto_dscclk(union block_sequence_params *params);

void hwss_dsc_set_config(union block_sequence_params *params);

void hwss_dsc_enable(union block_sequence_params *params);

void hwss_tg_set_dsc_config(union block_sequence_params *params);

void hwss_dsc_disconnect(union block_sequence_params *params);

void hwss_dsc_read_state(union block_sequence_params *params);

void hwss_dsc_enable_with_opp(union block_sequence_params *params);

void hwss_stream_enc_update_hdmi_info_packets(union block_sequence_params *params);

void hwss_hpo_frl_stream_enc_update_hdmi_info_packets(union block_sequence_params *params);

void hwss_hpo_dp_stream_enc_update_dp_info_packets_sdp_line_num(union block_sequence_params *params);

void hwss_hpo_dp_stream_enc_update_dp_info_packets(union block_sequence_params *params);

void hwss_stream_enc_update_dp_info_packets_sdp_line_num(union block_sequence_params *params);

void hwss_stream_enc_update_dp_info_packets(union block_sequence_params *params);

void hwss_stream_enc_dp_set_dsc_config(union block_sequence_params *params);

void hwss_hpo_dp_stream_enc_dp_set_dsc_pps_info_packet(union block_sequence_params *params);

void hwss_stream_enc_dp_set_dsc_pps_info_packet(union block_sequence_params *params);

void hwss_hpo_frl_stream_enc_set_dsc_config(union block_sequence_params *params);

void hwss_set_dmdata_attributes(union block_sequence_params *params);

void hwss_dp_trace_source_sequence(union block_sequence_params *params);

void hwss_link_increase_mst_payload(union block_sequence_params *params);

void hwss_link_reduce_mst_payload(union block_sequence_params *params);

void hwss_dp_set_test_pattern(union block_sequence_params *params);

void hwss_link_set_dpms_off(union block_sequence_params *params);

void hwss_audio_az_disable(union block_sequence_params *params);

void hwss_prepare_bandwidth(struct dc *dc, union block_sequence_params *params);

void hwss_link_set_dpms_on(union block_sequence_params *params);

void hwss_tg_program_global_sync(union block_sequence_params *params);

void hwss_tg_wait_for_state(union block_sequence_params *params);

void hwss_tg_wait_for_position(union block_sequence_params *params);

void hwss_hubp_get_outstanding_req(union block_sequence_params *params);

void hwss_tg_set_vtg_params(union block_sequence_params *params);

void hwss_hubp_enable_3dlut_fl(union block_sequence_params *params);

void hwss_update_info_frame(struct dc *dc, union block_sequence_params *params);

void hwss_tg_setup_vertical_interrupt0(union block_sequence_params *params);

void hwss_tg_setup_vertical_interrupt2(union block_sequence_params *params);

void hwss_dpp_set_hdr_multiplier(union block_sequence_params *params);

void hwss_program_det_size(union block_sequence_params *params);

void hwss_program_det_segments(union block_sequence_params *params);

void hwss_opp_set_dyn_expansion(union block_sequence_params *params);

void hwss_opp_program_fmt(union block_sequence_params *params);

void hwss_opp_program_bit_depth_reduction(union block_sequence_params *params);

void hwss_opp_set_disp_pattern_generator(union block_sequence_params *params);

void hwss_abm_set_pipe(union block_sequence_params *params);

void hwss_abm_set_level(union block_sequence_params *params);

void hwss_abm_set_immediate_disable(union block_sequence_params *params);

void hwss_panel_cntl_store_backlight_level(union block_sequence_params *params);

void hwss_mpc_remove_mpcc(union block_sequence_params *params);

bool hwss_dc_set_optimized_required(union block_sequence_params *params);

void hwss_hubp_disconnect(union block_sequence_params *params);

void hwss_hubbub_force_pstate_change_control(union block_sequence_params *params);

void hwss_tg_enable_crtc(union block_sequence_params *params);

void hwss_tg_set_gsl(union block_sequence_params *params);

void hwss_tg_set_gsl_source_select(union block_sequence_params *params);

void hwss_hubp_wait_flip_pending(struct hubp *hubp,
		unsigned int polling_interval_us);

void hwss_tg_wait_double_buffer_pending(union block_sequence_params *params);

void hwss_update_force_pstate(union block_sequence_params *params);

void hwss_hubbub_apply_dedcn21_147_wa(union block_sequence_params *params);

void hwss_mpc_set_dwb_mux(union block_sequence_params *params);

void hwss_mpc_disable_dwb_mux(union block_sequence_params *params);

void hwss_mcif_wb_config_buf(union block_sequence_params *params);

void hwss_mcif_wb_config_arb(union block_sequence_params *params);

void hwss_mcif_wb_enable(union block_sequence_params *params);

void hwss_mcif_wb_disable(union block_sequence_params *params);

void hwss_dwbc_enable(union block_sequence_params *params);

void hwss_dwbc_disable(union block_sequence_params *params);

void hwss_dwbc_update(union block_sequence_params *params);

void hwss_hubp_update_mall_sel(union block_sequence_params *params);

void hwss_hubp_prepare_subvp_buffering(union block_sequence_params *params);

void hwss_hubp_set_blank_en(union block_sequence_params *params);

void hwss_hubp_disable_control(union block_sequence_params *params);

void hwss_hubbub_soft_reset(union block_sequence_params *params);

void hwss_hubbub_perfmon_reset(union block_sequence_params *params);

void hwss_hubbub_perfmon_arm_out_of_order_bw(union block_sequence_params *params);

void hwss_hubbub_perfmon_start_out_of_order_bw(union block_sequence_params *params);

void hwss_hubbub_perfmon_start_in_order_bw(union block_sequence_params *params);

void hwss_hubbub_perfmon_start_memory_latencies(union block_sequence_params *params);

void hwss_hubbub_perfmon_start_urgent_assertion_count(union block_sequence_params *params);

void hwss_hubbub_perfmon_start_urgent_request_count(union block_sequence_params *params);

void hwss_hubbub_perfmon_start_urgent_ramp_latency(union block_sequence_params *params);

void hwss_hubbub_perfmon_start_prefetch_data_size(union block_sequence_params *params);

void hwss_hubbub_perfmon_get_out_of_order_bw(union block_sequence_params *params);

void hwss_hubbub_perfmon_get_in_order_bw(union block_sequence_params *params);

void hwss_hubbub_perfmon_get_memory_latencies(union block_sequence_params *params);

void hwss_hubbub_perfmon_get_urgent_assertion_count(union block_sequence_params *params);

void hwss_hubbub_perfmon_get_urgent_request_count(union block_sequence_params *params);

void hwss_hubbub_perfmon_get_prefetch_data_size(union block_sequence_params *params);

void hwss_hubbub_perfmon_get_urgent_ramp_latency(union block_sequence_params *params);

void hwss_hubp_clk_cntl(union block_sequence_params *params);

void hwss_hubp_init(union block_sequence_params *params);

void hwss_hubp_set_vm_system_aperture_settings(union block_sequence_params *params);

void hwss_hubp_set_flip_int(union block_sequence_params *params);

void hwss_dpp_dppclk_control(union block_sequence_params *params);

void hwss_disable_phantom_crtc(union block_sequence_params *params);

void hwss_dsc_pg_status(union block_sequence_params *params);

void hwss_dsc_wait_disconnect_pending_clear(union block_sequence_params *params);

void hwss_dsc_disable(union block_sequence_params *params);

void hwss_dccg_set_ref_dscclk(union block_sequence_params *params);

void hwss_dpp_pg_control(union block_sequence_params *params);

void hwss_hubp_pg_control(union block_sequence_params *params);

void hwss_hubp_reset(union block_sequence_params *params);

void hwss_dpp_reset(union block_sequence_params *params);

void hwss_dpp_root_clock_control(union block_sequence_params *params);

void hwss_dc_ip_request_status(union block_sequence_params *params);

void hwss_dc_ip_request_cntl(union block_sequence_params *params);

void hwss_dccg_update_dpp_dto(union block_sequence_params *params);

void hwss_hubp_vtg_sel(union block_sequence_params *params);

void hwss_hubp_setup2(union block_sequence_params *params);

void hwss_hubp_setup(union block_sequence_params *params);

void hwss_hubp_set_unbounded_requesting(union block_sequence_params *params);

void hwss_hubp_setup_interdependent2(union block_sequence_params *params);

void hwss_hubp_setup_interdependent(union block_sequence_params *params);

void hwss_dpp_set_cursor_matrix(union block_sequence_params *params);

void hwss_mpc_update_blending(union block_sequence_params *params);

void hwss_mpc_assert_idle_mpcc(union block_sequence_params *params);

void hwss_mpc_insert_plane(union block_sequence_params *params);

void hwss_dpp_set_scaler(union block_sequence_params *params);

void hwss_hubp_mem_program_viewport(union block_sequence_params *params);

void hwss_send_cursor_info_to_dmu(union block_sequence_params *params);

void hwss_set_cursor_attribute(union block_sequence_params *params);

void hwss_hubp_set_cursor_attributes(union block_sequence_params *params);

void hwss_dpp_set_cursor_attributes(union block_sequence_params *params);

void hwss_set_cursor_position(union block_sequence_params *params);

void hwss_program_cursor_position(struct dc *dc, struct pipe_ctx *pipe_ctx);

void hwss_set_cursor_sdr_white_level(union block_sequence_params *params);

void hwss_program_gamut_remap(struct pipe_ctx *pipe_ctx);

void hwss_program_output_csc(union block_sequence_params *params);

void hwss_hubp_set_legacy_tiling_compat_level(union block_sequence_params *params);

void hwss_hubp_set_blank(union block_sequence_params *params);

void hwss_phantom_hubp_post_enable(union block_sequence_params *params);

void hwss_tg_delay_cursor_until_vupdate(union block_sequence_params *params);

void hwss_mpc_cursor_lock(union block_sequence_params *params);

void hwss_dmub_hw_lock_mgr_cmd(union block_sequence_params *params);

void hwss_begin_cursor_offload_update(struct dc *dc, union block_sequence_params *params);

void hwss_commit_cursor_offload_update(struct dc *dc, union block_sequence_params *params);

void hwss_update_cursor_offload_pipe(struct dc *dc, union block_sequence_params *params);

void hwss_abort_cursor_offload_update(struct dc *dc, union block_sequence_params *params);

void hwss_setup_periodic_interrupt(struct dc *dc, struct pipe_ctx *pipe_ctx);

void hwss_hubp_wait_for_dcc_meta_prop(struct dc *dc, struct pipe_ctx *top_pipe_to_program);

void hwss_set_input_transfer_func(struct dc *dc, struct pipe_ctx *pipe_ctx);

void hwss_resolve_set_input_transfer_func_params(struct dc *dc,
		struct pipe_ctx *pipe_ctx,
		struct set_input_transfer_func_params *params);

void hwss_dpp_set_input_transfer_func(union block_sequence_params *params);

void hwss_add_optc_pipe_control_lock(struct block_sequence_state *seq_state,
		struct dc *dc, struct pipe_ctx *pipe_ctx, bool lock);

void hwss_pipe_control_lock(struct dc *dc,
		struct pipe_ctx *pipe_ctx, bool lock);

void hwss_add_hubp_set_flip_control_gsl(struct block_sequence_state *seq_state,
		struct hubp *hubp, bool flip_immediate);

void hwss_add_hubp_program_triplebuffer(struct block_sequence_state *seq_state,
		struct hubp *hubp, bool enableTripleBuffer);

void hwss_add_hubp_update_plane_addr(struct block_sequence_state *seq_state,
		struct dc *dc, struct pipe_ctx *pipe_ctx);

void hwss_add_dpp_set_input_transfer_func(struct block_sequence_state *seq_state,
		const struct set_input_transfer_func_params *params);

void hwss_add_dpp_program_gamut_remap(struct block_sequence_state *seq_state,
		struct pipe_ctx *pipe_ctx);

void hwss_add_dpp_program_bias_and_scale(struct block_sequence_state *seq_state,
		struct dpp *dpp,
		struct dc_plane_state *plane_state);

void hwss_add_optc_program_manual_trigger(struct block_sequence_state *seq_state,
		struct timing_generator *tg);

void hwss_add_dpp_set_output_transfer_func(struct block_sequence_state *seq_state,
		struct dc *dc, struct pipe_ctx *pipe_ctx);

void hwss_set_output_transfer_func(struct dc *dc, struct pipe_ctx *pipe_ctx);

void hwss_add_mpc_update_visual_confirm(struct block_sequence_state *seq_state,
		struct dc *dc, struct pipe_ctx *pipe_ctx, int mpcc_id);

void hwss_add_mpc_power_on_mpc_mem_pwr(struct block_sequence_state *seq_state,
		struct mpc *mpc, int mpcc_id, bool power_on);

void hwss_add_mpc_set_output_csc(struct block_sequence_state *seq_state,
		struct mpc *mpc, int opp_id, const uint16_t *regval, enum mpc_output_csc_mode ocsc_mode);

void hwss_add_mpc_set_ocsc_default(struct block_sequence_state *seq_state,
		struct mpc *mpc, int opp_id, enum dc_color_space colorspace, enum mpc_output_csc_mode ocsc_mode);

void hwss_add_dmub_send_dmcub_cmd(struct block_sequence_state *seq_state,
		struct dc_context *ctx, union dmub_rb_cmd *cmd, enum dm_dmub_wait_type wait_type);

void hwss_add_dmub_subvp_save_surf_addr(struct block_sequence_state *seq_state,
		struct dc_dmub_srv *dc_dmub_srv, struct dc_plane_address *addr, uint8_t subvp_index);

void hwss_add_lsdma_send_pio_copy(struct block_sequence_state *seq_state,
		struct dc_dmub_srv *dc_dmub_srv, uint64_t src_addr, uint64_t dst_addr,
		uint32_t byte_count, uint32_t overlap_disable);
void hwss_add_hubp_wait_pipe_read_start(struct block_sequence_state *seq_state,
		struct hubp *hubp);

void hwss_add_optc_set_odm_combine(struct block_sequence_state *seq_state,
		struct timing_generator *tg, int opp_inst[MAX_PIPES], int opp_head_count,
		int odm_slice_width, int last_odm_slice_width);

void hwss_add_optc_set_odm_bypass(struct block_sequence_state *seq_state,
		struct timing_generator *optc, struct dc_crtc_timing *timing);

void hwss_add_tg_program_global_sync(struct block_sequence_state *seq_state,
		struct timing_generator *tg,
		int vready_offset,
		unsigned int vstartup_lines,
		unsigned int vupdate_offset_pixels,
		unsigned int vupdate_vupdate_width_pixels,
		unsigned int pstate_keepout_start_lines);

void hwss_add_tg_wait_for_state(struct block_sequence_state *seq_state,
		struct timing_generator *tg, enum crtc_state state);

void hwss_add_tg_wait_for_position(struct block_sequence_state *seq_state,
		struct timing_generator *tg, unsigned int line,
		unsigned int window_start, bool *window_valid);

void hwss_add_hubp_get_outstanding_req(struct block_sequence_state *seq_state,
		struct hubp *hubp, uint32_t *status);

void hwss_add_tg_set_vtg_params(struct block_sequence_state *seq_state,
		struct timing_generator *tg, struct dc_crtc_timing *dc_crtc_timing, bool program_fp2);

void hwss_add_vertical_interrupt_setup(struct block_sequence_state *seq_state,
		struct timing_generator *tg, uint32_t start_line, uint32_t end_line);

void hwss_add_tg_setup_vertical_interrupt2(struct block_sequence_state *seq_state,
		struct timing_generator *tg, int start_line);

void hwss_add_dpp_set_hdr_multiplier(struct block_sequence_state *seq_state,
		struct dpp *dpp, uint32_t hw_mult);

void hwss_add_hubp_program_det_size(struct block_sequence_state *seq_state,
		struct hubbub *hubbub, unsigned int hubp_inst, unsigned int det_buffer_size_kb);

void hwss_add_hubp_program_mcache_id(struct block_sequence_state *seq_state,
		struct hubp *hubp, struct dml2_hubp_pipe_mcache_regs *mcache_regs);

void hwss_add_hubbub_force_pstate_change_control(struct block_sequence_state *seq_state,
		struct hubbub *hubbub, bool enable, bool allow);

void hwss_add_hubp_program_det_segments(struct block_sequence_state *seq_state,
		struct hubbub *hubbub, unsigned int hubp_inst, unsigned int det_size);

void hwss_add_opp_set_dyn_expansion(struct block_sequence_state *seq_state,
		struct output_pixel_processor *opp, enum dc_color_space color_sp,
		enum dc_color_depth color_dpth, enum signal_type signal);

void hwss_add_opp_program_fmt(struct block_sequence_state *seq_state,
		struct output_pixel_processor *opp, struct bit_depth_reduction_params *fmt_bit_depth,
		struct clamping_and_pixel_encoding_params *clamping);

bool hwss_add_abm_set_pipe(struct block_sequence_state *seq_state,
		struct pipe_ctx *pipe_ctx);

bool hwss_prepare_abm_set_pipe(const struct pipe_ctx *pipe_ctx,
		struct set_abm_pipe_params *params);

bool hwss_should_skip_abm_immediate_disable(const struct pipe_ctx *pipe_ctx);

void hwss_add_abm_set_level(struct block_sequence_state *seq_state,
		struct abm *abm, uint32_t abm_level);

void hwss_add_tg_enable_crtc(struct block_sequence_state *seq_state,
		struct timing_generator *tg);

void hwss_add_hubp_wait_flip_pending(struct block_sequence_state *seq_state,
		struct hubp *hubp, unsigned int polling_interval_us);

void hwss_add_tg_wait_double_buffer_pending(struct block_sequence_state *seq_state,
		struct timing_generator *tg, unsigned int timeout_us, unsigned int polling_interval_us);

void hwss_add_dccg_set_dto_dscclk(struct block_sequence_state *seq_state,
		struct dccg *dccg, int inst, int num_slices_h);

/* Resolves DSC geometry and driver state for pipe; pass NULL if the caller does not need OPTC parameters. */
bool hwss_prepare_dsc_config_for_pipe(struct pipe_ctx *pipe_ctx, int opp_cnt, uint32_t dsc_padding,
			struct dsc_optc_config *dsc_optc_cfg);

void hwss_add_mpc_remove_mpcc(struct block_sequence_state *seq_state,
		struct mpc *mpc, struct mpc_tree *mpc_tree_params, struct mpcc *mpcc_to_remove);

void hwss_add_hubp_disconnect(struct block_sequence_state *seq_state,
		struct hubp *hubp);

void hwss_add_dsc_enable_with_opp(struct block_sequence_state *seq_state,
		struct pipe_ctx *pipe_ctx);

void hwss_add_dsc_disconnect(struct block_sequence_state *seq_state,
		struct display_stream_compressor *dsc);

void hwss_add_dc_set_optimized_required(struct block_sequence_state *seq_state,
		bool optimized_required);

/* Callers must use hwss_add_abm_immediate_disable_and_store_backlight(): this step alone
 * does not store the backlight level.
 */
bool hwss_add_abm_set_immediate_disable(struct block_sequence_state *seq_state,
		struct pipe_ctx *pipe_ctx);

bool hwss_add_panel_cntl_store_backlight_level(struct block_sequence_state *seq_state,
		struct panel_cntl *panel_cntl);

bool hwss_add_abm_immediate_disable_and_store_backlight(
		struct block_sequence_state *seq_state, struct pipe_ctx *pipe_ctx);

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
		bool disable_dyn_exp_for_test_pattern);

void hwss_add_opp_program_bit_depth_reduction(struct block_sequence_state *seq_state,
		struct output_pixel_processor *opp,
		bool use_default_params,
		struct pipe_ctx *pipe_ctx);

void hwss_add_dpp_program_cm_hist(struct block_sequence_state *seq_state,
		struct dpp *dpp,
		struct cm_hist_control cm_hist_control,
		enum dc_color_space color_space);

bool hwss_add_dc_ip_request_status(struct block_sequence_state *seq_state,
		struct dce_hwseq *hws);

void hwss_add_dc_ip_request_cntl(struct block_sequence_state *seq_state,
		struct dc *dc,
		bool enable);

void hwss_add_dwbc_update(struct block_sequence_state *seq_state,
		struct dwbc *dwb,
		struct dc_dwb_params *dwb_params);

void hwss_add_mcif_wb_config_buf(struct block_sequence_state *seq_state,
		struct mcif_wb *mcif_wb,
		struct mcif_buf_params *mcif_buf_params,
		unsigned int dest_height);

void hwss_add_mcif_wb_config_arb(struct block_sequence_state *seq_state,
		struct mcif_wb *mcif_wb,
		struct mcif_arb_params *mcif_arb_params);

void hwss_add_mcif_wb_enable(struct block_sequence_state *seq_state,
		struct mcif_wb *mcif_wb);

void hwss_add_mcif_wb_disable(struct block_sequence_state *seq_state,
		struct mcif_wb *mcif_wb);

void hwss_add_mpc_set_dwb_mux(struct block_sequence_state *seq_state,
		struct mpc *mpc,
		int dwb_id,
		int mpcc_id);

void hwss_add_mpc_disable_dwb_mux(struct block_sequence_state *seq_state,
		struct mpc *mpc,
		unsigned int dwb_id);

void hwss_add_dwbc_enable(struct block_sequence_state *seq_state,
		struct dwbc *dwb,
		struct dc_dwb_params *dwb_params);

void hwss_add_dwbc_disable(struct block_sequence_state *seq_state,
		struct dwbc *dwb);

void hwss_add_tg_set_gsl(struct block_sequence_state *seq_state,
		struct timing_generator *tg,
		struct gsl_params gsl);

void hwss_add_tg_set_gsl_source_select(struct block_sequence_state *seq_state,
		struct timing_generator *tg,
		int group_idx,
		uint32_t gsl_ready_signal);

void hwss_add_hubp_update_mall_sel(struct block_sequence_state *seq_state,
		struct hubp *hubp,
		uint32_t mall_sel,
		bool cache_cursor);

void hwss_add_hubp_prepare_subvp_buffering(struct block_sequence_state *seq_state,
		struct hubp *hubp,
		bool enable);

void hwss_add_hubp_set_blank_en(struct block_sequence_state *seq_state,
		struct hubp *hubp,
		bool enable);

void hwss_add_hubp_disable_control(struct block_sequence_state *seq_state,
		struct hubp *hubp,
		bool disable);

void hwss_add_hubbub_soft_reset(struct block_sequence_state *seq_state,
		struct hubbub *hubbub,
		bool reset);

void hwss_add_hubbub_perfmon_reset(struct block_sequence_state *seq_state,
		struct hubbub *hubbub);

void hwss_add_hubbub_perfmon_arm_out_of_order_bw(struct block_sequence_state *seq_state,
		struct hubbub *hubbub);

void hwss_add_hubbub_perfmon_start_out_of_order_bw(struct block_sequence_state *seq_state,
		struct hubbub *hubbub);

void hwss_add_hubbub_perfmon_start_in_order_bw(struct block_sequence_state *seq_state,
		struct hubbub *hubbub);

void hwss_add_hubbub_perfmon_start_memory_latencies(struct block_sequence_state *seq_state,
		struct hubbub *hubbub);

void hwss_add_hubbub_perfmon_start_urgent_assertion_count(struct block_sequence_state *seq_state,
		struct hubbub *hubbub);

void hwss_add_hubbub_perfmon_start_urgent_request_count(struct block_sequence_state *seq_state,
		struct hubbub *hubbub);

void hwss_add_hubbub_perfmon_start_urgent_ramp_latency(struct block_sequence_state *seq_state,
		struct hubbub *hubbub,
		const struct hubbub_urgent_latency_params *latency_params);

void hwss_add_hubbub_perfmon_start_prefetch_data_size(struct block_sequence_state *seq_state,
		struct hubbub *hubbub);

void hwss_add_hubbub_perfmon_get_out_of_order_bw(struct block_sequence_state *seq_state,
		struct hubbub *hubbub, uint32_t refclk_mhz,
		uint32_t *bandwidth_mbps, uint32_t *duration_ns);

void hwss_add_hubbub_perfmon_get_in_order_bw(struct block_sequence_state *seq_state,
		struct hubbub *hubbub, uint32_t refclk_mhz, uint32_t min_duration_ns,
		uint32_t *bandwidth_mbps, uint32_t *duration_ns);

void hwss_add_hubbub_perfmon_get_memory_latencies(struct block_sequence_state *seq_state,
		struct hubbub *hubbub, uint32_t refclk_mhz,
		struct dc_probe_latencies *result);

void hwss_add_hubbub_perfmon_get_urgent_assertion_count(struct block_sequence_state *seq_state,
		struct hubbub *hubbub, uint32_t refclk_mhz,
		uint32_t *assertion_count, uint32_t *deassertion_count);

void hwss_add_hubbub_perfmon_get_urgent_request_count(struct block_sequence_state *seq_state,
		struct hubbub *hubbub, uint32_t *request_count);

void hwss_add_hubbub_perfmon_get_prefetch_data_size(struct block_sequence_state *seq_state,
		struct hubbub *hubbub, uint32_t *prefetch_data_size);

void hwss_add_hubbub_perfmon_get_urgent_ramp_latency(struct block_sequence_state *seq_state,
		struct hubbub *hubbub, uint32_t refclk_mhz,
		uint32_t *latency_ns);

void hwss_add_hubp_clk_cntl(struct block_sequence_state *seq_state,
		struct hubp *hubp,
		bool enable);

void hwss_add_dpp_dppclk_control(struct block_sequence_state *seq_state,
		struct dpp *dpp,
		bool dppclk_div,
		bool enable);

void hwss_add_disable_phantom_crtc(struct block_sequence_state *seq_state,
		struct timing_generator *tg);

bool hwss_add_dsc_pg_status(struct block_sequence_state *seq_state,
		struct dce_hwseq *hws,
		struct display_stream_compressor *dsc);

void hwss_add_dsc_wait_disconnect_pending_clear(struct block_sequence_state *seq_state,
		struct display_stream_compressor *dsc);

void hwss_add_dsc_disable(struct block_sequence_state *seq_state,
		struct display_stream_compressor *dsc);

void hwss_add_dccg_set_ref_dscclk(struct block_sequence_state *seq_state,
		struct dccg *dccg,
		const struct display_stream_compressor *dsc);

bool hwss_is_dpp_root_clock_control_allowed(struct dce_hwseq *hws, bool clock_on);

void hwss_add_dpp_root_clock_control(struct block_sequence_state *seq_state,
		struct dce_hwseq *hws,
		unsigned int dpp_inst,
		bool clock_on);

void hwss_add_dpp_pg_control(struct block_sequence_state *seq_state,
		struct dce_hwseq *hws,
		struct dpp *dpp,
		bool power_on,
		bool disable_power_gate);

void hwss_add_hubp_pg_control(struct block_sequence_state *seq_state,
		struct dce_hwseq *hws,
		unsigned int hubp_inst,
		bool power_on,
		bool disable_power_gate,
		bool ignore_pg);

void hwss_add_hubp_set_blank(struct block_sequence_state *seq_state,
		struct hubp *hubp,
		bool blank);

void hwss_add_hubp_init(struct block_sequence_state *seq_state,
		struct hubp *hubp);

void hwss_add_hubp_reset(struct block_sequence_state *seq_state,
		struct hubp *hubp);

void hwss_add_dpp_reset(struct block_sequence_state *seq_state,
		struct dpp *dpp);

void hwss_add_opp_pipe_clock_control(struct block_sequence_state *seq_state,
		struct output_pixel_processor *opp,
		bool enable);

void hwss_add_hubp_set_vm_system_aperture_settings(struct block_sequence_state *seq_state,
		struct hubp *hubp,
		uint64_t sys_default,
		uint64_t sys_low,
		uint64_t sys_high);

void hwss_add_hubp_set_flip_int(struct block_sequence_state *seq_state,
		struct hubp *hubp);

void hwss_add_dccg_update_dpp_dto(struct block_sequence_state *seq_state,
		struct dccg *dccg,
		int dpp_inst,
		int dppclk_khz);

void hwss_add_hubp_vtg_sel(struct block_sequence_state *seq_state,
		struct hubp *hubp,
		uint32_t otg_inst);

void hwss_add_hubp_setup2(struct block_sequence_state *seq_state,
		struct hubp *hubp,
		struct dml2_dchub_per_pipe_register_set *hubp_regs,
		union dml2_global_sync_programming *global_sync,
		struct dc_crtc_timing *timing);

void hwss_add_hubp_setup(struct block_sequence_state *seq_state,
		struct hubp *hubp,
		struct _vcs_dpi_display_dlg_regs_st *dlg_regs,
		struct _vcs_dpi_display_ttu_regs_st *ttu_regs,
		struct _vcs_dpi_display_rq_regs_st *rq_regs,
		struct _vcs_dpi_display_pipe_dest_params_st *pipe_dest);

void hwss_add_hubp_set_unbounded_requesting(struct block_sequence_state *seq_state,
		struct hubp *hubp,
		bool unbounded_req);

void hwss_add_hubp_setup_interdependent2(struct block_sequence_state *seq_state,
		struct hubp *hubp,
		struct dml2_dchub_per_pipe_register_set *hubp_regs);

void hwss_add_hubp_setup_interdependent(struct block_sequence_state *seq_state,
		struct hubp *hubp,
		struct _vcs_dpi_display_dlg_regs_st *dlg_regs,
		struct _vcs_dpi_display_ttu_regs_st *ttu_regs);
void hwss_add_hubp_program_surface_config(struct block_sequence_state *seq_state,
		struct hubp *hubp,
		enum surface_pixel_format format,
		struct dc_tiling_info *tiling_info,
		struct plane_size plane_size,
		enum dc_rotation_angle rotation,
		struct dc_plane_dcc_param *dcc,
		bool horizontal_mirror,
		int compat_level);

void hwss_add_dpp_setup_dpp(struct block_sequence_state *seq_state,
		struct dpp *dpp,
		struct dc_plane_state *plane_state);

void hwss_add_dpp_set_cursor_matrix(struct block_sequence_state *seq_state,
		struct dpp *dpp,
		enum dc_color_space color_space,
		struct dc_csc_transform *cursor_csc_color_matrix);

void hwss_add_mpc_update_blending(struct block_sequence_state *seq_state,
		struct mpc *mpc,
		struct mpcc_blnd_cfg blnd_cfg,
		int mpcc_id);

void hwss_add_mpc_assert_idle_mpcc(struct block_sequence_state *seq_state,
		struct mpc *mpc,
		int mpcc_id);

void hwss_add_mpc_insert_plane(struct block_sequence_state *seq_state,
		struct mpc *mpc,
		struct mpc_tree *mpc_tree_params,
		struct mpcc_blnd_cfg blnd_cfg,
		struct mpcc_sm_cfg *sm_cfg,
		struct mpcc *insert_above_mpcc,
		int dpp_id,
		int mpcc_id);

void hwss_add_dpp_set_scaler(struct block_sequence_state *seq_state,
		struct dpp *dpp,
		const struct scaler_data *scl_data);

void hwss_add_dpp_program_upsp(struct block_sequence_state *seq_state,
		struct dpp *dpp,
		const struct dscl_prog_data *dscl_prog_data);

void hwss_add_hubp_mem_program_viewport(struct block_sequence_state *seq_state,
		struct hubp *hubp,
		const struct rect *viewport,
		const struct rect *viewport_c);

void hwss_add_abort_cursor_offload_update(struct block_sequence_state *seq_state,
		struct dc *dc,
		struct pipe_ctx *pipe_ctx);

void hwss_add_set_cursor_attribute(struct block_sequence_state *seq_state,
		struct dc *dc,
		struct pipe_ctx *pipe_ctx);

void hwss_add_hubp_set_cursor_attributes(struct block_sequence_state *seq_state,
		struct hubp *hubp,
		const struct dc_cursor_attributes *attributes);

void hwss_add_dpp_set_cursor_attributes(struct block_sequence_state *seq_state,
		struct dpp *dpp,
		struct dc_cursor_attributes *attributes);

void hwss_add_set_cursor_position(struct block_sequence_state *seq_state,
		struct dc *dc,
		struct pipe_ctx *pipe_ctx);

void hwss_add_set_cursor_sdr_white_level(struct block_sequence_state *seq_state,
		struct pipe_ctx *pipe_ctx);

void hwss_add_program_output_csc(struct block_sequence_state *seq_state,
		struct dc *dc,
		struct pipe_ctx *pipe_ctx,
		enum dc_color_space colorspace,
		uint16_t *matrix,
		int opp_id);

void hwss_add_phantom_hubp_post_enable(struct block_sequence_state *seq_state,
		struct hubp *hubp);

void hwss_add_update_force_pstate(struct block_sequence_state *seq_state,
		struct dc *dc,
		struct dc_state *context);

void hwss_add_hubbub_apply_dedcn21_147_wa(struct block_sequence_state *seq_state,
		struct hubbub *hubbub);

void hwss_add_tg_set_dsc_config(struct block_sequence_state *seq_state,
		struct timing_generator *tg,
		const struct dsc_optc_config *dsc_optc_cfg,
		bool enable);

void hwss_add_opp_program_left_edge_extra_pixel(struct block_sequence_state *seq_state,
		struct output_pixel_processor *opp,
		enum dc_pixel_encoding pixel_encoding,
		bool is_otg_master);

void hwss_add_hubp_enable_3dlut_fl(struct block_sequence_state *seq_state,
		struct hubp *hubp);

uint8_t hwss_build_cursor_offload_pipe_list(struct pipe_ctx *pipe_ctx,
		struct dpp **dpp,
		struct hubp **hubp);

void hwss_add_begin_cursor_offload_update(struct block_sequence_state *seq_state,
		struct dc *dc,
		struct pipe_ctx *pipe_ctx);

void hwss_add_cursor_lock(struct block_sequence_state *seq_state,
		struct dc *dc,
		struct pipe_ctx *pipe_ctx,
		bool lock);

void hwss_add_tg_delay_cursor_until_vupdate(struct block_sequence_state *seq_state,
		const struct tg_delay_cursor_until_vupdate_params *params);

void hwss_add_mpc_cursor_lock(struct block_sequence_state *seq_state,
		const struct mpc_cursor_lock_params *params);

void hwss_add_dmub_hw_lock_mgr_cmd(struct block_sequence_state *seq_state,
		const struct dmub_hw_lock_mgr_cmd_params *params);

void hwss_add_send_update_cursor_info_to_dmu(struct block_sequence_state *seq_state,
		struct pipe_ctx *pipe_ctx);

void hwss_add_update_cursor_offload_pipe(struct block_sequence_state *seq_state,
		struct dc *dc,
		struct pipe_ctx *pipe_ctx);

void hwss_add_commit_cursor_offload_update(struct block_sequence_state *seq_state,
		struct dc *dc,
		struct pipe_ctx *pipe_ctx);

void hwss_add_program_cursor_update_now(struct block_sequence_state *seq_state,
		struct dc_dmub_srv *dmub_srv,
		uint32_t otg_inst);

void hwss_add_stream_enc_update_hdmi_info_packets(struct block_sequence_state *seq_state,
		struct pipe_ctx *pipe_ctx);

void hwss_add_hpo_frl_stream_enc_update_hdmi_info_packets(struct block_sequence_state *seq_state,
		struct pipe_ctx *pipe_ctx);

void hwss_add_hpo_dp_stream_enc_update_dp_info_packets_sdp_line_num(struct block_sequence_state *seq_state,
		struct pipe_ctx *pipe_ctx);

void hwss_add_hpo_dp_stream_enc_update_dp_info_packets(struct block_sequence_state *seq_state,
		struct pipe_ctx *pipe_ctx);

void hwss_add_stream_enc_update_dp_info_packets_sdp_line_num(struct block_sequence_state *seq_state,
		struct pipe_ctx *pipe_ctx);

void hwss_add_stream_enc_update_dp_info_packets(struct block_sequence_state *seq_state,
		struct pipe_ctx *pipe_ctx);

bool hwss_add_dsc_set_config(struct block_sequence_state *seq_state,
		struct display_stream_compressor *dsc);

/* Composes DSC sub-sequence (prepare, set config, enable with OPP) for a pipe. */
bool hwss_add_dsc_sequence_for_pipe(struct block_sequence_state *seq_state,
		struct pipe_ctx *pipe_ctx, int opp_cnt, uint32_t dsc_padding,
		struct dsc_optc_config *dsc_optc_cfg);

/* Composes full DSC sequence (DCCG DTO clocks, DSC, OPP, TG) for a stream. */
bool hwss_add_dsc_sequence_for_stream(struct block_sequence_state *seq_state,
		struct pipe_ctx *pipe_ctx, uint32_t dsc_padding,
		struct dsc_optc_config *dsc_optc_cfg);

void hwss_add_stream_enc_dp_set_dsc_config(struct block_sequence_state *seq_state,
		struct stream_encoder *stream_enc,
		const struct dsc_optc_config *dsc_optc_cfg);

void hwss_add_hpo_dp_stream_enc_dp_set_dsc_pps_info_packet(struct block_sequence_state *seq_state,
		struct hpo_dp_stream_encoder *hpo_dp_stream_enc,
		bool immediate_update,
		uint8_t *dsc_packed_pps,
		bool pps_sdp_stream);

void hwss_add_stream_enc_dp_set_dsc_pps_info_packet(struct block_sequence_state *seq_state,
		struct stream_encoder *stream_enc,
		bool immediate_update,
		uint8_t *dsc_packed_pps,
		bool pps_sdp_stream);

void hwss_add_hpo_frl_stream_enc_set_dsc_config(struct block_sequence_state *seq_state,
		struct hpo_frl_stream_encoder *hpo_frl_stream_enc,
		const struct dc_crtc_timing *timing,
		uint8_t *dsc_packed_pps);

void hwss_add_setup_periodic_interrupt(struct block_sequence_state *seq_state,
		struct dc *dc,
		struct pipe_ctx *pipe_ctx);

void hwss_add_dp_trace_source_sequence(struct block_sequence_state *seq_state,
		struct dc_link *link,
		enum dpcd_source_sequence source);

void hwss_add_set_dmdata_attributes(struct block_sequence_state *seq_state,
		struct pipe_ctx *pipe_ctx);

void hwss_add_link_increase_mst_payload(struct block_sequence_state *seq_state,
		struct pipe_ctx *pipe_ctx,
		uint32_t mst_stream_bw);

void hwss_add_link_reduce_mst_payload(struct block_sequence_state *seq_state,
		struct pipe_ctx *pipe_ctx,
		uint32_t mst_stream_bw);

void hwss_add_dp_set_test_pattern(struct block_sequence_state *seq_state,
		struct dc_link *link,
		enum dp_test_pattern test_pattern,
		enum dp_test_pattern_color_space test_pattern_color_space,
		const struct link_training_settings *p_link_settings,
		const unsigned char *p_custom_pattern,
		unsigned int cust_pattern_size);

void hwss_add_link_set_dpms_off(struct block_sequence_state *seq_state,
		struct pipe_ctx *pipe_ctx);

bool hwss_add_audio_az_disable(struct block_sequence_state *seq_state,
		struct audio *audio);

void hwss_add_prepare_bandwidth(struct block_sequence_state *seq_state,
		struct dc *dc,
		struct dc_state *context);

void hwss_add_link_set_dpms_on(struct block_sequence_state *seq_state,
		struct dc_state *state,
		struct pipe_ctx *pipe_ctx);

/* Clock manager BLS executor functions */
void hwss_clk_mgr_set_max_memclk(union block_sequence_params *params);
void hwss_clk_mgr_update_clocks(union block_sequence_params *params);

bool hwss_hubbub_program_watermarks(union block_sequence_params *params);

bool hwss_hubbub_program_arbiter(union block_sequence_params *params);

void hwss_hubbub_program_compbuf_segments(union block_sequence_params *params);

/* Clock manager BLS add-helper functions */
void hwss_add_clk_mgr_set_max_memclk(struct block_sequence_state *seq_state,
		struct clk_mgr *clk_mgr,
		unsigned int memclk_mhz);

void hwss_add_clk_mgr_update_clocks(struct block_sequence_state *seq_state,
		struct clk_mgr *clk_mgr);

struct hubbub_program_watermarks_params hwss_prepare_hubbub_program_watermarks(
		const struct dc *dc,
		struct hubbub *hubbub,
		union dcn_watermark_set *watermarks,
		unsigned int refclk_mhz,
		bool safe_to_lower);

void hwss_add_hubbub_program_watermarks(struct block_sequence_state *seq_state,
		const struct dc *dc,
		struct hubbub *hubbub,
		union dcn_watermark_set *watermarks,
		unsigned int refclk_mhz,
		bool safe_to_lower);

struct hubbub_program_arbiter_params hwss_prepare_hubbub_program_arbiter(
		struct hubbub *hubbub,
		const struct dml2_display_arb_regs *arb_regs,
		bool safe_to_lower);

void hwss_add_hubbub_program_arbiter(struct block_sequence_state *seq_state,
		struct hubbub *hubbub,
		const struct dml2_display_arb_regs *arb_regs,
		bool safe_to_lower);

void hwss_add_hubbub_program_compbuf_segments(struct block_sequence_state *seq_state,
		struct hubbub *hubbub,
		unsigned int compbuf_size,
		bool safe_to_lower);

void hwss_dmub_hw_control_lock_fast(union block_sequence_params *params);
void hwss_add_dmub_hw_control_lock_fast(struct block_sequence_state *seq_state,
		struct dc *dc, bool lock);

void hwss_dmub_fams2_update_config(union block_sequence_params *params);
void hwss_add_dmub_fams2_update_config(struct block_sequence_state *seq_state,
		struct dc *dc, struct dc_state *context, bool enable);

#endif /* __DC_HW_SEQUENCER_H__ */
