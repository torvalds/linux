// SPDX-License-Identifier: GPL-2.0-or-later
/*
 *  Copyright (c) 1998-2005 Vojtech Pavlik
 */

/*
 * Logitech ADI joystick family driver for Linux
 */

#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/string.h>
#include <linux/slab.h>
#include <linux/input.h>
#include <linux/gameport.h>
#include <linux/jiffies.h>

#define DRIVER_DESC	"Logitech ADI joystick family driver"

MODULE_AUTHOR("Vojtech Pavlik <vojtech@ucw.cz>");
MODULE_DESCRIPTION(DRIVER_DESC);
MODULE_LICENSE("GPL");

/*
 * Times, array sizes, flags, ids.
 */

#define ADI_MAX_START		200	/* Trigger to packet timeout [200us] */
#define ADI_MAX_STROBE		40	/* Single bit timeout [40us] */
#define ADI_INIT_DELAY		10	/* Delay after init packet [10ms] */
#define ADI_DATA_DELAY		4	/* Delay after data packet [4ms] */

#define ADI_MAX_LENGTH		256
#define ADI_MIN_LENGTH		8
#define ADI_MIN_LEN_LENGTH	10
#define ADI_MIN_ID_LENGTH	66
#define ADI_MAX_NAME_LENGTH	64
#define ADI_MAX_CNAME_LENGTH	16
#define ADI_MAX_PHYS_LENGTH	64

#define ADI_FLAG_HAT		BIT(2)
#define ADI_FLAG_10BIT		BIT(3)
#define ADI_DATA_BIT		BIT(5)
#define ADI_STROBE_MASK		GENMASK(5, 4)

#define ADI_ID_WMED		0x00
#define ADI_ID_TPD		0x01
#define ADI_ID_SIDECAR		0x02
#define ADI_ID_CM2		0x03
#define ADI_ID_WMI		0x04
#define ADI_ID_WMF		0x05
#define ADI_ID_WGP		0x06
#define ADI_ID_WMED3D		0x07
#define ADI_ID_WGPE		0x08
#define ADI_ID_WGP_USB		0x09
#define ADI_ID_MAX		0x0a

/*
 * Names, buttons, axes ...
 */

static const unsigned char adi_wmgpe_abs[] = {
	ABS_X, ABS_Y, ABS_HAT0X, ABS_HAT0Y
};

static const unsigned char adi_wmi_abs[] = {
	ABS_X, ABS_Y, ABS_THROTTLE,
	ABS_HAT0X, ABS_HAT0Y, ABS_HAT1X, ABS_HAT1Y, ABS_HAT2X, ABS_HAT2Y
};

static const unsigned char adi_wmed3d_abs[] = {
	ABS_X, ABS_Y, ABS_THROTTLE, ABS_RZ, ABS_HAT0X, ABS_HAT0Y
};

static const unsigned char adi_cm2_abs[] = {
	ABS_X, ABS_Y, ABS_Z, ABS_RX, ABS_RY, ABS_RZ
};

static const unsigned char adi_wmf_abs[] = {
	ABS_WHEEL, ABS_GAS, ABS_BRAKE,
	ABS_HAT0X, ABS_HAT0Y, ABS_HAT1X, ABS_HAT1Y, ABS_HAT2X, ABS_HAT2Y
};

static const unsigned short adi_wmgpe_key[] = {
	BTN_A, BTN_B, BTN_C, BTN_X, BTN_Y, BTN_Z,
	BTN_TL, BTN_TR, BTN_START, BTN_MODE, BTN_SELECT
};

static const unsigned short adi_wmi_key[] = {
	BTN_TRIGGER, BTN_TOP, BTN_THUMB, BTN_TOP2,
	BTN_BASE, BTN_BASE2, BTN_BASE3, BTN_BASE4, BTN_EXTRA
};

static const unsigned short adi_wmed3d_key[] = {
	BTN_TRIGGER, BTN_THUMB, BTN_THUMB2, BTN_TOP, BTN_TOP2,
	BTN_BASE, BTN_BASE2
};

static const unsigned short adi_cm2_key[] = {
	BTN_1, BTN_2, BTN_3, BTN_4, BTN_5, BTN_6, BTN_7, BTN_8
};

struct adi_model {
	const char *name;
	const unsigned char *abs;
	const unsigned short *key;
	unsigned char num_abs;
	unsigned char num_key;
};

