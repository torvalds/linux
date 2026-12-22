// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Topping M62 and E2x2 OTG -- the cards' vendor controls.
 *
 * The M62's analogue input gains, output volumes, source selectors,
 * loopback gains and port power settings, and the E2x2 OTG's digital
 * input gains, faders, source selectors and output switches, are not
 * described by the USB Audio Class.  They are reached over a vendor
 * protocol on the card's HID interface, which hid-topping speaks.
 * This file owns the controls; that driver is the transport.
 * The two meet through the component framework, with this side
 * as the master, in the same shape as HD-audio and the graphics
 * drivers in sound/hda/core/component.c: the master owns a struct
 * topping_component, and the HID driver fills in its one operation
 * when it binds and clears it when it unbinds.
 *
 * THE CONTROLS LIVE AS LONG AS THE CARD.  They are created at the first
 * bind of the HID driver and not removed when it unbinds: a value
 * written meanwhile is kept, and the next bind writes everything back.
 * Nothing about them changes in between, not even their active flag --
 * alsa-lib's simple mixer handles an INFO event by removing the element
 * and adding it again, which is exactly the churn a sound server must
 * not see.  So reloading either driver changes nothing that anyone
 * holding the card can see: the controls keep their numids, a stored
 * alsactl state keeps matching them, and a mixer application keeps its
 * elements.
 *
 * THE CARD'S STATE CANNOT BE READ.  The card reports what a hand does to
 * its hardware, every turn of a front-panel knob, and when a session
 * opens it announces the gains of the inputs that have something
 * plugged in and the M62's port power settings, though an announce can
 * leave those out; nothing answers a request for a value.  A host that
 * does not set the card inherits whatever the last host, or a hand on
 * the panel, left in a battery-powered card.  So the first bind writes
 * everything, and from then on the cache is the truth, which the card's
 * own reports keep up to date: each output listens to the host's main
 * stream, Playback 1/2, with the mixer out of the path, or at 0 dB
 * through it where there is no way around it, as on an M62 in Mobile
 * Mode; every input gain starts at 0 dB, where it changes nothing; the
 * analogue headphone stage starts at its quiet end; the digital stream
 * to a phone starts at unity; and the M62's USB-C port charges the card,
 * while its OTG port leaves a phone to its own battery.  That follows
 * the usual Linux division -- the kernel puts the hardware into a
 * defined state, and the level a user hears is set from userspace, by
 * alsactl's restore or init and by the sound server, both of which run
 * after the card appears.
 */

#include <linux/bitmap.h>
#include <linux/bits.h>
#include <linux/build_bug.h>
#include <linux/cleanup.h>
#include <linux/component.h>
#include <linux/device.h>
#include <linux/kref.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/usb.h>
#include <linux/workqueue.h>

#include <sound/control.h>
#include <sound/core.h>
#include <sound/tlv.h>
#include <sound/topping.h>

#include "usbaudio.h"
#include "mixer.h"
#include "helper.h"
#include "mixer_topping.h"

/* ------------------------------------------------------------------ */
/* what the controls are						*/
/* ------------------------------------------------------------------ */

/*
 * The two volume tapers, measured against the vendor application's own
 * readout: index 0 is always mute, index 99 always the maximum, the
 * step is 0.5 dB above -10 dB and 1 dB below it, and the family that
 * has to cover 97 dB in 98 steps takes 2 dB below -52 dB as well.
 */
static const DECLARE_TLV_DB_SCALE(topping_tlv_gain, 0, 100, 0);

static const unsigned int topping_tlv_out_9[] = {
	TLV_DB_RANGE_HEAD(4),
	0, 0, SNDRV_CTL_TLVD_DB_SCALE_ITEM(SNDRV_CTL_TLVD_DB_GAIN_MUTE, 0, 1),
	1, 19, SNDRV_CTL_TLVD_DB_SCALE_ITEM(-8800, 200, 0),
	20, 61, SNDRV_CTL_TLVD_DB_SCALE_ITEM(-5100, 100, 0),
	62, 99, SNDRV_CTL_TLVD_DB_SCALE_ITEM(-950, 50, 0),
};

static const unsigned int topping_tlv_out_0[] = {
	TLV_DB_RANGE_HEAD(3),
	0, 0, SNDRV_CTL_TLVD_DB_SCALE_ITEM(SNDRV_CTL_TLVD_DB_GAIN_MUTE, 0, 1),
	1, 79, SNDRV_CTL_TLVD_DB_SCALE_ITEM(-8800, 100, 0),
	80, 99, SNDRV_CTL_TLVD_DB_SCALE_ITEM(-950, 50, 0),
};

/*
 * One row per knob.  A row is the whole description of a control: what
 * to call it, which target and property carry it, the second target
 * that has to be written in step with the first, the range, what the
 * first bind writes, and the scale.  Adding a knob is adding a row.
 *
 * The outputs come in pairs and the device announces only the second
 * of each pair, so both are written and the second is the one listened
 * for.
 */
struct topping_ctl_desc {
	const char *name;
	u8 target;		/* the target that reports */
	u8 target_pair;		/* written too, or 0 */
	u8 prop;
	int min, max;
	int first;		/* written at the first bind */
	const unsigned int *tlv;	/* NULL for a switch */
	const s32 *map;		/* what each step writes, or NULL: the step */
	bool sw;		/* an on/off switch, not a level */
	bool mute;		/* a MUTE, 1 when on: the switch is its inverse */
	bool zero_mute;	/* the MUTE of the level above, as its 0 */
	u8 resend;		/* written again after this one if on, or 0 */
	u8 modes;		/* the modes that have it, or 0 for all */
};

/*
 * THE M62 HAS THREE OPERATING MODES, chosen on its panel, and tells
 * which in the high byte of bcdDevice: 01xx Mobile, 02xx Live Streaming,
 * 03xx Pro Audio.  Live Streaming and Pro Audio keep everything these
 * controls reach at the same targets; Live Streaming only adds two mixes
 * and an effects bus, which none of them reaches.  Mobile Mode is another
 * mixer behind the same targets: the card mixes all of its inputs into
 * one stereo recording, which is the whole of its capture, and has no
 * output selectors and no loopback returns.  A row that belongs to
 * Mobile Mode alone, or to the other two alone, says which.
 */
#define TOPPING_MOBILE		BIT(0)
#define TOPPING_PRO		BIT(1)

/*
 * A loopback return's gain, in whole decibels: step 0 is off and step
 * n is n - 90 dB, up to +12 dB.  These are the values the vendor
 * application writes for each step, Q25 with 0 dB at 1 << 25.
 */
