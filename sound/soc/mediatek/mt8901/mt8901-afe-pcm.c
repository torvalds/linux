// SPDX-License-Identifier: GPL-2.0
/*
 * MediaTek ALSA SoC AFE platform driver for 8901
 *
 * Copyright (c) 2026 MediaTek Inc.
 * Author: Trevor Wu <trevor.wu@mediatek.com>
 *         Weiyi Hsieh <weiyi.hsieh@mediatek.com>
 */

#include <linux/delay.h>
#include <sound/pcm_params.h>
#include "mt8901-afe-common.h"
#include "mt8901-reg.h"
#include "../common/mtk-afe-fe-dai.h"

#define MICROSECONDS_PER_SECOND (1000000UL)
#define STEREO_CH 2
#define CLK_RATE_26M		26000000
#define CM_UPDATE_CNT_OFFSET	10
#define MT8901_CM0_MAX_CH 8
#define MT8901_CM1_MAX_CH 16
#define MT8901_CM2_MAX_CH 32

/* experience values */
#define IO_INTF_DELAY_IN_SAMPLES 3
#define SERIAL_TO_PARALLEL_DELAY_IN_SAMPLES 1
#define CHANNEL_MERGE_DELAY_IN_SAMPLES 1
#define INTERCONN_DELAY_IN_SAMPLES 1

#define MTK_PCM_RATES (SNDRV_PCM_RATE_8000_48000 |\
		       SNDRV_PCM_RATE_88200 |\
		       SNDRV_PCM_RATE_96000 |\
		       SNDRV_PCM_RATE_176400 |\
		       SNDRV_PCM_RATE_192000 |\
		       SNDRV_PCM_RATE_352800 |\
		       SNDRV_PCM_RATE_384000)

#define MTK_PCM_FORMATS (SNDRV_PCM_FMTBIT_S16_LE |\
			 SNDRV_PCM_FMTBIT_S24_LE |\
			 SNDRV_PCM_FMTBIT_S32_LE)

struct mtk_dai_memif_priv {
	unsigned int fs_timing;
	unsigned int domain;
	unsigned int minlen;
	unsigned int maxlen;
};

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

struct mt8901_afe_memif_minlen {
	unsigned int len;
	unsigned int reg_value;
};

static const struct mt8901_afe_memif_minlen mt8901_memif_minlen[] = {
	{ .len = 0, .reg_value = 0, },
	{ .len = 16, .reg_value = 1, },
	{ .len = 32, .reg_value = 2, },
	{ .len = 64, .reg_value = 3, },
};

static int mt8901_memif_set_minlen(struct mtk_base_afe *afe,
				   int id, unsigned int len)
{
	int i, value = 0;
	struct mtk_base_afe_memif *memif = &afe->memif[id];
	const struct mtk_base_memif_data *data = memif->data;

	if (data->minlen_reg < 0)
		return 0;

	for (i = 0; i < ARRAY_SIZE(mt8901_memif_minlen); i++)
		if (mt8901_memif_minlen[i].len == len)
			value = mt8901_memif_minlen[i].reg_value;

	regmap_update_bits(afe->regmap, data->minlen_reg,
			   data->minlen_mask << data->minlen_shift,
			   value << data->minlen_shift);
	return 0;
}

struct mt8901_afe_memif_maxlen {
	unsigned int len;
	unsigned int reg_value;
};

static const struct mt8901_afe_memif_maxlen mt8901_memif_maxlen[] = {
	{ .len = 4, .reg_value = 0, },
	{ .len = 16, .reg_value = 1, },
	{ .len = 32, .reg_value = 2, },
	{ .len = 64, .reg_value = 3, },
};

static int mt8901_memif_set_maxlen(struct mtk_base_afe *afe,
				   int id, unsigned int len)
{
	int i, value = 0;
	struct mtk_base_afe_memif *memif = &afe->memif[id];
	const struct mtk_base_memif_data *data = memif->data;

	if (data->maxlen_reg < 0)
		return 0;

	for (i = 0; i < ARRAY_SIZE(mt8901_memif_maxlen); i++)
		if (mt8901_memif_maxlen[i].len == len)
			value = mt8901_memif_maxlen[i].reg_value;

	regmap_update_bits(afe->regmap, data->maxlen_reg,
			   data->maxlen_mask << data->maxlen_shift,
			   value << data->maxlen_shift);

	return 0;
}