#define ADI_MODEL(_name, _abs, _key) {	\
	.name = (_name),		\
	.abs = (_abs),			\
	.num_abs = ARRAY_SIZE(_abs),	\
	.key = (_key),			\
	.num_key = ARRAY_SIZE(_key),	\
}

static const struct adi_model adi_models[] = {
	[ADI_ID_WMED] = ADI_MODEL("WingMan Extreme Digital", adi_wmi_abs, adi_wmi_key),
	[ADI_ID_TPD] = ADI_MODEL("ThunderPad Digital", adi_wmgpe_abs, adi_wmgpe_key),
	[ADI_ID_SIDECAR] = ADI_MODEL("SideCar", adi_wmf_abs, adi_cm2_key),
	[ADI_ID_CM2] = ADI_MODEL("CyberMan 2", adi_cm2_abs, adi_cm2_key),
	[ADI_ID_WMI] = ADI_MODEL("WingMan Interceptor", adi_wmi_abs, adi_wmi_key),
	[ADI_ID_WMF] = ADI_MODEL("WingMan Formula", adi_wmf_abs, adi_cm2_key),
	[ADI_ID_WGP] = ADI_MODEL("WingMan GamePad", adi_wmgpe_abs, adi_wmgpe_key),
	[ADI_ID_WMED3D] = ADI_MODEL("WingMan Extreme Digital 3D", adi_wmed3d_abs, adi_wmed3d_key),
	[ADI_ID_WGPE] = ADI_MODEL("WingMan GamePad Extreme", adi_wmgpe_abs, adi_wmgpe_key),
	[ADI_ID_WGP_USB] = ADI_MODEL("WingMan GamePad USB", adi_wmgpe_abs, adi_wmgpe_key),
	[ADI_ID_MAX] = ADI_MODEL(NULL, adi_wmi_abs, adi_wmi_key),
};

/*
 * Hat to axis conversion arrays.
 */

static struct {
	int x;
	int y;
} adi_hat_to_axis[] = {
	{ 0, 0 }, { 0, -1 }, { 1, -1 }, { 1, 0 }, { 1, 1 },
	{ 0, 1 }, { -1, 1 }, { -1, 0 }, { -1, -1 }
};

/*
 * Per-port information.
 */

struct adi {
	struct input_dev *dev;
	int length;
	int ret;
	int idx;
	u8 id;
	u8 buttons;
	u8 axes10;
	u8 axes8;
	s8 pad;
	u8 hats;
	const struct adi_model *model;
	char name[ADI_MAX_NAME_LENGTH];
	char cname[ADI_MAX_CNAME_LENGTH];
	char phys[ADI_MAX_PHYS_LENGTH];
	u8 data[ADI_MAX_LENGTH];
};

struct adi_port {
	struct gameport *gameport;
	struct adi adi[2];
	int bad;
	int reads;
};

static int adi_num_axes(const struct adi *adi)
{
	return adi->axes10 + adi->axes8 + (adi->hats + (adi->pad != -1)) * 2;
}

/*
 * adi_read_packet() reads a Logitech ADI packet.
 */

static void adi_read_packet(struct adi_port *port)
{
	struct adi *adi = port->adi;
	struct gameport *gameport = port->gameport;
	unsigned char u, v, w, x;
	int t[2], s[2], i;
	unsigned long flags;

	for (i = 0; i < 2; i++) {
		adi[i].ret = -1;
		t[i] = gameport_time(gameport, ADI_MAX_START);
		s[i] = 0;
	}

	local_irq_save(flags);

	gameport_trigger(gameport);
	v = gameport_read(gameport);

	do {
		u = v;
		w = u ^ (v = x = gameport_read(gameport));
		for (i = 0; i < 2; i++, w >>= 2, x >>= 2) {
			t[i]--;
			if ((w & ADI_STROBE_MASK) && s[i]) {
				if ((w & ADI_STROBE_MASK) != ADI_STROBE_MASK &&
				    adi[i].ret < ADI_MAX_LENGTH - 1 && t[i] > 0) {
					adi[i].data[++adi[i].ret] = w;
					t[i] = gameport_time(gameport, ADI_MAX_STROBE);
				} else {
					t[i] = 0;
				}
			} else if (!(x & ADI_STROBE_MASK)) {
				s[i] = 1;
			}
		}
	} while (t[0] > 0 || t[1] > 0);

	local_irq_restore(flags);
}

