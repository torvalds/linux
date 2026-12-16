// SPDX-License-Identifier: GPL-2.0
//
// MAX98390 HDA driver
//

#include <linux/array_size.h>
#include <linux/bits.h>
#include <linux/cleanup.h>
#include <linux/component.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/firmware.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pm.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/sprintf.h>
#include <linux/string.h>
#include <linux/unaligned.h>
#include <sound/hda_codec.h>
#include <sound/max98390.h>
#include "hda_component.h"
#include "../generic.h"
#include "max98390_hda.h"

#define MAX98390_HDA_NUM_AMPS 4
#define MAX98390_HDA_AMP_EN_DEM BIT(7)
#define MAX98390_HDA_DSP_GLOBAL_EN BIT(0)
#define MAX98390_HDA_DSMIG_EQ8_EN BIT(5)
#define MAX98390_HDA_DSM_VOL_MINUS_7_5DB 0x91
#define MAX98390_HDA_AMP_OFF_DELAY_US (50 * USEC_PER_MSEC)
#define MAX98390_HDA_BIQUAD_COEFS 5
#define MAX98390_HDA_COEF_STRIDE (DSM_EQ_BQ1_B1_BYTE0 - DSM_EQ_BQ1_B0_BYTE0)
#define MAX98390_HDA_BIQUAD_STRIDE (DSM_EQ_BQ2_B0_BYTE0 - DSM_EQ_BQ1_B0_BYTE0)

struct max98390_hda_priv {
	struct device *dev;
	struct regmap *regmap;
	const struct firmware *dsm_fw;
	struct mutex lock; /* Protects amp enable state, playback_started and dsm_fw */
	ktime_t global_disable_time;
	int index;
	unsigned int channel;
	bool is_tweeter;
	bool playback_started;
};

static const struct reg_sequence max98390_hda_init_regs[] = {
	{ MAX98390_CLK_MON, 0x6f },
	{ MAX98390_DAT_MON, 0x00 },
	{ MAX98390_PWR_GATE_CTL, 0x00 },
	{ MAX98390_PCM_RX_EN_A, 0x03 },
	{ MAX98390_ENV_TRACK_VOUT_HEADROOM, 0x0e },
	{ MAX98390_BOOST_BYPASS1, 0x46 },
	{ MAX98390_FET_SCALING3, 0x03 },
	{ MAX98390_PCM_MODE_CFG, 0xc0 },
	{ MAX98390_PCM_MASTER_MODE, 0x1c },
	{ MAX98390_PCM_CLK_SETUP, 0x44 },
	{ MAX98390_PCM_SR_SETUP, 0x08 },
	{ MAX98390_R23FF_GLOBAL_EN, 0x00 },
	{ MAX98390_R203A_AMP_EN, MAX98390_HDA_AMP_EN_DEM },
	{ MAX98390_R23E1_DSP_GLOBAL_EN, 0x00 },
};

/* 2nd-order Butterworth high-pass at 100 Hz */
static const u32 max98390_hda_hpf_100hz[MAX98390_HDA_BIQUAD_COEFS] = {
	0x0fda43, 0xe04b7a, 0x0fda43, 0xe04bd3, 0x0fb4df,
};

/* 2nd-order Butterworth high-pass at 3 kHz */
static const u32 max98390_hda_hpf_3khz[MAX98390_HDA_BIQUAD_COEFS] = {
	0x0c1cfc, 0xe7c608, 0x0c1cfc, 0xe8bb6b, 0x092f5c,
};

static const u32 max98390_hda_unity[MAX98390_HDA_BIQUAD_COEFS] = {
	0x100000, 0, 0, 0, 0,
};

static int max98390_hda_set_global_enable(struct max98390_hda_priv *priv, bool enable)
{
	int ret;

	ret = regmap_write(priv->regmap, MAX98390_R23FF_GLOBAL_EN,
			   enable ? MAX98390_GLOBAL_EN_MASK : 0);
	if (!enable)
		priv->global_disable_time = ktime_get();

	return ret;
}

static int max98390_hda_set_speaker_enable(struct max98390_hda_priv *priv, bool enable)
{
	unsigned int val = MAX98390_HDA_AMP_EN_DEM;
	s64 elapsed_us;

	if (enable) {
		val |= MAX98390_AMP_EN_MASK;
	} else {
		elapsed_us = ktime_us_delta(ktime_get(), priv->global_disable_time);
		if (elapsed_us < MAX98390_HDA_AMP_OFF_DELAY_US)
			fsleep(MAX98390_HDA_AMP_OFF_DELAY_US - elapsed_us);
	}

	return regmap_write(priv->regmap, MAX98390_R203A_AMP_EN, val);
}

static int max98390_hda_set_amp_enable(struct max98390_hda_priv *priv, bool enable)
{
	int ret;

	if (enable) {
		ret = max98390_hda_set_speaker_enable(priv, true);
		if (ret)
			return ret;

		return max98390_hda_set_global_enable(priv, true);
	}

	ret = max98390_hda_set_global_enable(priv, false);
	if (ret)
		return ret;

	return max98390_hda_set_speaker_enable(priv, false);
}