static int mt8901_memif_set_domain(struct mtk_base_afe *afe,
				   int id, unsigned int domain)
{
	struct mtk_base_afe_memif *memif = &afe->memif[id];
	const struct mtk_base_memif_data *data = memif->data;

	if (data->domain_reg >= 0)
		regmap_update_bits(afe->regmap, data->domain_reg,
				   data->domain_mask << data->domain_shift,
				   domain << data->domain_shift);

	return 0;
}

static void mt8901_afe_irq_clear(struct mtk_base_afe *afe,
				 const struct mtk_base_irq_data *irq_data)
{
	unsigned int val = 0;

	regmap_read(afe->regmap, irq_data->irq_clr_reg, &val);
	regmap_update_bits(afe->regmap, irq_data->irq_clr_reg,
			   BIT(irq_data->irq_clr_shift),
			   ~val & BIT(irq_data->irq_clr_shift));
}

static void mt8901_afe_irq_enable(struct mtk_base_afe *afe,
				  const struct mtk_base_irq_data *irq_data)
{
	if (irq_data->irq_mask_reg >= 0)
		regmap_set_bits(afe->regmap, irq_data->irq_mask_reg,
				BIT(irq_data->irq_mask_shift));

	if (irq_data->irq_en_reg >= 0)
		regmap_set_bits(afe->regmap, irq_data->irq_en_reg,
				BIT(irq_data->irq_en_shift));
}

static void mt8901_afe_irq_disable(struct mtk_base_afe *afe,
				   const struct mtk_base_irq_data *irq_data)
{
	if (irq_data->irq_en_reg >= 0)
		regmap_clear_bits(afe->regmap, irq_data->irq_en_reg,
				  BIT(irq_data->irq_en_shift));

	/* clear pending IRQ */
	mt8901_afe_irq_clear(afe, irq_data);

	if (irq_data->irq_mask_reg >= 0)
		regmap_clear_bits(afe->regmap, irq_data->irq_mask_reg,
				  BIT(irq_data->irq_mask_shift));
}

static void mt8901_afe_irq_configure(struct mtk_base_afe *afe, int id,
				     int fs, unsigned int domain,
				     unsigned int counter)
{
	struct mtk_base_afe_memif *memif = &afe->memif[id];
	struct mtk_base_afe_irq *irqs = &afe->irqs[memif->irq_usage];
	const struct mtk_base_irq_data *irq_data = irqs->irq_data;
	int msk, shift;

	/* set irq counter */
	msk = irq_data->irq_cnt_maskbit;
	shift = irq_data->irq_cnt_shift;
	regmap_update_bits(afe->regmap, irq_data->irq_cnt_reg,
			   msk << shift, counter << shift);

	if (irq_data->irq_fs_reg >= 0) {
		msk = irq_data->irq_fs_maskbit;
		shift = irq_data->irq_fs_shift;
		regmap_update_bits(afe->regmap, irq_data->irq_fs_reg,
				   msk << shift, fs << shift);
	}

	if (irq_data->irq_domain_reg >= 0) {
		msk = irq_data->irq_domain_maskbit;
		shift = irq_data->irq_domain_shift;
		regmap_update_bits(afe->regmap, irq_data->irq_domain_reg,
				   msk << shift, domain << shift);
	}
}

static unsigned long mt8901_get_prefetch_delay(struct mtk_base_afe *afe,
					       int id, unsigned int minlen,
					       unsigned int rate,
					       unsigned int channel,
					       unsigned int bitwidth)
{
	unsigned long delay_us = 0;
	unsigned long pbuf_delay;

	if (rate == 0 || channel == 0 || bitwidth == 0) {
		dev_warn(afe->dev,
			 "%s(), unexpected parameter rate %u, ch %u, bit %u\n",
			 __func__, rate, channel, bitwidth);
		return 0;
	}

	delay_us = IO_INTF_DELAY_IN_SAMPLES +
		   SERIAL_TO_PARALLEL_DELAY_IN_SAMPLES +
		   CHANNEL_MERGE_DELAY_IN_SAMPLES +
		   INTERCONN_DELAY_IN_SAMPLES;

	pbuf_delay = minlen * BITS_PER_BYTE / (channel * bitwidth);
	delay_us += pbuf_delay;
	delay_us = delay_us * MICROSECONDS_PER_SECOND / rate;

	return delay_us;
}