/*
 * adi_move_bits() detects a possible 2-stream mode, and moves
 * the bits accordingly.
 */

static void adi_move_bits(struct adi_port *port, int length)
{
	struct adi *adi = port->adi;
	int i, offset;

	adi[0].idx = 0;
	adi[1].idx = 0;

	if (adi[0].ret <= 0 || adi[1].ret <= 0)
		return;
	if (adi[0].data[0] & ADI_DATA_BIT || !(adi[1].data[0] & ADI_DATA_BIT))
		return;

	if (length <= 0)
		goto err_out;

	offset = ((length - 1) >> 1) + 1;
	if (adi[0].ret + adi[1].ret >= ADI_MAX_LENGTH ||
	    offset + adi[1].ret >= ADI_MAX_LENGTH)
		goto err_out;

	for (i = 1; i <= adi[1].ret; i++)
		adi[0].data[offset + i] = adi[1].data[i];

	adi[0].ret += adi[1].ret;
	adi[1].ret = -1;
	return;

err_out:
	adi[0].ret = -1;
	adi[1].ret = -1;
}

/*
 * adi_get_bits() gathers bits from the data packet.
 */

static inline int adi_get_bits(struct adi *adi, int count)
{
	int bits = 0;
	int i;

	adi->idx += count;
	if (adi->idx > adi->ret)
		return 0;

	for (i = 0; i < count; i++)
		bits |= !!(adi->data[adi->idx - i] & ADI_DATA_BIT) << i;
	return bits;
}

/*
 * adi_decode() decodes Logitech joystick data into input events.
 */

static int adi_decode(struct adi *adi)
{
	struct input_dev *dev = adi->dev;
	const unsigned char *abs = adi->model->abs;
	const unsigned short *key = adi->model->key;
	int i, t;

	if (adi->ret < adi->length ||
	    adi->id != (adi_get_bits(adi, 4) | (adi_get_bits(adi, 4) << 4)))
		return -1;

	for (i = 0; i < adi->axes10; i++)
		input_report_abs(dev, *abs++, adi_get_bits(adi, 10));

	for (i = 0; i < adi->axes8; i++)
		input_report_abs(dev, *abs++, adi_get_bits(adi, 8));

	for (i = 0; i < adi->buttons && i < 63; i++) {
		if (i == adi->pad) {
			t = adi_get_bits(adi, 4);
			input_report_abs(dev, *abs++, !!(t & BIT(2)) - !!(t & BIT(0)));
			input_report_abs(dev, *abs++, !!(t & BIT(1)) - !!(t & BIT(3)));
		}
		input_report_key(dev, *key++, adi_get_bits(adi, 1));
	}

	for (i = 0; i < adi->hats; i++) {
		t = adi_get_bits(adi, 4);
		if (t > 8)
			t = 0;
		input_report_abs(dev, *abs++, adi_hat_to_axis[t].x);
		input_report_abs(dev, *abs++, adi_hat_to_axis[t].y);
	}

	for (i = 63; i < adi->buttons; i++)
		input_report_key(dev, *key++, adi_get_bits(adi, 1));

	input_sync(dev);

	return 0;
}

/*
 * adi_read() reads the data packet and decodes it.
 */

static int adi_read(struct adi_port *port)
{
	int i;
	int result = 0;

	adi_read_packet(port);
	adi_move_bits(port, port->adi[0].length);

	for (i = 0; i < 2; i++)
		if (port->adi[i].length)
			result |= adi_decode(port->adi + i);

	return result;
}

/*
 * adi_poll() repeatedly polls the Logitech joysticks.
 */

static void adi_poll(struct gameport *gameport)
{
	struct adi_port *port = gameport_get_drvdata(gameport);

	port->bad -= adi_read(port);
	port->reads++;
}

/*
 * adi_open() is a callback from the input open routine.
 */

static int adi_open(struct input_dev *dev)
{
	struct adi_port *port = input_get_drvdata(dev);

	gameport_start_polling(port->gameport);
	return 0;
}

/*
 * adi_close() is a callback from the input close routine.
 */

static void adi_close(struct input_dev *dev)
{
	struct adi_port *port = input_get_drvdata(dev);

	gameport_stop_polling(port->gameport);
}

/*
 * adi_init_digital() sends a trigger & delay sequence
 * to reset and initialize a Logitech joystick into digital mode.
 */

