// SPDX-License-Identifier: GPL-2.0-or-later
// ma5311.c -- ma5311 ALSA SoC Audio driver
//
// Copyright 2026 Iron Device Corporation
//
// Author: Gyuhwa Park <gyuwha.park@irondevice.com>
// Author: Hyunuk Son <hyunuk.son@irondevice.com>

#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>
#include <sound/soc-component.h>
#include <sound/tlv.h>

#include "ma5311.h"

/* Board-selected delays; RSTN timing has not been hardware-validated. */
#define MA5311_RESET_ASSERT_MS 50
#define MA5311_RESET_RECOVERY_MS 50

#define MA5311_PLL_MATCH(_input_clk, _post_n, _n, _f1, _f2, _f3_p_cp)	\
	{								\
		.input_clk = (_input_clk),				\
		.post_n = (_post_n),					\
		.n = (_n),						\
		.f1 = (_f1),						\
		.f2 = (_f2),						\
		.f3_p_cp = (_f3_p_cp),					\
	}

struct ma5311_pll_match {
	unsigned int input_clk;
	unsigned int post_n;
	unsigned int n;
	unsigned int f1;
	unsigned int f2;
	unsigned int f3_p_cp;
};

struct ma5311_priv {
	bool amp_power_status;
	bool adc_power_status;
	enum ma5311_mode amp_mode;
	unsigned int num_of_pll_matches;
	struct device *dev;
	struct regmap *ctrl_regmap;
	struct i2c_client *adc_client;
	struct regmap *adc_regmap;
	struct gpio_desc *reset_gpio;
	const struct ma5311_pll_match *pll_matches;
	unsigned int format;
	unsigned int frame_size;
	unsigned int last_bclk;
	unsigned int sys_clk_id;

	/* For dai configuration backup */
	unsigned int dai_sys_clk; /* 0x00: MA5311_DAC_CLKSYSTEM_MASK */
	unsigned int dai_clk_mode;
	unsigned int dai_leftpol;
	unsigned int dai_sck_edge;
	unsigned int dai_spk_mute;
	unsigned int dai_tdm1_rx_pos;
	unsigned int dai_tdm2_data_len;
	unsigned int dai_tdm2_capture_cfg;
	unsigned int dai_data_path;
	unsigned int dai_tdm_slot_enable;
	unsigned int dai_pll_input; /* 0xa2: PLL input and reference clock selection */
	unsigned int dai_pll_post_n;
	unsigned int dai_pll_n;
	unsigned int dai_pll_f1;
	unsigned int dai_pll_f2;
	unsigned int dai_pll_f3_p_cp;
	unsigned int dai_sdo_len;
	unsigned int dai_sck_rate;
	unsigned int dai_o_format;
	unsigned int dai_adc_mix_ch;
	unsigned int dai_mas_clk_sel; /* 0xb8: MA5311_LRCK_SCK_MAS_CLK_SEL_MASK */
	unsigned int dai_adc_clk; /* 0xb8: MA5311_DAC_ADC_CLK_ON_MASK */

	unsigned int dai_adc1_word_len;
	unsigned int dai_adc1_sck_rate;
	unsigned int dai_adc2_word_len;
	unsigned int dai_adc2_sck_rate;
	unsigned int dai_adc3_word_len;
	unsigned int dai_adc3_sck_rate;
	unsigned int dai_adc4_word_len;
	unsigned int dai_adc4_sck_rate;

	bool flag_ext_rst;
	bool flag_dai_tdm;
};

static const struct ma5311_pll_match ma5311_pll_matches[] = {
	/* Input clock in Hz; register values produce a 24.576 MHz PLL clock. */
	MA5311_PLL_MATCH(1536000, 0x07, 0xE0, 0x00, 0x00, 0x03),
	MA5311_PLL_MATCH(3072000, 0x07, 0x70, 0x00, 0x00, 0x03),
	MA5311_PLL_MATCH(6144000, 0x07, 0x70, 0x00, 0x00, 0x07),
	MA5311_PLL_MATCH(12288000, 0x07, 0x70, 0x00, 0x00, 0x0B),
};

static const struct reg_default ma5311_ctrl_reg_def[] = {
	{ 0x00, 0x08 },
	{ 0x01, 0x00 },
	{ 0x02, 0x00 },
	{ 0x03, 0x01 },
	{ 0x04, 0x17 },
	{ 0x05, 0x01 },
	{ 0x09, 0x00 },
	{ 0x0A, 0x58 },
	{ 0x0B, 0x58 },
	{ 0x0E, 0xAF },
	{ 0x0F, 0x0F },
	{ 0x10, 0x00 },
	{ 0x11, 0x00 },
	{ 0x12, 0x01 },
	{ 0x14, 0x5B },
	{ 0x15, 0x01 },
	{ 0x16, 0x0F },
	{ 0x17, 0x0F },
	{ 0x18, 0x0F },
	{ 0x19, 0x00 },
	{ 0x1A, 0x00 },
	{ 0x1B, 0x00 },
	{ 0x23, 0x19 },
	{ 0x24, 0x00 },
	{ 0x25, 0x00 },
	{ 0x26, 0x04 },
	{ 0x2B, 0x00 },
	{ 0x2C, 0x0C },
	{ 0x2D, 0x0C },
	{ 0x2E, 0x0C },
	{ 0x2F, 0x0C },
	{ 0x30, 0x0C },
	{ 0x33, 0x2C },
	{ 0x34, 0x00 },
	{ 0x35, 0x00 },
	{ 0x36, 0x92 },
	{ 0x37, 0x01 },
	{ 0x38, 0x41 },
	{ 0x39, 0x00 },
	{ 0x3A, 0x00 },
	{ 0x3B, 0x00 },
	{ 0x3C, 0x00 },
	{ 0x3D, 0x00 },
	{ 0x40, 0x00 },
	{ 0x41, 0x00 },
	{ 0x42, 0x00 },
	{ 0x43, 0x00 },
	{ 0x44, 0x00 },
	{ 0x45, 0x00 },
	{ 0x46, 0x20 },
	{ 0x47, 0x00 },
	{ 0x48, 0x00 },
	{ 0x49, 0x00 },
	{ 0x4A, 0x00 },
	{ 0x4B, 0x00 },
	{ 0x4C, 0x00 },
	{ 0x4D, 0x00 },
	{ 0x4E, 0x00 },
	{ 0x4F, 0x00 },
	{ 0x50, 0x00 },
	{ 0x51, 0x00 },
	{ 0x52, 0x00 },
	{ 0x53, 0x00 },
	{ 0x54, 0x00 },
	{ 0x55, 0x20 },
	{ 0x56, 0x00 },
	{ 0x57, 0x00 },
	{ 0x58, 0x00 },
	{ 0x59, 0x00 },
	{ 0x5A, 0x00 },
	{ 0x5B, 0x00 },
	{ 0x5C, 0x00 },
	{ 0x5D, 0x00 },
	{ 0x5E, 0x00 },
	{ 0x5F, 0x00 },
	{ 0x60, 0x00 },
	{ 0x61, 0x00 },
	{ 0x62, 0x00 },
	{ 0x63, 0x00 },
	{ 0x64, 0x20 },
	{ 0x65, 0x00 },
	{ 0x66, 0x00 },
	{ 0x67, 0x00 },
	{ 0x68, 0x00 },
	{ 0x69, 0x00 },
	{ 0x6A, 0x00 },
	{ 0x6B, 0x00 },
	{ 0x6C, 0x00 },
	{ 0x6D, 0x00 },
	{ 0x6E, 0x00 },
	{ 0x6F, 0x00 },
	{ 0x70, 0x00 },
	{ 0x71, 0x00 },
	{ 0x72, 0x00 },
	{ 0x73, 0x20 },
	{ 0x74, 0x00 },
	{ 0x75, 0x00 },
	{ 0x76, 0x00 },
	{ 0x77, 0x00 },
	{ 0x78, 0x00 },
	{ 0x79, 0x00 },
	{ 0x7A, 0x00 },
	{ 0x7B, 0x00 },
	{ 0x7C, 0x00 },
	{ 0x7D, 0x00 },
	{ 0x7E, 0x00 },
	{ 0x7F, 0x00 },
	{ 0x80, 0x00 },
	{ 0x81, 0x00 },
	{ 0x82, 0x20 },
	{ 0x83, 0x00 },
	{ 0x84, 0x00 },
	{ 0x85, 0x00 },
	{ 0x86, 0x00 },
	{ 0x87, 0x00 },
	{ 0x88, 0x00 },
	{ 0x89, 0x00 },
	{ 0x8A, 0x00 },
	{ 0x8B, 0x08 },
	{ 0x8C, 0x20 },
	{ 0x8D, 0x00 },
	{ 0x8E, 0x00 },
	{ 0x8F, 0x02 },
	{ 0x91, 0x00 },
	{ 0xA1, 0x40 },
	{ 0xA2, 0x48 },
	{ 0xA3, 0x20 },
	{ 0xA4, 0x00 },
	{ 0xA5, 0x1A },
	{ 0xA6, 0x52 },
	{ 0xA7, 0x00 },
	{ 0xA8, 0x28 },
	{ 0xA9, 0x25 },
	{ 0xAA, 0x44 },
	{ 0xAB, 0x62 },
	{ 0xAC, 0x04 },
	{ 0xAD, 0x00 },
	{ 0xAE, 0x00 },
	{ 0xAF, 0x00 },
	{ 0xB0, 0x00 },
	{ 0xB1, 0x00 },
	{ 0xB2, 0x00 },
	{ 0xB3, 0x04 },
	{ 0xB4, 0x00 },
	{ 0xB5, 0x00 },
	{ 0xB7, 0x20 },
	{ 0xB8, 0x44 },
	{ 0xB9, 0x0B },
	{ 0xBB, 0x42 },
	{ 0xBC, 0x82 },
	{ 0xBD, 0x61 },
	{ 0xBE, 0x67 },
	{ 0xBF, 0x67 },
};

static const struct reg_default ma5311_adc_reg_def[] = {
	{ 0x00, 0x89 },
	{ 0x01, 0x6C },
	{ 0x02, 0x07 },
	{ 0x03, 0x00 },
	{ 0x04, 0xFF },
	{ 0x05, 0xFF },
	{ 0x06, 0x00 },
	{ 0x07, 0xC0 },
	{ 0x08, 0xC0 },
	{ 0x09, 0x10 },
	{ 0x0A, 0x10 },
	{ 0x0B, 0xFF },
	{ 0x0C, 0x6C },
	{ 0x0D, 0x6C },
	{ 0x0E, 0x00 },
	{ 0x0F, 0x82 },
	{ 0x10, 0x89 },
	{ 0x11, 0x6C },
	{ 0x12, 0x07 },
	{ 0x13, 0x00 },
	{ 0x14, 0xFF },
	{ 0x15, 0xFF },
	{ 0x16, 0x00 },
	{ 0x17, 0xC0 },
	{ 0x18, 0xC0 },
	{ 0x19, 0x10 },
	{ 0x1A, 0x10 },
	{ 0x1B, 0xFF },
	{ 0x1C, 0x6C },
	{ 0x1D, 0x6C },
	{ 0x1E, 0x00 },
	{ 0x1F, 0x82 },
	{ 0x20, 0x89 },
	{ 0x21, 0x6C },
	{ 0x22, 0x07 },
	{ 0x23, 0x00 },
	{ 0x24, 0xFF },
	{ 0x25, 0xFF },
	{ 0x26, 0x00 },
	{ 0x27, 0xC0 },
	{ 0x28, 0xC0 },
	{ 0x29, 0x10 },
	{ 0x2A, 0x10 },
	{ 0x2B, 0xFF },
	{ 0x2C, 0x6C },
	{ 0x2D, 0x6C },
	{ 0x2E, 0x00 },
	{ 0x2F, 0x82 },
	{ 0x30, 0x89 },
	{ 0x31, 0x6C },
	{ 0x32, 0x07 },
	{ 0x33, 0x00 },
	{ 0x34, 0xFF },
	{ 0x35, 0xFF },
	{ 0x36, 0x00 },
	{ 0x37, 0xC0 },
	{ 0x38, 0xC0 },
	{ 0x39, 0x10 },
	{ 0x3A, 0x10 },
	{ 0x3B, 0xFF },
	{ 0x3C, 0x6C },
	{ 0x3D, 0x6C },
	{ 0x3E, 0x00 },
	{ 0x3F, 0x82 },
};

