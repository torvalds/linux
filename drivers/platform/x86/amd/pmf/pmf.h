/* SPDX-License-Identifier: GPL-2.0 */
/*
 * AMD Platform Management Framework Driver
 *
 * Copyright (c) 2022, Advanced Micro Devices, Inc.
 * All Rights Reserved.
 *
 * Author: Shyam Sundar S K <Shyam-sundar.S-k@amd.com>
 */

#ifndef PMF_H
#define PMF_H

#include <linux/acpi.h>
#include <linux/amd-pmf-io.h>
#include <linux/bits.h>
#include <linux/circ_buf.h>
#include <linux/compiler_attributes.h>
#include <linux/compiler_types.h>
#include <linux/errno.h>
#include <linux/input.h>
#include <linux/mutex_types.h>
#include <linux/power_supply.h>
#include <linux/platform_device.h>
#include <linux/platform_profile.h>
#include <linux/sizes.h>
#include <linux/types.h>

#define POLICY_BUF_MAX_SZ		0x4b000
#define POLICY_SIGN_COOKIE		0x31535024
#define POLICY_COOKIE_OFFSET		0x10

/* Policy binary PSP header */
#define POLICY_PSP_HEADER_SIZE		SZ_256
#define POLICY_PSP_SIG_ALG_OFFSET	0x34
#define POLICY_PSP_SIG_ALG_RSA2K	0
#define POLICY_PSP_SIG_ALG_RSA4K	2
#define POLICY_PSP_SIG_ALG_ALT		12
#define POLICY_PSP_SIG_SIZE_RSA2K	SZ_256
#define POLICY_PSP_SIG_SIZE_RSA4K	SZ_512
#define POLICY_PSP_SIG_SIZE_ALT		1932

/* List of supported CPU ids */
#define AMD_CPU_ID_RMB                  0x14b5
#define AMD_CPU_ID_PS                   0x14e8
#define PCI_DEVICE_ID_AMD_1AH_M20H_ROOT 0x1507
#define PCI_DEVICE_ID_AMD_1AH_M60H_ROOT 0x1122
#define PCI_DEVICE_ID_AMD_1AH_M80H_ROOT	0x115b

/* Aliases required by PCI_DEVICE_DATA() macro naming convention */
#define PCI_DEVICE_ID_AMD_CPU_ID_RMB	AMD_CPU_ID_RMB
#define PCI_DEVICE_ID_AMD_CPU_ID_PS	AMD_CPU_ID_PS

struct cookie_header {
	u32 sign;
	u32 length;
} __packed;

/* APMF Functions */
#define APMF_FUNC_VERIFY_INTERFACE			0
#define APMF_FUNC_GET_SYS_PARAMS			1
#define APMF_FUNC_SBIOS_REQUESTS			2
#define APMF_FUNC_SBIOS_HEARTBEAT			4
#define APMF_FUNC_AUTO_MODE					5
#define APMF_FUNC_SET_FAN_IDX				7
#define APMF_FUNC_OS_POWER_SLIDER_UPDATE		8
#define APMF_FUNC_STATIC_SLIDER_GRANULAR       9
#define APMF_FUNC_DYN_SLIDER_AC				11
#define APMF_FUNC_DYN_SLIDER_DC				12
#define APMF_FUNC_NOTIFY_SMART_PC_UPDATES		14
#define APMF_FUNC_SBIOS_HEARTBEAT_V2			16

/* Message Definitions */
#define SET_SPL				0x03 /* SPL: Sustained Power Limit */
#define SET_SPPT			0x05 /* SPPT: Slow Package Power Tracking */
#define SET_FPPT			0x07 /* FPPT: Fast Package Power Tracking */
#define GET_SPL				0x0B
#define GET_SPPT			0x0D
#define GET_FPPT			0x0F
#define SET_DRAM_ADDR_HIGH	0x14
#define SET_DRAM_ADDR_LOW	0x15
#define SET_TRANSFER_TABLE	0x16
#define SET_STT_MIN_LIMIT	0x18 /* STT: Skin Temperature Tracking */
#define SET_STT_LIMIT_APU	0x19
#define SET_STT_LIMIT_HS2	0x1A
#define SET_SPPT_APU_ONLY	0x1D
#define GET_SPPT_APU_ONLY	0x1E
#define GET_STT_MIN_LIMIT	0x1F
#define GET_STT_LIMIT_APU	0x20
#define GET_STT_LIMIT_HS2	0x21
#define SET_P3T				0x23 /* P3T: Peak Package Power Limit */
#define SET_PMF_PPT            0x25
#define SET_PMF_PPT_APU_ONLY   0x26

/* Message IDs for 1AH_M80H platform */
#define SET_1AH_M80H_STT_MIN_LIMIT		0x06
#define SET_1AH_M80H_STT_LIMIT_APU		0x07
#define SET_1AH_M80H_STT_LIMIT_HS2		0x08
#define GET_1AH_M80H_METRICS_TABLE_LOG_SAMPLE	0x0E
#define GET_1AH_M80H_METRICS_TABLE_DRAM_ADDR	0x0F
#define SET_1AH_M80H_PMF_FPPT_APU_ONLY		0x10
#define SET_1AH_M80H_PMF_SPPT_APU_ONLY		0x11
#define SET_1AH_M80H_PMF_FPPT_SPM		0x12
#define SET_1AH_M80H_PMF_SPPT_SPM		0x13

/* OS slider update notification */
#define DC_BEST_PERF		0
#define DC_BETTER_PERF		1
#define DC_BATTERY_SAVER	3
#define AC_BEST_PERF		4
#define AC_BETTER_PERF		5
#define AC_BETTER_BATTERY	6

/* Fan Index for Auto Mode */
#define FAN_INDEX_AUTO		0xFFFFFFFF

#define ARG_NONE 0
#define AVG_SAMPLE_SIZE 3

/* Policy Actions */
#define PMF_POLICY_SPL						2
#define PMF_POLICY_SPPT						3
#define PMF_POLICY_FPPT						4
#define PMF_POLICY_SPPT_APU_ONLY				5
#define PMF_POLICY_STT_MIN					6
#define PMF_POLICY_STT_SKINTEMP_APU				7
#define PMF_POLICY_STT_SKINTEMP_HS2				8
#define PMF_POLICY_SYSTEM_STATE					9
#define PMF_POLICY_BIOS_OUTPUT_1				10
#define PMF_POLICY_BIOS_OUTPUT_2				11
#define PMF_POLICY_P3T						38
#define PMF_POLICY_PMF_PPT					54
#define PMF_POLICY_PMF_PPT_APU_ONLY				55
#define PMF_POLICY_BIOS_OUTPUT_3				57
#define PMF_POLICY_BIOS_OUTPUT_4				58
#define PMF_POLICY_BIOS_OUTPUT_5				59
#define PMF_POLICY_BIOS_OUTPUT_6				60
#define PMF_POLICY_BIOS_OUTPUT_7				61
#define PMF_POLICY_BIOS_OUTPUT_8				62
#define PMF_POLICY_BIOS_OUTPUT_9				63
#define PMF_POLICY_BIOS_OUTPUT_10				64

/* TA macros */
#define PMF_TA_IF_VERSION_MAJOR				1
#define TA_PMF_ACTION_MAX					32
#define TA_PMF_UNDO_MAX						8
#define TA_OUTPUT_RESERVED_MEM				922
#define MAX_OPERATION_PARAMS					4

#define TA_ERROR_CRYPTO_INVALID_PARAM				0x20002
#define TA_ERROR_CRYPTO_BIN_TOO_LARGE				0x2000d

/* TA version-2 array sizes */
#define TA_PMF_NUM_ACPI_SENSOR_DATA	3
#define TA_PMF_ACPI_SENSOR_MAX		4
#define TA_PMF_ACTION_MAX_V2		100
#define TA_PMF_UNDO_MAX_V2		100
#define TA_PMF_NAME_TRACKING_MAX	100
#define TA_PMF_NAME_LENGTH_MAX		256
#define SIDELOAD_POLICY_MAX		400

#define PMF_IF_V1		1
#define PMF_IF_V2		2