static int mt8901_afe_fe_hw_params(struct snd_pcm_substream *substream,
				   struct snd_pcm_hw_params *params,
				   struct snd_soc_dai *dai)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(dai);
	struct mt8901_afe_private *afe_priv = afe->platform_priv;
	int id = snd_soc_rtd_to_cpu(rtd, 0)->id;
	const struct mt8901_afe_channel_merge *cm = mt8901_afe_found_cm(dai);
	struct mtk_dai_memif_priv *memif_priv = afe_priv->dai_priv[id];
	unsigned int channels = params_channels(params);
	unsigned int rate = params_rate(params);
	unsigned int domain = memif_priv->domain;
	int ret;

	/* only the UL memifs behind a channel merge have a cm */
	if (cm) {
		ret = mt8901_afe_config_cm(afe, cm, channels, rate, domain);
		if (ret)
			return ret;
	}

	mt8901_memif_set_domain(afe, id, domain);

	mt8901_memif_set_minlen(afe, id, memif_priv->minlen);

	mt8901_memif_set_maxlen(afe, id, memif_priv->maxlen);

	return mtk_afe_fe_hw_params(substream, params, dai);
}

static int mt8901_afe_fe_trigger(struct snd_pcm_substream *substream, int cmd,
				 struct snd_soc_dai *dai)
{
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(dai);
	const struct mt8901_afe_channel_merge *cm = mt8901_afe_found_cm(dai);
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_pcm_runtime * const runtime = substream->runtime;
	int id = snd_soc_rtd_to_cpu(rtd, 0)->id;
	struct mtk_base_afe_memif *memif = &afe->memif[id];
	struct mtk_base_afe_irq *irqs = &afe->irqs[memif->irq_usage];
	const struct mtk_base_irq_data *irq_data = irqs->irq_data;
	unsigned int counter = runtime->period_size;
	struct mt8901_afe_private *afe_priv = afe->platform_priv;
	struct mtk_dai_memif_priv *memif_priv = afe_priv->dai_priv[id];
	int fs;
	int ret;

	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
	case SNDRV_PCM_TRIGGER_RESUME:
		/* set irq fs */
		fs = afe->irq_fs(substream, runtime->rate);
		if (fs < 0)
			return -EINVAL;

		ret = mtk_memif_set_enable(afe, id);
		if (ret) {
			dev_err(afe->dev,
				"%s(), error, id %d, memif enable, ret %d\n",
				__func__, id, ret);
			return ret;
		}

		mt8901_afe_enable_cm(afe, cm, true);

		mt8901_afe_irq_configure(afe, id, fs, memif_priv->domain,
					 counter);

		/* delay for uplink */
		if (substream->stream == SNDRV_PCM_STREAM_CAPTURE) {
			unsigned long prefetch_delay =
				mt8901_get_prefetch_delay(afe, id,
							  memif_priv->minlen,
							  runtime->rate,
							  runtime->channels,
							  runtime->sample_bits);

			udelay(prefetch_delay);
		}

		/* enable interrupt */
		mt8901_afe_irq_enable(afe, irq_data);
		return 0;
	case SNDRV_PCM_TRIGGER_STOP:
	case SNDRV_PCM_TRIGGER_SUSPEND:
		mt8901_afe_enable_cm(afe, cm, false);

		ret = mtk_memif_set_disable(afe, id);
		if (ret)
			dev_err(afe->dev,
				"%s(), error, id %d, memif enable, ret %d\n",
				__func__, id, ret);

		/* disable interrupt */
		mt8901_afe_irq_disable(afe, irq_data);
		return ret;
	default:
		return -EINVAL;
	}
}

static const struct snd_soc_dai_ops mt8901_afe_fe_dai_ops = {
	.startup	= mtk_afe_fe_startup,
	.shutdown	= mtk_afe_fe_shutdown,
	.hw_params	= mt8901_afe_fe_hw_params,
	.hw_free	= mtk_afe_fe_hw_free,
	.prepare	= mtk_afe_fe_prepare,
	.trigger	= mt8901_afe_fe_trigger,
};