static bool ma5311_ctrl_readable_register(struct device *dev, unsigned int reg)
{
	if (reg > MA5311_DAC_FF_VERSION)
		return false;

	switch (reg) {
	case MA5311_DAC_00_SYSTEM_CTRL1 ... MA5311_DAC_05_ADC_DAC_MIX2:
	case MA5311_DAC_09_OUTPUT_CTRL ... MA5311_DAC_0B_SPK_VOL_R:
	case MA5311_DAC_0E_MUTE_VOL_CTRL ... MA5311_DAC_12_SYSTEM_CTRL5:
	case MA5311_DAC_14_MODULATOR2 ... MA5311_DAC_1B_BASS_SPK7:
	case MA5311_DAC_23_COMP_LIM1 ... MA5311_DAC_26_COMP_LIM4:
	case MA5311_DAC_2B_EQ_MODE ... MA5311_DAC_30_EQ_GRAPHIC5:
	case MA5311_DAC_33_FLL_CTRL3 ... MA5311_DAC_3D_TEST3:
	case MA5311_DAC_40_EQ_CTRL1 ... MA5311_DAC_8F_PLL_F3_P_CP:
	case MA5311_DAC_91_ADC_DAC_MIX:
	case MA5311_DAC_A1_TOP_MAN1_FOR_SDO ... MA5311_DAC_B5_MCLKO_TEST:
	case MA5311_DAC_B7_TOP_MAN4 ... MA5311_DAC_B9_PLL_A_SETTING:
	case MA5311_DAC_BB_CLASS_G_LEVEL1 ... MA5311_DAC_BF_POWER_METER:
	case MA5311_DAC_EA_DAC_STATUS ... MA5311_DAC_EC_DAC_SCP_STATUS:
	case MA5311_DAC_FB_STATUS2 ... MA5311_DAC_FD_POWER_METER_DISPLAY:
	case MA5311_DAC_FF_VERSION:
		break;
	default:
		return false;
	}

	return true;
}

static bool ma5311_ctrl_writeable_register(struct device *dev, unsigned int reg)
{
	if (reg > MA5311_DAC_FF_VERSION)
		return false;

	switch (reg) {
	case MA5311_DAC_00_SYSTEM_CTRL1 ... MA5311_DAC_05_ADC_DAC_MIX2:
	case MA5311_DAC_09_OUTPUT_CTRL ... MA5311_DAC_0B_SPK_VOL_R:
	case MA5311_DAC_0E_MUTE_VOL_CTRL ... MA5311_DAC_12_SYSTEM_CTRL5:
	case MA5311_DAC_14_MODULATOR2 ... MA5311_DAC_1B_BASS_SPK7:
	case MA5311_DAC_23_COMP_LIM1 ... MA5311_DAC_26_COMP_LIM4:
	case MA5311_DAC_2B_EQ_MODE ... MA5311_DAC_30_EQ_GRAPHIC5:
	case MA5311_DAC_33_FLL_CTRL3 ... MA5311_DAC_3D_TEST3:
	case MA5311_DAC_40_EQ_CTRL1 ... MA5311_DAC_8F_PLL_F3_P_CP:
	case MA5311_DAC_91_ADC_DAC_MIX:
	case MA5311_DAC_A1_TOP_MAN1_FOR_SDO ... MA5311_DAC_B5_MCLKO_TEST:
	case MA5311_DAC_B7_TOP_MAN4 ... MA5311_DAC_B9_PLL_A_SETTING:
	case MA5311_DAC_BB_CLASS_G_LEVEL1 ... MA5311_DAC_BF_POWER_METER:
		break;
	default:
		return false;
	}

	return true;
}

static bool ma5311_ctrl_volatile_register(struct device *dev, unsigned int reg)
{
	if (reg > MA5311_DAC_FF_VERSION)
		return false;

	switch (reg) {
	case MA5311_DAC_EA_DAC_STATUS ... MA5311_DAC_EC_DAC_SCP_STATUS:
	case MA5311_DAC_FB_STATUS2 ... MA5311_DAC_FD_POWER_METER_DISPLAY:
	case MA5311_DAC_FF_VERSION:
		break;
	default:
		return false;
	}

	return true;
}

static bool ma5311_adc_readable_register(struct device *dev, unsigned int reg)
{
	if (reg > MA5311_ADC_CH4_3F_OUTPUT_FORMAT)
		return false;

	switch (reg) {
	case MA5311_ADC_CH1_00_GENERAL_SETTING ... MA5311_ADC_CH4_3F_OUTPUT_FORMAT:
		break;
	default:
		return false;
	}

	return true;
}

static bool ma5311_adc_writeable_register(struct device *dev, unsigned int reg)
{
	if (reg > MA5311_ADC_CH4_3F_OUTPUT_FORMAT)
		return false;

	switch (reg) {
	case MA5311_ADC_CH1_00_GENERAL_SETTING ... MA5311_ADC_CH4_3F_OUTPUT_FORMAT:
		break;
	default:
		return false;
	}

	return true;
}

static const DECLARE_TLV_DB_RANGE(ma5311_adc_vol_tlv,
				  0x00, 0xef, TLV_DB_MINMAX_ITEM(-7200, 1763),
				  0xf0, 0xff, TLV_DB_SCALE_ITEM(1763, 0, 0));

static const DECLARE_TLV_DB_RANGE(ma5311_adc_pga_tlv,
				  0x00, 0x3b, TLV_DB_MINMAX_ITEM(-1200, 3225),
				  0x3c, 0x3f, TLV_DB_SCALE_ITEM(3225, 0, 0));

static const DECLARE_TLV_DB_RANGE(ma5311_spk_tlv,
				  0x00, 0xa8, TLV_DB_MINMAX_ITEM(-6000, 2400),
				  0xa9, 0xff, TLV_DB_SCALE_ITEM(-6000, 0, 0));

static const char *const ma5311_aif_in_source_text[] = {
	"Mono Both", "Stereo",
};

static const char *const ma5311_rx_slot_text[] = {
	"None", "Slot01", "Slot23", "Slot45", "Slot67",
};

static const char *const ma5311_reset_text[] = {
	"idle", "reset",
};

static const unsigned int ma5311_tdm_rx_slot_values[] = {
	MA5311_DISABLE_TDM_SLOT,
	MA5311_TDM_SLOT0_RX_POS_0 | MA5311_TDM_SLOT1_RX_POS_1,
	MA5311_TDM_SLOT0_RX_POS_2 | MA5311_TDM_SLOT1_RX_POS_3,
	MA5311_TDM_SLOT0_RX_POS_4 | MA5311_TDM_SLOT1_RX_POS_5,
	MA5311_TDM_SLOT0_RX_POS_6 | MA5311_TDM_SLOT1_RX_POS_7,
};

static const struct soc_enum ma5311_reset_enum =
	SOC_ENUM_SINGLE_EXT(ARRAY_SIZE(ma5311_reset_text), ma5311_reset_text);

static SOC_ENUM_SINGLE_VIRT_DECL(ma5311_aif_in_source_enum,
				 ma5311_aif_in_source_text);

static const struct soc_enum ma5311_rx_slot_enum =
	SOC_VALUE_ENUM_SINGLE(MA5311_DAC_37_TDM1, 0,
			      MA5311_TDM_SLOT0_RX_POS_MASK |
			      MA5311_TDM_SLOT1_RX_POS_MASK,
			      ARRAY_SIZE(ma5311_rx_slot_text),
			      ma5311_rx_slot_text,
			      ma5311_tdm_rx_slot_values);

static void ma5311_restore_dai_config(struct ma5311_priv *ma5311)
{
	/* Restore clock settings without powering up the chip or PLL. */
	regmap_update_bits(ma5311->ctrl_regmap,
			   MA5311_DAC_00_SYSTEM_CTRL1,
			   MA5311_DAC_CLKSYSTEM_MASK,
			   ma5311->dai_sys_clk);

	regmap_update_bits(ma5311->ctrl_regmap,
			   MA5311_DAC_01_INPUT1_CTRL1,
			   MA5311_LEFTPOL_MASK |
			   MA5311_SCK_RISING_MASK |
			   MA5311_CONTROLLER_DEVICE_MASK,
			   ma5311->dai_leftpol |
			   ma5311->dai_sck_edge |
			   ma5311->dai_clk_mode);

	regmap_update_bits(ma5311->ctrl_regmap,
			   MA5311_DAC_0E_MUTE_VOL_CTRL,
			   MA5311_DAC_MUTE_VOL_MASK,
			   ma5311->dai_spk_mute);

	regmap_update_bits(ma5311->ctrl_regmap,
			   MA5311_DAC_37_TDM1,
			   MA5311_TDM_SLOT0_RX_POS_MASK |
			   MA5311_TDM_SLOT1_RX_POS_MASK,
			   ma5311->dai_tdm1_rx_pos);

	regmap_update_bits(ma5311->ctrl_regmap,
			   MA5311_DAC_38_TDM2,
			   MA5311_DAC_38_DATA_LEN_MASK |
			   MA5311_ADC_TDM2_SETTING_MASK,
			   ma5311->dai_tdm2_data_len |
			   ma5311->dai_tdm2_capture_cfg);

	regmap_write(ma5311->ctrl_regmap,
		     MA5311_DAC_39_DATA_PATH,
		     ma5311->dai_data_path);

	regmap_write(ma5311->ctrl_regmap,
		     MA5311_DAC_3A_TDM_SLOT_ENABLE,
		     ma5311->dai_tdm_slot_enable);

	regmap_write(ma5311->ctrl_regmap,
		     MA5311_DAC_8B_PLL_POST_N,
		     ma5311->dai_pll_post_n);

	regmap_write(ma5311->ctrl_regmap,
		     MA5311_DAC_8C_PLL_N,
		     ma5311->dai_pll_n);

	regmap_write(ma5311->ctrl_regmap,
		     MA5311_DAC_8D_PLL_F1,
		     ma5311->dai_pll_f1);

	regmap_write(ma5311->ctrl_regmap,
		     MA5311_DAC_8E_PLL_F2,
		     ma5311->dai_pll_f2);

	regmap_write(ma5311->ctrl_regmap,
		     MA5311_DAC_8F_PLL_F3_P_CP,
		     ma5311->dai_pll_f3_p_cp);

	regmap_update_bits(ma5311->ctrl_regmap,
			   MA5311_DAC_91_ADC_DAC_MIX,
			   MA5311_DAC_ADC_DAC_MIX_CH_MASK,
			   ma5311->dai_adc_mix_ch);

	regmap_update_bits(ma5311->ctrl_regmap,
			   MA5311_DAC_A1_TOP_MAN1_FOR_SDO,
			   MA5311_TOP_MAN1_SOO_LENGTH_MASK |
			   MA5311_DAC_A1_SCK_RATE_MASK |
			   MA5311_TOP_MAN1_O_FORMAT_MASK,
			   ma5311->dai_sdo_len |
			   ma5311->dai_sck_rate |
			   ma5311->dai_o_format);

	regmap_update_bits(ma5311->ctrl_regmap,
			   MA5311_DAC_A2_TOP_MAN2,
			   MA5311_DAC_PLLIN_CLK_MASK |
			   MA5311_DAC_PLL_REF_CLK1_MASK |
			   MA5311_DAC_PLL_REF_CLK2_MASK,
			   ma5311->dai_pll_input);

	regmap_update_bits(ma5311->adc_regmap,
			   MA5311_ADC_CH1_0F_OUTPUT_FORMAT,
			   MA5311_ADC_OUTPUT_WORD_LENGTH_MASK |
			   MA5311_ADC_OUTPUT_SCK_RATE_MASK,
			   ma5311->dai_adc1_word_len |
			   ma5311->dai_adc1_sck_rate);

	regmap_update_bits(ma5311->adc_regmap,
			   MA5311_ADC_CH2_1F_OUTPUT_FORMAT,
			   MA5311_ADC_OUTPUT_WORD_LENGTH_MASK |
			   MA5311_ADC_OUTPUT_SCK_RATE_MASK,
			   ma5311->dai_adc2_word_len |
			   ma5311->dai_adc2_sck_rate);

	regmap_update_bits(ma5311->adc_regmap,
			   MA5311_ADC_CH3_2F_OUTPUT_FORMAT,
			   MA5311_ADC_OUTPUT_WORD_LENGTH_MASK |
			   MA5311_ADC_OUTPUT_SCK_RATE_MASK,
			   ma5311->dai_adc3_word_len |
			   ma5311->dai_adc3_sck_rate);

	regmap_update_bits(ma5311->adc_regmap,
			   MA5311_ADC_CH4_3F_OUTPUT_FORMAT,
			   MA5311_ADC_OUTPUT_WORD_LENGTH_MASK |
			   MA5311_ADC_OUTPUT_SCK_RATE_MASK,
			   ma5311->dai_adc4_word_len |
			   ma5311->dai_adc4_sck_rate);

	regmap_update_bits(ma5311->ctrl_regmap,
			   MA5311_DAC_B8_TOP_MAN5,
			   MA5311_LRCK_SCK_MAS_CLK_SEL_MASK |
			   MA5311_DAC_ADC_CLK_ON_MASK,
			   ma5311->dai_mas_clk_sel | ma5311->dai_adc_clk);
}