#define APTS_MAX_STATES		16
#define CUSTOM_BIOS_INPUT_BITS	GENMASK(16, 7)
#define BIOS_INPUTS_MAX		10
#define BIOS_INPUTS_EXT_MAX	20
#define CUSTOM_BIOS_INPUT_RING_ENTRIES	64	/* Must be power of two for CIRC_* macros */

/* amd_pmf_send_cmd() set/get */
#define SET_CMD		false
#define GET_CMD		true

#define METRICS_TABLE_ID	7
#define BIOS_OUTPUT_MAX		10

extern int metrics_table_loop_ms;

#define AMD_PMF_METRIC_CORE_TYPE_MAX	4
#define AMD_PMF_METRIC_CCX_MAX		4
#define AMD_PMF_NUM_CLK_DPM_LEVELS	8
#define AMD_PMF_NUM_MAX_CORES		12

typedef void (*apmf_event_handler_t)(acpi_handle handle, u32 event, void *data);

static const uuid_t amd_pmf_ta_uuid[] __used = { UUID_INIT(0xd9b39bf2, 0x66bd, 0x4154, 0xaf, 0xb8,
							   0x8a, 0xcc, 0x2b, 0x2b, 0x60, 0xd6),
						 UUID_INIT(0x6fd93b77, 0x3fb8, 0x524d, 0xb1, 0x2d,
							   0xc5, 0x29, 0xb1, 0x3d, 0x85, 0x43),
					       };

static const uuid_t amd_pmf_ta_uuid_v2[] __used = { UUID_INIT(0xf51cad64, 0xea14, 0x4789, 0xb6,
							      0xae, 0x89, 0xec, 0x7a, 0x1b, 0x8b,
							      0x94),
						  };

/* APTS PMF BIOS Interface */
struct amd_pmf_apts_output {
	u16 table_version;
	u32 fan_table_idx;
	u32 pmf_ppt;
	u32 ppt_pmf_apu_only;
	u32 stt_min_limit;
	u8 stt_skin_temp_limit_apu;
	u8 stt_skin_temp_limit_hs2;
} __packed;

/* As per APMF Spec 2.03 */
struct amd_pmf_apts_output_v2 {
	u16 table_version;
	u32 fan_table_idx;
	u32 pmf_slow_ppt;
	u32 ppt_pmf_apu_only;
	u32 stt_min_limit;
	u8 stt_skin_temp_limit_apu;
	u8 stt_skin_temp_limit_hs2;
	u32 pmf_fast_ppt;
	u32 ppt_fast_pmf_apu_only;
} __packed;

struct amd_pmf_apts_granular_output_v2 {
	u16 size;
	struct amd_pmf_apts_output_v2 val;
} __packed;

struct amd_pmf_apts_granular_output {
	u16 size;
	struct amd_pmf_apts_output val;
} __packed;

struct amd_pmf_apts_granular_v2 {
	u16 size;
	struct amd_pmf_apts_output_v2 states[APTS_MAX_STATES];
};

struct amd_pmf_apts_granular {
	u16 size;
	struct amd_pmf_apts_output val[APTS_MAX_STATES];
};

struct sbios_hb_event_v2 {
	u16 size;
	u8 load;
	u8 unload;
	u8 suspend;
	u8 resume;
} __packed;

enum sbios_hb_v2 {
	ON_LOAD,
	ON_UNLOAD,
	ON_SUSPEND,
	ON_RESUME,
};

/* AMD PMF BIOS interfaces */
struct apmf_verify_interface {
	u16 size;
	u16 version;
	u32 notification_mask;
	u32 supported_functions;
} __packed;

struct apmf_system_params {
	u16 size;
	u32 valid_mask;
	u32 flags;
	u8 command_code;
	u32 heartbeat_int;
} __packed;

struct apmf_sbios_req {
	u16 size;
	u32 pending_req;
	u8 rsd;
	u8 cql_event;
	u8 amt_event;
	u32 fppt;
	u32 sppt;
	u32 fppt_apu_only;
	u32 spl;
	u32 stt_min_limit;
	u8 skin_temp_apu;
	u8 skin_temp_hs2;
} __packed;

/* As per APMF spec 1.3 */
struct apmf_sbios_req_v1 {
	u16 size;
	u32 pending_req;
	u8 rsvd;
	u8 cql_event;
	u8 amt_event;
	u32 fppt;
	u32 sppt;
	u32 sppt_apu_only;
	u32 spl;
	u32 stt_min_limit;
	u8 skin_temp_apu;
	u8 skin_temp_hs2;
	u8 enable_cnqf;
	u32 custom_policy[BIOS_INPUTS_MAX];
} __packed;

struct apmf_sbios_req_v2 {
	u16 size;
	u32 pending_req;
	u8 rsd;
	u32 ppt_pmf;
	u32 ppt_pmf_apu_only;
	u32 stt_min_limit;
	u8 skin_temp_apu;
	u8 skin_temp_hs2;
	u32 custom_policy[BIOS_INPUTS_MAX];
} __packed;

/* As per APMF 2.03 */
struct apmf_sbios_req_v2_ext {
	u16 size;
	u32 pending_req;
	u8 rsvd;
	u32 ppt_pmf;
	u32 ppt_pmf_apu_only;
	u32 stt_min_limit;
	u8 skin_temp_apu;
	u8 skin_temp_hs2;
	u32 custom_policy[BIOS_INPUTS_MAX];	/* inputs 1-10 */
	u8 asm_lite_ctrl;
	u32 custom_policy_ext[BIOS_INPUTS_MAX];	/* inputs 11-20 */
} __packed;

struct apmf_fan_idx {
	u16 size;
	u8 fan_ctl_mode;
	u32 fan_ctl_idx;
} __packed;

