/*
 * Copyright 2018 Advanced Micro Devices, Inc.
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

#ifndef _DMUB_DC_SRV_H_
#define _DMUB_DC_SRV_H_

#include "dm_services_types.h"
#include "dmub/dmub_srv.h"

#define DMUB_CMD_DEFAULT_MAX_WAIT_US 500000

struct dmub_srv;
struct dc;
struct dc_context;
struct pipe_ctx;
struct hubp;
struct dpp;
struct dc_crtc_timing_adjust;
struct dc_crtc_timing;
struct dc_state;
struct dc_surface_update;

struct dc_dmub_srv {
	struct dmub_srv *dmub;

	struct dc_context *ctx;
	void *dm;

	int32_t idle_exit_counter;
	union dmub_shared_state_ips_driver_signals driver_signals;
	bool idle_allowed;
	bool needs_idle_wake;
	bool cursor_offload_enabled;
	bool disable_timeout;
	bool enable_dmu_recovery;
};

bool dc_dmub_srv_wait_for_pending(struct dc_dmub_srv *dc_dmub_srv);

bool dc_dmub_srv_optimized_init_done(struct dc_dmub_srv *dc_dmub_srv);

bool dc_dmub_srv_cmd_list_queue_execute(struct dc_dmub_srv *dc_dmub_srv,
		unsigned int count,
		const union dmub_rb_cmd *cmd_list);

bool dc_dmub_srv_cmd_list_queue_execute_timeout(struct dc_dmub_srv *dc_dmub_srv,
		unsigned int count,
		const union dmub_rb_cmd *cmd_list,
		unsigned int timeout_us);

bool dc_dmub_srv_wait_for_idle(struct dc_dmub_srv *dc_dmub_srv,
		enum dm_dmub_wait_type wait_type,
		union dmub_rb_cmd *cmd_list,
		unsigned int timeout_us);

bool dc_dmub_srv_cmd_run(struct dc_dmub_srv *dc_dmub_srv, union dmub_rb_cmd *cmd, enum dm_dmub_wait_type wait_type);

bool dc_dmub_srv_cmd_run_list(struct dc_dmub_srv *dc_dmub_srv, unsigned int count, union dmub_rb_cmd *cmd_list, enum dm_dmub_wait_type wait_type);

bool dc_dmub_srv_notify_stream_mask(struct dc_dmub_srv *dc_dmub_srv,
				   unsigned int stream_mask);

bool dc_dmub_srv_is_restore_required(struct dc_dmub_srv *dc_dmub_srv);

bool dc_dmub_srv_get_dmub_outbox0_msg(const struct dc *dc, struct dmcub_trace_buf_entry *entry);

void dc_dmub_trace_event_control(struct dc *dc, bool enable);

void dc_dmub_srv_drr_update_cmd(struct dc *dc, uint32_t tg_inst, uint32_t vtotal_min, uint32_t vtotal_max);

void dc_dmub_srv_set_drr_manual_trigger_cmd(struct dc *dc, uint32_t tg_inst);
bool dc_dmub_srv_p_state_delegate(struct dc *dc, bool enable_pstate, struct dc_state *context);

void dc_dmub_srv_query_caps_cmd(struct dc_dmub_srv *dc_dmub_srv);
void dc_dmub_srv_get_visual_confirm_color_cmd(struct dc *dc, struct pipe_ctx *pipe_ctx);
void dc_dmub_srv_clear_inbox0_ack(struct dc_dmub_srv *dmub_srv);
void dc_dmub_srv_wait_for_inbox0_ack(struct dc_dmub_srv *dmub_srv);
void dc_dmub_srv_send_inbox0_cmd(struct dc_dmub_srv *dmub_srv, union dmub_inbox0_data_register data);

bool dc_dmub_srv_get_diagnostic_data(struct dc_dmub_srv *dc_dmub_srv);

void dc_dmub_setup_subvp_dmub_command(struct dc *dc, struct dc_state *context, bool enable);
void dc_dmub_srv_log_diagnostic_data(struct dc_dmub_srv *dc_dmub_srv);

bool dc_dmub_should_update_cursor_data(struct pipe_ctx *pipe_ctx);
void dc_send_update_cursor_info_to_dmu(const struct dc_context *ctx, uint8_t pipe_idx,
		struct hubp *hubp, struct dpp *dpp, uint8_t otg_inst, uint8_t panel_inst);
bool dc_dmub_check_min_version(struct dmub_srv *srv);

void dc_dmub_srv_enable_dpia_trace(const struct dc *dc);
void dc_dmub_srv_subvp_save_surf_addr(const struct dc_dmub_srv *dc_dmub_srv, const struct dc_plane_address *addr, uint8_t subvp_index);

bool dc_dmub_srv_is_hw_pwr_up(struct dc_dmub_srv *dc_dmub_srv, bool wait);

void dc_dmub_srv_apply_idle_power_optimizations(const struct dc *dc, bool allow_idle);

/**
 * dc_dmub_srv_set_power_state() - Sets the power state for DMUB service.
 *
 * Controls whether messaging the DMCUB or interfacing with it via HW register
 * interaction is permittable.
 *
 * @dc_dmub_srv - The DC DMUB service pointer
 * @power_state - the DC power state
 */