static void adi_init_digital(struct gameport *gameport)
{
	static const int seq[] = { 4, -2, -3, 10, -6, -11, -7, -9, 11, 0 };
	int i;

	for (i = 0; seq[i]; i++) {
		gameport_trigger(gameport);
		if (seq[i] > 0)
			msleep(seq[i]);
		if (seq[i] < 0) {
			mdelay(-seq[i]);
			udelay(-seq[i] * 14);	/* It looks like mdelay() is off by approx 1.4% */
		}
	}
}

static void adi_id_decode(struct adi *adi, struct adi_port *port)
{
	struct device *dev = &port->gameport->dev;
	const struct adi_model *model;
	int i, t;

	if (adi->ret < ADI_MIN_ID_LENGTH) /* Minimum ID packet length */
		return;

	t = adi_get_bits(adi, 10);
	if (adi->ret < t) {
		dev_warn(dev, "Short ID packet: reported: %d != read: %d\n",
			 t, adi->ret);
		return;
	}

	adi->id = adi_get_bits(adi, 4) | (adi_get_bits(adi, 4) << 4);

	t = adi_get_bits(adi, 4);
	if (t & ADI_FLAG_HAT)
		adi->hats++;

	adi->length = adi_get_bits(adi, 10);

	if (adi->length >= ADI_MAX_LENGTH || adi->length < ADI_MIN_LENGTH) {
		dev_warn(dev, "Bad data packet length (%d).\n", adi->length);
		adi->length = 0;
		return;
	}

	adi->axes8 = adi_get_bits(adi, 4);
	adi->buttons = adi_get_bits(adi, 6);

	if (adi_get_bits(adi, 6) != 8 && adi->hats) {
		dev_warn(dev, "Other than 8-dir POVs not supported yet.\n");
		adi->length = 0;
		return;
	}

	adi->buttons += adi_get_bits(adi, 6);
	adi->hats += adi_get_bits(adi, 4);

	i = adi_get_bits(adi, 4);

	if (t & ADI_FLAG_10BIT) {
		if (i > adi->axes8) {
			dev_warn(dev, "Bad 10-bit axis count (%d > %d)\n",
				 i, adi->axes8);
			adi->length = 0;
			return;
		}
		adi->axes10 = adi->axes8 - i;
		adi->axes8 = i;
	}

	t = adi_get_bits(adi, 4);

	for (i = 0; i < t; i++)
		adi->cname[i] = adi_get_bits(adi, 8);
	adi->cname[i] = 0;

	t = 8 + adi->buttons + adi->axes10 * 10 + adi->axes8 * 8 + adi->hats * 4;
	if (adi->length != t && adi->length != t + (t & 1)) {
		dev_warn(dev, "Expected length %d != data length %d\n",
			 t, adi->length);
		adi->length = 0;
		return;
	}

	switch (adi->id) {
	case ADI_ID_TPD:
		adi->pad = 4;
		break;
	case ADI_ID_WGP:
		adi->pad = 0;
		break;
	default:
		adi->pad = -1;
		break;
	}

	if (adi->pad >= 0) {
		if (adi->buttons <= adi->pad + 4) {
			dev_warn(dev, "Invalid button count %d for pad %d\n",
				 adi->buttons, adi->pad);
			adi->length = 0;
			return;
		}
		adi->buttons -= 4;
	}

	model = &adi_models[adi->id < ADI_ID_MAX ? adi->id : ADI_ID_MAX];
	if (adi_num_axes(adi) > model->num_abs || adi->buttons > model->num_key) {
		dev_warn(dev,
			 "Model %#x reports too many axes (%d, max %d) or buttons (%d, max %d)\n",
			 adi->id, adi_num_axes(adi), model->num_abs,
			 adi->buttons, model->num_key);
		adi->length = 0;
		return;
	}

	adi->model = model;
}