static int ma5311_reset(struct snd_soc_component *component)
{
	struct ma5311_priv *ma5311 = snd_soc_component_get_drvdata(component);
	unsigned int status, revision, i;
	int ret;

	ret = regmap_read(ma5311->ctrl_regmap, MA5311_DAC_FF_VERSION, &status);
	if (ret) {
		dev_err(component->dev, "Register read operation failed\n");
		return ret;
	}

	revision = status & MA5311_REV_NUM_STATUS;
	dev_dbg(component->dev, "MA5311 revision: %u\n", revision);

	/*
	 * Critical register settings including speaker, ADC, PGA gains are
	 * following factory defaults, while rest of settings are fixed
	 * in practical settings including data format and path settings.
	 */

	for (i = 0; i < ARRAY_SIZE(ma5311_ctrl_reg_def); i++) {
		regmap_write(ma5311->ctrl_regmap,
			     ma5311_ctrl_reg_def[i].reg,
			     ma5311_ctrl_reg_def[i].def);
	}

	for (i = 0; i < ARRAY_SIZE(ma5311_adc_reg_def); i++) {
		regmap_write(ma5311->adc_regmap,
			     ma5311_adc_reg_def[i].reg,
			     ma5311_adc_reg_def[i].def);
	}

	if (ma5311->flag_ext_rst)
		ma5311_restore_dai_config(ma5311);

	return 0;
}

static int ma5311_adc_volume_control_get(struct snd_kcontrol *kcontrol,
					 struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct ma5311_priv *ma5311 = snd_soc_component_get_drvdata(component);
	const struct soc_mixer_control *mc =
		(const struct soc_mixer_control *)kcontrol->private_value;
	unsigned int val;
	int ret;

	ret = regmap_read(ma5311->adc_regmap, mc->reg, &val);
	if (ret)
		return ret;

	ucontrol->value.integer.value[0] = val & MA5311_ADC_VOL_CTRL_MASK;

	return 0;
}

static int ma5311_adc_volume_control_put(struct snd_kcontrol *kcontrol,
					 struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct ma5311_priv *ma5311 = snd_soc_component_get_drvdata(component);
	const struct soc_mixer_control *mc =
		(const struct soc_mixer_control *)kcontrol->private_value;
	long input = ucontrol->value.integer.value[0];
	unsigned int val;
	bool changed;
	int ret;

	if (input < 0 || input > MA5311_ADC_VOL_CTRL_MASK)
		return -EINVAL;

	val = input;

	ret = regmap_update_bits_check(ma5311->adc_regmap, mc->reg,
				       MA5311_ADC_VOL_CTRL_MASK, val, &changed);
	if (ret)
		return ret;

	return changed;
}

static int ma5311_adc_pga_control_get(struct snd_kcontrol *kcontrol,
				      struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct ma5311_priv *ma5311 = snd_soc_component_get_drvdata(component);
	const struct soc_mixer_control *mc =
		(const struct soc_mixer_control *)kcontrol->private_value;
	unsigned int val;
	int ret;

	ret = regmap_read(ma5311->adc_regmap, mc->reg, &val);
	if (ret)
		return ret;

	ucontrol->value.integer.value[0] = val & MA5311_ADC_PGA_CTRL_MASK;

	return 0;
}

static int ma5311_adc_pga_control_put(struct snd_kcontrol *kcontrol,
				      struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct ma5311_priv *ma5311 = snd_soc_component_get_drvdata(component);
	const struct soc_mixer_control *mc =
		(const struct soc_mixer_control *)kcontrol->private_value;
	long input = ucontrol->value.integer.value[0];
	unsigned int val;
	int ret;
	bool changed;

	if (input < 0 || input > MA5311_ADC_PGA_CTRL_MASK)
		return -EINVAL;

	val = input;

	ret = regmap_update_bits_check(ma5311->adc_regmap, mc->reg,
				       MA5311_ADC_PGA_CTRL_MASK, val, &changed);
	if (ret)
		return ret;

	return changed;
}

static int ma5311_startup(struct snd_soc_component *component)
{
	struct ma5311_priv *ma5311 = snd_soc_component_get_drvdata(component);

	regmap_update_bits(ma5311->ctrl_regmap,
			   MA5311_DAC_A2_TOP_MAN2,
			   MA5311_PLL_MASK, MA5311_PLL_ON);

	regmap_update_bits(ma5311->ctrl_regmap,
			   MA5311_DAC_00_SYSTEM_CTRL1,
			   MA5311_POWER_MASK, MA5311_POWER_ON);

	if (ma5311->amp_mode == MA5311_MONO_BOTH_MODE) {
		regmap_update_bits(ma5311->ctrl_regmap,
				   MA5311_DAC_10_SYSTEM_CTRL3,
				   MA5311_SPK_MODE_MASK,
				   MA5311_SPK_MONO_BOTH);
		regmap_update_bits(ma5311->ctrl_regmap,
				   MA5311_DAC_37_TDM1,
				   MA5311_DAC_TDM_STEREO_MASK,
				   MA5311_DAC_TDM_MONO);
	} else {
		regmap_update_bits(ma5311->ctrl_regmap,
				   MA5311_DAC_10_SYSTEM_CTRL3,
				   MA5311_SPK_MODE_MASK,
				   MA5311_SPK_STEREO);
		regmap_update_bits(ma5311->ctrl_regmap,
				   MA5311_DAC_37_TDM1,
				   MA5311_DAC_TDM_STEREO_MASK,
				   MA5311_DAC_TDM_STEREO);
	}

	ma5311->amp_power_status = true;
	msleep(55);

	return 0;
}

static int ma5311_shutdown(struct snd_soc_component *component)
{
	struct ma5311_priv *ma5311 = snd_soc_component_get_drvdata(component);

	regmap_update_bits(ma5311->ctrl_regmap, MA5311_DAC_0E_MUTE_VOL_CTRL,
			   MA5311_DAC_MUTE_VOL_MASK, MA5311_SPK_MUTE);

	msleep(55);

	regmap_update_bits(ma5311->ctrl_regmap, MA5311_DAC_10_SYSTEM_CTRL3,
			   MA5311_SPK_MODE_MASK, MA5311_SPK_OFF);

	ma5311->amp_power_status = false;

	/* Capture shares the PLL and global power with playback. */
	if (!ma5311->adc_power_status) {
		regmap_update_bits(ma5311->ctrl_regmap,
				   MA5311_DAC_A2_TOP_MAN2,
				   MA5311_PLL_MASK, MA5311_PLL_OFF);

		regmap_update_bits(ma5311->ctrl_regmap,
				   MA5311_DAC_00_SYSTEM_CTRL1,
				   MA5311_POWER_MASK, MA5311_POWER_OFF);
	}

	return 0;
}

static int ma5311_reset_control_get(struct snd_kcontrol *kcontrol,
				    struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct ma5311_priv *ma5311 = snd_soc_component_get_drvdata(component);

	if (!ma5311->reset_gpio)
		return -ENODEV;

	ucontrol->value.enumerated.item[0] = 0;

	return 0;
}

static int ma5311_reset_control_put(struct snd_kcontrol *kcontrol,
				    struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct ma5311_priv *ma5311 = snd_soc_component_get_drvdata(component);
	struct snd_soc_dapm_context *dapm =
		snd_soc_component_to_dapm(component);
	struct snd_kcontrol *slot_control;
	unsigned int val = ucontrol->value.enumerated.item[0];
	unsigned int rx_slot;
	int ret = 0;

	if (!val)
		return 0;

	if (!ma5311->reset_gpio)
		return -ENODEV;

	if (val >= ARRAY_SIZE(ma5311_reset_text))
		return -EINVAL;

	slot_control = snd_soc_card_get_kcontrol(component->card,
						 "RX Slot Configuration");
	if (!slot_control)
		return -ENOENT;

	snd_soc_dapm_mutex_lock(dapm);

	if (ma5311->amp_power_status || ma5311->adc_power_status) {
		dev_warn(component->dev,
			 "Reset denied: playback or capture path is powered\n");
		ret = -EBUSY;
		goto unlock;
	}

	if (snd_soc_component_active(component)) {
		dev_warn(component->dev,
			 "Reset denied: pcm stream is in active state\n");
		ret = -EBUSY;
		goto unlock;
	}

	gpiod_set_value_cansleep(ma5311->reset_gpio, 1);
	msleep(MA5311_RESET_ASSERT_MS);

	gpiod_set_value_cansleep(ma5311->reset_gpio, 0);
	msleep(MA5311_RESET_RECOVERY_MS);

	rx_slot = snd_soc_dapm_kcontrol_get_value(slot_control);
	rx_slot &= MA5311_TDM_SLOT0_RX_POS_MASK |
		MA5311_TDM_SLOT1_RX_POS_MASK;
	ma5311->dai_tdm1_rx_pos = rx_slot;

	ma5311->flag_ext_rst = true;
	ret = ma5311_reset(component);
	ma5311->flag_ext_rst = false;

unlock:
	snd_soc_dapm_mutex_unlock(dapm);

	return ret;
}

static const struct snd_kcontrol_new ma5311_reset_controls[] = {
	SOC_ENUM_EXT(MA5311_RESET_CTRL_NAME, ma5311_reset_enum,
		     ma5311_reset_control_get, ma5311_reset_control_put),
};