static const s32 topping_m62_lb_gain[] = {
	0, 1190, 1335, 1498, 1681, 1886,
	2117, 2375, 2665, 2990, 3355, 3764,
	4224, 4739, 5318, 5966, 6694, 7511,
	8428, 9456, 10610, 11905, 13358, 14988,
	16817, 18869, 21171, 23754, 26653, 29905,
	33554, 37648, 42242, 47396, 53180, 59669,
	66949, 75119, 84284, 94569, 106108, 119055,
	133582, 149882, 168170, 188690, 211714, 237547,
	266532, 299054, 335544, 376486, 422425, 473968,
	531801, 596691, 669498, 751190, 842849, 945692,
	1061084, 1190556, 1335825, 1498821, 1681705, 1886904,
	2117141, 2375471, 2665323, 2990541, 3355443, 3764869,
	4224252, 4739689, 5318019, 5966915, 6694989, 7511901,
	8428492, 9456923, 10610843, 11905561, 13358259, 14988214,
	16817052, 18869043, 21171415, 23754718, 26653232, 29905418,
	33554432, 37648691, 42242527, 47396894, 53180190, 59669155,
	66949893, 75119016, 84284922, 94569238, 106108430, 119055617,
	133582599,
};

static_assert(ARRAY_SIZE(topping_m62_lb_gain) == 103);

static const DECLARE_TLV_DB_SCALE(topping_tlv_lb, -9000, 100, 1);

/*
 * Each level has the MUTE the vendor application shows beside it, as a
 * switch of the same name: property 05 for an input and 04 for an
 * output, where 1 is muted.  The application writes all of them with
 * the sound on at every connect, and so does the first bind here; the
 * card reports the outputs' in its announce, and that report has the
 * last word.  The card also releases a MUTE by itself: HP's in about
 * half the writes of HP's volume made under it, and any port's when its
 * level is turned on the panel.  So a level set while its switch is off
 * is only kept, and written on the switch's way on, as the application
 * writes a level turned under a MUTE before releasing it.  The card
 * reports most of its own releases, and the switch follows the report;
 * a release left unreported is not guessed at.  A loopback return's
 * MUTE has no property: the application writes the gain to off and
 * back, and off is the bottom step of the return's volume here.
 */
static const struct topping_ctl_desc topping_m62_ctls[] = {
	{ "Mic1 Analog Capture Volume", 0x21, 0, 0x04, 0, 88,
	  0, topping_tlv_gain },			/* 0 dB */
	{ "Mic1 Analog Capture Switch", 0x21, 0, 0x05, 0, 1, 1,
	  .sw = true, .mute = true },
	{ "Mic2 Analog Capture Volume", 0x22, 0, 0x04, 0, 88,
	  0, topping_tlv_gain },			/* 0 dB */
	{ "Mic2 Analog Capture Switch", 0x22, 0, 0x05, 0, 1, 1,
	  .sw = true, .mute = true },
	{ "Aux Capture Volume", 0x23, 0, 0x04, 0, 99,
	  81, topping_tlv_out_9 },		/* 0 dB */
	{ "Aux Capture Switch", 0x23, 0, 0x05, 0, 1, 1,
	  .sw = true, .mute = true },
	{ "Bluetooth Capture Volume", 0x25, 0, 0x04, 0, 99,
	  99, topping_tlv_out_0 },		/* 0 dB */
	{ "Bluetooth Capture Switch", 0x25, 0, 0x05, 0, 1, 1,
	  .sw = true, .mute = true },
	{ "OTG Capture Volume", 0x27, 0, 0x04, 0, 99,
	  99, topping_tlv_out_0 },		/* 0 dB */
	{ "OTG Capture Switch", 0x27, 0, 0x05, 0, 1, 1,
	  .sw = true, .mute = true },
	{ "Headphone Playback Volume", 0x64, 0x63, 0x03, 0, 99,
	  0, topping_tlv_out_9 },		/* the quiet end */
	{ "Headphone Playback Switch", 0x64, 0x63, 0x04, 0, 1, 1,
	  .sw = true, .mute = true },
	{ "OTG Playback Volume", 0x62, 0x61, 0x03, 0, 99,
	  99, topping_tlv_out_0 },		/* 0 dB, unity */
	{ "OTG Playback Switch", 0x62, 0x61, 0x04, 0, 1, 1,
	  .sw = true, .mute = true },
	/*
	 * A loopback return's gain is written to both targets of its pair
	 * and never reported.  It starts at 0 dB, unity, as the vendor
	 * application sets it.
	 */
	{ "Loopback 1/2 Capture Volume", 0x51, 0x52, 0x03, 0, 102,
	  90, topping_tlv_lb, topping_m62_lb_gain, .modes = TOPPING_PRO },
	{ "Loopback 3/4 Capture Volume", 0x53, 0x54, 0x03, 0, 102,
	  90, topping_tlv_lb, topping_m62_lb_gain, .modes = TOPPING_PRO },
	{ "Loopback 5/6 Capture Volume", 0x55, 0x56, 0x03, 0, 102,
	  90, topping_tlv_lb, topping_m62_lb_gain, .modes = TOPPING_PRO },
	{ "Loopback 7/8 Capture Volume", 0x57, 0x58, 0x03, 0, 102,
	  90, topping_tlv_lb, topping_m62_lb_gain, .modes = TOPPING_PRO },
	/*
	 * In Mobile Mode two of those pairs carry the vendor application's
	 * Playback 1/2 knob, the level of the host's playback in the
	 * headphones, which carry it with every input while the recording
	 * does not, and its Recording fader, the level of the recording.
	 * Both are whole decibels, -90 to +12 and -90 to 0, where Pro Audio
	 * Mode takes Q25 on the same targets.  Neither is reported, nor is
	 * either MUTE, so the first bind writes 0 dB and the sound on: the
	 * knob then passes the playback's level on unchanged, as Pro Audio
	 * Mode's outputs do with the mixer out of the path, and the fader is
	 * at its top.
	 */
	{ "PCM Playback Volume", 0x53, 0x54, 0x03, -90, 12,
	  0, topping_tlv_lb, .modes = TOPPING_MOBILE },
	{ "PCM Playback Switch", 0x53, 0x54, 0x04, 0, 1, 1,
	  .sw = true, .mute = true, .modes = TOPPING_MOBILE },
	{ "Recording Capture Volume", 0x51, 0x52, 0x03, -90, 0,
	  0, topping_tlv_lb, .modes = TOPPING_MOBILE },
	{ "Recording Capture Switch", 0x51, 0x52, 0x04, 0, 1, 1,
	  .sw = true, .mute = true, .modes = TOPPING_MOBILE },
};

/*
 * WHAT AN OUTPUT CAN LISTEN TO.  The same numbering serves the outputs
 * and the loopback returns, and it has a hole where 4 and 5 would be,
 * so the index of a control item is not the value the card wants and
 * the two are kept side by side.
 */
static const char * const topping_m62_sources[] = {
	"Mix A", "Mix B", "Mix C", "IN 1", "IN 2", "IN 1+2", "AUX", "BT",
	"OTG IN", "Playback 1/2", "Playback 3/4", "Playback 5/6",
	"Playback 7/8", "Playback 9/10",
};

static const u8 topping_m62_source_value[] = {
	1, 2, 3, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16,
};

static_assert(ARRAY_SIZE(topping_m62_sources) ==
	      ARRAY_SIZE(topping_m62_source_value));

/* items, not card values */
#define TOPPING_M62_BT			7
#define TOPPING_M62_OTG_IN		8
#define TOPPING_M62_PLAYBACK_1_2	9
#define TOPPING_M62_PLAYBACK_3_4	10