struct amd_pmf_metrics_iod {
	u32 counter_acc;
	/* Set Voltage */
	u64 vddcr_set_voltage;
	u64 vddcr_soc_set_voltage;
	u64 vddcr_npu_set_voltage;
	u64 vddcr_lp_set_voltage;
	u64 vddcr_gfx_set_voltage;
	u64 vdd_misc_set_voltage;
	/* Telemetry Voltages */
	u64 vddcr_telemetry_voltage;
	u64 vddcr_soc_telemetry_voltage;
	u64 vddcr_npu_telemetry_voltage;
	u64 vddcr_lp_telemetry_voltage;
	u64 vddcr_gfx_telemetry_voltage;
	u64 vdd_misc_telemetry_voltage;
	/* Telemetry Powers */
	u64 vddcr_telemetry_power;
	u64 vddcr_soc_telemetry_power;
	u64 vddcr_npu_telemetry_power;
	u64 vddcr_lp_telemetry_power;
	u64 vddcr_gfx_telemetry_power;
	u64 vdd_misc_telemetry_power;
	/* Throttlers - Fast PPT */
	u32 fppt_fused_limit;
	u32 fppt_max_irm_limit;
	u32 fppt_max_pbo_limit;
	u32 fppt_limit;
	u64 fppt_value_acc;
	u32 fppt_residency_acc;
	/* Throttlers - Slow PPT */
	u32 sppt_fused_limit;
	u32 sppt_max_irm_limit;
	u32 sppt_max_pbo_limit;
	u32 sppt_limit;
	u64 sppt_value_acc;
	u32 sppt_residency_acc;
	/* Throttlers - STAPM */
	u32 spl_fused_limit;
	u32 spl_max_irm_limit;
	u32 spl_max_pbo_limit;
	u32 spl_limit;
	u64 spl_value_acc;
	u32 spl_residency_acc;
	/* Throttlers - TDC VDDCR */
	u32 tdc_vddcr_fused_limit;
	u32 tdc_vddcr_max_irm_limit;
	u32 tdc_vddcr_max_pbo_limit;
	u32 tdc_vddcr_limit;
	u64 tdc_vddcr_value_acc;
	u32 tdc_vddcr_residency_acc;
	/* Throttlers - TDC VDDCR_SOC */
	u32 tdc_vddcr_soc_fused_limit;
	u32 tdc_vddcr_soc_max_irm_limit;
	u32 tdc_vddcr_soc_max_pbo_limit;
	u32 tdc_vddcr_soc_limit;
	u64 tdc_vddcr_soc_value_acc;
	u32 tdc_vddcr_soc_residency_acc;
	/* Throttlers - TDC VDDCR_NPU */
	u32 tdc_vddcr_npu_fused_limit;
	u32 tdc_vddcr_npu_max_irm_limit;
	u32 tdc_vddcr_npu_max_pbo_limit;
	u32 tdc_vddcr_npu_limit;
	u64 tdc_vddcr_npu_value_acc;
	u32 tdc_vddcr_npu_residency_acc;
	/* Throttlers - TDC VDDCR_LP */
	u32 tdc_vddcr_lp_fused_limit;
	u32 tdc_vddcr_lp_max_irm_limit;
	u32 tdc_vddcr_lp_max_pbo_limit;
	u32 tdc_vddcr_lp_limit;
	u64 tdc_vddcr_lp_value_acc;
	u32 tdc_vddcr_lp_residency_acc;
	/* Throttlers - TDC VDDCR_GFX */
	u32 tdc_vddcr_gfx_fused_limit;
	u32 tdc_vddcr_gfx_max_irm_limit;
	u32 tdc_vddcr_gfx_max_pbo_limit;
	u32 tdc_vddcr_gfx_limit;
	u64 tdc_vddcr_gfx_value_acc;
	u32 tdc_vddcr_gfx_residency_acc;
	/* Throttlers - EDC VDDCR */
	u32 edc_vddcr_fused_limit;
	u32 edc_vddcr_max_irm_limit;
	u32 edc_vddcr_max_pbo_limit;
	u32 edc_vddcr_limit;
	/* Throttlers - Thermal */
	u32 thm_fused_limit;
	u32 thm_limit;
	u64 thm_value_acc;
	u32 thm_residency_acc;
	u32 prochot_residency_acc;
	u64 gfx_temp_acc;
	u64 soc_temp_acc;
	u32 p3t_fused_limit;
	u64 p3t_value_acc;
	/* Power */
	u64 system_power_acc;
	u64 apu_power_acc;
	u64 dgpu_power_acc;
	u64 npu_power_acc;
	/* Frequencies */
	u64 fclk_freq_eff_acc;
	u64 memclk_freq_eff_acc;
	u64 lclk_freq_eff_acc;
	u64 gfxclk_freq_eff_acc;
	u64 socclk_freq_eff_acc;
	u64 vclk_freq_eff_acc;
	u64 vpeclk_freq_eff_acc;
	u64 aieclk_freq_eff_acc;
	u64 npuhclk_freq_eff_acc;
	/* Bandwidth */
	u64 dram_read_bandwidth;
	u64 dram_write_bandwidth;
	/* Activity Monitors */
	u64 gfx_busy_acc;
	u64 vcn_busy_acc;
	u64 npu_busy_acc[3];
	/* STT Limits */
	u32 stt_min_limit;
	u64 stt_apu_hotspot_temp_acc;
	u64 stt_hs2_hotspot_temp_acc;
	u32 stt_apu_temp_limit;
	u64 stt_apu_skin_temp_acc;
	/* Residencies */
	u64 cpuoff_residency_ccx0;
	u64 cpuoff_residency_ccx1;
	u64 cpuoff_residency_ccx2;
	u64 cpuoff_residency_ccx3;
	/* DF-pstates */
	u32 fclk_freq_table[AMD_PMF_NUM_CLK_DPM_LEVELS];
	u32 uclk_freq_table[AMD_PMF_NUM_CLK_DPM_LEVELS];
	u32 ddr_rate_table[AMD_PMF_NUM_CLK_DPM_LEVELS];
	u8 dfpstate_source[AMD_PMF_NUM_CLK_DPM_LEVELS];
	/* System */
	u8 gfx_disabled;
	u8 spare2[3];
	u32 gfxclk_fmax;
	u8 cclk_core_fuse_enable[AMD_PMF_METRIC_CORE_TYPE_MAX][AMD_PMF_NUM_MAX_CORES];
	u8 cclk_core_enabled[AMD_PMF_METRIC_CORE_TYPE_MAX][AMD_PMF_NUM_MAX_CORES];
	u32 cclk_fmax[AMD_PMF_METRIC_CORE_TYPE_MAX][AMD_PMF_NUM_MAX_CORES];
	/* Overclock Capable */
	u8 cpu_precise_and_direct_oc_capable;
	u8 gfx_precise_and_direct_oc_capable;
	u8 pbo_basic_oc_capable;
	u8 pbo_advanced_oc_capable;
	u8 pbo_nitro_oc_capable;
	u8 memory_and_fabric_oc_capable;
	u8 misc_oc_capable;
	u8 extreme_cold_oc_capable;
	u8 down_config_control_capable;
	u8 spare0[3];
	/* Overclock Status */
	u32 fit_limit_scalar;
	u8 ln2_enabled;
	u8 cpu_precise_and_direct_oc_enabled;
	u8 gfx_precise_and_direct_oc_enabled;
	u8 spare1[2];
	/* Voltage Guardband in PSM count */
	s8 psm_guardband[5][5][3];
	s32 core_power_limit_offset;
	u32 max_freq_offset[5];
	u64 npu_temp_acc;
	u64 dfpstate_residency_acc[AMD_PMF_NUM_CLK_DPM_LEVELS];
	u32 cclk_fboost;
	/* PMF */
	u32 pmf_fast_apu_ppt_limit;
	u64 pmf_fast_apu_ppt_value_acc;
	u32 pmf_fast_apu_ppt_residency_acc;
	u32 pmf_slow_apu_ppt_limit;
	u64 pmf_slow_apu_ppt_value_acc;
	u32 pmf_slow_apu_ppt_residency_acc;
	u32 pmf_fast_spm_limit;
	u64 pmf_fast_spm_value_acc;
	u32 pmf_fast_spm_residency_acc;
	u32 pmf_slow_spm_limit;
	u64 pmf_slow_spm_value_acc;
	u32 pmf_slow_spm_residency_acc;
	u32 spare3[5];
} __packed __aligned(4);

struct amd_pmf_metrics_ccx {
	u64 core_c0[AMD_PMF_NUM_MAX_CORES];
	u64 core_cc6[AMD_PMF_NUM_MAX_CORES];
	u64 core_freq[AMD_PMF_NUM_MAX_CORES];
	u64 core_freqeff[AMD_PMF_NUM_MAX_CORES];
	u64 core_temp[AMD_PMF_NUM_MAX_CORES];
	u64 core_power[AMD_PMF_NUM_MAX_CORES];
} __packed __aligned(4);

struct amd_pmf_metrics_v3 {
	struct amd_pmf_metrics_iod iod;
	struct amd_pmf_metrics_ccx ccx[AMD_PMF_METRIC_CCX_MAX];
} __packed __aligned(4);

struct smu_pmf_metrics_v2 {
	u16 core_frequency[16];		/* MHz */
	u16 core_power[16];		/* mW */
	u16 core_temp[16];		/* centi-C */
	u16 gfx_temp;			/* centi-C */
	u16 soc_temp;			/* centi-C */
	u16 stapm_opn_limit;		/* mW */
	u16 stapm_cur_limit;		/* mW */
	u16 infra_cpu_maxfreq;		/* MHz */
	u16 infra_gfx_maxfreq;		/* MHz */
	u16 skin_temp;			/* centi-C */
	u16 gfxclk_freq;		/* MHz */
	u16 fclk_freq;			/* MHz */
	u16 gfx_activity;		/* GFX busy % [0-100] */
	u16 socclk_freq;		/* MHz */
	u16 vclk_freq;			/* MHz */
	u16 vcn_activity;		/* VCN busy % [0-100] */
	u16 vpeclk_freq;		/* MHz */
	u16 npuclk_freq;		/* MHz */
	u16 npu_busy[8];		/* NPU busy % [0-100] */
	u16 dram_reads;			/* MB/sec */
	u16 dram_writes;		/* MB/sec */
	u16 core_c0residency[16];	/* C0 residency % [0-100] */
	u16 npu_power;			/* mW */
	u32 apu_power;			/* mW */
	u32 gfx_power;			/* mW */
	u32 dgpu_power;			/* mW */
	u32 socket_power;		/* mW */
	u32 all_core_power;		/* mW */
	u32 filter_alpha_value;		/* time constant [us] */
	u32 metrics_counter;
	u16 memclk_freq;		/* MHz */
	u16 mpnpuclk_freq;		/* MHz */
	u16 npu_reads;			/* MB/sec */
	u16 npu_writes;			/* MB/sec */
	u32 throttle_residency_prochot;
	u32 throttle_residency_spl;
	u32 throttle_residency_fppt;
	u32 throttle_residency_sppt;
	u32 throttle_residency_thm_core;
	u32 throttle_residency_thm_gfx;
	u32 throttle_residency_thm_soc;
	u16 psys;
	u16 spare1;
	u32 spare[6];
} __packed;

