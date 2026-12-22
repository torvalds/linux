// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * USB audio mixer range quirks
 *
 * Copyright (c) 2002 by Takashi Iwai <tiwai@suse.de>
 */

#include <linux/string.h>
#include <linux/usb.h>

#include <sound/core.h>
#include <sound/control.h>

#include "../../usbaudio.h"
#include "../../mixer.h"
#include "../../mixer_quirks.h"

#define USB_MIXER_RANGE_ALL (USB_MIXER_RANGE_MIN | USB_MIXER_RANGE_MAX | USB_MIXER_RANGE_RES)

struct usb_mixer_range_map {
	u32 usb_id;
	struct usb_mixer_range range;
};

static const struct usb_mixer_range_map mixer_range_quirks[] = {
	/* M-Audio Fast Track C400 */
	{ USB_ID(0x0763, 0x2030),
	  { .name = "Effect Duration", .flags = USB_MIXER_RANGE_ALL,
	    .min = 0x0000, .max = 0xffff, .res = 0x00e6 } },
	{ USB_ID(0x0763, 0x2030),
	  { .name = "Effect Volume", .flags = USB_MIXER_RANGE_MIN | USB_MIXER_RANGE_MAX,
	    .min = 0x00, .max = 0xff } },
	{ USB_ID(0x0763, 0x2030),
	  { .name = "Effect Feedback Volume", .flags = USB_MIXER_RANGE_MIN | USB_MIXER_RANGE_MAX,
	    .min = 0x00, .max = 0xff } },
	{ USB_ID(0x0763, 0x2030),
	  { .name = "*Effect Return*", .flags = USB_MIXER_RANGE_ALL,
	    .min = 0xb706, .max = 0xff7b, .res = 0x0073 } },
	{ USB_ID(0x0763, 0x2030),
	  { .name = "*Playback Volume*", .flags = USB_MIXER_RANGE_ALL,
	    .min = 0xb5fb, .max = 0xfcfe, .res = 0x0073 } },
	{ USB_ID(0x0763, 0x2030),
	  { .name = "*Effect Send*", .flags = USB_MIXER_RANGE_ALL,
	    .min = 0xb5fb, .max = 0xfcfe, .res = 0x0073 } },
	/* M-Audio Fast Track C600 */
	{ USB_ID(0x0763, 0x2031),
	  { .name = "Effect Duration", .flags = USB_MIXER_RANGE_ALL,
	    .min = 0x0000, .max = 0xffff, .res = 0x00e6 } },
	{ USB_ID(0x0763, 0x2031),
	  { .name = "Effect Volume", .flags = USB_MIXER_RANGE_MIN | USB_MIXER_RANGE_MAX,
	    .min = 0x00, .max = 0xff } },
	{ USB_ID(0x0763, 0x2031),
	  { .name = "Effect Feedback Volume", .flags = USB_MIXER_RANGE_MIN | USB_MIXER_RANGE_MAX,
	    .min = 0x00, .max = 0xff } },
	{ USB_ID(0x0763, 0x2031),
	  { .name = "*Effect Return*", .flags = USB_MIXER_RANGE_ALL,
	    .min = 0xb706, .max = 0xff7b, .res = 0x0073 } },
	{ USB_ID(0x0763, 0x2031),
	  { .name = "*Playback Volume*", .flags = USB_MIXER_RANGE_ALL,
	    .min = 0xb5fb, .max = 0xfcfe, .res = 0x0073 } },
	{ USB_ID(0x0763, 0x2031),
	  { .name = "*Effect Send*", .flags = USB_MIXER_RANGE_ALL,
	    .min = 0xb5fb, .max = 0xfcfe, .res = 0x0073 } },
	/* M-Audio Fast Track Ultra 8R */
	{ USB_ID(0x0763, 0x2081),
	  { .name = "Effect Duration", .flags = USB_MIXER_RANGE_ALL,
	    .min = 0x0000, .max = 0x7f00, .res = 0x0100 } },
	{ USB_ID(0x0763, 0x2081),
	  { .name = "Effect Volume", .flags = USB_MIXER_RANGE_MIN | USB_MIXER_RANGE_MAX,
	    .min = 0x00, .max = 0x7f } },
	{ USB_ID(0x0763, 0x2081),
	  { .name = "Effect Feedback Volume", .flags = USB_MIXER_RANGE_MIN | USB_MIXER_RANGE_MAX,
	    .min = 0x00, .max = 0x7f } },
	/* M-Audio Fast Track Ultra */
	{ USB_ID(0x0763, 0x2080),
	  { .name = "Effect Duration", .flags = USB_MIXER_RANGE_ALL,
	    .min = 0x0000, .max = 0x7f00, .res = 0x0100 } },
	{ USB_ID(0x0763, 0x2080),
	  { .name = "Effect Volume", .flags = USB_MIXER_RANGE_MIN | USB_MIXER_RANGE_MAX,
	    .min = 0x00, .max = 0x7f } },
	{ USB_ID(0x0763, 0x2080),
	  { .name = "Effect Feedback Volume", .flags = USB_MIXER_RANGE_MIN | USB_MIXER_RANGE_MAX,
	    .min = 0x00, .max = 0x7f } },
	/* CM102-A+/102S+ */
	{ USB_ID(0x0d8c, 0x0103),
	  { .name = "PCM Playback Volume", .flags = USB_MIXER_RANGE_MIN,
	    .min = -256 } },
	/* MS LifeChat LX-3000 Headset */
	{ USB_ID(0x045e, 0x070f),
	  { .name = "Speaker Playback Volume", .flags = USB_MIXER_RANGE_RES,
	    .res = 192 } },
	/* QuickCam E3500 */
	{ USB_ID(0x046d, 0x09a4),
	  { .name = "Mic Capture Volume", .flags = USB_MIXER_RANGE_ALL,
	    .min = 6080, .max = 8768, .res = 192 } },
	/* PDP Riffmaster for PS4/PS5 */
	{ USB_ID(0x0e6f, 0x024a),
	  { .name = "PCM Playback Volume", .flags = USB_MIXER_RANGE_MIN,
	    .min = -2560 } }, /* Mute below this value */
	{ USB_ID(0x0e6f, 0x0249),
	  { .name = "PCM Playback Volume", .flags = USB_MIXER_RANGE_MIN,
	    .min = -2560 } },
	/* MOONDROP Quark2 */
	{ USB_ID(0x3302, 0x12db),
	  { .name = "PCM Playback Volume", .flags = USB_MIXER_RANGE_MIN,
	    .min = -14208 } }, /* Mute below this value */
	/* Huawei Technologies Co., Ltd. CM-Q3 */
	{ USB_ID(0x12d1, 0x3a07),
	  { .name = "PCM Playback Volume", .flags = USB_MIXER_RANGE_MIN,
	    .min = -11264 } }, /* Mute below this value */
	/* MOONDROP JU Jiu */
	{ USB_ID(0x31b2, 0x0111),
	  { .name = "PCM Playback Volume", .flags = USB_MIXER_RANGE_MIN,
	    .min = -10880 } }, /* Mute below this value */
	/* TTGK Technology ECHO-A */
	{ USB_ID(0x3302, 0x12c5),
	  { .iface = 0, .unit = 16, .flags = USB_MIXER_RANGE_MIN,
	    .min = -14464 } }, /* Mute below -56.5 dB */
	{ USB_ID(0x3302, 0x12c5),
	  { .name = "PCM Playback Volume", .flags = USB_MIXER_RANGE_MIN,
	    .min = -14464 } }, /* Preserve the legacy name match */
};