/* the items of a selector, and what the card wants for each */
struct topping_sources {
	const char * const *items;
	const u8 *values;
	unsigned int num;
};

static const struct topping_sources topping_m62_src = {
	topping_m62_sources, topping_m62_source_value,
	ARRAY_SIZE(topping_m62_sources),
};

struct topping_enum_desc {
	const char *name;
	u8 target;
	u8 prop;
	unsigned int first;	/* the item written at the first bind */
	const struct topping_sources *src;
	u8 modes;		/* the modes that have it, or 0 for all */
};

/* the power settings of the two ports, as the vendor application has them */
static const char * const topping_m62_usbc_power[] = {
	"Charge", "Discharge", "Off",
};

static const u8 topping_m62_usbc_power_value[] = { 1, 2, 3 };

static const struct topping_sources topping_m62_usbc = {
	topping_m62_usbc_power, topping_m62_usbc_power_value,
	ARRAY_SIZE(topping_m62_usbc_power),
};

static const char * const topping_m62_otg_power[] = { "Discharge", "Off" };

static const u8 topping_m62_otg_power_value[] = { 1, 0 };

static const struct topping_sources topping_m62_otg = {
	topping_m62_otg_power, topping_m62_otg_power_value,
	ARRAY_SIZE(topping_m62_otg_power),
};

/*
 * A source selector answers on ONE target of a pair, unlike a volume
 * or a mute, which must be written to both: the second target of an
 * output's pair, the first of a loopback return's.  It is never
 * reported, so it is always written at the first bind.  The outputs
 * start on the host's main stream, the loopback returns where the
 * vendor application puts them.
 *
 * The power settings of the USB-C port the card is connected by and of
 * its OTG port are in the card's announce, but not in every one, and
 * another host can leave them anywhere: set to Off or Discharge, the
 * USB-C port does not charge the card from this computer, and the card
 * runs its battery down.  So they are written like everything else, the
 * USB-C port to Charge and the OTG port to Off, which leaves a phone on
 * that port to its own battery rather than the card's.
 *
 * The names end in "Source", not "Route": alsa-lib's simple mixer joins
 * a "... Playback Route" or "... Capture Route" enumeration to the
 * volume of the same name and then reads and writes only the
 * enumeration, which would take the volume away from every mixer
 * built on it.
 */
static const struct topping_enum_desc topping_m62_enums[] = {
	{ "Headphone Playback Source", 0x64, 0x02,
	  TOPPING_M62_PLAYBACK_1_2, &topping_m62_src, TOPPING_PRO },
	{ "OTG Playback Source", 0x62, 0x02,
	  TOPPING_M62_PLAYBACK_1_2, &topping_m62_src, TOPPING_PRO },
	{ "Loopback 1/2 Capture Source", 0x51, 0x02,
	  TOPPING_M62_PLAYBACK_1_2, &topping_m62_src, TOPPING_PRO },
	{ "Loopback 3/4 Capture Source", 0x53, 0x02,
	  TOPPING_M62_PLAYBACK_3_4, &topping_m62_src, TOPPING_PRO },
	{ "Loopback 5/6 Capture Source", 0x55, 0x02,
	  TOPPING_M62_BT, &topping_m62_src, TOPPING_PRO },
	{ "Loopback 7/8 Capture Source", 0x57, 0x02,
	  TOPPING_M62_OTG_IN, &topping_m62_src, TOPPING_PRO },
	{ "USB-C Port Power", 0x11, 0x1c, 0, &topping_m62_usbc },	/* Charge */
	{ "OTG Port Power", 0x11, 0x1b, 1, &topping_m62_otg },		/* Off */
};

/*
 * THE E2X2 OTG REPORTS LITTLE OF WHAT IS SHOWN HERE.  Its gains, faders,
 * selectors and output switches are only ever written, by its vendor
 * application as by this driver, so every one of them is written at
 * the first bind and the cache is the truth from then on.  None of them
 * has a control on the front panel, so another host can leave any of
 * them anywhere -- every output switched off, say -- and this side has
 * to be able to put it back.  What the panel owns is left alone: the
 * 48V and INST buttons, and the monitor mix knob, which the card
 * reports and does not take from the host anyway.  MON is the
 * exception, for the reason given at its rows.
 *
 * The card keeps its own state, saving a change about five seconds
 * after it is made, so nothing is written that does not have to be: a
 * put that leaves the cache as it was writes nothing, and only a bind
 * or a resume writes everything.
 *
 * Input gain is digital, +0 to +20 dB in whole decibels, and these are
 * the values the vendor application writes for each step.  The Mobile
 * input's gain is the one on its left channel, 0x22; it moves both.
 */
static const s32 topping_e2x2_gain[] = {
	33554432, 37648680, 42242512, 47396908, 53180188, 59669144,
	66949880, 75119016, 84284904, 94569240, 106108440, 119055624,
	133582616, 149882144, 168170512, 188690432, 211714144, 237547200,
	266532320, 299054176, 335544320,
};

static_assert(ARRAY_SIZE(topping_e2x2_gain) == 21);

/* A fader in whole decibels: step 0 is off, step n is n - 81 dB. */
static const s32 topping_e2x2_fader[] = {
	0, 3355, 3765, 4224, 4740, 5318,
	5967, 6695, 7512, 8428, 9457, 10611,
	11906, 13358, 14988, 16817, 18869, 21171,
	23755, 26653, 29905, 33554, 37649, 42243,
	47397, 53180, 59669, 66950, 75119, 84285,
	94569, 106108, 119056, 133583, 149882, 168171,
	188690, 211714, 237547, 266532, 299054, 335544,
	376487, 422425, 473969, 531802, 596692, 669499,
	751190, 842849, 945692, 1061084, 1190556, 1335826,
	1498821, 1681705, 1886904, 2117142, 2375472, 2665323,
	2990542, 3355443, 3764869, 4224253, 4739689, 5318019,
	5966916, 6694989, 7511902, 8428492, 9456924, 10610843,
	11905562, 13358260, 14988214, 16817053, 18869044, 21171415,
	23754719, 26653233, 29905419, 33554432,
};

static_assert(ARRAY_SIZE(topping_e2x2_fader) == 82);

static const DECLARE_TLV_DB_SCALE(topping_tlv_fader, -8100, 100, 1);