struct smu_pmf_metrics {
	u16 gfxclk_freq; /* in MHz */
	u16 socclk_freq; /* in MHz */
	u16 vclk_freq; /* in MHz */
	u16 dclk_freq; /* in MHz */
	u16 memclk_freq; /* in MHz */
	u16 spare;
	u16 gfx_activity; /* in Centi */
	u16 uvd_activity; /* in Centi */
	u16 voltage[2]; /* in mV */
	u16 currents[2]; /* in mA */
	u16 power[2];/* in mW */
	u16 core_freq[8]; /* in MHz */
	u16 core_power[8]; /* in mW */
	u16 core_temp[8]; /* in centi-Celsius */
	u16 l3_freq; /* in MHz */
	u16 l3_temp; /* in centi-Celsius */
	u16 gfx_temp; /* in centi-Celsius */
	u16 soc_temp; /* in centi-Celsius */
	u16 throttler_status;
	u16 current_socketpower; /* in mW */
	u16 stapm_orig_limit; /* in W */
	u16 stapm_cur_limit; /* in W */
	u32 apu_power; /* in mW */
	u32 dgpu_power; /* in mW */
	u16 vdd_tdc_val; /* in mA */
	u16 soc_tdc_val; /* in mA */
	u16 vdd_edc_val; /* in mA */
	u16 soc_edcv_al; /* in mA */
	u16 infra_cpu_maxfreq; /* in MHz */
	u16 infra_gfx_maxfreq; /* in MHz */
	u16 skin_temp; /* in centi-Celsius */
	u16 device_state;
	u16 curtemp; /* in centi-Celsius */
	u16 filter_alpha_value;
	u16 avg_gfx_clkfrequency;
	u16 avg_fclk_frequency;
	u16 avg_gfx_activity;
	u16 avg_socclk_frequency;
	u16 avg_vclk_frequency;
	u16 avg_vcn_activity;
	u16 avg_dram_reads;
	u16 avg_dram_writes;
	u16 avg_socket_power;
	u16 avg_core_power[2];
	u16 avg_core_c0residency[16];
	u16 spare1;
	u32 metrics_counter;
} __packed;

enum amd_stt_skin_temp {
	STT_TEMP_APU,
	STT_TEMP_HS2,
	STT_TEMP_COUNT,
};

enum amd_slider_op {
	SLIDER_OP_GET,
	SLIDER_OP_SET,
};

enum power_source {
	POWER_SOURCE_AC,
	POWER_SOURCE_DC,
	POWER_SOURCE_MAX,
};

enum power_modes {
	POWER_MODE_PERFORMANCE,
	POWER_MODE_BALANCED_POWER,
	POWER_MODE_POWER_SAVER,
	POWER_MODE_MAX,
};

enum power_modes_v2 {
	POWER_MODE_BEST_PERFORMANCE,
	POWER_MODE_BALANCED,
	POWER_MODE_BEST_POWER_EFFICIENCY,
	POWER_MODE_ENERGY_SAVE,
	POWER_MODE_V2_MAX,
};

struct pmf_bios_inputs_prev {
	u32 custom_bios_inputs[BIOS_INPUTS_EXT_MAX];
};

/**
 * struct pmf_bios_input_entry - Snapshot of custom BIOS input event
 * @val: Array of custom BIOS input values
 * @preq: Pending request value associated with this event
 */
struct pmf_bios_input_entry {
	u32 val[BIOS_INPUTS_EXT_MAX];
	u32 preq;
};

struct pmf_cbi_ring_buffer {
	struct pmf_bios_input_entry data[CUSTOM_BIOS_INPUT_RING_ENTRIES];
	int head;
	int tail;
};

/* SoC-specific SMU mailbox register offsets */
struct amd_pmf_smu_regs {
	u32 msg_reg;
	u32 resp_reg;
	u32 arg_reg[3];
};

struct amd_pmf_arg_data {
	u32 lo;
	u32 hi;
	u32 size;
};

struct amd_pmf_dev;

struct amd_pmf_policy_msg_ids;

/**
 * struct amd_pmf_sps_ops - Static slider operations
 * @load_defaults: Read the static slider defaults advertised by the BIOS
 * @set_power_limits: Program the power limits of the given power mode
 *
 * The layout of the static slider tables and the SMU messages used to
 * program them differ between the PMF interface versions, so the static
 * slider handling is selected per version.
 */
struct amd_pmf_sps_ops {
	int (*load_defaults)(struct amd_pmf_dev *dev);
	int (*set_power_limits)(struct amd_pmf_dev *dev, int pwr_mode);
};

struct amd_pmf_ta_ops {
	const uuid_t *uuids;
	int num_uuids;
	size_t shm_size;
	const struct amd_pmf_policy_msg_ids *msg_ids;
	int (*invoke_init)(struct amd_pmf_dev *dev);
	int (*invoke_enact)(struct amd_pmf_dev *dev);
};

struct amd_pmf_dev {
	void __iomem *regbase;
	void __iomem *smu_virt_addr;
	void *buf;
	u32 base_addr;
	u32 cpu_id;
	struct device *dev;
	struct mutex lock; /* protects the PMF interface */
	u32 supported_func;
	enum platform_profile_option current_profile;
	const struct amd_pmf_sps_ops *sps_ops;
	struct device *ppdev; /* platform profile class device */
	struct dentry *dbgfs_dir;
	int hb_interval; /* SBIOS heartbeat interval */
	struct delayed_work heart_beat;
	struct smu_pmf_metrics m_table;
	struct smu_pmf_metrics_v2 m_table_v2;
	struct delayed_work work_buffer;
	ktime_t start_time;
	int socket_power_history[AVG_SAMPLE_SIZE];
	int socket_power_history_idx;
	bool amt_enabled;
	struct mutex update_mutex; /* protects race between ACPI handler and metrics thread */
	bool cnqf_enabled;
	bool cnqf_supported;
	struct notifier_block pwr_src_notifier;
	/* Smart PC solution builder */
	struct dentry *esbin;
	unsigned char *policy_buf;
	resource_size_t policy_sz;
	struct tee_context *tee_ctx;
	struct tee_shm *fw_shm_pool;
	u32 session_id;
	void *shbuf;
	struct delayed_work pb_work;
	struct pmf_action_table *prev_data;
	resource_size_t policy_addr;
	void __iomem *policy_base;
	bool smart_pc_enabled;
	u16 pmf_if_version;
	struct input_dev *pmf_idev;
	size_t mtable_size;
	struct resource *res;
	struct apmf_sbios_req_v2 req; /* To get custom bios pending request */
	struct mutex cb_mutex;
	u32 notifications;
	struct apmf_sbios_req_v1 req1;
	struct pmf_bios_inputs_prev cb_prev; /* To preserve custom BIOS inputs */
	bool cb_flag;			     /* To handle first custom BIOS input */
	struct pmf_cbi_ring_buffer cbi_buf;
	struct mutex cbi_mutex;		     /* Protects ring buffer access */
	struct mutex metrics_mutex;
	u32 bios_output[BIOS_OUTPUT_MAX];
	const struct amd_pmf_smu_regs *smu_regs;
	void __iomem *metrics_table_virt;	/* Mapped DRAM virtual address for metrics table */
	phys_addr_t metrics_table_phys;		/* DRAM physical address for metrics table */
	struct amd_pmf_metrics_v3 mtable_v3;	/* IOD and CCX */
	struct amd_pmf_arg_data dram_addr;
	struct amd_pmf_metrics_v3 prev_metrics;	/* Previous metrics for delta calculation */
	bool npu_metrics_have_prev;
	const struct amd_pmf_ta_ops *ta_ops;
	struct amd_pmf_metrics_v3 smartpc_prev_metrics;	/* Smart PC delta baseline */
	bool smartpc_metrics_have_prev;
	struct apmf_sbios_req_v2_ext req_ext;
};