/* Apply special range quirks before the table-driven ones. */
void snd_usb_mixer_apply_special_range_quirks(struct usb_mixer_elem_info *cval,
					      struct snd_kcontrol *kctl)
{
	struct snd_usb_audio *chip = cval->head.mixer->chip;

	if (chip->quirk_flags & QUIRK_FLAG_MIC_RES_384) {
		if (!strcmp(kctl->id.name, "Mic Capture Volume")) {
			usb_audio_info(chip,
				"set resolution quirk: cval->res = 384\n");
			cval->res = 384;
		}
	} else if (chip->quirk_flags & QUIRK_FLAG_MIC_RES_16) {
		if (!strcmp(kctl->id.name, "Mic Capture Volume")) {
			usb_audio_info(chip,
				"set resolution quirk: cval->res = 16\n");
			cval->res = 16;
		}
	}

	switch (chip->usb_id) {
	case USB_ID(0x0471, 0x0101):
	case USB_ID(0x0471, 0x0104):
	case USB_ID(0x0471, 0x0105):
	case USB_ID(0x0672, 0x1041):
	/* quirk for UDA1321/N101.
	 * note that detection between firmware 2.1.1.7 (N101)
	 * and later 2.1.1.21 is not very clear from datasheets.
	 * I hope that the min value is -15360 for newer firmware --jk
	 */
		if (!strcmp(kctl->id.name, "PCM Playback Volume") &&
		    cval->min == -15616) {
			usb_audio_info(chip,
				 "set volume quirk for UDA1321/N101 chip\n");
			cval->max = -256;
		}
		break;
	case USB_ID(0x0495, 0x3042): /* ESS Technology Asus USB DAC */
		if (strstr(kctl->id.name, "Playback Volume") ||
		    strstr(kctl->id.name, "Capture Volume")) {
			cval->min >>= 8;
			cval->max = 0;
			cval->res = 1;
		}
		break;
	}
}

const struct usb_mixer_range *
snd_usb_mixer_lookup_range_quirk(struct usb_mixer_elem_info *cval,
				 struct snd_kcontrol *kctl)
{
	struct snd_usb_audio *chip = cval->head.mixer->chip;
	const struct usb_mixer_range *range;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(mixer_range_quirks); i++) {
		if (mixer_range_quirks[i].usb_id != chip->usb_id)
			continue;
		range = &mixer_range_quirks[i].range;
		if (snd_usb_mixer_range_matches(cval, kctl, range))
			return range;
	}
	return NULL;
}
