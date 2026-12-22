// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * PCM179X ASoC codec driver
 *
 * Copyright (c) Amarula Solutions B.V. 2013
 *
 *     Michael Trimarchi <michael@amarulasolutions.com>
 */

#include <linux/module.h>
#include <linux/slab.h>
#include <linux/kernel.h>
#include <linux/device.h>

#include <sound/core.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/initval.h>
#include <sound/soc.h>
#include <sound/tlv.h>
#include <linux/of.h>
#include <linux/property.h>

#include "pcm179x.h"

#define PCM179X_DAC_VOL_LEFT	0x10
#define PCM179X_DAC_VOL_RIGHT	0x11
#define PCM179X_FMT_CONTROL	0x12
#define PCM179X_MODE_CONTROL	0x13
#define PCM179X_SOFT_MUTE	PCM179X_FMT_CONTROL

#define PCM179X_FMT_MASK	0x70
#define PCM179X_FMT_SHIFT	4
#define PCM179X_MUTE_MASK	0x01
#define PCM179X_MUTE_SHIFT	0
#define PCM179X_ATLD_ENABLE	(1 << 7)

static const struct reg_default pcm179x_reg_defaults[] = {
	{ 0x10, 0xff },
	{ 0x11, 0xff },
	{ 0x12, 0x50 },
	{ 0x13, 0x00 },
	{ 0x14, 0x00 },
	{ 0x15, 0x01 },
	{ 0x16, 0x00 },
	{ 0x17, 0x00 },
};

static bool pcm179x_accessible_reg(struct device *dev, unsigned int reg)
{
	return reg >= 0x10 && reg <= 0x17;
}

static bool pcm179x_writeable_reg(struct device *dev, unsigned int reg)
{
	bool accessible;

	accessible = pcm179x_accessible_reg(dev, reg);

	return accessible && reg != 0x16 && reg != 0x17;
}

struct pcm179x_private {
	struct regmap *regmap;
	unsigned int format;
	unsigned int rate;
	enum pcm179x_type codec_model;
};

struct pcm179x_fmt_table {
	unsigned int fmt;	/* SND_SOC_DAIFMT_* */
	unsigned int width;	/* sample width in bits */
	unsigned int value;	/* FMT[2:0] */
};

/*
 * Register 18 FMT[2:0] is not encoded the same way by every model: value 001
 * and value 100 are 20-bit and 16-bit I2S on the PCM1792A/PCM1796 but 32-bit
 * and 32-bit I2S on the PCM1795, and neither model has a 32-bit
 * left-justified mode.
 *
 * The PCM1792A/PCM1796 have no 32-bit format at all, so a 32-bit container
 * keeps the 24-bit value and is clocked out as 24-bit data, as this driver has
 * always done. Only the PCM1795 has real 32-bit formats.
 */
static const struct pcm179x_fmt_table pcm179x_fmt[] = {
	{ SND_SOC_DAIFMT_RIGHT_J, 16, 0 },
	{ SND_SOC_DAIFMT_RIGHT_J, 24, 2 },
	{ SND_SOC_DAIFMT_RIGHT_J, 32, 2 },
	{ SND_SOC_DAIFMT_LEFT_J,  24, 3 },
	{ SND_SOC_DAIFMT_LEFT_J,  32, 3 },
	{ SND_SOC_DAIFMT_I2S,     16, 4 },
	{ SND_SOC_DAIFMT_I2S,     24, 5 },
	{ SND_SOC_DAIFMT_I2S,     32, 5 },
};

static const struct pcm179x_fmt_table pcm1795_fmt[] = {
	{ SND_SOC_DAIFMT_RIGHT_J, 16, 0 },
	{ SND_SOC_DAIFMT_RIGHT_J, 24, 2 },
	{ SND_SOC_DAIFMT_RIGHT_J, 32, 1 },
	{ SND_SOC_DAIFMT_LEFT_J,  24, 3 },
	{ SND_SOC_DAIFMT_LEFT_J,  32, 3 },
	{ SND_SOC_DAIFMT_I2S,     24, 5 },
	{ SND_SOC_DAIFMT_I2S,     32, 4 },
};

struct pcm179x_model {
	const struct pcm179x_fmt_table *fmt;
	unsigned int num_fmt;
};

static const struct pcm179x_model pcm179x_models[] = {
	[PCM1792A] = { pcm179x_fmt, ARRAY_SIZE(pcm179x_fmt) },
	[PCM1795] = { pcm1795_fmt, ARRAY_SIZE(pcm1795_fmt) },
	[PCM1796] = { pcm179x_fmt, ARRAY_SIZE(pcm179x_fmt) },
};

static int pcm179x_fmt_value(struct pcm179x_private *priv, unsigned int fmt,
			     unsigned int width)
{
	const struct pcm179x_model *model = &pcm179x_models[priv->codec_model];
	const struct pcm179x_fmt_table *fmt_tbl = model->fmt;

	for (unsigned int i = 0; i < model->num_fmt; i++)
		if (fmt_tbl[i].fmt == fmt && fmt_tbl[i].width == width)
			return fmt_tbl[i].value;

	return -EINVAL;
}

static int pcm179x_set_dai_fmt(struct snd_soc_dai *codec_dai,
                             unsigned int format)
{
	struct snd_soc_component *component = codec_dai->component;
	struct pcm179x_private *priv = snd_soc_component_get_drvdata(component);

	priv->format = format;

	return 0;
}