static void max98390_hda_pre_playback_hook(struct device *dev, int action)
{
	struct max98390_hda_priv *priv = dev_get_drvdata(dev);
	int ret;

	if (action != HDA_GEN_PCM_ACT_CLOSE)
		return;

	guard(mutex)(&priv->lock);

	priv->playback_started = false;
	ret = max98390_hda_set_global_enable(priv, false);
	if (ret)
		dev_err(dev, "Failed to disable amp: %d\n", ret);
}

static void max98390_hda_playback_hook(struct device *dev, int action)
{
	struct max98390_hda_priv *priv = dev_get_drvdata(dev);
	int ret;

	guard(mutex)(&priv->lock);

	switch (action) {
	case HDA_GEN_PCM_ACT_OPEN:
		priv->playback_started = true;
		ret = max98390_hda_set_amp_enable(priv, true);
		break;
	case HDA_GEN_PCM_ACT_CLOSE:
		ret = max98390_hda_set_speaker_enable(priv, false);
		break;
	default:
		return;
	}

	if (ret)
		dev_err(dev, "Failed to set amp state: %d\n", ret);
}

static int max98390_hda_check_dsm_fw(const struct firmware *fw)
{
	unsigned int start, size;

	if (fw->size < MAX98390_DSM_PAYLOAD_OFFSET)
		return -EINVAL;

	start = get_unaligned_le16(fw->data);
	size = get_unaligned_le16(fw->data + 2);

	if (!size || start < MAX98390_PWR_GATE_CTL || start + size - 1 > DSMIG_EN ||
	    fw->size < MAX98390_DSM_PAYLOAD_OFFSET + size)
		return -EINVAL;

	return 0;
}

static void max98390_hda_get_dsm_fw(struct max98390_hda_priv *priv, struct hda_codec *codec)
{
	const struct firmware *fw;
	int ret;

	char *name __free(kfree) = kasprintf(GFP_KERNEL, "maxim/max98390-hda-%08x-%d.bin",
					     codec->core.subsystem_id, priv->index);
	if (!name)
		return;

	ret = firmware_request_nowarn(&fw, name, priv->dev);
	if (ret) {
		dev_dbg(priv->dev, "%s not found, using default tuning\n", name);
		return;
	}

	if (max98390_hda_check_dsm_fw(fw)) {
		dev_err(priv->dev, "Invalid %s, using default tuning\n", name);
		release_firmware(fw);
		return;
	}

	dev_info(priv->dev, "Loaded %s\n", name);
	priv->dsm_fw = fw;
}

static int max98390_hda_set_biquad(struct max98390_hda_priv *priv, unsigned int reg,
				   const u32 *coefs)
{
	u8 buf[3];
	int ret;
	int i;

	for (i = 0; i < MAX98390_HDA_BIQUAD_COEFS; i++) {
		put_unaligned_le24(coefs[i], buf);
		ret = regmap_bulk_write(priv->regmap, reg + i * MAX98390_HDA_COEF_STRIDE,
					buf, sizeof(buf));
		if (ret)
			return ret;
	}

	return 0;
}

static int max98390_hda_set_default_dsm_params(struct max98390_hda_priv *priv)
{
	const u32 *hpf = priv->is_tweeter ? max98390_hda_hpf_3khz : max98390_hda_hpf_100hz;
	unsigned int reg;
	int ret;

	ret = max98390_hda_set_biquad(priv, DSM_EQ_BQ1_B0_BYTE0, hpf);
	if (ret)
		return ret;

	for (reg = DSM_EQ_BQ2_B0_BYTE0; reg <= DSM_EQ_BQ8_B0_BYTE0;
	     reg += MAX98390_HDA_BIQUAD_STRIDE) {
		ret = max98390_hda_set_biquad(priv, reg, max98390_hda_unity);
		if (ret)
			return ret;
	}

	ret = regmap_write(priv->regmap, DSM_VOL_CTRL, MAX98390_HDA_DSM_VOL_MINUS_7_5DB);
	if (ret)
		return ret;

	return regmap_write(priv->regmap, DSMIG_EN, MAX98390_HDA_DSMIG_EQ8_EN);
}

static int max98390_hda_set_dsm_params(struct max98390_hda_priv *priv)
{
	const u8 *data;
	int ret;

	ret = max98390_hda_set_default_dsm_params(priv);
	if (ret)
		return ret;

	if (priv->dsm_fw) {
		data = priv->dsm_fw->data;
		ret = regmap_bulk_write(priv->regmap, get_unaligned_le16(data),
					data + MAX98390_DSM_PAYLOAD_OFFSET,
					get_unaligned_le16(data + 2));
		if (ret)
			return ret;
	}

	return regmap_write(priv->regmap, MAX98390_R23E1_DSP_GLOBAL_EN, MAX98390_HDA_DSP_GLOBAL_EN);
}