struct apmf_sps_prop_granular_v2 {
	u8 power_states[POWER_SOURCE_MAX][POWER_MODE_V2_MAX];
} __packed;

struct apmf_sps_prop_granular {
	u32 fppt;
	u32 sppt;
	u32 sppt_apu_only;
	u32 spl;
	u32 stt_min;
	u8 stt_skin_temp[STT_TEMP_COUNT];
	u32 fan_id;
} __packed;

/* Static Slider */
struct apmf_static_slider_granular_output {
	u16 size;
	struct apmf_sps_prop_granular prop[POWER_SOURCE_MAX * POWER_MODE_MAX];
} __packed;

struct amd_pmf_static_slider_granular {
	u16 size;
	struct apmf_sps_prop_granular prop[POWER_SOURCE_MAX][POWER_MODE_MAX];
};

struct apmf_static_slider_granular_output_v2 {
	u16 size;
	struct apmf_sps_prop_granular_v2 sps_idx;
} __packed;

struct amd_pmf_static_slider_granular_v2 {
	u16 size;
	struct apmf_sps_prop_granular_v2 sps_idx;
};

struct os_power_slider {
	u16 size;
	u8 slider_event;
} __packed;

struct amd_pmf_notify_smart_pc_update {
	u16 size;
	u32 pending_req;
	u32 custom_bios[BIOS_INPUTS_MAX];
} __packed;

struct fan_table_control {
	bool manual;
	unsigned long fan_id;
};

struct power_table_control {
	u32 spl;
	u32 sppt;
	u32 fppt;
	u32 sppt_apu_only;
	u32 stt_min;
	u32 stt_skin_temp[STT_TEMP_COUNT];
	u32 reserved[16];
};

/* Auto Mode Layer */
enum auto_mode_transition_priority {
	AUTO_TRANSITION_TO_PERFORMANCE, /* Any other mode to Performance Mode */
	AUTO_TRANSITION_FROM_QUIET_TO_BALANCE, /* Quiet Mode to Balance Mode */
	AUTO_TRANSITION_TO_QUIET, /* Any other mode to Quiet Mode */
	AUTO_TRANSITION_FROM_PERFORMANCE_TO_BALANCE, /* Performance Mode to Balance Mode */
	AUTO_TRANSITION_MAX,
};

enum auto_mode_mode {
	AUTO_QUIET,
	AUTO_BALANCE,
	AUTO_PERFORMANCE_ON_LAP,
	AUTO_PERFORMANCE,
	AUTO_MODE_MAX,
};

struct auto_mode_trans_params {
	u32 time_constant; /* minimum time required to switch to next mode */
	u32 power_delta; /* delta power to shift mode */
	u32 power_threshold;
	u32 timer; /* elapsed time. if timer > TimeThreshold, it will move to next mode */
	u32 applied;
	enum auto_mode_mode target_mode;
	u32 shifting_up;
};

struct auto_mode_mode_settings {
	struct power_table_control power_control;
	struct fan_table_control fan_control;
	u32 power_floor;
};

struct auto_mode_mode_config {
	struct auto_mode_trans_params transition[AUTO_TRANSITION_MAX];
	struct auto_mode_mode_settings mode_set[AUTO_MODE_MAX];
	enum auto_mode_mode current_mode;
};

struct apmf_auto_mode {
	u16 size;
	/* time constant */
	u32 balanced_to_perf;
	u32 perf_to_balanced;
	u32 quiet_to_balanced;
	u32 balanced_to_quiet;
	/* power floor */
	u32 pfloor_perf;
	u32 pfloor_balanced;
	u32 pfloor_quiet;
	/* Power delta for mode change */
	u32 pd_balanced_to_perf;
	u32 pd_perf_to_balanced;
	u32 pd_quiet_to_balanced;
	u32 pd_balanced_to_quiet;
	/* skin temperature limits */
	u8 stt_apu_perf_on_lap; /* CQL ON */
	u8 stt_hs2_perf_on_lap; /* CQL ON */
	u8 stt_apu_perf;
	u8 stt_hs2_perf;
	u8 stt_apu_balanced;
	u8 stt_hs2_balanced;
	u8 stt_apu_quiet;
	u8 stt_hs2_quiet;
	u32 stt_min_limit_perf_on_lap; /* CQL ON */
	u32 stt_min_limit_perf;
	u32 stt_min_limit_balanced;
	u32 stt_min_limit_quiet;
	/* SPL based */
	u32 fppt_perf_on_lap; /* CQL ON */
	u32 sppt_perf_on_lap; /* CQL ON */
	u32 spl_perf_on_lap; /* CQL ON */
	u32 sppt_apu_only_perf_on_lap; /* CQL ON */
	u32 fppt_perf;
	u32 sppt_perf;
	u32 spl_perf;
	u32 sppt_apu_only_perf;
	u32 fppt_balanced;
	u32 sppt_balanced;
	u32 spl_balanced;
	u32 sppt_apu_only_balanced;
	u32 fppt_quiet;
	u32 sppt_quiet;
	u32 spl_quiet;
	u32 sppt_apu_only_quiet;
	/* Fan ID */
	u32 fan_id_perf;
	u32 fan_id_balanced;
	u32 fan_id_quiet;
} __packed;

/* CnQF Layer */
enum cnqf_trans_priority {
	CNQF_TRANSITION_TO_TURBO, /* Any other mode to Turbo Mode */
	CNQF_TRANSITION_FROM_BALANCE_TO_PERFORMANCE, /* quiet/balance to Performance Mode */
	CNQF_TRANSITION_FROM_QUIET_TO_BALANCE, /* Quiet Mode to Balance Mode */
	CNQF_TRANSITION_TO_QUIET, /* Any other mode to Quiet Mode */
	CNQF_TRANSITION_FROM_PERFORMANCE_TO_BALANCE, /* Performance/Turbo to Balance Mode */
	CNQF_TRANSITION_FROM_TURBO_TO_PERFORMANCE, /* Turbo mode to Performance Mode */
	CNQF_TRANSITION_MAX,
};

enum cnqf_mode {
	CNQF_MODE_QUIET,
	CNQF_MODE_BALANCE,
	CNQF_MODE_PERFORMANCE,
	CNQF_MODE_TURBO,
	CNQF_MODE_MAX,
};

enum apmf_cnqf_pos {
	APMF_CNQF_TURBO,
	APMF_CNQF_PERFORMANCE,
	APMF_CNQF_BALANCE,
	APMF_CNQF_QUIET,
	APMF_CNQF_MAX,
};

struct cnqf_mode_settings {
	struct power_table_control power_control;
	struct fan_table_control fan_control;
	u32 power_floor;
};

struct cnqf_tran_params {
	u32 time_constant; /* minimum time required to switch to next mode */
	u32 power_threshold;
	u32 timer; /* elapsed time. if timer > timethreshold, it will move to next mode */
	u32 total_power;
	u32 count;
	bool priority;
	bool shifting_up;
	enum cnqf_mode target_mode;
};

struct cnqf_config {
	struct cnqf_tran_params trans_param[POWER_SOURCE_MAX][CNQF_TRANSITION_MAX];
	struct cnqf_mode_settings mode_set[POWER_SOURCE_MAX][CNQF_MODE_MAX];
	struct power_table_control defaults;
	enum cnqf_mode current_mode;
	u32 power_src;
	u32 avg_power;
};

struct apmf_cnqf_power_set {
	u32 pfloor;
	u32 fppt;
	u32 sppt;
	u32 sppt_apu_only;
	u32 spl;
	u32 stt_min_limit;
	u8 stt_skintemp[STT_TEMP_COUNT];
	u32 fan_id;
} __packed;

struct apmf_dyn_slider_output {
	u16 size;
	u16 flags;
	u32 t_perf_to_turbo;
	u32 t_balanced_to_perf;
	u32 t_quiet_to_balanced;
	u32 t_balanced_to_quiet;
	u32 t_perf_to_balanced;
	u32 t_turbo_to_perf;
	struct apmf_cnqf_power_set ps[APMF_CNQF_MAX];
} __packed;