static const struct topping_ctl_desc topping_e2x2_ctls[] = {
	/*
	 * An input's MUTE has no property of its own.  The vendor
	 * application writes the gain to 0, writes 0 again at every step of
	 * the knob while the MUTE is lit, and on release writes back the
	 * gain it kept; the gain itself never reaches 0.  So each gain has
	 * its MUTE after it, as a switch of the same name, and the two write
	 * that one property: 0 while the switch is off, the gain otherwise,
	 * and a gain set while the switch is off is only kept.  A fader's
	 * MUTE is the same 0, which is already the fader's bottom step.
	 */
	{ "Mic1 Digital Capture Volume", 0x21, 0, 0x05, 0, 20,
	  0, topping_tlv_gain, topping_e2x2_gain },
	{ "Mic1 Digital Capture Switch", 0x21, 0, 0x05, 0, 1, 1,
	  .sw = true, .zero_mute = true },
	{ "Mic2 Digital Capture Volume", 0x23, 0, 0x05, 0, 20,
	  0, topping_tlv_gain, topping_e2x2_gain },
	{ "Mic2 Digital Capture Switch", 0x23, 0, 0x05, 0, 1, 1,
	  .sw = true, .zero_mute = true },
	{ "OTG Capture Volume", 0x22, 0, 0x05, 0, 20,
	  0, topping_tlv_gain, topping_e2x2_gain },
	{ "OTG Capture Switch", 0x22, 0, 0x05, 0, 1, 1,
	  .sw = true, .zero_mute = true },
	/*
	 * Output 1+2's fader as "Master": the sound server's stock
	 * profile takes a control by that name for the volume of the
	 * output, so the desktop's own slider moves this fader, and there
	 * is no second level left somewhere out of sight.
	 */
	{ "Master Playback Volume", 0x31, 0x32, 0x03, 0, 81,
	  81, topping_tlv_fader, topping_e2x2_fader },
	{ "OTG Playback Volume", 0x33, 0x34, 0x03, 0, 81,
	  81, topping_tlv_fader, topping_e2x2_fader },
	{ "SPDIF Playback Volume", 0x5a, 0x5b, 0x03, 0, 81,
	  81, topping_tlv_fader, topping_e2x2_fader },
	{ "Loopback 1+2 Capture Volume", 0x51, 0x52, 0x03, 0, 81,
	  81, topping_tlv_fader, topping_e2x2_fader },
	{ "Loopback 3+4 Capture Volume", 0x53, 0x54, 0x03, 0, 81,
	  81, topping_tlv_fader, topping_e2x2_fader },
	{ "Loopback 5+6 Capture Volume", 0x55, 0x56, 0x03, 0, 81,
	  81, topping_tlv_fader, topping_e2x2_fader },
	/*
	 * Not "Headphone Playback Switch": the sound server's stock
	 * profile would take a control by that name for the mute of the
	 * whole output, and muting would then silence the headphones
	 * alone while TRS and AUX play on.
	 */
	{ "Output 1+2 Headphone Playback Switch", 0x37, 0, 0x01, 0, 1, 1,
	  .sw = true },
	{ "Output 1+2 TRS Playback Switch", 0x37, 0, 0x03, 0, 1, 1,
	  .sw = true },
	{ "Output 1+2 AUX Playback Switch", 0x37, 0, 0x05, 0, 1, 1,
	  .sw = true },
	{ "Output 1+2 Headphone Gain Playback Switch", 0x35, 0, 0x02, 0, 1, 0,
	  .sw = true },
	/*
	 * MON has buttons on the front panel, and the card reports them,
	 * but it is written here all the same.  After every power-on the
	 * card mixes as though monitoring were on, whatever the buttons
	 * show: the monitor mix knob stays in the playback path, passing
	 * all of it at its rightmost position and none at its leftmost,
	 * until MON on IN 1 and on IN 2 have both been switched off, from
	 * the panel or by a write.  The vendor application writes both at
	 * every connect, and this driver does the same at every bind.
	 *
	 * Written from the host, MON off on IN 2 also silences the monitor
	 * mix while IN 1 still monitors, until the knob is turned or a MON
	 * on is written.  So after either is written, the other is written
	 * again if it is on: a MON on is the cure, and a second MON off
	 * would be the very write that does the harm.
	 */
	{ "Mic1 Monitor Playback Switch", 0x21, 0, 0x01, 0, 1, 0,
	  .sw = true, .resend = 0x23 },
	{ "Mic2 Monitor Playback Switch", 0x23, 0, 0x01, 0, 1, 0,
	  .sw = true, .resend = 0x21 },
};

/* The vendor application's numbering, in the order of its menu. */
static const char * const topping_e2x2_sources[] = {
	"Mix A", "Mix B", "Mix C", "Mix D", "IN 1", "IN 2", "IN 1+2",
	"Mobile IN", "Playback 1/2", "Playback 3/4", "Playback 5/6",
	"Playback 7/8",
};

static const u8 topping_e2x2_source_value[] = {
	11, 12, 13, 14, 1, 3, 5, 2, 7, 8, 9, 10,
};

static_assert(ARRAY_SIZE(topping_e2x2_sources) ==
	      ARRAY_SIZE(topping_e2x2_source_value));

static const struct topping_sources topping_e2x2_src = {
	topping_e2x2_sources, topping_e2x2_source_value,
	ARRAY_SIZE(topping_e2x2_sources),
};

/*
 * The outputs listen to the host's main stream, and each loopback to
 * one of the others, as the vendor application sets them: nothing is
 * recorded from a loopback until someone chooses what.
 */
static const struct topping_enum_desc topping_e2x2_enums[] = {
	{ "Output 1+2 Playback Source", 0x35, 0x01, 8, &topping_e2x2_src },
	{ "OTG Playback Source", 0x36, 0x01, 8, &topping_e2x2_src },
	{ "SPDIF Playback Source", 0x5c, 0x01, 8, &topping_e2x2_src },
	{ "Loopback 1+2 Capture Source", 0x57, 0x01, 9, &topping_e2x2_src },
	{ "Loopback 3+4 Capture Source", 0x58, 0x01, 10, &topping_e2x2_src },
	{ "Loopback 5+6 Capture Source", 0x59, 0x01, 11, &topping_e2x2_src },
};

/* written at every bind and after every resume, with no control */
struct topping_fixed {
	u8 target;
	u8 prop;
	s32 value;
};

/*
 * What the vendor application writes, always the same, to properties
 * whose meaning is not known; written here so that the card is in the
 * state that application leaves it in whatever another host did.
 */
static const struct topping_fixed topping_e2x2_fixed[] = {
	{ 0x36, 0x02, 0 },
	{ 0x37, 0x02, 1 },
	{ 0x37, 0x04, 1 },
	{ 0x37, 0x06, 1 },
};

struct topping_model {
	const struct topping_ctl_desc *ctls;
	unsigned int num_ctls;
	const struct topping_enum_desc *enums;
	unsigned int num_enums;
	const struct topping_fixed *fixed;
	unsigned int num_fixed;
	bool bcd_mode;		/* tells its mode in bcdDevice, as the M62 does */
};

static const struct topping_model topping_m62 = {
	.ctls = topping_m62_ctls,
	.num_ctls = ARRAY_SIZE(topping_m62_ctls),
	.enums = topping_m62_enums,
	.num_enums = ARRAY_SIZE(topping_m62_enums),
	.bcd_mode = true,
};

static const struct topping_model topping_e2x2_otg = {
	.ctls = topping_e2x2_ctls,
	.num_ctls = ARRAY_SIZE(topping_e2x2_ctls),
	.enums = topping_e2x2_enums,
	.num_enums = ARRAY_SIZE(topping_e2x2_enums),
	.fixed = topping_e2x2_fixed,
	.num_fixed = ARRAY_SIZE(topping_e2x2_fixed),
};