static int adi_init_input(struct adi *adi, struct adi_port *port, int half)
{
	struct input_dev *input_dev;
	int i;

	input_dev = input_allocate_device();
	if (!input_dev)
		return -ENOMEM;
	adi->dev = input_dev;

	if (adi->model->name)
		scnprintf(adi->name, sizeof(adi->name),
			  "Logitech %s [%s]", adi->model->name, adi->cname);
	else
		scnprintf(adi->name, sizeof(adi->name),
			  "Logitech Unknown Device %#x [%s]",
			  adi->id, adi->cname);
	snprintf(adi->phys, ADI_MAX_PHYS_LENGTH, "%s/input%d", port->gameport->phys, half);

	input_dev->name = adi->name;
	input_dev->phys = adi->phys;
	input_dev->id.bustype = BUS_GAMEPORT;
	input_dev->id.vendor = GAMEPORT_ID_VENDOR_LOGITECH;
	input_dev->id.product = adi->id;
	input_dev->id.version = 0x0100;
	input_dev->dev.parent = &port->gameport->dev;

	input_set_drvdata(input_dev, port);

	input_dev->open = adi_open;
	input_dev->close = adi_close;

	input_dev->evbit[0] = BIT_MASK(EV_KEY) | BIT_MASK(EV_ABS);

	for (i = 0; i < adi_num_axes(adi); i++)
		set_bit(adi->model->abs[i], input_dev->absbit);

	for (i = 0; i < adi->buttons; i++)
		set_bit(adi->model->key[i], input_dev->keybit);

	return 0;
}

static void adi_init_center(struct adi *adi)
{
	int i, t, x;

	if (!adi->length)
		return;

	for (i = 0; i < adi_num_axes(adi); i++) {
		t = adi->model->abs[i];
		x = input_abs_get_val(adi->dev, t);

		if (t == ABS_THROTTLE || t == ABS_RUDDER || adi->id == ADI_ID_WGPE)
			x = i < adi->axes10 ? 512 : 128;

		if (i < adi->axes10)
			input_set_abs_params(adi->dev, t, 64, x * 2 - 64, 2, 16);
		else if (i < adi->axes10 + adi->axes8)
			input_set_abs_params(adi->dev, t, 48, x * 2 - 48, 1, 16);
		else
			input_set_abs_params(adi->dev, t, -1, 1, 0, 0);
	}
}

/*
 * adi_connect() probes for Logitech ADI joysticks.
 */

static int adi_connect(struct gameport *gameport, struct gameport_driver *drv)
{
	struct adi_port *port;
	int i;
	int err;

	port = kzalloc_obj(*port);
	if (!port)
		return -ENOMEM;

	port->gameport = gameport;

	gameport_set_drvdata(gameport, port);

	err = gameport_open(gameport, drv, GAMEPORT_MODE_RAW);
	if (err)
		goto fail1;

	adi_init_digital(gameport);
	adi_read_packet(port);

	if (port->adi[0].ret >= ADI_MIN_LEN_LENGTH)
		adi_move_bits(port, adi_get_bits(port->adi, 10));

	for (i = 0; i < 2; i++) {
		adi_id_decode(port->adi + i, port);

		if (!port->adi[i].length)
			continue;

		err = adi_init_input(port->adi + i, port, i);
		if (err)
			goto fail2;
	}

	if (!port->adi[0].length && !port->adi[1].length) {
		err = -ENODEV;
		goto fail2;
	}

	gameport_set_poll_handler(gameport, adi_poll);
	gameport_set_poll_interval(gameport, 20);

	msleep(ADI_INIT_DELAY);
	if (adi_read(port)) {
		msleep(ADI_DATA_DELAY);
		adi_read(port);
	}

	for (i = 0; i < 2; i++)
		if (port->adi[i].length > 0) {
			adi_init_center(port->adi + i);
			err = input_register_device(port->adi[i].dev);
			if (err)
				goto fail3;
		}

	return 0;

fail3:
	while (--i >= 0) {
		if (port->adi[i].length > 0) {
			input_unregister_device(port->adi[i].dev);
			port->adi[i].dev = NULL;
		}
	}
fail2:
	for (i = 0; i < 2; i++)
		input_free_device(port->adi[i].dev);
	gameport_close(gameport);
fail1:
	gameport_set_drvdata(gameport, NULL);
	kfree(port);
	return err;
}

static void adi_disconnect(struct gameport *gameport)
{
	int i;
	struct adi_port *port = gameport_get_drvdata(gameport);

	for (i = 0; i < 2; i++)
		if (port->adi[i].length > 0)
			input_unregister_device(port->adi[i].dev);
	gameport_close(gameport);
	gameport_set_drvdata(gameport, NULL);
	kfree(port);
}

static struct gameport_driver adi_drv = {
	.driver		= {
		.name	= "adi",
	},
	.description	= DRIVER_DESC,
	.connect	= adi_connect,
	.disconnect	= adi_disconnect,
};

module_gameport_driver(adi_drv);