static const struct snd_kcontrol_new ma5311_snd_controls[] = {
	SOC_SINGLE_TLV(MA5311_LEFT_VOL_CTRL_NAME, MA5311_DAC_0A_SPK_VOL_L, 0,
		       168, 1, ma5311_spk_tlv),
	SOC_SINGLE_TLV(MA5311_RIGHT_VOL_CTRL_NAME, MA5311_DAC_0B_SPK_VOL_R, 0,
		       168, 1, ma5311_spk_tlv),

	SOC_SINGLE_EXT_TLV(MA5311_ADC1_LEFT_VOL_CTRL_NAME,
			   MA5311_ADC_CH1_07_VOLUME_LEFT, 0,
			   MA5311_ADC_VOL_CTRL_MASK, 0,
			   ma5311_adc_volume_control_get,
			   ma5311_adc_volume_control_put, ma5311_adc_vol_tlv),

	SOC_SINGLE_EXT_TLV(MA5311_ADC1_RIGHT_VOL_CTRL_NAME,
			   MA5311_ADC_CH1_08_VOLUME_RIGHT, 0,
			   MA5311_ADC_VOL_CTRL_MASK, 0,
			   ma5311_adc_volume_control_get,
			   ma5311_adc_volume_control_put, ma5311_adc_vol_tlv),

	SOC_SINGLE_EXT_TLV(MA5311_ADC2_LEFT_VOL_CTRL_NAME,
			   MA5311_ADC_CH2_17_VOLUME_LEFT, 0,
			   MA5311_ADC_VOL_CTRL_MASK, 0,
			   ma5311_adc_volume_control_get,
			   ma5311_adc_volume_control_put, ma5311_adc_vol_tlv),

	SOC_SINGLE_EXT_TLV(MA5311_ADC2_RIGHT_VOL_CTRL_NAME,
			   MA5311_ADC_CH2_18_VOLUME_RIGHT, 0,
			   MA5311_ADC_VOL_CTRL_MASK, 0,
			   ma5311_adc_volume_control_get,
			   ma5311_adc_volume_control_put, ma5311_adc_vol_tlv),

	SOC_SINGLE_EXT_TLV(MA5311_ADC3_LEFT_VOL_CTRL_NAME,
			   MA5311_ADC_CH3_27_VOLUME_LEFT, 0,
			   MA5311_ADC_VOL_CTRL_MASK, 0,
			   ma5311_adc_volume_control_get,
			   ma5311_adc_volume_control_put, ma5311_adc_vol_tlv),

	SOC_SINGLE_EXT_TLV(MA5311_ADC3_RIGHT_VOL_CTRL_NAME,
			   MA5311_ADC_CH3_28_VOLUME_RIGHT, 0,
			   MA5311_ADC_VOL_CTRL_MASK, 0,
			   ma5311_adc_volume_control_get,
			   ma5311_adc_volume_control_put, ma5311_adc_vol_tlv),

	SOC_SINGLE_EXT_TLV(MA5311_ADC4_LEFT_VOL_CTRL_NAME,
			   MA5311_ADC_CH4_37_VOLUME_LEFT, 0,
			   MA5311_ADC_VOL_CTRL_MASK, 0,
			   ma5311_adc_volume_control_get,
			   ma5311_adc_volume_control_put, ma5311_adc_vol_tlv),

	SOC_SINGLE_EXT_TLV(MA5311_ADC4_RIGHT_VOL_CTRL_NAME,
			   MA5311_ADC_CH4_38_VOLUME_RIGHT, 0,
			   MA5311_ADC_VOL_CTRL_MASK, 0,
			   ma5311_adc_volume_control_get,
			   ma5311_adc_volume_control_put, ma5311_adc_vol_tlv),

	SOC_SINGLE_EXT_TLV(MA5311_ADC1_LEFT_PGA_CTRL_NAME,
			   MA5311_ADC_CH1_09_PGA_LEFT, 0,
			   MA5311_ADC_PGA_CTRL_MASK, 0,
			   ma5311_adc_pga_control_get,
			   ma5311_adc_pga_control_put, ma5311_adc_pga_tlv),

	SOC_SINGLE_EXT_TLV(MA5311_ADC1_RIGHT_PGA_CTRL_NAME,
			   MA5311_ADC_CH1_0A_PGA_RIGHT, 0,
			   MA5311_ADC_PGA_CTRL_MASK, 0,
			   ma5311_adc_pga_control_get,
			   ma5311_adc_pga_control_put, ma5311_adc_pga_tlv),

	SOC_SINGLE_EXT_TLV(MA5311_ADC2_LEFT_PGA_CTRL_NAME,
			   MA5311_ADC_CH2_19_PGA_LEFT, 0,
			   MA5311_ADC_PGA_CTRL_MASK, 0,
			   ma5311_adc_pga_control_get,
			   ma5311_adc_pga_control_put, ma5311_adc_pga_tlv),

	SOC_SINGLE_EXT_TLV(MA5311_ADC2_RIGHT_PGA_CTRL_NAME,
			   MA5311_ADC_CH2_1A_PGA_RIGHT, 0,
			   MA5311_ADC_PGA_CTRL_MASK, 0,
			   ma5311_adc_pga_control_get,
			   ma5311_adc_pga_control_put, ma5311_adc_pga_tlv),

	SOC_SINGLE_EXT_TLV(MA5311_ADC3_LEFT_PGA_CTRL_NAME,
			   MA5311_ADC_CH3_29_PGA_LEFT, 0,
			   MA5311_ADC_PGA_CTRL_MASK, 0,
			   ma5311_adc_pga_control_get,
			   ma5311_adc_pga_control_put, ma5311_adc_pga_tlv),

	SOC_SINGLE_EXT_TLV(MA5311_ADC3_RIGHT_PGA_CTRL_NAME,
			   MA5311_ADC_CH3_2A_PGA_RIGHT, 0,
			   MA5311_ADC_PGA_CTRL_MASK, 0,
			   ma5311_adc_pga_control_get,
			   ma5311_adc_pga_control_put, ma5311_adc_pga_tlv),

	SOC_SINGLE_EXT_TLV(MA5311_ADC4_LEFT_PGA_CTRL_NAME,
			   MA5311_ADC_CH4_39_PGA_LEFT, 0,
			   MA5311_ADC_PGA_CTRL_MASK, 0,
			   ma5311_adc_pga_control_get,
			   ma5311_adc_pga_control_put, ma5311_adc_pga_tlv),

	SOC_SINGLE_EXT_TLV(MA5311_ADC4_RIGHT_PGA_CTRL_NAME,
			   MA5311_ADC_CH4_3A_PGA_RIGHT, 0,
			   MA5311_ADC_PGA_CTRL_MASK, 0,
			   ma5311_adc_pga_control_get,
			   ma5311_adc_pga_control_put, ma5311_adc_pga_tlv),
};

static int ma5311_dapm_aif_in_put(struct snd_kcontrol *kcontrol,
				  struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_dapm_context *dapm =
		snd_soc_dapm_kcontrol_to_dapm(kcontrol);
	struct snd_soc_component *component = snd_soc_dapm_to_component(dapm);
	struct ma5311_priv *ma5311 = snd_soc_component_get_drvdata(component);
	unsigned int val = ucontrol->value.enumerated.item[0];
	unsigned int old_val = snd_soc_dapm_kcontrol_get_value(kcontrol);

	if (val >= ARRAY_SIZE(ma5311_aif_in_source_text)) {
		dev_err(ma5311->dev, "%s: Out of range\n", __func__);
		return -EINVAL;
	}

	if (old_val == val)
		return 0;

	if (ma5311->amp_power_status) {
		dev_warn(ma5311->dev,
			 "Cannot change AIF IN Source during playback\n");
		return -EBUSY;
	}

	return snd_soc_dapm_put_enum_double(kcontrol, ucontrol);
}

static const struct snd_kcontrol_new ma5311_aif_in_source_control = {
	.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
	.name = MA5311_AIF_IN_NAME,
	.info = snd_soc_info_enum_double,
	.get = snd_soc_dapm_get_enum_double,
	.put = ma5311_dapm_aif_in_put,
	.private_value = (unsigned long)&ma5311_aif_in_source_enum,
};

static const struct snd_kcontrol_new ma5311_rx_slot_control =
	SOC_DAPM_ENUM("Route", ma5311_rx_slot_enum);

static int ma5311_aif_in_event(struct snd_soc_dapm_widget *w,
			       struct snd_kcontrol *kcontrol, int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);
	struct ma5311_priv *ma5311 = snd_soc_component_get_drvdata(component);
	unsigned int mux = snd_soc_dapm_kcontrol_get_value(w->kcontrols[0]);

	switch (event) {
	case SND_SOC_DAPM_PRE_PMU:
		switch (mux) {
		case MA5311_MONO_BOTH_MODE:
			regmap_update_bits(ma5311->ctrl_regmap,
					   MA5311_DAC_10_SYSTEM_CTRL3,
					   MA5311_SPK_MODE_MASK,
					   MA5311_SPK_MONO_BOTH);
			regmap_update_bits(ma5311->ctrl_regmap,
					   MA5311_DAC_37_TDM1,
					   MA5311_DAC_TDM_STEREO_MASK,
					   MA5311_DAC_TDM_MONO);
			break;
		case MA5311_STEREO_MODE:
			regmap_update_bits(ma5311->ctrl_regmap,
					   MA5311_DAC_10_SYSTEM_CTRL3,
					   MA5311_SPK_MODE_MASK,
					   MA5311_SPK_STEREO);
			regmap_update_bits(ma5311->ctrl_regmap,
					   MA5311_DAC_37_TDM1,
					   MA5311_DAC_TDM_STEREO_MASK,
					   MA5311_DAC_TDM_STEREO);
			break;
		default:
			dev_err(ma5311->dev, "%s: Invalid value (%u)\n",
				__func__, mux);
			return -EINVAL;
		}

		ma5311->amp_mode = mux;
		break;
	}

	return 0;
}

static int ma5311_power_event(struct snd_soc_dapm_widget *w,
			      struct snd_kcontrol *kcontrol, int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);

	switch (event) {
	case SND_SOC_DAPM_POST_PMU:
		return ma5311_startup(component);
	case SND_SOC_DAPM_PRE_PMD:
		return ma5311_shutdown(component);
	}

	return 0;
}

static int ma5311_adc_event(struct snd_soc_dapm_widget *w,
			    struct snd_kcontrol *kcontrol, int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);
	struct ma5311_priv *ma5311 = snd_soc_component_get_drvdata(component);
	unsigned int format = ma5311->format;

	switch (event) {
	case SND_SOC_DAPM_PRE_PMU:
		regmap_update_bits(ma5311->ctrl_regmap, MA5311_DAC_A2_TOP_MAN2,
				   MA5311_PLL_MASK, MA5311_PLL_ON);

		regmap_update_bits(ma5311->ctrl_regmap,
				   MA5311_DAC_00_SYSTEM_CTRL1,
				   MA5311_POWER_MASK, MA5311_POWER_ON);

		switch (format) {
		case SND_SOC_DAIFMT_I2S:
			regmap_update_bits(ma5311->adc_regmap,
					   MA5311_ADC_CH1_00_GENERAL_SETTING,
					   MA5311_ADC_POWER_MASK,
					   MA5311_ADC_POWER_ON);
			regmap_update_bits(ma5311->adc_regmap,
					   MA5311_ADC_CH1_0E_MUTE_DATA_FLOW,
					   MA5311_ADC_MUTE_BOTH_MASK,
					   MA5311_ADC_BOTH_DEMUTE);
			break;
		case SND_SOC_DAIFMT_DSP_A:
			regmap_update_bits(ma5311->adc_regmap,
					   MA5311_ADC_CH1_00_GENERAL_SETTING,
					   MA5311_ADC_POWER_MASK,
					   MA5311_ADC_POWER_ON);
			regmap_update_bits(ma5311->adc_regmap,
					   MA5311_ADC_CH1_0E_MUTE_DATA_FLOW,
					   MA5311_ADC_MUTE_BOTH_MASK,
					   MA5311_ADC_BOTH_DEMUTE);

			regmap_update_bits(ma5311->adc_regmap,
					   MA5311_ADC_CH2_10_GENERAL_SETTING,
					   MA5311_ADC_POWER_MASK,
					   MA5311_ADC_POWER_ON);
			regmap_update_bits(ma5311->adc_regmap,
					   MA5311_ADC_CH2_1E_MUTE_DATA_FLOW,
					   MA5311_ADC_MUTE_BOTH_MASK,
					   MA5311_ADC_BOTH_DEMUTE);

			regmap_update_bits(ma5311->adc_regmap,
					   MA5311_ADC_CH3_20_GENERAL_SETTING,
					   MA5311_ADC_POWER_MASK,
					   MA5311_ADC_POWER_ON);
			regmap_update_bits(ma5311->adc_regmap,
					   MA5311_ADC_CH3_2E_MUTE_DATA_FLOW,
					   MA5311_ADC_MUTE_BOTH_MASK,
					   MA5311_ADC_BOTH_DEMUTE);

			regmap_update_bits(ma5311->adc_regmap,
					   MA5311_ADC_CH4_30_GENERAL_SETTING,
					   MA5311_ADC_POWER_MASK,
					   MA5311_ADC_POWER_ON);
			regmap_update_bits(ma5311->adc_regmap,
					   MA5311_ADC_CH4_3E_MUTE_DATA_FLOW,
					   MA5311_ADC_MUTE_BOTH_MASK,
					   MA5311_ADC_BOTH_DEMUTE);
			break;
		default:
			dev_err(ma5311->dev, "%s: Invalid value (%u)\n",
				__func__, format);
			return -EINVAL;
		}

		ma5311->adc_power_status = true;
		break;

	case SND_SOC_DAPM_POST_PMD:
		switch (format) {
		case SND_SOC_DAIFMT_I2S:
			regmap_update_bits(ma5311->adc_regmap,
					   MA5311_ADC_CH1_0E_MUTE_DATA_FLOW,
					   MA5311_ADC_MUTE_BOTH_MASK,
					   MA5311_ADC_BOTH_MUTE);
			regmap_update_bits(ma5311->adc_regmap,
					   MA5311_ADC_CH1_00_GENERAL_SETTING,
					   MA5311_ADC_POWER_MASK,
					   MA5311_ADC_POWER_DOWN);
			break;
		case SND_SOC_DAIFMT_DSP_A:
			regmap_update_bits(ma5311->adc_regmap,
					   MA5311_ADC_CH1_0E_MUTE_DATA_FLOW,
					   MA5311_ADC_MUTE_BOTH_MASK,
					   MA5311_ADC_BOTH_MUTE);
			regmap_update_bits(ma5311->adc_regmap,
					   MA5311_ADC_CH1_00_GENERAL_SETTING,
					   MA5311_ADC_POWER_MASK,
					   MA5311_ADC_POWER_DOWN);
			regmap_update_bits(ma5311->adc_regmap,
					   MA5311_ADC_CH2_1E_MUTE_DATA_FLOW,
					   MA5311_ADC_MUTE_BOTH_MASK,
					   MA5311_ADC_BOTH_MUTE);
			regmap_update_bits(ma5311->adc_regmap,
					   MA5311_ADC_CH2_10_GENERAL_SETTING,
					   MA5311_ADC_POWER_MASK,
					   MA5311_ADC_POWER_DOWN);
			regmap_update_bits(ma5311->adc_regmap,
					   MA5311_ADC_CH3_2E_MUTE_DATA_FLOW,
					   MA5311_ADC_MUTE_BOTH_MASK,
					   MA5311_ADC_BOTH_MUTE);
			regmap_update_bits(ma5311->adc_regmap,
					   MA5311_ADC_CH3_20_GENERAL_SETTING,
					   MA5311_ADC_POWER_MASK,
					   MA5311_ADC_POWER_DOWN);
			regmap_update_bits(ma5311->adc_regmap,
					   MA5311_ADC_CH4_3E_MUTE_DATA_FLOW,
					   MA5311_ADC_MUTE_BOTH_MASK,
					   MA5311_ADC_BOTH_MUTE);
			regmap_update_bits(ma5311->adc_regmap,
					   MA5311_ADC_CH4_30_GENERAL_SETTING,
					   MA5311_ADC_POWER_MASK,
					   MA5311_ADC_POWER_DOWN);
			break;
		default:
			dev_err(ma5311->dev, "%s: Invalid value (%u)\n",
				__func__, format);
			return -EINVAL;
		}

		ma5311->adc_power_status = false;

		if (!ma5311->amp_power_status) {
			regmap_update_bits(ma5311->ctrl_regmap,
					   MA5311_DAC_A2_TOP_MAN2,
					   MA5311_PLL_MASK, MA5311_PLL_OFF);

			regmap_update_bits(ma5311->ctrl_regmap,
					   MA5311_DAC_00_SYSTEM_CTRL1,
					   MA5311_POWER_MASK, MA5311_POWER_OFF);
		}
	}

	return 0;
}