/*
 * One per card, and as long-lived as the card's controls: each control
 * holds a reference, and so does the mixer until it disconnects.  The
 * controls are freed with the card, which can be well after the
 * disconnect, and nothing here may go before them.
 */
struct topping_mixer {
	struct kref ref;
	struct device *dev;		/* the audio control interface */
	struct snd_card *card;
	struct usb_mixer_interface *mixer;

	const struct topping_model *model;
	u8 mode;			/* TOPPING_MOBILE or TOPPING_PRO */
	struct topping_component comp;
	struct work_struct resume_work;

	/*
	 * One writer at a time, end to end, and @bound with it: a write
	 * reaches the card through comp.ops only under this lock and only
	 * while @bound is set, and the HID driver clears comp.ops only
	 * after @bound has been cleared under it.
	 */
	struct mutex lock;
	bool bound;
	bool created;			/* the controls exist */

	spinlock_t val_lock;		/* the cache and kctl[] against reports */
	int *val;			/* one per row of the model's ctls */
	unsigned long *kept;		/* levels set under their MUTE, unwritten */
	unsigned int *sel;		/* one per row of its enums */

	/* the volume controls and switches first, then the selectors */
	struct snd_kcontrol **kctl;
};

static void topping_mixer_release(struct kref *ref)
{
	struct topping_mixer *tm = container_of(ref, struct topping_mixer,
						ref);

	kfree(tm->kctl);
	kfree(tm->sel);
	bitmap_free(tm->kept);
	kfree(tm->val);
	mutex_destroy(&tm->lock);
	kfree(tm);
}

/* ------------------------------------------------------------------ */
/* writing to the card							*/
/* ------------------------------------------------------------------ */

static int topping_write(struct topping_mixer *tm, u8 target, u8 prop,
			 s32 value)
{
	lockdep_assert_held(&tm->lock);

	return tm->comp.ops->write(tm->comp.dev, target, prop, value);
}

/* whether a row for @modes exists on this card */
static bool topping_here(const struct topping_mixer *tm, u8 modes)
{
	return !modes || (modes & tm->mode);
}

/* -1 when this frame is not one of ours */
static int topping_index_of(const struct topping_mixer *tm, u8 target,
			    u8 prop)
{
	const struct topping_model *m = tm->model;
	int i;

	for (i = 0; i < m->num_ctls; i++)
		if (m->ctls[i].target == target && m->ctls[i].prop == prop &&
		    topping_here(tm, m->ctls[i].modes))
			return i;
	return -1;
}

/* whether the row after @idx is the MUTE of the level in it */
static bool topping_muted(const struct topping_model *m, int idx)
{
	return idx + 1 < m->num_ctls && m->ctls[idx + 1].mute;
}

/* the same, for a MUTE written as the level's 0 */
static bool topping_zero_muted(const struct topping_model *m, int idx)
{
	return idx + 1 < m->num_ctls && m->ctls[idx + 1].zero_mute;
}

static int topping_write_ctl(struct topping_mixer *tm, int idx, int value)
{
	const struct topping_model *m = tm->model;
	const struct topping_ctl_desc *d = &m->ctls[idx];
	const struct topping_ctl_desc *lvl;
	s32 wire = d->mute ? !value : d->map ? d->map[value] : value;
	bool kept;
	int err, other, on;

	/*
	 * A level set while its switch is off is only kept: written under
	 * the MUTE, it may be taken for a release.  The switch writes it on
	 * its way on, before the MUTE 0, so that the sound comes back at it.
	 */
	if (topping_muted(m, idx)) {
		scoped_guard(spinlock_irqsave, &tm->val_lock) {
			on = tm->val[idx + 1];
			if (!on)
				__set_bit(idx, tm->kept);
		}
		if (!on)
			return 0;
	} else if (d->mute && value) {
		scoped_guard(spinlock_irqsave, &tm->val_lock) {
			kept = test_bit(idx - 1, tm->kept);
			other = tm->val[idx - 1];
		}
		if (kept) {
			err = topping_write_ctl(tm, idx - 1, other);
			if (err)
				return err;
		}
	}

	/*
	 * A zero_mute switch and the level above it write one property: 0
	 * while the switch is off, the level otherwise.  A level set while
	 * its switch is off is only kept here as well.
	 */
	if (d->zero_mute) {
		lvl = &m->ctls[idx - 1];
		scoped_guard(spinlock_irqsave, &tm->val_lock)
			other = tm->val[idx - 1];
		wire = !value ? 0 : lvl->map ? lvl->map[other] : other;
	} else if (topping_zero_muted(m, idx)) {
		scoped_guard(spinlock_irqsave, &tm->val_lock)
			on = tm->val[idx + 1];
		if (!on)
			return 0;
	}

	err = topping_write(tm, d->target, d->prop, wire);
	if (!err && d->target_pair) {
		/*
		 * The device announces only one of a pair, so the other
		 * would drift away unheard.
		 */
		err = topping_write(tm, d->target_pair, d->prop, wire);
	}
	if (!err && topping_muted(m, idx)) {
		scoped_guard(spinlock_irqsave, &tm->val_lock)
			__clear_bit(idx, tm->kept);
	}
	if (!err && d->resend) {
		other = topping_index_of(tm, d->resend, d->prop);
		scoped_guard(spinlock_irqsave, &tm->val_lock)
			on = tm->val[other];
		if (on)
			err = topping_write(tm, d->resend, d->prop, on);
	}
	return err;
}

static int topping_write_sel(struct topping_mixer *tm, int idx,
			     unsigned int item)
{
	const struct topping_enum_desc *d = &tm->model->enums[idx];

	return topping_write(tm, d->target, d->prop, d->src->values[item]);
}

/*
 * Brings the card into line with the cache: at the first bind, from the
 * values the cache was born with; at a later bind, with what was set
 * while this side was alone, which is still only in the cache; and after
 * a resume, in case the card came up on its own defaults or was changed
 * on its panel while the host slept.  A level whose switch is off is
 * kept for the switch, as a put keeps it.
 *
 * Errors are not passed on.  The HID driver logs the ones that mean
 * something, and a card that cannot be written now is written again by
 * the next bind or resume.
 */
static void topping_sync(struct topping_mixer *tm)
{
	const struct topping_model *m = tm->model;
	int i, value;

	lockdep_assert_held(&tm->lock);

	for (i = 0; i < m->num_ctls; i++) {
		if (!topping_here(tm, m->ctls[i].modes))
			continue;
		if (topping_zero_muted(m, i))
			continue;		/* its switch writes it */
		scoped_guard(spinlock_irqsave, &tm->val_lock)
			value = tm->val[i];
		topping_write_ctl(tm, i, value);
	}
	for (i = 0; i < m->num_enums; i++) {
		if (!topping_here(tm, m->enums[i].modes))
			continue;
		scoped_guard(spinlock_irqsave, &tm->val_lock)
			value = tm->sel[i];
		topping_write_sel(tm, i, value);
	}
	for (i = 0; i < m->num_fixed; i++)
		topping_write(tm, m->fixed[i].target, m->fixed[i].prop,
			      m->fixed[i].value);
}