static struct snd_soc_dai_driver mt8901_memif_dai_driver[] = {
	/* FE DAIs: memory interfaces to CPU */
	{
		.name = "DL0",
		.id = MT8901_AFE_MEMIF_DL0,
		.playback = {
			.stream_name = "DL0",
			.channels_min = 1,
			.channels_max = STEREO_CH,
			.rates = MTK_PCM_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mt8901_afe_fe_dai_ops,
	},
	{
		.name = "DL1",
		.id = MT8901_AFE_MEMIF_DL1,
		.playback = {
			.stream_name = "DL1",
			.channels_min = 1,
			.channels_max = STEREO_CH,
			.rates = MTK_PCM_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mt8901_afe_fe_dai_ops,
	},
	{
		.name = "DL2",
		.id = MT8901_AFE_MEMIF_DL2,
		.playback = {
			.stream_name = "DL2",
			.channels_min = 1,
			.channels_max = STEREO_CH,
			.rates = MTK_PCM_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mt8901_afe_fe_dai_ops,
	},
	{
		.name = "DL3",
		.id = MT8901_AFE_MEMIF_DL3,
		.playback = {
			.stream_name = "DL3",
			.channels_min = 1,
			.channels_max = STEREO_CH,
			.rates = MTK_PCM_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mt8901_afe_fe_dai_ops,
	},
	{
		.name = "DL4",
		.id = MT8901_AFE_MEMIF_DL4,
		.playback = {
			.stream_name = "DL4",
			.channels_min = 1,
			.channels_max = STEREO_CH,
			.rates = MTK_PCM_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mt8901_afe_fe_dai_ops,
	},
	{
		.name = "DL5",
		.id = MT8901_AFE_MEMIF_DL5,
		.playback = {
			.stream_name = "DL5",
			.channels_min = 1,
			.channels_max = STEREO_CH,
			.rates = MTK_PCM_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mt8901_afe_fe_dai_ops,
	},
	{
		.name = "DL_24CH",
		.id = MT8901_AFE_MEMIF_DL_24CH_0,
		.playback = {
			.stream_name = "DL_24CH",
			.channels_min = 1,
			.channels_max = MT8901_CM0_MAX_CH,
			.rates = MTK_PCM_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mt8901_afe_fe_dai_ops,
	},
	{
		.name = "UL0",
		.id = MT8901_AFE_MEMIF_UL0,
		.capture = {
			.stream_name = "UL0",
			.channels_min = 1,
			.channels_max = STEREO_CH,
			.rates = MTK_PCM_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mt8901_afe_fe_dai_ops,
	},
	{
		.name = "UL1",
		.id = MT8901_AFE_MEMIF_UL1,
		.capture = {
			.stream_name = "UL1",
			.channels_min = 1,
			.channels_max = STEREO_CH,
			.rates = MTK_PCM_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mt8901_afe_fe_dai_ops,
	},
	{
		.name = "UL2",
		.id = MT8901_AFE_MEMIF_UL2,
		.capture = {
			.stream_name = "UL2",
			.channels_min = 1,
			.channels_max = STEREO_CH,
			.rates = MTK_PCM_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mt8901_afe_fe_dai_ops,
	},
	{
		.name = "UL3",
		.id = MT8901_AFE_MEMIF_UL3,
		.capture = {
			.stream_name = "UL3",
			.channels_min = 1,
			.channels_max = STEREO_CH,
			.rates = MTK_PCM_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mt8901_afe_fe_dai_ops,
	},
	{
		.name = "UL4",
		.id = MT8901_AFE_MEMIF_UL4,
		.capture = {
			.stream_name = "UL4",
			.channels_min = 1,
			.channels_max = STEREO_CH,
			.rates = MTK_PCM_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mt8901_afe_fe_dai_ops,
	},
	{
		.name = "UL5",
		.id = MT8901_AFE_MEMIF_UL5,
		.capture = {
			.stream_name = "UL5",
			.channels_min = 1,
			.channels_max = STEREO_CH,
			.rates = MTK_PCM_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mt8901_afe_fe_dai_ops,
	},
	{
		.name = "VUL_CM0",
		.id = MT8901_AFE_MEMIF_VUL_CM0,
		.capture = {
			.stream_name = "VUL_CM0",
			.channels_min = 1,
			.channels_max = MT8901_CM0_MAX_CH,
			.rates = MTK_PCM_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mt8901_afe_fe_dai_ops,
	},
	{
		.name = "VUL_CM1",
		.id = MT8901_AFE_MEMIF_VUL_CM1,
		.capture = {
			.stream_name = "VUL_CM1",
			.channels_min = 1,
			.channels_max = MT8901_CM1_MAX_CH,
			.rates = MTK_PCM_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mt8901_afe_fe_dai_ops,
	},
	{
		.name = "VUL_CM2",
		.id = MT8901_AFE_MEMIF_VUL_CM2,
		.capture = {
			.stream_name = "VUL_CM2",
			.channels_min = 1,
			.channels_max = MT8901_CM2_MAX_CH,
			.rates = MTK_PCM_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mt8901_afe_fe_dai_ops,
	},
};