static const struct snd_soc_dapm_widget ma5311_dapm_widgets[] = {
	/* Playback */
	SND_SOC_DAPM_AIF_IN("AIF IN", "Playback", 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_MUX_E("AIF IN Source", SND_SOC_NOPM, 0, 0,
			   &ma5311_aif_in_source_control, ma5311_aif_in_event,
			   SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMU),
	SND_SOC_DAPM_MUX("RX Slot Configuration", SND_SOC_NOPM, 0, 0,
			 &ma5311_rx_slot_control),
	SND_SOC_DAPM_OUT_DRV_E("AMP Power", SND_SOC_NOPM, 0, 0, NULL, 0,
			       ma5311_power_event,
			       SND_SOC_DAPM_POST_PMU | SND_SOC_DAPM_PRE_PMD),
	SND_SOC_DAPM_OUTPUT("AOUT1L"),
	SND_SOC_DAPM_OUTPUT("AOUT1R"),

	/* Capture */
	SND_SOC_DAPM_INPUT("ADC IN"),
	SND_SOC_DAPM_ADC_E("ADC", NULL, SND_SOC_NOPM, 0, 0, ma5311_adc_event,
			   SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMD),
	SND_SOC_DAPM_AIF_OUT("AIF OUT", "Capture", 0, SND_SOC_NOPM, 0, 0),
};

static const struct snd_soc_dapm_route ma5311_dapm_routes[] = {
	/* Playback */
	{ "AIF IN Source", "Mono Both", "AIF IN" },
	{ "AIF IN Source", "Stereo", "AIF IN" },

	{ "RX Slot Configuration", "None", "AIF IN Source" },
	{ "RX Slot Configuration", "Slot01", "AIF IN Source" },
	{ "RX Slot Configuration", "Slot23", "AIF IN Source" },
	{ "RX Slot Configuration", "Slot45", "AIF IN Source" },
	{ "RX Slot Configuration", "Slot67", "AIF IN Source" },

	{ "AMP Power", NULL, "RX Slot Configuration" },

	{ "AOUT1L", NULL, "AMP Power" },
	{ "AOUT1R", NULL, "AMP Power" },

	/* Capture */
	{ "ADC", NULL, "ADC IN" },
	{ "AIF OUT", NULL, "ADC" },
};

static int ma5311_probe(struct snd_soc_component *component)
{
	struct ma5311_priv *ma5311 = snd_soc_component_get_drvdata(component);
	int ret;

	if (ma5311->reset_gpio) {
		ret = snd_soc_add_component_controls(component,
						     ma5311_reset_controls,
						     ARRAY_SIZE(ma5311_reset_controls));
		if (ret)
			return ret;
	}

	return ma5311_reset(component);
}

static const struct snd_soc_component_driver ma5311_component = {
	.probe = ma5311_probe,
	.controls = ma5311_snd_controls,
	.num_controls = ARRAY_SIZE(ma5311_snd_controls),
	.dapm_widgets = ma5311_dapm_widgets,
	.num_dapm_widgets = ARRAY_SIZE(ma5311_dapm_widgets),
	.dapm_routes = ma5311_dapm_routes,
	.num_dapm_routes = ARRAY_SIZE(ma5311_dapm_routes),
};

static const struct regmap_config ma5311_ctrl_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,

	.max_register = MA5311_DAC_FF_VERSION,
	.readable_reg = ma5311_ctrl_readable_register,
	.writeable_reg = ma5311_ctrl_writeable_register,
	.volatile_reg = ma5311_ctrl_volatile_register,

	.cache_type = REGCACHE_FLAT,
	.reg_defaults = ma5311_ctrl_reg_def,
	.num_reg_defaults = ARRAY_SIZE(ma5311_ctrl_reg_def),
};

static const struct regmap_config ma5311_adc_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,

	.max_register = MA5311_ADC_CH4_3F_OUTPUT_FORMAT,
	.readable_reg = ma5311_adc_readable_register,
	.writeable_reg = ma5311_adc_writeable_register,

	.cache_type = REGCACHE_FLAT,
	.reg_defaults = ma5311_adc_reg_def,
	.num_reg_defaults = ARRAY_SIZE(ma5311_adc_reg_def),
};

static int ma5311_setup_pll(struct snd_soc_component *component,
			    unsigned int bclk)
{
	struct ma5311_priv *ma5311 = snd_soc_component_get_drvdata(component);
	unsigned int i = 0;
	unsigned int pll_post_n;
	unsigned int pll_n;
	unsigned int pll_f1;
	unsigned int pll_f2;
	unsigned int pll_f3_p_cp;

	dev_dbg(component->dev, "PLL input BCLK: %u Hz\n", bclk);

	if (ma5311->sys_clk_id == MA5311_PLL_CLKIN_BCLK) {
		for (i = 0; i < ma5311->num_of_pll_matches; i++) {
			if (ma5311->pll_matches[i].input_clk == bclk)
				break;
		}

		if (i == ma5311->num_of_pll_matches) {
			dev_warn(component->dev,
				 "%s: No matching value between pll table and SCK\n",
				 __func__);
			return -EINVAL;
		}

		pll_post_n = ma5311->pll_matches[i].post_n;
		pll_n = ma5311->pll_matches[i].n;
		pll_f1 = ma5311->pll_matches[i].f1;
		pll_f2 = ma5311->pll_matches[i].f2;
		pll_f3_p_cp = ma5311->pll_matches[i].f3_p_cp;

		regmap_update_bits(ma5311->ctrl_regmap,
				   MA5311_DAC_A2_TOP_MAN2,
				   MA5311_DAC_PLLIN_CLK_MASK,
				   MA5311_DAC_PLLIN_EXT_OSC);

		regmap_update_bits(ma5311->ctrl_regmap,
				   MA5311_DAC_A2_TOP_MAN2,
				   MA5311_DAC_PLL_REF_CLK1_MASK,
				   MA5311_DAC_PLL_REF_EXT_CLK);

		regmap_update_bits(ma5311->ctrl_regmap,
				   MA5311_DAC_A2_TOP_MAN2,
				   MA5311_DAC_PLL_REF_CLK2_MASK,
				   MA5311_DAC_PLL_REF_CLK2_SCK);

		ma5311->dai_pll_input = MA5311_DAC_PLLIN_EXT_OSC |
					MA5311_DAC_PLL_REF_EXT_CLK |
					MA5311_DAC_PLL_REF_CLK2_SCK;
	} else if (ma5311->sys_clk_id == MA5311_INTERNAL_OSC) {
		pll_post_n = MA5311_INT_OSC_POST_N;
		pll_n = MA5311_INT_OSC_N;
		pll_f1 = MA5311_INT_OSC_F1;
		pll_f2 = MA5311_INT_OSC_F2;
		pll_f3_p_cp = MA5311_INT_OSC_F3_P_CP;

		regmap_update_bits(ma5311->ctrl_regmap,
				   MA5311_DAC_A2_TOP_MAN2,
				   MA5311_DAC_PLLIN_CLK_MASK,
				   MA5311_DAC_PLLIN_INT_OSC);

		regmap_update_bits(ma5311->ctrl_regmap,
				   MA5311_DAC_A2_TOP_MAN2,
				   MA5311_DAC_PLL_REF_CLK1_MASK,
				   MA5311_DAC_PLL_REF_INT_OSC);

		regmap_update_bits(ma5311->ctrl_regmap,
				   MA5311_DAC_A2_TOP_MAN2,
				   MA5311_DAC_PLL_REF_CLK2_MASK,
				   MA5311_DAC_PLL_REF_CLK2_REF1);

		ma5311->dai_pll_input = MA5311_DAC_PLLIN_INT_OSC |
					MA5311_DAC_PLL_REF_INT_OSC |
					MA5311_DAC_PLL_REF_CLK2_REF1;
	} else {
		return 0;
	}

	regmap_update_bits(ma5311->ctrl_regmap,
			   MA5311_DAC_A2_TOP_MAN2,
			   MA5311_PLL_MASK, MA5311_PLL_ON);

	regmap_write(ma5311->ctrl_regmap, MA5311_DAC_8B_PLL_POST_N,
		     pll_post_n);
	ma5311->dai_pll_post_n = pll_post_n;

	regmap_write(ma5311->ctrl_regmap, MA5311_DAC_8C_PLL_N,
		     pll_n);
	ma5311->dai_pll_n = pll_n;

	regmap_write(ma5311->ctrl_regmap, MA5311_DAC_8D_PLL_F1,
		     pll_f1);
	ma5311->dai_pll_f1 = pll_f1;

	regmap_write(ma5311->ctrl_regmap, MA5311_DAC_8E_PLL_F2,
		     pll_f2);
	ma5311->dai_pll_f2 = pll_f2;

	regmap_write(ma5311->ctrl_regmap, MA5311_DAC_8F_PLL_F3_P_CP,
		     pll_f3_p_cp);
	ma5311->dai_pll_f3_p_cp = pll_f3_p_cp;

	return 0;
}

static int ma5311_dai_hw_params(struct snd_pcm_substream *substream,
				struct snd_pcm_hw_params *params,
				struct snd_soc_dai *dai)
{
	struct snd_soc_component *component = dai->component;
	struct ma5311_priv *ma5311 = snd_soc_component_get_drvdata(component);
	unsigned int bclk = 0;
	unsigned int frame_size;
	int ret;

	switch (params_rate(params)) {
	case 48000:
		break;

	default:
		dev_err(component->dev, "%s: unsupported sample rate: %u\n",
			__func__, params_rate(params));

		return -EINVAL;
	}

	if (params_channels(params) > 8) {
		dev_err(component->dev, "%s: unsupported channel count: %u\n",
			__func__, params_channels(params));

		return -EINVAL;
	}

	if (ma5311->format == SND_SOC_DAIFMT_DSP_A) {
		if (ma5311->frame_size)
			frame_size = ma5311->frame_size;
		else
			frame_size = params_channels(params) *
				     params_physical_width(params);

		bclk = params_rate(params) * frame_size;
		dev_dbg(component->dev, "Estimated TDM BCLK: %u Hz\n", bclk);
	} else if (ma5311->format == SND_SOC_DAIFMT_I2S) {
		bclk = params_rate(params) * params_physical_width(params) * 2;
		dev_dbg(component->dev, "Estimated I2S BCLK: %u Hz\n", bclk);
	} else {
		return -EINVAL;
	}

	if (ma5311->sys_clk_id == MA5311_PLL_CLKIN_BCLK) {
		regmap_update_bits(ma5311->ctrl_regmap,
				   MA5311_DAC_00_SYSTEM_CTRL1,
				   MA5311_DAC_CLKSYSTEM_MASK,
				   MA5311_DAC_EXT_CLK_24_576);
		ma5311->dai_sys_clk = MA5311_DAC_EXT_CLK_24_576;
	} else {
		regmap_update_bits(ma5311->ctrl_regmap,
				   MA5311_DAC_00_SYSTEM_CTRL1,
				   MA5311_DAC_CLKSYSTEM_MASK,
				   MA5311_DAC_INT_OSCILLATOR);
		ma5311->dai_sys_clk = MA5311_DAC_INT_OSCILLATOR;
	}