static void topping_resume_work(struct work_struct *work)
{
	struct topping_mixer *tm = container_of(work, struct topping_mixer,
						resume_work);

	guard(mutex)(&tm->lock);
	if (tm->bound)
		topping_sync(tm);
}

/* ------------------------------------------------------------------ */
/* what the HID driver tells this side					*/
/* ------------------------------------------------------------------ */

/*
 * Every frame the card sends, meters included, in the HID driver's
 * interrupt context -- hence the spinlock.
 *
 * The notify happens under the same lock that guards the cache, not
 * after it.  snd_ctl_notify() dereferences the id it is given, and the
 * control's own private_free clears kctl[] under this lock.  It is safe
 * from here: it takes read_lock_irqsave and allocates with GFP_ATOMIC.
 */
static void topping_report_sel(struct topping_mixer *tm, u8 target,
			       u8 prop, s32 value)
{
	const struct topping_model *m = tm->model;
	const struct topping_enum_desc *d;
	struct snd_kcontrol *kctl;
	unsigned int item;
	int i;

	for (i = 0; i < m->num_enums; i++) {
		d = &m->enums[i];
		if (d->target == target && d->prop == prop &&
		    topping_here(tm, d->modes))
			break;
	}
	if (i == m->num_enums)
		return;			/* a meter, or something unnamed */

	for (item = 0; item < d->src->num; item++)
		if (d->src->values[item] == value)
			break;
	if (item == d->src->num)
		return;

	guard(spinlock_irqsave)(&tm->val_lock);

	if (tm->sel[i] == item)
		return;
	tm->sel[i] = item;

	kctl = tm->kctl[m->num_ctls + i];
	if (kctl)
		snd_ctl_notify(tm->card, SNDRV_CTL_EVENT_MASK_VALUE, &kctl->id);
}

static void topping_report(struct topping_component *comp, u8 target,
			   u8 prop, s32 value)
{
	struct topping_mixer *tm = container_of(comp, struct topping_mixer,
						comp);
	int idx;

	idx = topping_index_of(tm, target, prop);
	if (idx < 0) {
		topping_report_sel(tm, target, prop, value);
		return;
	}
	if (tm->model->ctls[idx].mute)
		value = !value;
	if (value < tm->model->ctls[idx].min ||
	    value > tm->model->ctls[idx].max)
		return;

	guard(spinlock_irqsave)(&tm->val_lock);

	/*
	 * The card's word, on a level or on the release of its MUTE, drops
	 * a level kept under that MUTE, rather than have it written over
	 * the card's later.
	 */
	if (topping_muted(tm->model, idx))
		__clear_bit(idx, tm->kept);
	else if (tm->model->ctls[idx].mute && value)
		__clear_bit(idx - 1, tm->kept);

	if (tm->val[idx] == value)
		return;
	tm->val[idx] = value;

	if (tm->kctl[idx])
		snd_ctl_notify(tm->card, SNDRV_CTL_EVENT_MASK_VALUE,
			       &tm->kctl[idx]->id);
}

/* Atomic context, so the writing is left to a worker. */
static void topping_resumed(struct topping_component *comp)
{
	struct topping_mixer *tm = container_of(comp, struct topping_mixer,
						comp);

	schedule_work(&tm->resume_work);
}

/*
 * The HID driver is going and takes its operation with it.  Clearing
 * @bound under the lock waits out a write already inside it, and turns
 * every later one into a cache update that the next bind writes out.
 */
static void topping_unbound(struct topping_component *comp)
{
	struct topping_mixer *tm = container_of(comp, struct topping_mixer,
						comp);

	guard(mutex)(&tm->lock);
	tm->bound = false;
}

static const struct topping_audio_ops topping_mixer_ops = {
	.report		= topping_report,
	.resumed	= topping_resumed,
	.unbound	= topping_unbound,
};

/* ------------------------------------------------------------------ */
/* the volume controls							*/
/* ------------------------------------------------------------------ */

static int topping_ctl_info(struct snd_kcontrol *kctl,
			    struct snd_ctl_elem_info *uinfo)
{
	struct topping_mixer *tm = snd_kcontrol_chip(kctl);
	const struct topping_ctl_desc *d;

	d = &tm->model->ctls[kctl->private_value];
	uinfo->type = d->sw ? SNDRV_CTL_ELEM_TYPE_BOOLEAN :
			      SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = 1;
	uinfo->value.integer.min = d->min;
	uinfo->value.integer.max = d->max;
	uinfo->value.integer.step = 1;
	return 0;
}

static int topping_ctl_get(struct snd_kcontrol *kctl,
			   struct snd_ctl_elem_value *ucontrol)
{
	struct topping_mixer *tm = snd_kcontrol_chip(kctl);

	guard(spinlock_irqsave)(&tm->val_lock);
	ucontrol->value.integer.value[0] = tm->val[kctl->private_value];
	return 0;
}

static int topping_ctl_put(struct snd_kcontrol *kctl,
			   struct snd_ctl_elem_value *ucontrol)
{
	struct topping_mixer *tm = snd_kcontrol_chip(kctl);
	int idx = kctl->private_value;
	int value, prev, err;

	value = ucontrol->value.integer.value[0];
	if (value < tm->model->ctls[idx].min ||
	    value > tm->model->ctls[idx].max)
		return -EINVAL;

	/*
	 * Held from the comparison to the end of the write, so that two
	 * writers cannot reach the device in one order and the cache in
	 * the other.  The wake inside the write is safe under it: the
	 * resume it may run on this thread only schedules work.
	 */
	guard(mutex)(&tm->lock);

	/*
	 * The cache takes the new value BEFORE the write, not after.  A
	 * hand on the front panel during the write produces a report the
	 * cache stores; updating afterwards would throw that away and
	 * leave a value the device had already moved away from.  Written
	 * first, the device's own report is simply the last word, which
	 * is the right bias.
	 */
	scoped_guard(spinlock_irqsave, &tm->val_lock) {
		if (tm->val[idx] == value)
			return 0;
		prev = tm->val[idx];
		tm->val[idx] = value;
	}

	/* kept, and written when the HID driver binds again */
	if (!tm->bound)
		return 1;

	err = topping_write_ctl(tm, idx, value);
	if (err < 0) {
		/* put back what was there, unless the device has spoken */
		scoped_guard(spinlock_irqsave, &tm->val_lock) {
			if (tm->val[idx] == value)
				tm->val[idx] = prev;
		}
		return err;
	}

	return 1;
}

static const struct snd_kcontrol_new topping_ctl = {
	.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
	.access = SNDRV_CTL_ELEM_ACCESS_READWRITE |
		  SNDRV_CTL_ELEM_ACCESS_TLV_READ,
	.info = topping_ctl_info,
	.get = topping_ctl_get,
	.put = topping_ctl_put,
};

/* the same, with no scale to read */
static const struct snd_kcontrol_new topping_sw = {
	.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
	.access = SNDRV_CTL_ELEM_ACCESS_READWRITE,
	.info = topping_ctl_info,
	.get = topping_ctl_get,
	.put = topping_ctl_put,
};

/* ------------------------------------------------------------------ */
/* the selectors: sources, and the M62's port power			*/
/* ------------------------------------------------------------------ */