/* Smart PC - TA internals */
enum system_state {
	SYSTEM_STATE_S0i3,
	SYSTEM_STATE_S4,
	SYSTEM_STATE_SCREEN_LOCK,
	SYSTEM_STATE_MAX,
};

struct amd_pmf_pb_bitmap {
	const char *name;
	u32 bit_mask;
};

static const struct amd_pmf_pb_bitmap custom_bios_inputs[] __used = {
	{"NOTIFY_CUSTOM_BIOS_INPUT1",     BIT(5)},
	{"NOTIFY_CUSTOM_BIOS_INPUT2",     BIT(6)},
	{"NOTIFY_CUSTOM_BIOS_INPUT3",     BIT(7)},
	{"NOTIFY_CUSTOM_BIOS_INPUT4",     BIT(8)},
	{"NOTIFY_CUSTOM_BIOS_INPUT5",     BIT(9)},
	{"NOTIFY_CUSTOM_BIOS_INPUT6",     BIT(10)},
	{"NOTIFY_CUSTOM_BIOS_INPUT7",     BIT(11)},
	{"NOTIFY_CUSTOM_BIOS_INPUT8",     BIT(12)},
	{"NOTIFY_CUSTOM_BIOS_INPUT9",     BIT(13)},
	{"NOTIFY_CUSTOM_BIOS_INPUT10",    BIT(14)},
};

static const struct amd_pmf_pb_bitmap custom_bios_inputs_v1[] __used = {
	{"NOTIFY_CUSTOM_BIOS_INPUT1",     BIT(7)},
	{"NOTIFY_CUSTOM_BIOS_INPUT2",     BIT(8)},
	{"NOTIFY_CUSTOM_BIOS_INPUT3",     BIT(9)},
	{"NOTIFY_CUSTOM_BIOS_INPUT4",     BIT(10)},
	{"NOTIFY_CUSTOM_BIOS_INPUT5",     BIT(11)},
	{"NOTIFY_CUSTOM_BIOS_INPUT6",     BIT(12)},
	{"NOTIFY_CUSTOM_BIOS_INPUT7",     BIT(13)},
	{"NOTIFY_CUSTOM_BIOS_INPUT8",     BIT(14)},
	{"NOTIFY_CUSTOM_BIOS_INPUT9",     BIT(15)},
	{"NOTIFY_CUSTOM_BIOS_INPUT10",    BIT(16)},
};

static const struct amd_pmf_pb_bitmap custom_bios_inputs_ext[] __used = {
	{"NOTIFY_CUSTOM_BIOS_INPUT1",  BIT(5)},
	{"NOTIFY_CUSTOM_BIOS_INPUT2",  BIT(6)},
	{"NOTIFY_CUSTOM_BIOS_INPUT3",  BIT(7)},
	{"NOTIFY_CUSTOM_BIOS_INPUT4",  BIT(8)},
	{"NOTIFY_CUSTOM_BIOS_INPUT5",  BIT(9)},
	{"NOTIFY_CUSTOM_BIOS_INPUT6",  BIT(10)},
	{"NOTIFY_CUSTOM_BIOS_INPUT7",  BIT(11)},
	{"NOTIFY_CUSTOM_BIOS_INPUT8",  BIT(12)},
	{"NOTIFY_CUSTOM_BIOS_INPUT9",  BIT(13)},
	{"NOTIFY_CUSTOM_BIOS_INPUT10", BIT(14)},
	{"NOTIFY_CUSTOM_BIOS_INPUT11", BIT(16)},
	{"NOTIFY_CUSTOM_BIOS_INPUT12", BIT(17)},
	{"NOTIFY_CUSTOM_BIOS_INPUT13", BIT(18)},
	{"NOTIFY_CUSTOM_BIOS_INPUT14", BIT(19)},
	{"NOTIFY_CUSTOM_BIOS_INPUT15", BIT(20)},
	{"NOTIFY_CUSTOM_BIOS_INPUT16", BIT(21)},
	{"NOTIFY_CUSTOM_BIOS_INPUT17", BIT(22)},
	{"NOTIFY_CUSTOM_BIOS_INPUT18", BIT(23)},
	{"NOTIFY_CUSTOM_BIOS_INPUT19", BIT(24)},
	{"NOTIFY_CUSTOM_BIOS_INPUT20", BIT(25)},
};

/* Command ids for TA communication */
enum ta_pmf_command {
	TA_PMF_COMMAND_POLICY_BUILDER_INITIALIZE,
	TA_PMF_COMMAND_POLICY_BUILDER_ENACT_POLICIES,
};

enum ta_pmf_error_type {
	TA_PMF_TYPE_SUCCESS,
	TA_PMF_ERROR_TYPE_GENERIC,
	TA_PMF_ERROR_TYPE_CRYPTO,
	TA_PMF_ERROR_TYPE_CRYPTO_VALIDATE,
	TA_PMF_ERROR_TYPE_CRYPTO_VERIFY_OEM,
	TA_PMF_ERROR_TYPE_POLICY_BUILDER,
	TA_PMF_ERROR_TYPE_PB_CONVERT,
	TA_PMF_ERROR_TYPE_PB_SETUP,
	TA_PMF_ERROR_TYPE_PB_ENACT,
	TA_PMF_ERROR_TYPE_ASD_GET_DEVICE_INFO,
	TA_PMF_ERROR_TYPE_ASD_GET_DEVICE_PCIE_INFO,
	TA_PMF_ERROR_TYPE_SYS_DRV_FW_VALIDATION,
	TA_PMF_ERROR_TYPE_MAX,
};

struct pmf_action_table {
	enum system_state system_state;
	u32 spl;		/* in mW */
	u32 sppt;		/* in mW */
	u32 sppt_apuonly;	/* in mW */
	u32 fppt;		/* in mW */
	u32 stt_minlimit;	/* in mW */
	u32 stt_skintemp_apu;	/* in C */
	u32 stt_skintemp_hs2;	/* in C */
	u32 p3t_limit;		/* in mW */
	u32 pmf_ppt;		/* in mW */
	u32 pmf_ppt_apu_only;	/* in mW */
};

/* Input conditions */
struct ta_pmf_condition_info {
	u32 power_source;
	u32 bat_percentage;
	u32 power_slider;
	u32 lid_state;
	bool user_present;
	u32 bios_input_1[2];
	u32 monitor_count;
	u32 rsvd2[2];
	u32 bat_design;
	u32 full_charge_capacity;
	int drain_rate;
	bool user_engaged;
	u32 device_state;
	u32 socket_power;
	u32 skin_temperature;
	u32 rsvd3[2];
	u32 platform_type;
	u32 rsvd3_1[2];
	u32 ambient_light;
	u32 length;
	u32 avg_c0residency;
	u32 max_c0residency;
	u32 s0i3_entry;
	u32 gfx_busy;
	u32 rsvd4[7];
	bool camera_state;
	u32 workload_type;
	u32 display_type;
	u32 display_state;
	u32 rsvd5_1[17];
	u32 bios_input_2[8];
	u32 rsvd5[125];
};

struct ta_pmf_load_policy_table {
	u32 table_size;
	u8 table[POLICY_BUF_MAX_SZ];
};

/* TA initialization params */
struct ta_pmf_init_table {
	u32 frequency; /* SMU sampling frequency */
	bool validate;
	bool sku_check;
	bool metadata_macrocheck;
	struct ta_pmf_load_policy_table policies_table;
};

/* Everything the TA needs to Enact Policies */
struct ta_pmf_enact_table {
	struct ta_pmf_condition_info ev_info;
	u32 name;
};

struct ta_pmf_action {
	u32 action_index;
	u32 value;
	u32 spl_arg;
};

/* Output actions from TA */
struct ta_pmf_enact_result {
	u32 actions_count;
	struct ta_pmf_action actions_list[TA_PMF_ACTION_MAX];
	u32 undo_count;
	struct ta_pmf_action undo_list[TA_PMF_UNDO_MAX];
};

union ta_pmf_input {
	struct ta_pmf_enact_table enact_table;
	struct ta_pmf_init_table init_table;
};