	if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK) {
		if (ma5311->sys_clk_id == MA5311_PLL_CLKIN_BCLK &&
		    ma5311->last_bclk != bclk) {
			dev_dbg(component->dev, "Playback BCLK: %u Hz\n", bclk);
			ret = ma5311_setup_pll(component, bclk);

			if (ret) {
				ma5311->last_bclk = 0;
				dev_err(component->dev,
					"Failed to configure PLL: %d\n", ret);
				return ret;
			}

			ma5311->last_bclk = bclk;
		} else if (ma5311->sys_clk_id == MA5311_INTERNAL_OSC) {
			ret = ma5311_setup_pll(component, MA5311_DUMMY_BCLK);

			if (ret) {
				ma5311->last_bclk = 0;
				dev_err(component->dev,
					"Failed to configure PLL: %d\n", ret);
				return ret;
			}

			ma5311->last_bclk = 0;
		}

		switch (params_format(params)) {
		case SNDRV_PCM_FORMAT_S16_LE:
			regmap_update_bits(ma5311->ctrl_regmap,
					   MA5311_DAC_A1_TOP_MAN1_FOR_SDO,
					   MA5311_TOP_MAN1_SOO_LENGTH_MASK,
					   MA5311_TOP_MAN1_SDO_16B);
			ma5311->dai_sdo_len = MA5311_TOP_MAN1_SDO_16B;
			regmap_update_bits(ma5311->ctrl_regmap,
					   MA5311_DAC_A1_TOP_MAN1_FOR_SDO,
					   MA5311_DAC_A1_SCK_RATE_MASK,
					   MA5311_DAC_A1_SCK_RATE_32FS);
			ma5311->dai_sck_rate = MA5311_DAC_A1_SCK_RATE_32FS;
			regmap_update_bits(ma5311->ctrl_regmap,
					   MA5311_DAC_38_TDM2,
					   MA5311_DAC_38_DATA_LEN_MASK,
					   MA5311_DAC_38_DATA_LEN_16);
			ma5311->dai_tdm2_data_len = MA5311_DAC_38_DATA_LEN_16;
			break;

		case SNDRV_PCM_FORMAT_S32_LE:
			regmap_update_bits(ma5311->ctrl_regmap,
					   MA5311_DAC_A1_TOP_MAN1_FOR_SDO,
					   MA5311_TOP_MAN1_SOO_LENGTH_MASK,
					   MA5311_TOP_MAN1_SDO_24B);
			ma5311->dai_sdo_len = MA5311_TOP_MAN1_SDO_24B;
			regmap_update_bits(ma5311->ctrl_regmap,
					   MA5311_DAC_A1_TOP_MAN1_FOR_SDO,
					   MA5311_DAC_A1_SCK_RATE_MASK,
					   MA5311_DAC_A1_SCK_RATE_64FS);
			ma5311->dai_sck_rate = MA5311_DAC_A1_SCK_RATE_64FS;
			regmap_update_bits(ma5311->ctrl_regmap,
					   MA5311_DAC_38_TDM2,
					   MA5311_DAC_38_DATA_LEN_MASK,
					   MA5311_DAC_38_DATA_LEN_32);
			ma5311->dai_tdm2_data_len = MA5311_DAC_38_DATA_LEN_32;
			break;

		default:
			dev_err(component->dev,
				"%s: unsupported PCM format: %d\n", __func__,
				params_format(params));
			return -EINVAL;
		}

		switch (ma5311->format) {
		case SND_SOC_DAIFMT_I2S:
			regmap_update_bits(ma5311->ctrl_regmap,
					   MA5311_DAC_37_TDM1,
					   MA5311_TDM_SLOT0_RX_POS_MASK |
					   MA5311_TDM_SLOT1_RX_POS_MASK,
					   MA5311_DISABLE_TDM_SLOT);
			regmap_update_bits(ma5311->ctrl_regmap,
					   MA5311_DAC_A1_TOP_MAN1_FOR_SDO,
					   MA5311_TOP_MAN1_O_FORMAT_MASK,
					   MA5311_TOP_MAN1_O_FORMAT_I2S);
			ma5311->dai_tdm1_rx_pos = MA5311_DISABLE_TDM_SLOT;
			ma5311->dai_o_format = MA5311_TOP_MAN1_O_FORMAT_I2S;
			break;

		case SND_SOC_DAIFMT_DSP_A:
			regmap_update_bits(ma5311->ctrl_regmap,
					   MA5311_DAC_A1_TOP_MAN1_FOR_SDO,
					   MA5311_TOP_MAN1_O_FORMAT_MASK,
					   MA5311_TOP_MAN1_O_FORMAT_TDM);
			ma5311->dai_o_format = MA5311_TOP_MAN1_O_FORMAT_TDM;
			break;

		default:
			return -EINVAL;
		}
	}

	if (substream->stream == SNDRV_PCM_STREAM_CAPTURE) {
		regmap_update_bits(ma5311->ctrl_regmap,
				   MA5311_DAC_B8_TOP_MAN5,
				   MA5311_DAC_ADC_CLK_ON_MASK,
				   MA5311_DAC_ADC_CLK_ON);
		ma5311->dai_adc_clk = MA5311_DAC_ADC_CLK_ON;

		if (ma5311->sys_clk_id == MA5311_PLL_CLKIN_BCLK &&
		    ma5311->last_bclk != bclk) {
			dev_dbg(component->dev, "Capture BCLK: %u Hz\n", bclk);
			ret = ma5311_setup_pll(component, bclk);
			if (ret) {
				ma5311->last_bclk = 0;
				dev_err(component->dev,
					"Failed to configure PLL: %d\n", ret);
				return ret;
			}

			ma5311->last_bclk = bclk;
		} else if (ma5311->sys_clk_id == MA5311_INTERNAL_OSC) {
			ret = ma5311_setup_pll(component, MA5311_DUMMY_BCLK);

			if (ret) {
				ma5311->last_bclk = 0;
				dev_err(component->dev,
					"Failed to configure PLL: %d\n", ret);
				return ret;
			}

			ma5311->last_bclk = 0;
		}

		switch (params_format(params)) {
		case SNDRV_PCM_FORMAT_S16_LE:
			regmap_update_bits(ma5311->ctrl_regmap,
					   MA5311_DAC_38_TDM2,
					   MA5311_DAC_38_DATA_LEN_MASK,
					   MA5311_DAC_38_DATA_LEN_16);
			ma5311->dai_tdm2_data_len = MA5311_DAC_38_DATA_LEN_16;
			regmap_update_bits(ma5311->ctrl_regmap,
					   MA5311_DAC_A1_TOP_MAN1_FOR_SDO,
					   MA5311_TOP_MAN1_SOO_LENGTH_MASK,
					   MA5311_TOP_MAN1_SDO_16B);
			ma5311->dai_sdo_len = MA5311_TOP_MAN1_SDO_16B;
			regmap_update_bits(ma5311->ctrl_regmap,
					   MA5311_DAC_A1_TOP_MAN1_FOR_SDO,
					   MA5311_DAC_A1_SCK_RATE_MASK,
					   MA5311_DAC_A1_SCK_RATE_32FS);
			ma5311->dai_sck_rate = MA5311_DAC_A1_SCK_RATE_32FS;

			regmap_update_bits(ma5311->adc_regmap,
					   MA5311_ADC_CH1_0F_OUTPUT_FORMAT,
					   MA5311_ADC_OUTPUT_WORD_LENGTH_MASK,
					   MA5311_ADC_WORD_LENGTH_16);
			ma5311->dai_adc1_word_len = MA5311_ADC_WORD_LENGTH_16;
			regmap_update_bits(ma5311->adc_regmap,
					   MA5311_ADC_CH2_1F_OUTPUT_FORMAT,
					   MA5311_ADC_OUTPUT_WORD_LENGTH_MASK,
					   MA5311_ADC_WORD_LENGTH_16);
			ma5311->dai_adc2_word_len = MA5311_ADC_WORD_LENGTH_16;
			regmap_update_bits(ma5311->adc_regmap,
					   MA5311_ADC_CH3_2F_OUTPUT_FORMAT,
					   MA5311_ADC_OUTPUT_WORD_LENGTH_MASK,
					   MA5311_ADC_WORD_LENGTH_16);
			ma5311->dai_adc3_word_len = MA5311_ADC_WORD_LENGTH_16;
			regmap_update_bits(ma5311->adc_regmap,
					   MA5311_ADC_CH4_3F_OUTPUT_FORMAT,
					   MA5311_ADC_OUTPUT_WORD_LENGTH_MASK,
					   MA5311_ADC_WORD_LENGTH_16);
			ma5311->dai_adc4_word_len = MA5311_ADC_WORD_LENGTH_16;

			regmap_update_bits(ma5311->adc_regmap,
					   MA5311_ADC_CH1_0F_OUTPUT_FORMAT,
					   MA5311_ADC_OUTPUT_SCK_RATE_MASK,
					   MA5311_ADC_SCK_RATE_16BIT_CFG);
			ma5311->dai_adc1_sck_rate = MA5311_ADC_SCK_RATE_16BIT_CFG;
			regmap_update_bits(ma5311->adc_regmap,
					   MA5311_ADC_CH2_1F_OUTPUT_FORMAT,
					   MA5311_ADC_OUTPUT_SCK_RATE_MASK,
					   MA5311_ADC_SCK_RATE_16BIT_CFG);
			ma5311->dai_adc2_sck_rate = MA5311_ADC_SCK_RATE_16BIT_CFG;
			regmap_update_bits(ma5311->adc_regmap,
					   MA5311_ADC_CH3_2F_OUTPUT_FORMAT,
					   MA5311_ADC_OUTPUT_SCK_RATE_MASK,
					   MA5311_ADC_SCK_RATE_16BIT_CFG);
			ma5311->dai_adc3_sck_rate = MA5311_ADC_SCK_RATE_16BIT_CFG;
			regmap_update_bits(ma5311->adc_regmap,
					   MA5311_ADC_CH4_3F_OUTPUT_FORMAT,
					   MA5311_ADC_OUTPUT_SCK_RATE_MASK,
					   MA5311_ADC_SCK_RATE_16BIT_CFG);
			ma5311->dai_adc4_sck_rate = MA5311_ADC_SCK_RATE_16BIT_CFG;
			break;

		case SNDRV_PCM_FORMAT_S32_LE:
			regmap_update_bits(ma5311->ctrl_regmap,
					   MA5311_DAC_38_TDM2,
					   MA5311_DAC_38_DATA_LEN_MASK,
					   MA5311_DAC_38_DATA_LEN_32);
			ma5311->dai_tdm2_data_len = MA5311_DAC_38_DATA_LEN_32;
			regmap_update_bits(ma5311->ctrl_regmap,
					   MA5311_DAC_A1_TOP_MAN1_FOR_SDO,
					   MA5311_TOP_MAN1_SOO_LENGTH_MASK,
					   MA5311_TOP_MAN1_SDO_24B);
			ma5311->dai_sdo_len = MA5311_TOP_MAN1_SDO_24B;
			regmap_update_bits(ma5311->ctrl_regmap,
					   MA5311_DAC_A1_TOP_MAN1_FOR_SDO,
					   MA5311_DAC_A1_SCK_RATE_MASK,
					   MA5311_DAC_A1_SCK_RATE_64FS);
			ma5311->dai_sck_rate = MA5311_DAC_A1_SCK_RATE_64FS;

			regmap_update_bits(ma5311->adc_regmap,
					   MA5311_ADC_CH1_0F_OUTPUT_FORMAT,
					   MA5311_ADC_OUTPUT_WORD_LENGTH_MASK,
					   MA5311_ADC_WORD_LENGTH_24);
			ma5311->dai_adc1_word_len = MA5311_ADC_WORD_LENGTH_24;
			regmap_update_bits(ma5311->adc_regmap,
					   MA5311_ADC_CH2_1F_OUTPUT_FORMAT,
					   MA5311_ADC_OUTPUT_WORD_LENGTH_MASK,
					   MA5311_ADC_WORD_LENGTH_24);
			ma5311->dai_adc2_word_len = MA5311_ADC_WORD_LENGTH_24;
			regmap_update_bits(ma5311->adc_regmap,
					   MA5311_ADC_CH3_2F_OUTPUT_FORMAT,
					   MA5311_ADC_OUTPUT_WORD_LENGTH_MASK,
					   MA5311_ADC_WORD_LENGTH_24);
			ma5311->dai_adc3_word_len = MA5311_ADC_WORD_LENGTH_24;
			regmap_update_bits(ma5311->adc_regmap,
					   MA5311_ADC_CH4_3F_OUTPUT_FORMAT,
					   MA5311_ADC_OUTPUT_WORD_LENGTH_MASK,
					   MA5311_ADC_WORD_LENGTH_24);
			ma5311->dai_adc4_word_len = MA5311_ADC_WORD_LENGTH_24;

			regmap_update_bits(ma5311->adc_regmap,
					   MA5311_ADC_CH1_0F_OUTPUT_FORMAT,
					   MA5311_ADC_OUTPUT_SCK_RATE_MASK,
					   MA5311_ADC_SCK_RATE_24BIT_CFG);
			ma5311->dai_adc1_sck_rate = MA5311_ADC_SCK_RATE_24BIT_CFG;
			regmap_update_bits(ma5311->adc_regmap,
					   MA5311_ADC_CH2_1F_OUTPUT_FORMAT,
					   MA5311_ADC_OUTPUT_SCK_RATE_MASK,
					   MA5311_ADC_SCK_RATE_24BIT_CFG);
			ma5311->dai_adc2_sck_rate = MA5311_ADC_SCK_RATE_24BIT_CFG;
			regmap_update_bits(ma5311->adc_regmap,
					   MA5311_ADC_CH3_2F_OUTPUT_FORMAT,
					   MA5311_ADC_OUTPUT_SCK_RATE_MASK,
					   MA5311_ADC_SCK_RATE_24BIT_CFG);
			ma5311->dai_adc3_sck_rate = MA5311_ADC_SCK_RATE_24BIT_CFG;
			regmap_update_bits(ma5311->adc_regmap,
					   MA5311_ADC_CH4_3F_OUTPUT_FORMAT,
					   MA5311_ADC_OUTPUT_SCK_RATE_MASK,
					   MA5311_ADC_SCK_RATE_24BIT_CFG);
			ma5311->dai_adc4_sck_rate = MA5311_ADC_SCK_RATE_24BIT_CFG;
			break;
		default:
			dev_err(component->dev,
				"%s: unsupported PCM format: %d\n", __func__,
				params_format(params));
			return -EINVAL;
		}

		switch (ma5311->format) {
		case SND_SOC_DAIFMT_I2S:
			dev_info(component->dev, "Working in I2S TX Mode\n");
			regmap_write(ma5311->ctrl_regmap,
				     MA5311_DAC_39_DATA_PATH,
				     MA5311_ADC_DATA_PATH_I2S);
			ma5311->dai_data_path = MA5311_ADC_DATA_PATH_I2S;

			regmap_write(ma5311->ctrl_regmap,
				     MA5311_DAC_3A_TDM_SLOT_ENABLE,
				     MA5311_TDM_SLOT_DISABLE_ALL);
			ma5311->dai_tdm_slot_enable = MA5311_TDM_SLOT_DISABLE_ALL;

			regmap_update_bits(ma5311->ctrl_regmap,
					   MA5311_DAC_91_ADC_DAC_MIX,
					   MA5311_DAC_ADC_DAC_MIX_CH_MASK,
					   MA5311_ADC_MIX_CH0);
			ma5311->dai_adc_mix_ch = MA5311_ADC_MIX_CH0;

			regmap_update_bits(ma5311->ctrl_regmap,
					   MA5311_DAC_A1_TOP_MAN1_FOR_SDO,
					   MA5311_TOP_MAN1_O_FORMAT_MASK,
					   MA5311_TOP_MAN1_O_FORMAT_I2S);
			ma5311->dai_o_format = MA5311_TOP_MAN1_O_FORMAT_I2S;

			break;

		case SND_SOC_DAIFMT_DSP_A:
			dev_info(component->dev, "Working in TDM TX Mode\n");
			regmap_update_bits(ma5311->ctrl_regmap,
					   MA5311_DAC_A1_TOP_MAN1_FOR_SDO,
					   MA5311_TOP_MAN1_O_FORMAT_MASK,
					   MA5311_TOP_MAN1_O_FORMAT_TDM);
			ma5311->dai_o_format = MA5311_TOP_MAN1_O_FORMAT_TDM;

			if (!ma5311->flag_dai_tdm) {
				regmap_update_bits(ma5311->ctrl_regmap,
						   MA5311_DAC_38_TDM2,
						   MA5311_ADC_TDM2_SETTING_MASK,
						   MA5311_DAC_38_CAPTURE_8CH_CFG);
				ma5311->dai_tdm2_capture_cfg = MA5311_DAC_38_CAPTURE_8CH_CFG;

				regmap_write(ma5311->ctrl_regmap,
					     MA5311_DAC_39_DATA_PATH, MA5311_ADC_DATA_PATH_TDM_8CH);
				ma5311->dai_data_path = MA5311_ADC_DATA_PATH_TDM_8CH;

				regmap_write(ma5311->ctrl_regmap,
					     MA5311_DAC_3A_TDM_SLOT_ENABLE,
					     MA5311_TDM_SLOT_ENABLE_ALL);
				ma5311->dai_tdm_slot_enable = MA5311_TDM_SLOT_ENABLE_ALL;
			}

			break;
		}
	}

	return 0;
}