static int max98390_hda_init(struct max98390_hda_priv *priv)
{
	int ret;

	ret = regmap_write(priv->regmap, MAX98390_SOFTWARE_RESET, MAX98390_SOFT_RESET_MASK);
	if (ret)
		return ret;

	msleep(20);

	ret = regmap_multi_reg_write(priv->regmap, max98390_hda_init_regs,
				     ARRAY_SIZE(max98390_hda_init_regs));
	if (ret)
		return ret;

	ret = regmap_write(priv->regmap, MAX98390_PCM_CH_SRC_1,
			   priv->channel << MAX98390_PCM_RX_CH_SRC_SHIFT);
	if (ret)
		return ret;

	return max98390_hda_set_dsm_params(priv);
}

static int max98390_hda_bind(struct device *dev, struct device *master, void *master_data)
{
	struct max98390_hda_priv *priv = dev_get_drvdata(dev);
	struct hda_component_parent *parent = master_data;
	struct hda_component *comp;
	int ret;

	comp = hda_component_from_index(parent, priv->index);
	if (!comp)
		return -EINVAL;

	if (comp->dev)
		return -EBUSY;

	scoped_guard(mutex, &priv->lock) {
		max98390_hda_get_dsm_fw(priv, parent->codec);
		ret = max98390_hda_init(priv);
		if (ret) {
			release_firmware(priv->dsm_fw);
			priv->dsm_fw = NULL;
			return ret;
		}
	}

	comp->dev = dev;
	strscpy(comp->name, dev_name(dev), sizeof(comp->name));
	comp->pre_playback_hook = max98390_hda_pre_playback_hook;
	comp->playback_hook = max98390_hda_playback_hook;

	return 0;
}

static void max98390_hda_unbind(struct device *dev, struct device *master, void *master_data)
{
	struct max98390_hda_priv *priv = dev_get_drvdata(dev);
	struct hda_component_parent *parent = master_data;
	struct hda_component *comp;

	comp = hda_component_from_index(parent, priv->index);
	if (comp && comp->dev == dev)
		memset(comp, 0, sizeof(*comp));

	guard(mutex)(&priv->lock);

	if (priv->playback_started) {
		priv->playback_started = false;
		max98390_hda_set_amp_enable(priv, false);
	}

	release_firmware(priv->dsm_fw);
	priv->dsm_fw = NULL;
}

static const struct component_ops max98390_hda_comp_ops = {
	.bind = max98390_hda_bind,
	.unbind = max98390_hda_unbind,
};

int max98390_hda_probe(struct device *dev, int index, struct regmap *regmap)
{
	struct max98390_hda_priv *priv;
	unsigned int rev_id;
	int ret;

	if (IS_ERR(regmap))
		return dev_err_probe(dev, PTR_ERR(regmap), "Failed to allocate regmap\n");

	priv = devm_kzalloc_obj(dev, *priv);
	if (!priv)
		return -ENOMEM;

	ret = devm_mutex_init(dev, &priv->lock);
	if (ret)
		return ret;

	priv->dev = dev;
	priv->regmap = regmap;
	priv->index = index;
	priv->channel = index % 2;
	priv->is_tweeter = index >= MAX98390_HDA_NUM_AMPS / 2;
	dev_set_drvdata(dev, priv);

	ret = regmap_read(regmap, MAX98390_R24FF_REV_ID, &rev_id);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to read revision ID\n");

	dev_dbg(dev, "Revision ID 0x%02x\n", rev_id);

	return component_add(dev, &max98390_hda_comp_ops);
}
EXPORT_SYMBOL_NS_GPL(max98390_hda_probe, "SND_HDA_SCODEC_MAX98390");

void max98390_hda_remove(struct device *dev)
{
	component_del(dev, &max98390_hda_comp_ops);
}
EXPORT_SYMBOL_NS_GPL(max98390_hda_remove, "SND_HDA_SCODEC_MAX98390");

static int max98390_hda_system_suspend(struct device *dev)
{
	struct max98390_hda_priv *priv = dev_get_drvdata(dev);
	int ret;

	guard(mutex)(&priv->lock);

	if (!priv->playback_started)
		return 0;

	ret = max98390_hda_set_amp_enable(priv, false);
	if (ret)
		dev_err(dev, "Failed to disable amp: %d\n", ret);

	return 0;
}

static int max98390_hda_system_resume(struct device *dev)
{
	struct max98390_hda_priv *priv = dev_get_drvdata(dev);
	int ret;

	guard(mutex)(&priv->lock);

	ret = max98390_hda_init(priv);
	if (ret)
		return ret;

	if (priv->playback_started)
		return max98390_hda_set_amp_enable(priv, true);

	return 0;
}

EXPORT_NS_GPL_DEV_SLEEP_PM_OPS(max98390_hda_pm_ops, SND_HDA_SCODEC_MAX98390) = {
	SYSTEM_SLEEP_PM_OPS(max98390_hda_system_suspend, max98390_hda_system_resume)
};

MODULE_DESCRIPTION("HDA MAX98390 side codec library");
MODULE_AUTHOR("Kevin Cuperus <cuperus.kevin@hotmail.com>");
MODULE_AUTHOR("Stephan Lensky <linux@slensky.com>");
MODULE_LICENSE("GPL");