void dc_dmub_srv_set_power_state(struct dc_dmub_srv *dc_dmub_srv, enum dc_acpi_cm_power_state power_state);

/**
 * dc_dmub_srv_notify_fw_dc_power_state() - Notifies firmware of the DC power state.
 *
 * Differs from dc_dmub_srv_set_power_state in that it needs to access HW in order
 * to message DMCUB of the state transition. Should come after the D0 exit and
 * before D3 set power state.
 *
 * @dc_dmub_srv - The DC DMUB service pointer
 * @power_state - the DC power state
 */
void dc_dmub_srv_notify_fw_dc_power_state(struct dc_dmub_srv *dc_dmub_srv,
					  enum dc_acpi_cm_power_state power_state);

/**
 * @dc_dmub_srv_should_detect() - Checks if link detection is required.
 *
 * While in idle power states we may need driver to manually redetect in
 * the case of a missing hotplug. Should be called from a polling timer.
 *
 * Return: true if redetection is required.
 */
bool dc_dmub_srv_should_detect(struct dc_dmub_srv *dc_dmub_srv);

/**
 * dc_wake_and_execute_dmub_cmd() - Wrapper for DMUB command execution.
 *
 * Refer to dc_wake_and_execute_dmub_cmd_list() for usage and limitations,
 * This function is a convenience wrapper for a single command execution.
 *
 * @ctx: DC context
 * @cmd: The command to send/receive
 * @wait_type: The wait behavior for the execution
 *
 * Return: true on command submission success, false otherwise
 */
bool dc_wake_and_execute_dmub_cmd(const struct dc_context *ctx, union dmub_rb_cmd *cmd,
				  enum dm_dmub_wait_type wait_type);

/**
 * dc_wake_and_execute_dmub_cmd_list() - Wrapper for DMUB command list execution.
 *
 * If the DMCUB hardware was asleep then it wakes the DMUB before
 * executing the command and attempts to re-enter if the command
 * submission was successful.
 *
 * This should be the preferred command submission interface provided
 * the DC lock is acquired.
 *
 * Entry/exit out of idle power optimizations would need to be
 * manually performed otherwise through dc_allow_idle_optimizations().
 *
 * @ctx: DC context
 * @count: Number of commands to send/receive
 * @cmd: Array of commands to send
 * @wait_type: The wait behavior for the execution
 *
 * Return: true on command submission success, false otherwise
 */
bool dc_wake_and_execute_dmub_cmd_list(const struct dc_context *ctx, unsigned int count,
				       union dmub_rb_cmd *cmd, enum dm_dmub_wait_type wait_type);

/**
 * dc_wake_and_execute_gpint()
 *
 * @ctx: DC context
 * @command_code: The command ID to send to DMCUB
 * @param: The parameter to message DMCUB
 * @response: Optional response out value - may be NULL.
 * @wait_type: The wait behavior for the execution
 */
bool dc_wake_and_execute_gpint(const struct dc_context *ctx, enum dmub_gpint_command command_code,
			       uint16_t param, uint32_t *response, enum dm_dmub_wait_type wait_type);