union ta_pmf_output {
	struct ta_pmf_enact_result policy_apply_table;
	u32 rsvd[TA_OUTPUT_RESERVED_MEM];
};

struct ta_pmf_shared_memory {
	int command_id;
	int resp_id;
	u32 pmf_result;
	u32 if_version;
	union ta_pmf_output pmf_output;
	union ta_pmf_input pmf_input;
};

struct ta_pmf_name_eval_info {
	u32 value1;
	u32 value2;
	u32 value3;
};

struct ta_pmf_name_eval_table {
	s32 result_count;
	struct ta_pmf_name_eval_info eval_results[TA_PMF_NAME_TRACKING_MAX];
};

struct ta_pmf_condition_info_v2 {
	u32 power_source;
	u32 bat_percentage;
	u32 power_slider;
	u32 lid_state;
	u32 user_present;
	u32 bios_input_1[2];
	u32 monitor_count;
	u32 mouse_count;
	u32 keyboard_count;
	u32 bat_design;
	u32 full_charge_capacity;
	s32 drain_rate;
	u32 user_engaged;
	u32 device_state;
	u32 socket_power;
	u32 skin_temperature;
	u32 day_of_week;
	u32 sys_time_minutes;
	u32 platform_type;
	u32 app_input1;
	u32 app_input2;
	u32 ambient_light;
	u32 proc_queue_len;
	u32 avg_c0residency;
	u32 max_c0residency;
	u32 s0i3_entry;
	u32 gfx_busy;
	u32 proc_time_avg;
	u32 proc_time_max;
	u32 irq_per_sec_avg;
	u32 irq_per_sec_max;
	u32 gpu_engine_time;
	u32 gpu_engine_util;
	u32 user_input_delay;
	u32 camera_state;
	u32 workload_type;
	u32 display_type;
	u32 display_state;
	u32 asm_state;
	u32 sensor_data[TA_PMF_ACPI_SENSOR_MAX * TA_PMF_NUM_ACPI_SENSOR_DATA];
	u32 sensor_status[TA_PMF_ACPI_SENSOR_MAX];
	u32 combined_socket_pwr;
	u32 bios_input_2[8];
	u32 hetero_state;
	u32 game_mode;
	u32 activity_balance;
	u32 pepl_level;
	u32 transport_mode;
	u32 asm_supported;
	u32 workload_class;
	u32 video_enc_sessions;
	u32 video_dec_sessions;
	u32 bios_input_3[10];
};

struct ta_pmf_enact_table_v2 {
	struct ta_pmf_condition_info_v2	ev_info;
	struct ta_pmf_name_eval_table name_ev_info;
};

union ta_pmf_input_v2 {
	struct ta_pmf_enact_table_v2 enact_table;
	struct ta_pmf_init_table init_table;
};

struct ta_pmf_sideload_policy_info {
	u16 num_policies;
	u32 priorities[SIDELOAD_POLICY_MAX];
	bool expression_result[SIDELOAD_POLICY_MAX];
	bool policy_applied[SIDELOAD_POLICY_MAX];
};

struct ta_pmf_agm_log_table {
	s32 policies_applied_count;
	u32 policy_priority_list[TA_PMF_ACTION_MAX_V2];
};

struct ta_pmf_enact_result_v2 {
	u32 actions_count;
	struct ta_pmf_action actions_list[TA_PMF_ACTION_MAX_V2];
	u32 undo_count;
	struct ta_pmf_action undo_list[TA_PMF_UNDO_MAX_V2];
	struct ta_pmf_agm_log_table agm_log_table;
	struct ta_pmf_sideload_policy_info sideload_policy_info;
};

struct ta_pmf_name_info {
	u32 type;
	u16 name[TA_PMF_NAME_LENGTH_MAX];
};

struct ta_pmf_oem_debug_table {
	u16 oem_major_version;
	u16 oem_minor_version;
};

struct ta_pmf_load_policy_result {
	bool add_policy_success;
	bool sideload_enabled;
	struct ta_pmf_oem_debug_table oem_table;
	u64 conditions_to_track[8];
	u32 max_policy_sppt_limit;
	s32 name_count;
	struct ta_pmf_name_info name_table;
};

union ta_pmf_output_v2 {
	struct ta_pmf_load_policy_result load_policy_result;
	struct ta_pmf_enact_result_v2 policy_apply_table;
};

struct ta_pmf_shared_memory_v2 {
	int command_id;
	int resp_id;
	u32 pmf_result;
	u32 if_version;
	union ta_pmf_output_v2 pmf_output;
	union ta_pmf_input_v2 pmf_input;
};

/* Core Layer */
int apmf_acpi_init(struct amd_pmf_dev *pmf_dev);
void apmf_acpi_deinit(struct amd_pmf_dev *pmf_dev);
int apmf_if_call_store_buffer(struct amd_pmf_dev *pdev, int fn, void *dest, size_t out_sz);
int apts_if_call_store_buffer(struct amd_pmf_dev *pdev, u32 index, void *data, size_t out_sz);
int amd_pmf_send_cmd(struct amd_pmf_dev *dev, u8 message, bool get, u32 arg, u32 *data);
int amd_pmf_init_metrics_table(struct amd_pmf_dev *dev);
int apmf_install_handler(struct amd_pmf_dev *pmf_dev);
int apmf_os_power_slider_update(struct amd_pmf_dev *dev, u8 flag);
int amd_pmf_set_dram_addr(struct amd_pmf_dev *dev, bool alloc_buffer);
int amd_pmf_notify_sbios_heartbeat_event_v2(struct amd_pmf_dev *dev, u8 flag);
void amd_pmf_set_device(struct device *p_device);

static inline int is_apmf_func_supported(struct amd_pmf_dev *pdev, unsigned long index)
{
	/* If bit-n is set, that indicates function n+1 is supported */
	return !!(pdev->supported_func & BIT(index - 1));
}

static inline int is_apmf_bios_input_notifications_supported(struct amd_pmf_dev *pdev)
{
	return !!(pdev->notifications & CUSTOM_BIOS_INPUT_BITS);
}

static inline int amd_pmf_get_power_source(void)
{
	if (power_supply_is_system_supplied() > 0)
		return POWER_SOURCE_AC;
	else
		return POWER_SOURCE_DC;
}

static inline bool amd_pmf_supports_accumulator_metrics(struct amd_pmf_dev *pdev)
{
	switch (pdev->cpu_id) {
	case PCI_DEVICE_ID_AMD_1AH_M80H_ROOT:
		return true;
	default:
		return false;
	}
}

static inline bool is_amd_pmf_1ah_m80h(struct amd_pmf_dev *pdev)
{
	return pdev->cpu_id == PCI_DEVICE_ID_AMD_1AH_M80H_ROOT;
}

/**
 * fixp_q88_fromint: Convert integer to Q8.8
 * @val: input value
 *
 * Converts an integer into binary fixed point format where 8 bits
 * are used for integer and 8 bits are used for the decimal.
 *
 * Return: unsigned integer converted to Q8.8 format
 */
static inline u32 fixp_q88_fromint(u32 val)
{
	return val << 8;
}

/* Metrics layer */
int amd_pmf_get_tbl_dram_addr(struct amd_pmf_dev *dev);
int amd_pmf_get_metrics_table_log_sample(struct amd_pmf_dev *dev);
u64 amd_pmf_avg_acc_metric(u32 curr_counter, u32 prev_counter, u64 curr_value, u64 prev_value);
u16 amd_pmf_q10_acc_to_int(u64 avg_acc);

/* SPS Layer */
int amd_pmf_get_pprof_modes(struct amd_pmf_dev *pmf);
void amd_pmf_update_slider(struct amd_pmf_dev *dev, bool op, int idx,
			   struct amd_pmf_static_slider_granular *table);
int amd_pmf_init_sps(struct amd_pmf_dev *dev);
int amd_pmf_power_slider_update_event(struct amd_pmf_dev *dev);
const char *amd_pmf_source_as_str(unsigned int state);

int apmf_update_fan_idx(struct amd_pmf_dev *pdev, bool manual, u32 idx);
int amd_pmf_set_sps_power_limits(struct amd_pmf_dev *pmf);

