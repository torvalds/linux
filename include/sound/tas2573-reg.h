/* SPDX-License-Identifier: GPL-2.0 */
//
// ALSA SoC Texas Instruments TAS2781 Audio Smart Amplifier
//
// Copyright (C) 2026 Texas Instruments Incorporated
// https://www.ti.com
//
// Register definitions for the TAS2573 Audio Smart Amplifier, used by the
// speaker calibration (FCT) and real-time speaker protection data.
//
// Author: Shenghao Ding <shenghao-ding@ti.com>
//

#ifndef __TAS2573_REG_H__
#define __TAS2573_REG_H__

/* Descriptor of a single register field: address plus value length. */
struct tasdev_reg_entry {
	const unsigned int reg;
	const unsigned char val_len;
};

/*
 * A named group of register fields accessed together. Each entry occupies
 * a fixed 4-byte slot in the userspace report, regardless of val_len.
 */
struct tasdev_reg_table {
	const struct tasdev_reg_entry *entries;
	unsigned int nentries;
	const char *tag;
};

#define TASDEV_REG_ENTRY(regid)		{ .reg = (regid), .val_len = 4 }
#define TASDEV_REG_ENTRY_B1(regid)	{ .reg = (regid), .val_len = 1 }

#define TAS2573_TDM_DET_REG		TASDEVICE_REG(0x00, 0x00, 0x14)

/* Registers for the speaker calibration */
#define TAS2573_FCT_INT_LATCH		TASDEVICE_REG(0x00, 0x00, 0x67)
/* YM57 */
#define TAS2573_FCT_OUTPUT_R0		TASDEVICE_REG(0x00, 0x65, 0x74)
/* YM58 */
#define TAS2573_FCT_OUTPUT_R0_LOW	TASDEVICE_REG(0x00, 0x65, 0x78)
/* YM59 */
#define TAS2573_FCT_OUTPUT_INV_R0	TASDEVICE_REG(0x00, 0x65, 0x7C)
/* YM61 */
#define TAS2573_FCT_OUTPUT_POWERTOT	TASDEVICE_REG(0x00, 0x66, 0x0C)
/* YM64 */
#define TAS2573_FCT_OUTPUT_F0		TASDEVICE_REG(0x00, 0x65, 0x18)
/* YM147 */
#define TAS2573_FCT_STATUS_CTRL		TASDEVICE_REG(0x00, 0x68, 0x74)
/* YM148 */
#define TAS2573_FCT_STATUS_BINNING	TASDEVICE_REG(0x00, 0x68, 0x78)
/* YM664 */
#define TAS2573_FCT_RE_OUT		TASDEVICE_REG(0x00, 0x7A, 0x18)
/* YM952 */
#define TAS2573_SILENCE_DETECTED	TASDEVICE_REG(0x00, 0x83, 0x60)
/* YM954 */
#define TAS2573_OPEN_CIRCUIT		TASDEVICE_REG(0x00, 0x83, 0x68)
/* YM955 */
#define TAS2573_SHORTCKT		TASDEVICE_REG(0x00, 0x83, 0x6C)

/* Registers for the realtime (RT) speaker protection data */
#define TAS2573_SPK_COIL_TEMPERATURE	TASDEVICE_REG(0x65, 0x12, 0x08)
#define TAS2573_RT_RE_OUT		TASDEVICE_REG(0x65, 0x17, 0x18)
#define TAS2573_A1_OUT			TASDEVICE_REG(0x65, 0x18, 0x18)
#define TAS2573_A2_OUT			TASDEVICE_REG(0x65, 0x18, 0x1C)
#define TAS2573_EXCURSION_GAIN		TASDEVICE_REG(0x65, 0x1B, 0x3C)
#define TAS2573_THERMAL_GAIN		TASDEVICE_REG(0x65, 0x1B, 0x58)

/* Register Array for the speaker calibration */
static const __maybe_unused struct tasdev_reg_entry fct_status_regs[] = {
	TASDEV_REG_ENTRY_B1(TAS2573_TDM_DET_REG),
	TASDEV_REG_ENTRY_B1(TAS2573_FCT_INT_LATCH),
	TASDEV_REG_ENTRY(TAS2573_FCT_STATUS_CTRL),
	TASDEV_REG_ENTRY(TAS2573_FCT_STATUS_BINNING),
	TASDEV_REG_ENTRY(TAS2573_SILENCE_DETECTED),
	TASDEV_REG_ENTRY(TAS2573_OPEN_CIRCUIT),
	TASDEV_REG_ENTRY(TAS2573_SHORTCKT),
	TASDEV_REG_ENTRY(TAS2573_FCT_OUTPUT_R0),
	TASDEV_REG_ENTRY(TAS2573_FCT_OUTPUT_R0_LOW),
	TASDEV_REG_ENTRY(TAS2573_FCT_OUTPUT_INV_R0),
	TASDEV_REG_ENTRY(TAS2573_FCT_OUTPUT_POWERTOT),
	TASDEV_REG_ENTRY(TAS2573_FCT_OUTPUT_F0),
	TASDEV_REG_ENTRY(TAS2573_FCT_RE_OUT),
};

static const __maybe_unused struct tasdev_reg_table calib_status_map = {
	.entries  = fct_status_regs,
	.nentries = ARRAY_SIZE(fct_status_regs),
	.tag   = "fct_status_regs",
};

/* Register Array for the realtime (RT) speaker protection data */
static const __maybe_unused struct tasdev_reg_entry tas2573_rt_data_regs[] = {
	TASDEV_REG_ENTRY_B1(TAS2573_TDM_DET_REG),
	TASDEV_REG_ENTRY(TAS2573_SPK_COIL_TEMPERATURE),
	TASDEV_REG_ENTRY(TAS2573_RT_RE_OUT),
	TASDEV_REG_ENTRY(TAS2573_A1_OUT),
	TASDEV_REG_ENTRY(TAS2573_A2_OUT),
	TASDEV_REG_ENTRY(TAS2573_EXCURSION_GAIN),
	TASDEV_REG_ENTRY(TAS2573_THERMAL_GAIN),
};

static const __maybe_unused struct tasdev_reg_table tas2573_rt_data_map = {
	.entries  = tas2573_rt_data_regs,
	.nentries = ARRAY_SIZE(tas2573_rt_data_regs),
	.tag   = "tas2573_rt_data_regs",
};
#endif