static int topping_sel_info(struct snd_kcontrol *kctl,
			    struct snd_ctl_elem_info *uinfo)
{
	struct topping_mixer *tm = snd_kcontrol_chip(kctl);
	const struct topping_enum_desc *d;

	d = &tm->model->enums[kctl->private_value - tm->model->num_ctls];
	return snd_ctl_enum_info(uinfo, 1, d->src->num, d->src->items);
}

static int topping_sel_get(struct snd_kcontrol *kctl,
			   struct snd_ctl_elem_value *ucontrol)
{
	struct topping_mixer *tm = snd_kcontrol_chip(kctl);
	int idx = kctl->private_value - tm->model->num_ctls;

	guard(spinlock_irqsave)(&tm->val_lock);
	ucontrol->value.enumerated.item[0] = tm->sel[idx];
	return 0;
}

static int topping_sel_put(struct snd_kcontrol *kctl,
			   struct snd_ctl_elem_value *ucontrol)
{
	struct topping_mixer *tm = snd_kcontrol_chip(kctl);
	int idx = kctl->private_value - tm->model->num_ctls;
	unsigned int item, prev;
	int err;

	item = ucontrol->value.enumerated.item[0];
	if (item >= tm->model->enums[idx].src->num)
		return -EINVAL;

	guard(mutex)(&tm->lock);

	/* as for a volume: the cache first, and a report has the last word */
	scoped_guard(spinlock_irqsave, &tm->val_lock) {
		if (tm->sel[idx] == item)
			return 0;
		prev = tm->sel[idx];
		tm->sel[idx] = item;
	}

	if (!tm->bound)
		return 1;

	err = topping_write_sel(tm, idx, item);
	if (err < 0) {
		scoped_guard(spinlock_irqsave, &tm->val_lock) {
			if (tm->sel[idx] == item)
				tm->sel[idx] = prev;
		}
		return err;
	}

	return 1;
}

static const struct snd_kcontrol_new topping_sel = {
	.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
	.access = SNDRV_CTL_ELEM_ACCESS_READWRITE,
	.info = topping_sel_info,
	.get = topping_sel_get,
	.put = topping_sel_put,
};

/* ------------------------------------------------------------------ */
/* creating the controls						*/
/* ------------------------------------------------------------------ */

/* @kctl->private_value is the slot: volumes first, then selectors */
static void topping_kctl_free(struct snd_kcontrol *kctl)
{
	struct topping_mixer *tm = snd_kcontrol_chip(kctl);

	scoped_guard(spinlock_irqsave, &tm->val_lock)
		tm->kctl[kctl->private_value] = NULL;

	kref_put(&tm->ref, topping_mixer_release);
}

static int topping_add_kctl(struct topping_mixer *tm,
			    const struct snd_kcontrol_new *tmpl,
			    const char *name, int slot,
			    const unsigned int *tlv)
{
	struct snd_kcontrol *k;
	int err;

	k = snd_ctl_new1(tmpl, tm);
	if (!k)
		return -ENOMEM;

	k->private_value = slot;
	k->tlv.p = tlv;
	strscpy(k->id.name, name, sizeof(k->id.name));
	kref_get(&tm->ref);
	k->private_free = topping_kctl_free;

	err = snd_ctl_add(tm->card, k);
	if (err < 0)
		return err;	/* freed, and the reference with it */

	scoped_guard(spinlock_irqsave, &tm->val_lock)
		tm->kctl[slot] = k;
	return 0;
}

static int topping_create_kctls(struct topping_mixer *tm)
{
	const struct topping_model *m = tm->model;
	int i, err;

	for (i = 0; i < m->num_ctls; i++) {
		if (!topping_here(tm, m->ctls[i].modes))
			continue;
		err = topping_add_kctl(tm, m->ctls[i].sw ? &topping_sw :
							   &topping_ctl,
				       m->ctls[i].name, i, m->ctls[i].tlv);
		if (err < 0)
			goto err_remove;
	}
	for (i = 0; i < m->num_enums; i++) {
		if (!topping_here(tm, m->enums[i].modes))
			continue;
		err = topping_add_kctl(tm, &topping_sel, m->enums[i].name,
				       m->num_ctls + i, NULL);
		if (err < 0)
			goto err_remove;
	}
	return 0;

err_remove:
	for (i = 0; i < m->num_ctls + m->num_enums; i++)
		if (tm->kctl[i])
			snd_ctl_remove(tm->card, tm->kctl[i]);
	return err;
}

/* ------------------------------------------------------------------ */
/* component master							*/
/* ------------------------------------------------------------------ */

/*
 * Where the callbacks find this card's context.  It lives in devres on
 * the audio control interface rather than in drvdata, because drvdata
 * on a usb_interface belongs to snd-usb-audio itself.  devres_find(),
 * keyed on the release function, gives it back inside the callbacks,
 * which are handed nothing but a struct device *.
 */
struct topping_master_res {
	struct topping_mixer *tm;
};

static void topping_master_release(struct device *dev, void *res)
{
	/*
	 * Storage only.  Taking the master down is a separate devres
	 * action registered after the match array, so that it runs
	 * before it -- see topping_master_teardown() below.
	 */
}

static struct topping_mixer *topping_get_master(struct device *dev)
{
	struct topping_master_res *res;

	res = devres_find(dev, topping_master_release, NULL, NULL);
	return res ? res->tm : NULL;
}

/*
 * Which of the registered components is ours.
 *
 * This is only ever called against devices that have registered with
 * component_add(), so it does not have to defend itself against the whole
 * device tree.  What it does have to do is tell this card's vendor
 * function apart from a second M62 on another port.
 *
 * The HID device sits two levels below the USB device:
 *
 *	hid_device  ->  usb_interface  ->  usb_device
 *
 * WHICH interface it is, is the HID driver's business: it registers a
 * component for the vendor interface and for nothing else.  So the test
 * here is one of descent alone and needs no HID symbols in sound/usb --
 * which also keeps this file free of any opinion about the M62's
 * interface numbering.
 */
static int topping_match_component(struct device *dev, void *data)
{
	return dev->parent && dev->parent->parent == data;
}

static int topping_master_bind(struct device *dev)
{
	struct topping_mixer *tm = topping_get_master(dev);
	bool first;
	int err;

	/*
	 * Not a bug, and deliberately not a WARN.  devres_release_all()
	 * moves every node off the device before it calls a single
	 * release, so between a failed probe beginning to unwind and the
	 * teardown action running, the context is already gone while the
	 * aggregate is still registered.  A component that arrives in
	 * that window has simply come at the wrong moment; EPROBE_DEFER
	 * says so, and the framework does not log it.
	 */
	if (!tm)
		return -EPROBE_DEFER;

	err = component_bind_all(dev, &tm->comp);
	if (err)
		return err;

	/*
	 * Created with our lock not held: snd_ctl_add() takes
	 * controls_rwsem for writing, and a put holding it for reading
	 * can be waiting for our lock.
	 */
	first = !tm->created;
	if (first) {
		err = topping_create_kctls(tm);
		if (err < 0) {
			component_unbind_all(dev, NULL);
			return err;
		}
		tm->created = true;
	}

	guard(mutex)(&tm->lock);
	tm->bound = true;
	topping_sync(tm);
	return 0;
}