/**
 * struct dc_dmub_fams2_config_data - Inputs of the FAMS2 config command.
 *
 * Filled by the caller from dc and dc_state, so that
 * dc_dmub_srv_fams2_update_config() needs neither of them.
 * Note: The stream arrays point into dc_state to keep union block_sequence_params
 * small; dc_state must outlive the command.
 */
struct dc_dmub_fams2_config_data {
	unsigned int fams_version_major;
	union dmub_fams2_global_feature_config features;
	bool imm_restore_drr;
	bool visual_confirm;
	bool enable;
	struct dmub_cmd_fams2_global_config global;
	const union dmub_cmd_fams2_config *stream_base;
	const union dmub_cmd_fams2_config *stream_sub;
	const union dmub_fams2_stream_static_sub_state_v2 *stream_sub_v2;
};

void dc_dmub_srv_fams2_update_config(struct dc_dmub_srv *dc_dmub_srv,
		const struct dc_dmub_fams2_config_data *data);
void dc_dmub_srv_fams2_drr_update(struct dc *dc,
		uint32_t tg_inst,
		uint32_t vtotal_min,
		uint32_t vtotal_max,
		uint32_t vtotal_mid,
		uint32_t vtotal_mid_frame_num,
		bool program_manual_trigger);
void dc_dmub_srv_fams2_passthrough_flip(
		struct dc *dc,
		struct dc_state *state,
		struct dc_stream_state *stream,
		struct dc_surface_update *srf_updates,
		int surface_count);

bool dmub_lsdma_init(struct dc_dmub_srv *dc_dmub_srv);

struct lsdma_linear_copy_params {
	uint32_t src_lo;
	uint32_t src_hi;

	uint32_t dst_lo;
	uint32_t dst_hi;

	uint32_t count            : 30;
	uint32_t read_compress    : 2;

	uint32_t tmz              : 4;
	uint32_t cache_policy_src : 3;
	uint32_t cache_policy_dst : 3;
	uint32_t data_format      : 6;
	uint32_t num_type         : 3;
	uint32_t write_compress   : 2;
	uint32_t max_com          : 2;
	uint32_t max_uncom        : 1;
	uint32_t reserved0        : 8;
};

bool dmub_lsdma_send_linear_copy_command(
	struct dc_dmub_srv *dc_dmub_srv,
	struct lsdma_linear_copy_params copy_data);

struct lsdma_linear_sub_window_copy_params {
	uint32_t src_lo;
	uint32_t src_hi;

	uint32_t dst_lo;
	uint32_t dst_hi;

	uint32_t src_x        : 16;
	uint32_t src_y        : 16;

	uint32_t dst_x        : 16;
	uint32_t dst_y        : 16;

	uint32_t rect_x       : 16;
	uint32_t rect_y       : 16;

	uint32_t src_pitch    : 16;
	uint32_t dst_pitch    : 16;

	uint32_t src_slice_pitch;
	uint32_t dst_slice_pitch;

	uint32_t tmz              : 4;
	uint32_t element_size     : 3;
	uint32_t src_cache_policy : 3;
	uint32_t dst_cache_policy : 3;
	uint32_t data_format      : 6;
	uint32_t num_type         : 3;
	uint32_t read_compress    : 2;
	uint32_t write_compress   : 2;
	uint32_t max_com          : 2;
	uint32_t max_uncom        : 1;
	uint32_t reserved0        : 3;
};

bool dmub_lsdma_send_linear_sub_window_copy_command(
	struct dc_dmub_srv *dc_dmub_srv,
	struct lsdma_linear_sub_window_copy_params copy_data
);
bool dmub_lsdma_send_pio_copy_command(
	struct dc_dmub_srv *dc_dmub_srv,
	uint64_t src_addr,
	uint64_t dst_addr,
	uint32_t byte_count,
	uint32_t overlap_disable);
bool dmub_lsdma_send_pio_constfill_command(
	struct dc_dmub_srv *dc_dmub_srv,
	uint64_t dst_addr,
	uint32_t byte_count,
	uint32_t data);

