// SPDX-License-Identifier: GPL-2.0
/*
 * MediaTek ALSA SoC AFE platform driver for 8901
 *
 * Copyright (c) 2026 MediaTek Inc.
 * Author: Trevor Wu <trevor.wu@mediatek.com>
 *         Weiyi Hsieh <weiyi.hsieh@mediatek.com>
 */

#include "mt8901-afe-common.h"
#include "mt8901-reg.h"

#define CLK_RATE_26M		26000000
#define CM_UPDATE_CNT_OFFSET	10

struct mt8901_afe_rate {
	unsigned int rate;
	unsigned int reg_value;
};

static const struct mt8901_afe_rate mt8901_afe_rates[] = {
	{ .rate = 8000, .reg_value = 0, },
	{ .rate = 11025, .reg_value = 1, },
	{ .rate = 12000, .reg_value = 2, },
	{ .rate = 16000, .reg_value = 4, },
	{ .rate = 22050, .reg_value = 5, },
	{ .rate = 24000, .reg_value = 6, },
	{ .rate = 32000, .reg_value = 8, },
	{ .rate = 44100, .reg_value = 9, },
	{ .rate = 48000, .reg_value = 10, },
	{ .rate = 88200, .reg_value = 13, },
	{ .rate = 96000, .reg_value = 14, },
	{ .rate = 176400, .reg_value = 17, },
	{ .rate = 192000, .reg_value = 18, },
	{ .rate = 352800, .reg_value = 21, },
	{ .rate = 384000, .reg_value = 22, },
};

int mt8901_afe_fs_timing(struct device *dev, unsigned int rate)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(mt8901_afe_rates); i++)
		if (mt8901_afe_rates[i].rate == rate)
			return mt8901_afe_rates[i].reg_value;

	dev_err(dev, "rate %u invalid!!!\n", rate);

	return -EINVAL;
}

enum {
	MT8901_AFE_CM0,
	MT8901_AFE_CM1,
	MT8901_AFE_CM2,
	MT8901_AFE_CM_NUM,
};

struct mt8901_afe_channel_merge {
	int id;
	int reg;
	unsigned int sel_shift;
	unsigned int sel_maskbit;
	unsigned int sel_default;
	unsigned int ch_num_shift;
	unsigned int ch_num_maskbit;
	unsigned int en_shift;
	unsigned int en_maskbit;
	unsigned int update_cnt_shift;
	unsigned int update_cnt_maskbit;
	unsigned int update_cnt_default;
	unsigned int domain_shift;
	unsigned int domain_maskbit;
	unsigned int fs_shift;
	unsigned int fs_maskbit;
	unsigned int output_mux_shift;
	unsigned int output_mux_maskbit;
};

static const struct mt8901_afe_channel_merge
	mt8901_afe_cm[MT8901_AFE_CM_NUM] = {
	[MT8901_AFE_CM0] = {
		.id = MT8901_AFE_CM0,
		.reg = AFE_CM0_CON0,
		.sel_shift = 31,
		.sel_maskbit = 0x1,
		.sel_default = 0,
		.ch_num_shift = 2,
		.ch_num_maskbit = 0x1f,
		.en_shift = 0,
		.en_maskbit = 0x1,
		.update_cnt_shift = 16,
		.update_cnt_maskbit = 0x7fff,
		.update_cnt_default = 0x6,
		.domain_shift = 13,
		.domain_maskbit = 0x7,
		.fs_shift = 8,
		.fs_maskbit = 0x1f,
		.output_mux_shift = 7,
		.output_mux_maskbit = 0x1,
	},
	[MT8901_AFE_CM1] = {
		.id = MT8901_AFE_CM1,
		.reg = AFE_CM1_CON0,
		.sel_shift = 31,
		.sel_maskbit = 0x1,
		.sel_default = 0,
		.ch_num_shift = 2,
		.ch_num_maskbit = 0x1f,
		.en_shift = 0,
		.en_maskbit = 0x1,
		.update_cnt_shift = 16,
		.update_cnt_maskbit = 0x7fff,
		.update_cnt_default = 0x6,
		.domain_shift = 13,
		.domain_maskbit = 0x7,
		.fs_shift = 8,
		.fs_maskbit = 0x1f,
		.output_mux_shift = 7,
		.output_mux_maskbit = 0x1,
	},
	[MT8901_AFE_CM2] = {
		.id = MT8901_AFE_CM2,
		.reg = AFE_CM2_CON0,
		.sel_shift = 31,
		.sel_maskbit = 0x1,
		.sel_default = 0,
		.ch_num_shift = 2,
		.ch_num_maskbit = 0x1f,
		.en_shift = 0,
		.en_maskbit = 0x1,
		.update_cnt_shift = 16,
		.update_cnt_maskbit = 0x7fff,
		.update_cnt_default = 0x6,
		.domain_shift = 13,
		.domain_maskbit = 0x7,
		.fs_shift = 8,
		.fs_maskbit = 0x1f,
		.output_mux_shift = 7,
		.output_mux_maskbit = 0x1,
	},
};