/*
 * No topping_get_master() here, deliberately.  This can run while the
 * interface's devres is unwinding, and devres_release_all() moves every
 * node off the device before it calls a single release, so the lookup
 * would come back empty and the unbind would be skipped altogether.
 *
 * Nor is anything needed from it: the HID driver kept the structure it
 * was handed at bind, and tells this side through it that it is going.
 */
static void topping_master_unbind(struct device *dev)
{
	component_unbind_all(dev, NULL);
}

static const struct component_master_ops topping_master_ops = {
	.bind	= topping_master_bind,
	.unbind	= topping_master_unbind,
};

/*
 * Registered as a devres action AFTER component_match_add(), because
 * devres unwinds in reverse: this then runs before the match array is
 * freed, and component_unbind_all() walks that array.
 *
 * Two roads reach it.  Normally topping_private_free() calls it through
 * devm_release_action().  The other is a probe that got as far as
 * creating this mixer and then failed: usb_audio_probe() leaves the
 * card and its mixer list alone in that case, as long as an earlier
 * interface had succeeded, so the mixer would outlive the interface
 * whose devres this is.  Unhooking it here is what keeps a later
 * disconnect from reaching this context.
 *
 * The mixer's reference is dropped last.  The controls hold theirs
 * until the card frees them.
 */
static void topping_master_teardown(void *data)
{
	struct topping_mixer *tm = data;

	component_master_del(tm->dev, &topping_master_ops);
	cancel_work_sync(&tm->resume_work);

	if (tm->mixer) {
		tm->mixer->private_data = NULL;
		tm->mixer->private_free = NULL;
	}

	kref_put(&tm->ref, topping_mixer_release);
}

static void topping_private_free(struct usb_mixer_interface *mixer)
{
	struct topping_mixer *tm = mixer->private_data;
	struct device *dev;

	if (!tm)
		return;

	/*
	 * Reached from snd_usb_mixer_disconnect(), on an unplug and on an
	 * unbind of the audio interface alike.  The action clears
	 * mixer->private_data on its way through and may drop the last
	 * reference, so the device is taken first.
	 */
	dev = tm->dev;
	devm_release_action(dev, topping_master_teardown, tm);
	devres_destroy(dev, topping_master_release, NULL, NULL);
}

static struct topping_mixer *topping_mixer_new(struct usb_mixer_interface *mixer,
					       struct device *dev,
					       const struct topping_model *m,
					       u8 mode)
{
	struct topping_mixer *tm;
	int i;

	tm = kzalloc_obj(*tm);
	if (!tm)
		return NULL;

	kref_init(&tm->ref);		/* the mixer's */
	tm->model = m;
	tm->mode = mode;
	tm->dev = dev;
	tm->card = mixer->chip->card;
	tm->mixer = mixer;
	tm->comp.audio_ops = &topping_mixer_ops;
	INIT_WORK(&tm->resume_work, topping_resume_work);
	mutex_init(&tm->lock);
	spin_lock_init(&tm->val_lock);

	tm->val = kzalloc_objs(*tm->val, m->num_ctls);
	tm->kept = bitmap_zalloc(m->num_ctls, GFP_KERNEL);
	tm->sel = kzalloc_objs(*tm->sel, m->num_enums);
	tm->kctl = kzalloc_objs(*tm->kctl, m->num_ctls + m->num_enums);
	if (!tm->val || !tm->kept || !tm->sel || !tm->kctl) {
		kref_put(&tm->ref, topping_mixer_release);
		return NULL;
	}

	/* what the cache is born with is what the first bind writes */
	for (i = 0; i < m->num_ctls; i++)
		tm->val[i] = m->ctls[i].first;
	for (i = 0; i < m->num_enums; i++)
		tm->sel[i] = m->enums[i].first;

	return tm;
}

int snd_topping_init(struct usb_mixer_interface *mixer)
{
	struct snd_usb_audio *chip = mixer->chip;
	struct component_match *match = NULL;
	const struct topping_model *model;
	struct topping_master_res *res;
	struct usb_interface *intf;
	struct topping_mixer *tm;
	struct device *dev;
	u8 mode = TOPPING_PRO;
	int err;

	switch (chip->usb_id) {
	case USB_ID(0x152a, 0x875c):
		model = &topping_m62;
		break;
	case USB_ID(0x152a, 0x8756):
		model = &topping_e2x2_otg;
		break;
	default:
		return -ENODEV;
	}

	if (model->bcd_mode &&
	    le16_to_cpu(chip->dev->descriptor.bcdDevice) >> 8 == 0x01)
		mode = TOPPING_MOBILE;

	/*
	 * The master hangs off the audio control interface rather than off
	 * the USB device: component_match_add() allocates the match list
	 * with devm, and on an interface that is released when the interface
	 * is unbound.  On the usb_device it would live until the device
	 * itself was released, and a rebind would stack a second list on top
	 * of the first.
	 */
	intf = usb_ifnum_to_if(chip->dev,
			       get_iface_desc(mixer->hostif)->bInterfaceNumber);
	if (!intf)
		return -ENODEV;
	dev = &intf->dev;

	tm = topping_mixer_new(mixer, dev, model, mode);
	if (!tm)
		return -ENOMEM;

	res = devres_alloc(topping_master_release, sizeof(*res), GFP_KERNEL);
	if (!res) {
		kref_put(&tm->ref, topping_mixer_release);
		return -ENOMEM;
	}
	res->tm = tm;
	devres_add(dev, res);

	mixer->private_data = tm;
	mixer->private_free = topping_private_free;

	component_match_add(dev, &match, topping_match_component,
			    &chip->dev->dev);

	/*
	 * component_match_add() reports a failed allocation by storing
	 * an error pointer rather than by returning, and
	 * component_master_add_with_match() dereferences what it is
	 * given without looking.
	 */
	if (IS_ERR(match)) {
		err = PTR_ERR(match);
		goto err_free;
	}

	/*
	 * This returns 0 with the aggregate merely pending when
	 * hid-topping has not registered its component yet:
	 * try_to_bring_up_aggregate_device() reports an incomplete set as
	 * "not ready", not as an error.  So the card comes up either way
	 * and grows the vendor controls if and when the other half appears.
	 */
	err = component_master_add_with_match(dev, &topping_master_ops, match);
	if (err < 0)
		goto err_free;

	/* Last, so that devres releases it first -- see the teardown. */
	err = devm_add_action(dev, topping_master_teardown, tm);
	if (err < 0) {
		component_master_del(dev, &topping_master_ops);
		goto err_free;
	}

	return 0;

err_free:
	mixer->private_data = NULL;
	mixer->private_free = NULL;
	devres_destroy(dev, topping_master_release, NULL, NULL);
	cancel_work_sync(&tm->resume_work);
	kref_put(&tm->ref, topping_mixer_release);
	usb_audio_err(chip, "Topping: no component master: %d\n", err);
	return err;
}