struct lsdma_send_tiled_to_tiled_copy_command_params {
	uint64_t src_addr;
	uint64_t dst_addr;

	uint32_t src_x            : 16;
	uint32_t src_y            : 16;

	uint32_t dst_x            : 16;
	uint32_t dst_y            : 16;

	uint32_t src_width        : 16;
	uint32_t dst_width        : 16;

	uint32_t rect_x           : 16;
	uint32_t rect_y           : 16;

	uint32_t src_height       : 16;
	uint32_t dst_height       : 16;

	uint32_t data_format      : 6;
	uint32_t swizzle_mode     : 5;
	uint32_t element_size     : 3;
	uint32_t dcc              : 1;
	uint32_t tmz              : 4;
	uint32_t read_compress    : 2;
	uint32_t write_compress   : 2;
	uint32_t max_com          : 2;
	uint32_t max_uncom        : 1;
	uint32_t src_cache_policy : 3;
	uint32_t dst_cache_policy : 3;
};

bool dmub_lsdma_send_tiled_to_tiled_copy_command(
	struct dc_dmub_srv *dc_dmub_srv,
	struct lsdma_send_tiled_to_tiled_copy_command_params params);
bool dmub_lsdma_send_poll_reg_write_command(struct dc_dmub_srv *dc_dmub_srv, uint32_t reg_addr, uint32_t reg_data);

/**
 * struct ips_residency_info - struct containing info from dmub_ips_residency_stats
 *
 * @ips_mode: The mode of IPS that the follow stats appertain to
 * @residency_percent: The percentage of time spent in given IPS mode in millipercent
 * @entry_counter: The number of entries made in to this IPS state
 * @total_active_time_us: uint32_t array of length 2 representing time in the given IPS mode
 *                        in microseconds. Index 0 is lower 32 bits, index 1 is upper 32 bits.
 * @total_inactive_time_us: uint32_t array of length 2 representing time outside the given IPS mode
 *                          in microseconds. Index 0 is lower 32 bits, index 1 is upper 32 bits.
 * @histogram: Histogram of given IPS state durations - bucket definitions in dmub_ips.c
 */
struct ips_residency_info {
	enum ips_residency_mode ips_mode;
	unsigned int residency_percent;
	unsigned int entry_counter;
	unsigned int total_active_time_us[2];
	unsigned int total_inactive_time_us[2];
	unsigned int histogram[16];
};

bool dc_dmub_srv_ips_residency_cntl(const struct dc_context *ctx, uint8_t panel_inst, bool start_measurement);

bool dc_dmub_srv_ips_query_residency_info(const struct dc_context *ctx, uint8_t panel_inst,
					  struct dmub_ips_residency_info *driver_info,
					  enum ips_residency_mode ips_mode);

/**
 * dc_dmub_srv_cursor_offload_init() - Enables or disables cursor offloading for a stream.
 *
 * @dc: pointer to DC object
 */
void dc_dmub_srv_cursor_offload_init(struct dc *dc);

/**
 * dc_dmub_srv_control_cursor_offload() - Enables or disables cursor offloading for a stream.
 *
 * @dc: pointer to DC object
 * @context: the DC context to reference for pipe allocations
 * @stream: the stream to control
 * @enable: true to enable cursor offload, false to disable
 */
void dc_dmub_srv_control_cursor_offload(struct dc *dc, struct dc_state *context,
					const struct dc_stream_state *stream, bool enable);

/**
 * dc_dmub_srv_program_cursor_now() - Requests immediate cursor programming for a given OTG.
 *
 * @dc_dmub_srv: DMUB service handle
 * @otg_inst: OTG instance of the stream
 */
void dc_dmub_srv_program_cursor_now(struct dc_dmub_srv *dc_dmub_srv, uint32_t otg_inst);

/**
 * dc_dmub_srv_is_cursor_offload_enabled() - Checks if cursor offload is supported.
 *
 * @dc: pointer to DC object
 *
 * Return: true if cursor offload is supported, false otherwise
 */
bool dc_dmub_srv_is_cursor_offload_enabled(const struct dc *dc);