static int mt8901_afe_memif_is_ul(int id)
{
	if (id >= MT8901_AFE_MEMIF_UL_START && id < MT8901_AFE_MEMIF_END)
		return 1;
	else
		return 0;
}

static const struct mt8901_afe_channel_merge *
	mt8901_afe_found_cm(struct snd_soc_dai *dai)
{
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(dai);
	int id = -EINVAL;

	if (mt8901_afe_memif_is_ul(dai->id) == 0)
		return NULL;

	switch (dai->id) {
	case MT8901_AFE_MEMIF_VUL_CM0:
		id = MT8901_AFE_CM0;
		break;
	case MT8901_AFE_MEMIF_VUL_CM1:
		id = MT8901_AFE_CM1;
		break;
	case MT8901_AFE_MEMIF_VUL_CM2:
		id = MT8901_AFE_CM2;
		break;
	default:
		break;
	}

	if (id < 0) {
		dev_dbg(afe->dev, "%s, memif %d cannot find CM!\n",
			__func__, dai->id);
		return NULL;
	}

	return &mt8901_afe_cm[id];
}

static unsigned int mt8901_afe_cm_derive_update_cnt(unsigned int rate,
						    unsigned int channels)
{
	unsigned int cnt;

	if (!rate || !channels)
		return 0;

	/* ((26M/fs) - 10) / ceil(ch/2) - 1 */
	cnt = CLK_RATE_26M / rate;
	if (cnt <= CM_UPDATE_CNT_OFFSET)
		return 0;

	cnt = (cnt - CM_UPDATE_CNT_OFFSET) / ((channels + 1) / 2);
	if (cnt <= 1)
		return 0;

	return cnt - 1;
}

static int mt8901_afe_config_cm(struct mtk_base_afe *afe,
				const struct mt8901_afe_channel_merge *cm,
				unsigned int channels, unsigned int rate,
				unsigned int domain)
{
	unsigned int update_cnt;
	int fs_index;

	if (!cm)
		return -EINVAL;

	fs_index = mt8901_afe_fs_timing(afe->dev, rate);
	if (fs_index < 0)
		return fs_index;

	regmap_update_bits(afe->regmap,
			   cm->reg,
			   cm->sel_maskbit << cm->sel_shift,
			   cm->sel_default << cm->sel_shift);

	regmap_update_bits(afe->regmap,
			   cm->reg,
			   cm->ch_num_maskbit << cm->ch_num_shift,
			   (channels - 1) << cm->ch_num_shift);

	update_cnt = mt8901_afe_cm_derive_update_cnt(rate, channels);
	regmap_update_bits(afe->regmap,
			   cm->reg,
			   cm->update_cnt_maskbit << cm->update_cnt_shift,
			   update_cnt << cm->update_cnt_shift);

	regmap_update_bits(afe->regmap,
			   cm->reg,
			   cm->domain_maskbit << cm->domain_shift,
			   domain << cm->domain_shift);

	regmap_update_bits(afe->regmap,
			   cm->reg,
			   cm->fs_maskbit << cm->fs_shift,
			   (unsigned int)fs_index << cm->fs_shift);

	return 0;
}

static int mt8901_afe_enable_cm(struct mtk_base_afe *afe,
				const struct mt8901_afe_channel_merge *cm,
				bool enable)
{
	if (!cm)
		return -EINVAL;

	regmap_update_bits(afe->regmap,
			   cm->reg,
			   cm->en_maskbit << cm->en_shift,
			   enable << cm->en_shift);

	return 0;
}