static inline int
apts_get_static_slider_granular_v3(struct amd_pmf_dev *pdev,
				   struct amd_pmf_apts_granular_output_v2 *data, u32 apts_idx)
{
	if (!is_apmf_func_supported(pdev, APMF_FUNC_STATIC_SLIDER_GRANULAR))
		return -EINVAL;

	return apts_if_call_store_buffer(pdev, apts_idx, data, sizeof(*data));
}

static inline int
apts_get_static_slider_granular_v2(struct amd_pmf_dev *pdev,
				   struct amd_pmf_apts_granular_output *data, u32 apts_idx)
{
	if (!is_apmf_func_supported(pdev, APMF_FUNC_STATIC_SLIDER_GRANULAR))
		return -EINVAL;

	return apts_if_call_store_buffer(pdev, apts_idx, data, sizeof(*data));
}

static inline int
apmf_get_static_slider_granular_v2(struct amd_pmf_dev *pdev,
				   struct apmf_static_slider_granular_output_v2 *data)
{
	if (!is_apmf_func_supported(pdev, APMF_FUNC_STATIC_SLIDER_GRANULAR))
		return -EINVAL;

	return apmf_if_call_store_buffer(pdev, APMF_FUNC_STATIC_SLIDER_GRANULAR,
					 data, sizeof(*data));
}

static inline int
apmf_get_static_slider_granular(struct amd_pmf_dev *pdev,
				struct apmf_static_slider_granular_output *data)
{
	if (!is_apmf_func_supported(pdev, APMF_FUNC_STATIC_SLIDER_GRANULAR))
		return -EINVAL;

	return apmf_if_call_store_buffer(pdev, APMF_FUNC_STATIC_SLIDER_GRANULAR,
					 data, sizeof(*data));
}

static inline bool is_pprof_balanced(struct amd_pmf_dev *pmf)
{
	return pmf->current_profile == PLATFORM_PROFILE_BALANCED;
}

/* Auto Mode Layer */
void amd_pmf_init_auto_mode(struct amd_pmf_dev *dev);
void amd_pmf_deinit_auto_mode(struct amd_pmf_dev *dev);
void amd_pmf_trans_automode(struct amd_pmf_dev *dev, int socket_power, ktime_t time_elapsed_ms);

void amd_pmf_update_2_cql(struct amd_pmf_dev *dev, bool is_cql_event);
int amd_pmf_reset_amt(struct amd_pmf_dev *dev);
void amd_pmf_handle_amt(struct amd_pmf_dev *dev);

static inline int apmf_get_auto_mode_def(struct amd_pmf_dev *pdev, struct apmf_auto_mode *data)
{
	return apmf_if_call_store_buffer(pdev, APMF_FUNC_AUTO_MODE, data, sizeof(*data));
}

static inline u32 apmf_get_custom_policy_ext(struct apmf_sbios_req_v2_ext *req, int index)
{
	switch (index) {
	case 0 ... BIOS_INPUTS_MAX - 1:
		return req->custom_policy[index];
	case BIOS_INPUTS_MAX ... BIOS_INPUTS_EXT_MAX - 1:
		return req->custom_policy_ext[index - BIOS_INPUTS_MAX];
	default:
		return 0;
	}
}

static inline int apmf_get_sbios_requests_v2_ext(struct amd_pmf_dev *pdev,
						 struct apmf_sbios_req_v2_ext *req)
{
	return apmf_if_call_store_buffer(pdev, APMF_FUNC_SBIOS_REQUESTS, req, sizeof(*req));
}

static inline int apmf_get_sbios_requests_v2(struct amd_pmf_dev *pdev,
					     struct apmf_sbios_req_v2 *req)
{
	return apmf_if_call_store_buffer(pdev, APMF_FUNC_SBIOS_REQUESTS, req, sizeof(*req));
}

static inline int apmf_get_sbios_requests_v1(struct amd_pmf_dev *pdev,
					     struct apmf_sbios_req_v1 *req)
{
	return apmf_if_call_store_buffer(pdev, APMF_FUNC_SBIOS_REQUESTS, req, sizeof(*req));
}

static inline int apmf_get_sbios_requests(struct amd_pmf_dev *pdev,
					  struct apmf_sbios_req *req)
{
	return apmf_if_call_store_buffer(pdev, APMF_FUNC_SBIOS_REQUESTS,
					 req, sizeof(*req));
}

/* CnQF Layer */
int amd_pmf_init_cnqf(struct amd_pmf_dev *dev);
void amd_pmf_deinit_cnqf(struct amd_pmf_dev *dev);
int amd_pmf_trans_cnqf(struct amd_pmf_dev *dev, int socket_power, ktime_t time_lapsed_ms);
extern const struct attribute_group cnqf_feature_attribute_group;

static inline int apmf_get_dyn_slider_def_ac(struct amd_pmf_dev *pdev,
					     struct apmf_dyn_slider_output *data)
{
	return apmf_if_call_store_buffer(pdev, APMF_FUNC_DYN_SLIDER_AC, data, sizeof(*data));
}

static inline int apmf_get_dyn_slider_def_dc(struct amd_pmf_dev *pdev,
					     struct apmf_dyn_slider_output *data)
{
	return apmf_if_call_store_buffer(pdev, APMF_FUNC_DYN_SLIDER_DC, data, sizeof(*data));
}

/* Smart PC builder Layer */
int amd_pmf_init_smart_pc(struct amd_pmf_dev *dev);
void amd_pmf_deinit_smart_pc(struct amd_pmf_dev *dev);
int apmf_check_smart_pc(struct amd_pmf_dev *pmf_dev);
int amd_pmf_smartpc_apply_bios_output(struct amd_pmf_dev *dev, u32 val, u32 preq, u32 idx);

/* Smart PC - TA interfaces */
void amd_pmf_populate_ta_inputs(struct amd_pmf_dev *dev, struct ta_pmf_enact_table *in);
int amd_pmf_invoke_cmd_enact(struct amd_pmf_dev *dev);
void amd_pmf_populate_ta_inputs_v2(struct amd_pmf_dev *dev, struct ta_pmf_enact_table_v2 *in);
int amd_pmf_invoke_cmd_enact_v2(struct amd_pmf_dev *dev);

static inline u32 amd_pmf_get_ta_custom_bios_inputs(struct ta_pmf_enact_table *in, int index)
{
	switch (index) {
	case 0 ... 1:
		return in->ev_info.bios_input_1[index];
	case 2 ... 9:
		return in->ev_info.bios_input_2[index - 2];
	default:
		return 0;
	}
}

static inline u32 amd_pmf_get_ta_custom_bios_inputs_v2(struct ta_pmf_enact_table_v2 *in, int index)
{
	switch (index) {
	case 0 ... 1:
		return in->ev_info.bios_input_1[index];
	case 2 ... 9:
		return in->ev_info.bios_input_2[index - 2];
	case 10 ... 19:
		return in->ev_info.bios_input_3[index - 10];
	default:
		return 0;
	}
}

#ifdef CONFIG_AMD_PMF_DEBUG
void amd_pmf_dump_ta_inputs(struct amd_pmf_dev *dev, struct ta_pmf_enact_table *in);
void amd_pmf_dump_ta_inputs_v2(struct amd_pmf_dev *dev, struct ta_pmf_enact_table_v2 *in);
#else
static inline void amd_pmf_dump_ta_inputs(struct amd_pmf_dev *dev, struct ta_pmf_enact_table *in) {}
static inline void amd_pmf_dump_ta_inputs_v2(struct amd_pmf_dev *dev,
					     struct ta_pmf_enact_table_v2 *in) {}
#endif

int amd_pmf_tee_init(struct amd_pmf_dev *dev, const uuid_t *uuid);
void amd_pmf_tee_deinit(struct amd_pmf_dev *dev);
int amd_pmf_start_policy_engine(struct amd_pmf_dev *dev);

/* Util Layer */
#if IS_ENABLED(CONFIG_AMD_PMF_UTIL_SUPPORT)
int amd_pmf_cdev_register(struct amd_pmf_dev *dev);
void amd_pmf_cdev_unregister(void);
#else
static inline int amd_pmf_cdev_register(struct amd_pmf_dev *dev) { return 0; }
static inline void amd_pmf_cdev_unregister(void) {}
#endif

#endif /* PMF_H */