static int ma5311_dai_set_fmt(struct snd_soc_dai *dai, unsigned int fmt)
{
	struct snd_soc_component *component = dai->component;
	struct ma5311_priv *ma5311 = snd_soc_component_get_drvdata(component);

	switch (fmt & SND_SOC_DAIFMT_FORMAT_MASK) {
	case SND_SOC_DAIFMT_I2S:
	case SND_SOC_DAIFMT_DSP_A:
		break;
	default:
		return -EINVAL;
	}

	switch (fmt & SND_SOC_DAIFMT_INV_MASK) {
	case SND_SOC_DAIFMT_NB_NF:
	case SND_SOC_DAIFMT_NB_IF:
	case SND_SOC_DAIFMT_IB_NF:
	case SND_SOC_DAIFMT_IB_IF:
		break;
	default:
		return -EINVAL;
	}

	switch (fmt & SND_SOC_DAIFMT_FORMAT_MASK) {
	case SND_SOC_DAIFMT_I2S:
	case SND_SOC_DAIFMT_DSP_A:
		break;

	default:
		return -EINVAL;
	}

	switch (fmt & SND_SOC_DAIFMT_MASTER_MASK) {
	case SND_SOC_DAIFMT_CBC_CFC:
		dev_dbg(component->dev, "BCLK and frame clock consumer\n");
		regmap_update_bits(ma5311->ctrl_regmap,
				   MA5311_DAC_01_INPUT1_CTRL1,
				   MA5311_CONTROLLER_DEVICE_MASK,
				   MA5311_DEVICE_MODE);
		regmap_update_bits(ma5311->ctrl_regmap,
				   MA5311_DAC_B8_TOP_MAN5,
				   MA5311_LRCK_SCK_MAS_CLK_SEL_MASK,
				   MA5311_LRCK_SCK_CLK_SLAVE_MODE);
		ma5311->dai_clk_mode = MA5311_DEVICE_MODE;
		ma5311->dai_mas_clk_sel = MA5311_LRCK_SCK_CLK_SLAVE_MODE;
		break;

	case SND_SOC_DAIFMT_CBP_CFP:
		dev_dbg(component->dev, "BCLK and frame clock provider\n");
		regmap_update_bits(ma5311->ctrl_regmap,
				   MA5311_DAC_01_INPUT1_CTRL1,
				   MA5311_CONTROLLER_DEVICE_MASK,
				   MA5311_CONTROLLER_MODE);
		regmap_update_bits(ma5311->ctrl_regmap,
				   MA5311_DAC_B8_TOP_MAN5,
				   MA5311_LRCK_SCK_MAS_CLK_SEL_MASK,
				   MA5311_LRCK_SCK_CLK_MASTER_MODE);

		ma5311->dai_clk_mode = MA5311_CONTROLLER_MODE;
		ma5311->dai_mas_clk_sel = MA5311_LRCK_SCK_CLK_MASTER_MODE;
		break;

	default:
		dev_err(component->dev,
			"%s: Unsupported Controller/Device : 0x%x\n", __func__,
			fmt);
		return -EINVAL;
	}

	switch (fmt & SND_SOC_DAIFMT_INV_MASK) {
	case SND_SOC_DAIFMT_NB_NF:
		dev_dbg(component->dev, "Normal BCLK, normal frame clock\n");
		regmap_update_bits(ma5311->ctrl_regmap,
				   MA5311_DAC_01_INPUT1_CTRL1,
				   MA5311_LEFTPOL_MASK |
				   MA5311_SCK_RISING_MASK,
				   MA5311_LOW_FIRST_CH |
				   MA5311_SCK_FALLING_EDGE);
		ma5311->dai_leftpol = MA5311_LOW_FIRST_CH;
		ma5311->dai_sck_edge = MA5311_SCK_FALLING_EDGE;
		break;

	case SND_SOC_DAIFMT_NB_IF:
		dev_dbg(component->dev, "Normal BCLK, inverted frame clock\n");
		regmap_update_bits(ma5311->ctrl_regmap,
				   MA5311_DAC_01_INPUT1_CTRL1,
				   MA5311_LEFTPOL_MASK |
				   MA5311_SCK_RISING_MASK,
				   MA5311_HIGH_FIRST_CH |
				   MA5311_SCK_FALLING_EDGE);
		ma5311->dai_leftpol = MA5311_HIGH_FIRST_CH;
		ma5311->dai_sck_edge = MA5311_SCK_FALLING_EDGE;
		break;

	case SND_SOC_DAIFMT_IB_NF:
		dev_dbg(component->dev, "Inverted BCLK, normal frame clock\n");
		regmap_update_bits(ma5311->ctrl_regmap,
				   MA5311_DAC_01_INPUT1_CTRL1,
				   MA5311_LEFTPOL_MASK |
				   MA5311_SCK_RISING_MASK,
				   MA5311_LOW_FIRST_CH |
				   MA5311_SCK_RISING_EDGE);
		ma5311->dai_leftpol = MA5311_LOW_FIRST_CH;
		ma5311->dai_sck_edge = MA5311_SCK_RISING_EDGE;
		break;

	case SND_SOC_DAIFMT_IB_IF:
		dev_dbg(component->dev,
			"Inverted BCLK, inverted frame clock\n");
		regmap_update_bits(ma5311->ctrl_regmap,
				   MA5311_DAC_01_INPUT1_CTRL1,
				   MA5311_LEFTPOL_MASK | MA5311_SCK_RISING_MASK,
				   MA5311_HIGH_FIRST_CH |
				   MA5311_SCK_RISING_EDGE);
		ma5311->dai_leftpol = MA5311_HIGH_FIRST_CH;
		ma5311->dai_sck_edge = MA5311_SCK_RISING_EDGE;
		break;

	default:
		dev_err(component->dev,
			"%s: Unsupported Bit & Frameclock : 0x%x\n", __func__,
			fmt);
		return -EINVAL;
	}

	ma5311->format = fmt & SND_SOC_DAIFMT_FORMAT_MASK;

	return 0;
}

static int ma5311_dai_set_sysclk(struct snd_soc_dai *dai, int clk_id,
				 unsigned int freq, int dir)
{
	struct snd_soc_component *component = dai->component;
	struct ma5311_priv *ma5311 = snd_soc_component_get_drvdata(component);

	switch (clk_id) {
	case MA5311_PLL_CLKIN_BCLK:
	case MA5311_INTERNAL_OSC:
		if (clk_id == MA5311_PLL_CLKIN_BCLK)
			dev_dbg(component->dev, "PLL input: BCLK\n");
		break;

	default:
		dev_err(component->dev, "%s: Invalid clk id: %d\n", __func__,
			clk_id);
		return -EINVAL;
	}

	ma5311->sys_clk_id = clk_id;

	return 0;
}