static int pcm179x_mute(struct snd_soc_dai *dai, int mute, int direction)
{
	struct snd_soc_component *component = dai->component;
	struct pcm179x_private *priv = snd_soc_component_get_drvdata(component);
	int ret;

	ret = regmap_update_bits(priv->regmap, PCM179X_SOFT_MUTE,
				 PCM179X_MUTE_MASK, !!mute);
	if (ret < 0)
		return ret;

	return 0;
}

static int pcm179x_hw_params(struct snd_pcm_substream *substream,
			     struct snd_pcm_hw_params *params,
			     struct snd_soc_dai *dai)
{
	struct snd_soc_component *component = dai->component;
	struct pcm179x_private *priv = snd_soc_component_get_drvdata(component);
	int val, ret;

	priv->rate = params_rate(params);

	val = pcm179x_fmt_value(priv, priv->format & SND_SOC_DAIFMT_FORMAT_MASK,
				params_width(params));
	if (val < 0) {
		dev_err(component->dev, "Invalid DAI format\n");
		return val;
	}

	val = val << PCM179X_FMT_SHIFT | PCM179X_ATLD_ENABLE;

	ret = regmap_update_bits(priv->regmap, PCM179X_FMT_CONTROL,
				 PCM179X_FMT_MASK | PCM179X_ATLD_ENABLE, val);
	if (ret < 0)
		return ret;

	return 0;
}

static const u64 pcm179x_selectable_formats =
	SND_SOC_POSSIBLE_DAIFMT_I2S	|
	SND_SOC_POSSIBLE_DAIFMT_LEFT_J  |
	SND_SOC_POSSIBLE_DAIFMT_RIGHT_J;

static const struct snd_soc_dai_ops pcm179x_dai_ops = {
	.set_fmt	= pcm179x_set_dai_fmt,
	.hw_params	= pcm179x_hw_params,
	.mute_stream	= pcm179x_mute,
	.auto_selectable_formats	= &pcm179x_selectable_formats,
	.num_auto_selectable_formats	= 1,
	.no_capture_mute = 1,
};

static const DECLARE_TLV_DB_SCALE(pcm179x_dac_tlv, -12000, 50, 1);

static const struct snd_kcontrol_new pcm179x_controls[] = {
	SOC_DOUBLE_R_RANGE_TLV("DAC Playback Volume", PCM179X_DAC_VOL_LEFT,
			 PCM179X_DAC_VOL_RIGHT, 0, 0xf, 0xff, 0,
			 pcm179x_dac_tlv),
	SOC_SINGLE("DAC Invert Output Switch", PCM179X_MODE_CONTROL, 7, 1, 0),
	SOC_SINGLE("DAC Rolloff Filter Switch", PCM179X_MODE_CONTROL, 1, 1, 0),
};

static const struct snd_soc_dapm_widget pcm179x_dapm_widgets[] = {
SND_SOC_DAPM_OUTPUT("IOUTL+"),
SND_SOC_DAPM_OUTPUT("IOUTL-"),
SND_SOC_DAPM_OUTPUT("IOUTR+"),
SND_SOC_DAPM_OUTPUT("IOUTR-"),
};

static const struct snd_soc_dapm_route pcm179x_dapm_routes[] = {
	{ "IOUTL+", NULL, "Playback" },
	{ "IOUTL-", NULL, "Playback" },
	{ "IOUTR+", NULL, "Playback" },
	{ "IOUTR-", NULL, "Playback" },
};

static struct snd_soc_dai_driver pcm179x_dai = {
	.name = "pcm179x-hifi",
	.playback = {
		.stream_name = "Playback",
		.channels_min = 2,
		.channels_max = 2,
		.rates = SNDRV_PCM_RATE_CONTINUOUS,
		.rate_min = 10000,
		.rate_max = 200000,
		.formats = PCM179X_FORMATS, },
	.ops = &pcm179x_dai_ops,
};

const struct regmap_config pcm179x_regmap_config = {
	.reg_bits		= 8,
	.val_bits		= 8,
	.max_register		= 23,
	.reg_defaults		= pcm179x_reg_defaults,
	.num_reg_defaults	= ARRAY_SIZE(pcm179x_reg_defaults),
	.writeable_reg		= pcm179x_writeable_reg,
	.readable_reg		= pcm179x_accessible_reg,
};
EXPORT_SYMBOL_GPL(pcm179x_regmap_config);

static const struct snd_soc_component_driver soc_component_dev_pcm179x = {
	.controls		= pcm179x_controls,
	.num_controls		= ARRAY_SIZE(pcm179x_controls),
	.dapm_widgets		= pcm179x_dapm_widgets,
	.num_dapm_widgets	= ARRAY_SIZE(pcm179x_dapm_widgets),
	.dapm_routes		= pcm179x_dapm_routes,
	.num_dapm_routes	= ARRAY_SIZE(pcm179x_dapm_routes),
	.idle_bias_on		= 1,
	.use_pmdown_time	= 1,
	.endianness		= 1,
};

int pcm179x_common_init(struct device *dev, struct regmap *regmap)
{
	struct pcm179x_private *pcm179x;

	pcm179x = devm_kzalloc_obj(dev, struct pcm179x_private);
	if (!pcm179x)
		return -ENOMEM;

	pcm179x->codec_model =
		(enum pcm179x_type)(uintptr_t)device_get_match_data(dev);
	pcm179x->regmap = regmap;
	dev_set_drvdata(dev, pcm179x);

	return devm_snd_soc_register_component(dev,
			&soc_component_dev_pcm179x, &pcm179x_dai, 1);
}
EXPORT_SYMBOL_GPL(pcm179x_common_init);

MODULE_DESCRIPTION("ASoC PCM179X driver");
MODULE_AUTHOR("Michael Trimarchi <michael@amarulasolutions.com>");
MODULE_LICENSE("GPL");