/**
 * dc_dmub_srv_boot_time_crc_init() - Initializes DMUB boot time CRC.
 *
 * @dc - pointer to DC object
 * @gpu_addr - address for the boot time CRC buffer
 * @size - size of the boot time CRC buffer
 */
void dc_dmub_srv_boot_time_crc_init(const struct dc *dc, uint64_t gpu_addr, uint32_t size);

/**
 * dc_dmub_srv_release_hw() - Notifies DMUB service that HW access is no longer required.
 *
 * @dc - pointer to DC object
 */
void dc_dmub_srv_release_hw(const struct dc *dc);

/**
 * dc_dmub_srv_log_preos_dmcub_info() - Logs preos dmcub fw info.
 *
 * @dc - pointer to DC object
 */
void dc_dmub_srv_log_preos_dmcub_info(struct dc_dmub_srv *dc_dmub_srv);

/**
 * dc_dmub_srv_ihc_set_dig_hdcp_interrupt_dest() - Configure IHC interrupt destination.
 * @dc_dmub_srv: DMUB service handle
 * @dig_id: DIG engine ID (0-3)
 * @to_dmu: Route interrupt to DMU (true) or not (false)
 *
 * Sends command to DMUB firmware to configure IHC interrupt routing
 * for HDCP I2C transfer requests.
 *
 * Return: true on success, false on failure
 */
bool dc_dmub_srv_ihc_set_dig_hdcp_interrupt_dest(
	struct dc_dmub_srv *dc_dmub_srv,
	uint8_t dig_id,
	bool to_dmu);

/**
 * dc_dmub_srv_get_fams2_debug_meta() - Queries for FAMS2 debug metadata from DMUB and logs it.
 *
 * @dc_dmub_srv - pointer to DMUB service object
 */
void dc_dmub_srv_get_fams2_debug_meta(struct dc_dmub_srv *dc_dmub_srv);

/**
 * dc_dmub_srv_panel_polarity_set_enable() - Enables or disables panel polarity.
 *
 * @dc_dmub_srv: DMUB service handle
 * @panel_inst: Panel instance
 * @enable: true to enable, false to disable
 */
void dc_dmub_srv_panel_polarity_set_enable(struct dc_dmub_srv *dc_dmub_srv, uint8_t panel_inst, bool enable);

/**
 * dc_dmub_srv_panel_polarity_reset() - Resets panel polarity.
 *
 * @dc_dmub_srv: DMUB service handle
 * @panel_inst: Panel instance
 */
void dc_dmub_srv_panel_polarity_reset(struct dc_dmub_srv *dc_dmub_srv, uint8_t panel_inst);

/**
 * dc_dmub_srv_panel_polarity_get_polarity() - Gets the current panel polarity.
 *
 * @dc_dmub_srv: DMUB service handle
 * @panel_inst: Panel instance
 * @polarity: Pointer to store the current polarity
 */
bool dc_dmub_srv_panel_polarity_get_polarity(struct dc_dmub_srv *dc_dmub_srv, uint8_t panel_inst, int32_t *polarity);

/**
 * dc_dmub_srv_hubbub_set_riommu_pctrl() - Program the RIOMMU PCTRL register via DMCUB.
 *
 * The RIOMMU PCTRL register (SMN address 0x16B0A100) controls the SDP port
 * disconnection hysteresis between rIOMMU & DCHVM. It is not accessible from
 * x86, so the write is offloaded to DMCUB.
 *
 * @ctx: dc context
 * @value: value to program into the register (e.g. 0x20)
 */
void dc_dmub_srv_hubbub_set_riommu_pctrl(const struct dc_context *ctx, uint32_t value);

/**
 * dc_dmub_srv_nbif_az_pme_restore() - Wake the AZ endpoint from D3 via DMCUB.
 *
 * Replaces the clk_mgr PME workaround on DCN4_2, where the NBIF AZ PME restore
 * is performed by DMCUB on the driver's behalf. No-op on other ASICs.
 *
 * @ctx: dc context
 * @az_inst: Azalia codec endpoint instance
 */
void dc_dmub_srv_nbif_az_pme_restore(const struct dc_context *ctx, uint32_t az_inst);

#endif /* _DMUB_DC_SRV_H_ */