static int ma5311_dai_set_tdm_slot(struct snd_soc_dai *dai,
				   unsigned int tx_mask, unsigned int rx_mask,
				   int slots, int slot_width)
{
	struct snd_soc_component *component = dai->component;
	struct ma5311_priv *ma5311 = snd_soc_component_get_drvdata(component);
	unsigned int rx_val = MA5311_TDM_SLOT0_RX_POS_0 |
			      MA5311_TDM_SLOT1_RX_POS_1;
	int ret;

	/* Reject invalid frame geometry before changing the hardware. */
	switch (slot_width) {
	case 16:
	case 32:
		break;
	default:
		dev_err(component->dev, "%s: unsupported TDM slot width: %d\n",
			__func__, slot_width);
		return -EINVAL;
	}

	switch (slots) {
	case 8:
		break;
	default:
		dev_err(component->dev, "%s: unsupported TDM slot count: %d\n",
			__func__, slots);
		return -EINVAL;
	}

	if (rx_mask & ~GENMASK(7, 0)) {
		dev_err(component->dev,
			"RX mask %#x exceeds %d slots\n", rx_mask, slots);
		return -EINVAL;
	}

	if (tx_mask != 0 && tx_mask != GENMASK(7, 0))
		return -EINVAL;

	switch (rx_mask) {
	case 0:
		break;

	case BIT(0) | BIT(1):
		rx_val = MA5311_TDM_SLOT0_RX_POS_0 |
			 MA5311_TDM_SLOT1_RX_POS_1;
		break;

	case BIT(2) | BIT(3):
		rx_val = MA5311_TDM_SLOT0_RX_POS_2 |
			 MA5311_TDM_SLOT1_RX_POS_3;
		break;

	case BIT(4) | BIT(5):
		rx_val = MA5311_TDM_SLOT0_RX_POS_4 |
			 MA5311_TDM_SLOT1_RX_POS_5;
		break;

	case BIT(6) | BIT(7):
		rx_val = MA5311_TDM_SLOT0_RX_POS_6 |
			 MA5311_TDM_SLOT1_RX_POS_7;
		break;

	default:
		dev_err(component->dev, "Unsupported RX mask: %#x\n",
			rx_mask);
		return -EINVAL;
	}

	ret = regmap_update_bits(ma5311->ctrl_regmap,
				 MA5311_DAC_37_TDM1,
				 MA5311_TDM_SLOT0_RX_POS_MASK |
				 MA5311_TDM_SLOT1_RX_POS_MASK,
				 rx_val);
	if (ret)
		return ret;

	ma5311->dai_tdm1_rx_pos = rx_val;

	switch (tx_mask) {
	case 0:
		break;

	case GENMASK(7, 0):
		regmap_update_bits(ma5311->ctrl_regmap,
				   MA5311_DAC_38_TDM2,
				   MA5311_ADC_TDM2_SETTING_MASK,
				   MA5311_DAC_38_CAPTURE_8CH_CFG);
		ma5311->dai_tdm2_capture_cfg = MA5311_DAC_38_CAPTURE_8CH_CFG;

		regmap_write(ma5311->ctrl_regmap,
			     MA5311_DAC_39_DATA_PATH, MA5311_ADC_DATA_PATH_TDM_8CH);
		ma5311->dai_data_path = MA5311_ADC_DATA_PATH_TDM_8CH;

		regmap_write(ma5311->ctrl_regmap,
			     MA5311_DAC_3A_TDM_SLOT_ENABLE,
			     MA5311_TDM_SLOT_ENABLE_ALL);
		ma5311->dai_tdm_slot_enable = MA5311_TDM_SLOT_ENABLE_ALL;
		break;

	default:
		dev_err(component->dev, "Unsupported TX mask: %#x\n",
			tx_mask);
		return -EINVAL;
	}

	ma5311->frame_size = slots * slot_width;

	dev_dbg(component->dev, "TDM slots=%d width=%d\n", slots, slot_width);

	if (!ma5311->flag_dai_tdm)
		ma5311->flag_dai_tdm = true;

	return 0;
}

static int ma5311_dai_mute_stream(struct snd_soc_dai *dai, int mute, int stream)
{
	struct snd_soc_component *component = dai->component;
	struct ma5311_priv *ma5311 = snd_soc_component_get_drvdata(component);
	unsigned int val = MA5311_SPK_UNMUTE;
	int ret;

	if (stream == SNDRV_PCM_STREAM_CAPTURE)
		return 0;

	if (mute)
		val = MA5311_SPK_MUTE;

	ret = regmap_update_bits(ma5311->ctrl_regmap,
				 MA5311_DAC_0E_MUTE_VOL_CTRL,
				 MA5311_DAC_MUTE_VOL_MASK, val);
	if (ret)
		return ret;

	ma5311->dai_spk_mute = val;

	return 0;
}

static const struct snd_soc_dai_ops ma5311_dai_ops_amp = {
	.hw_params = ma5311_dai_hw_params,
	.set_fmt = ma5311_dai_set_fmt,
	.set_sysclk = ma5311_dai_set_sysclk,
	.set_tdm_slot = ma5311_dai_set_tdm_slot,
	.mute_stream = ma5311_dai_mute_stream,
};

#define MA5311_RATES_PLAYBACK SNDRV_PCM_RATE_48000
#define MA5311_RATES_CAPTURE SNDRV_PCM_RATE_48000
#define MA5311_FORMATS (SNDRV_PCM_FMTBIT_S16_LE | SNDRV_PCM_FMTBIT_S32_LE)

static struct snd_soc_dai_driver ma5311_dai[] = {
	{
		.name = "ma5311-amplifier",
		.id = 0,
		.playback = {
			.stream_name = "Playback",
			.channels_min = 1,
			.channels_max = 8,
			.rates = MA5311_RATES_PLAYBACK,
			.formats = MA5311_FORMATS,
		},
		.capture = {
			.stream_name = "Capture",
			.channels_min = 1,
			.channels_max = 8,
			.rates = MA5311_RATES_CAPTURE,
			.formats = MA5311_FORMATS,
		},
		.ops = &ma5311_dai_ops_amp,
		.symmetric_rate = 1,
		.symmetric_sample_bits = 1,
	},
};

static void ma5311_unregister_ancillary_client(void *data)
{
	struct i2c_client *client = data;

	i2c_unregister_device(client);
}

static irqreturn_t ma5311_irq_thread(int irq, void *data)
{
	struct ma5311_priv *ma5311 = data;
	unsigned int dac_status;
	int ret = 0;

	ret = regmap_read(ma5311->ctrl_regmap,
			  MA5311_DAC_EA_DAC_STATUS, &dac_status);
	if (ret) {
		dev_err_ratelimited(ma5311->dev,
				    "I2C Read Failed During Interrupt Handling\n");
		return IRQ_NONE;
	}

	if (!(dac_status & MA5311_DAC_EA_FAULT_MASK))
		return IRQ_NONE;

	dev_err_ratelimited(ma5311->dev, "FAULT Asserted\n");

	return IRQ_HANDLED;
}

static int ma5311_i2c_probe(struct i2c_client *client)
{
	struct ma5311_priv *ma5311;
	int ret;
	unsigned int irq_type;

	ma5311 = devm_kzalloc(&client->dev, sizeof(*ma5311), GFP_KERNEL);
	if (!ma5311)
		return -ENOMEM;

	ma5311->ctrl_regmap = devm_regmap_init_i2c(client,
						   &ma5311_ctrl_regmap_config);
	if (IS_ERR(ma5311->ctrl_regmap))
		return dev_err_probe(&client->dev, PTR_ERR(ma5311->ctrl_regmap),
				     "%s: Failed to allocate control regmap\n",
				     __func__);

	ma5311->adc_client = i2c_new_ancillary_device(client, "adc", 0x3f);
	if (IS_ERR(ma5311->adc_client))
		return dev_err_probe(&client->dev, PTR_ERR(ma5311->adc_client),
				     "Failed to create ADC ancillary client\n");

	ret = devm_add_action_or_reset(&client->dev,
				       ma5311_unregister_ancillary_client,
				       ma5311->adc_client);
	if (ret)
		return ret;

	ma5311->adc_regmap = devm_regmap_init_i2c(ma5311->adc_client,
						  &ma5311_adc_regmap_config);
	if (IS_ERR(ma5311->adc_regmap))
		return dev_err_probe(&client->dev, PTR_ERR(ma5311->adc_regmap),
				     "Failed to allocate ADC regmap\n");

	ma5311->reset_gpio = devm_gpiod_get_optional(&client->dev, "reset",
						     GPIOD_OUT_LOW);
	if (IS_ERR(ma5311->reset_gpio))
		return dev_err_probe(&client->dev, PTR_ERR(ma5311->reset_gpio),
				     "Failed to acquire reset GPIO\n");

	if (ma5311->reset_gpio)
		msleep(MA5311_RESET_RECOVERY_MS);

	ma5311->amp_mode = MA5311_MONO_BOTH_MODE;
	ma5311->num_of_pll_matches = ARRAY_SIZE(ma5311_pll_matches);
	ma5311->pll_matches = ma5311_pll_matches;
	ma5311->format = SND_SOC_DAIFMT_I2S;
	ma5311->sys_clk_id = MA5311_PLL_CLKIN_BCLK;
	ma5311->dev = &client->dev;
	ma5311->frame_size = 0;
	ma5311->dai_sys_clk = 0;
	ma5311->dai_mas_clk_sel = MA5311_LRCK_SCK_CLK_SLAVE_MODE;
	ma5311->dai_adc_clk = 0;
	ma5311->dai_adc_mix_ch = MA5311_ADC_MIX_CH0;
	ma5311->dai_clk_mode = MA5311_DEVICE_MODE;
	ma5311->dai_leftpol = MA5311_LOW_FIRST_CH;
	ma5311->dai_sck_edge = MA5311_SCK_FALLING_EDGE;
	ma5311->dai_spk_mute = MA5311_SPK_MUTE;
	ma5311->dai_tdm1_rx_pos = MA5311_TDM_SLOT0_RX_POS_0 |
				  MA5311_TDM_SLOT1_RX_POS_1;
	ma5311->dai_tdm2_data_len = MA5311_DAC_38_DATA_LEN_16;
	ma5311->dai_tdm2_capture_cfg = MA5311_DAC_38_CAPTURE_8CH_CFG;
	ma5311->dai_data_path = MA5311_ADC_DATA_PATH_CH0;
	ma5311->dai_tdm_slot_enable = MA5311_TDM_SLOT_DISABLE_ALL;
	ma5311->dai_pll_input = MA5311_DAC_PLLIN_EXT_OSC |
				MA5311_DAC_PLL_REF_EXT_CLK |
				MA5311_DAC_PLL_REF_CLK2_SCK;
	ma5311->dai_pll_post_n = MA5311_PLL_POST_N_DEFAULT;
	ma5311->dai_pll_n = MA5311_PLL_N_DEFAULT;
	ma5311->dai_pll_f1 = MA5311_PLL_F1_DEFAULT;
	ma5311->dai_pll_f2 = MA5311_PLL_F2_DEFAULT;
	ma5311->dai_pll_f3_p_cp = MA5311_PLL_F3_P_CP_DEFAULT;
	ma5311->dai_sdo_len = MA5311_TOP_MAN1_SDO_16B;
	ma5311->dai_sck_rate = MA5311_DAC_A1_SCK_RATE_32FS;
	ma5311->dai_o_format = MA5311_TOP_MAN1_O_FORMAT_I2S;
	ma5311->dai_adc1_word_len = MA5311_ADC_WORD_LENGTH_24;
	ma5311->dai_adc1_sck_rate = MA5311_ADC_SCK_RATE_24BIT_CFG;
	ma5311->dai_adc2_word_len = MA5311_ADC_WORD_LENGTH_24;
	ma5311->dai_adc2_sck_rate = MA5311_ADC_SCK_RATE_24BIT_CFG;
	ma5311->dai_adc3_word_len = MA5311_ADC_WORD_LENGTH_24;
	ma5311->dai_adc3_sck_rate = MA5311_ADC_SCK_RATE_24BIT_CFG;
	ma5311->dai_adc4_word_len = MA5311_ADC_WORD_LENGTH_24;
	ma5311->dai_adc4_sck_rate = MA5311_ADC_SCK_RATE_24BIT_CFG;
	ma5311->flag_ext_rst = false;
	ma5311->flag_dai_tdm = false;
	i2c_set_clientdata(client, ma5311);

	ret = devm_snd_soc_register_component(&client->dev, &ma5311_component,
					      ma5311_dai, 1);
	if (ret) {
		dev_err(&client->dev, "Failed to register component: %d\n",
			ret);
		return ret;
	}

	if (client->irq > 0) {
		irq_type = irq_get_trigger_type(client->irq);
		if (irq_type != IRQ_TYPE_EDGE_FALLING)
			return dev_err_probe(&client->dev, -EINVAL,
					     "Falling-edge IRQ required\n");

		ret = devm_request_threaded_irq(&client->dev, client->irq, NULL,
						ma5311_irq_thread, IRQF_ONESHOT,
						"ma5311", ma5311);
		if (ret)
			return dev_err_probe(&client->dev, ret,
					     "Failed to request IRQ %d\n",
					     client->irq);
	} else {
		dev_warn(&client->dev, "No IRQ configured\n");
	}

	return ret;
}

static const struct i2c_device_id ma5311_i2c_id[] = {
	{ .name = "ma5311", .driver_data = 0 },
	{ }
};

MODULE_DEVICE_TABLE(i2c, ma5311_i2c_id);

static const struct of_device_id ma5311_of_match[] = {
	{ .compatible = "irondevice,ma5311" },
	{ }
};

MODULE_DEVICE_TABLE(of, ma5311_of_match);

static struct i2c_driver ma5311_i2c_driver = {
	.driver = {
		.name = "ma5311",
		.of_match_table = ma5311_of_match,
	},
	.probe = ma5311_i2c_probe,
	.id_table = ma5311_i2c_id,
};

module_i2c_driver(ma5311_i2c_driver);

MODULE_DESCRIPTION("ALSA SoC MA5311 driver");
MODULE_AUTHOR("Hyunuk Son, <hyunuk.son@irondevice.com>");
MODULE_LICENSE("GPL");
