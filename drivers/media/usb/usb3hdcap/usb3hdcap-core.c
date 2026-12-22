// SPDX-License-Identifier: GPL-2.0
/*
 * StarTech USB3HDCAP USB 3.0 HD Video Capture Driver
 * a.k.a. YUAN High-Tech Development Co., Ltd UB530
 *
 * Supported inputs are composite, S-Video, component, and HDMI. I haven't
 * attempted to support DVI or VGA.
 *
 * Tested video modes (all at 60fps):
 *     composite 240p and 480i
 *     S-Video 240p and 480i
 *     component 240p, 480i, 480p, 720p, 1080i
 *     HDMI 1080p
 *
 * Other video modes will probably "just work" if the appropriate entries
 * are added in the mode tables and code is added to disambiguate using
 * htotal if necessary.
 *
 * Audio is supported and should work with all inputs.
 *
 * Also partially supports the Micomsoft XCAPTURE-1 for composite, S-Video,
 * and HDMI... component is untested but should work.
 *
 * Based on USBPcap analysis and reverse engineering of CY3014.X64.SYS
 *   (version 1.1.0.193 of Fri, 04 Jun 2021 09:37:45 UTC)
 * MST3367 HDMI path based on hdcapm by Steven Toth
 * Driver structure based heavily on usbtv
 */

#include <linux/kernel.h>
#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/i2c.h>
#include <linux/slab.h>
#include <linux/module.h>
#include <linux/kref.h>
#include <linux/uaccess.h>
#include <linux/usb.h>
#include <linux/vmalloc.h>
#include <linux/mutex.h>
#include <media/i2c/mst3367.h>
#include <media/v4l2-common.h>
#include <media/v4l2-dv-timings.h>
#include <media/v4l2-event.h>
#include <media/v4l2-ioctl.h>
#include <media/videobuf2-vmalloc.h>

#include "usb3hdcap.h"

/* ------------------------------------------------------------------ */
/* USB control transfer helpers                                       */
/* ------------------------------------------------------------------ */

static int vendor_out(struct usb3hdcap *hdcap, u8 request, u16 value,
		      u16 index, u8 *data, u16 len)
{
	int ret;
	u8 *buf = NULL;

	if (len > 0) {
		buf = kmemdup(data, len, GFP_KERNEL);
		if (!buf)
			return -ENOMEM;
	}

	ret = usb_control_msg(hdcap->usb_dev,
			      usb_sndctrlpipe(hdcap->usb_dev, 0),
			      request,
			      USB_DIR_OUT | USB_TYPE_VENDOR | USB_RECIP_DEVICE,
			      value, index, buf, len, 1000);

	kfree(buf);

	if (ret < 0) {
		dev_err(hdcap->dev, "%s 0x%02x val=0x%04x idx=0x%04x: %d\n",
			__func__, request, value, index, ret);
		return ret;
	}

	return 0;
}

static int vendor_in(struct usb3hdcap *hdcap, u8 request, u16 value, u16 index,
		     u8 *data, u16 len)
{
	u8 *buf;
	int ret;

	buf = kmalloc(len, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	ret = usb_control_msg(hdcap->usb_dev,
			      usb_rcvctrlpipe(hdcap->usb_dev, 0),
			      request,
			      USB_DIR_IN | USB_TYPE_VENDOR | USB_RECIP_DEVICE,
			      value, index, buf, len, 1000);

	if (ret >= 0 && ret < len) {
		dev_err(hdcap->dev,
			"%s 0x%02x val=0x%04x idx=0x%04x: short read %d/%d\n",
			__func__, request, value, index, ret, len);
		ret = -EIO;
	}
	if (ret >= 0)
		memcpy(data, buf, len);

	kfree(buf);
	return ret;
}

/* ------------------------------------------------------------------ */
/* MCU I2C tunnel (XCAPTURE-1)                                        */
/*                                                                    */
/* The Nuvoton NUC100 MCU intercepts I2C traffic. Transactions are    */
/* tunneled through a different USB vendor protocol:                  */
/*   Write: bRequest=0xC0, wValue=0x5066 or addr|0x5000               */
/*   Read:  two-phase write+read, always through wValue=0x5066        */
/*                                                                    */
/* Some addresses need the 0x66 "gateway" (target addr in payload),   */
/* others use the I2C addr directly in wValue with 0x5000 flag.       */
/* ------------------------------------------------------------------ */

static bool mcu_use_gateway(u8 addr)
{
	return ((u8)(addr + 0x78) & 0xeb) || addr == 0x8c;
}

static int mcu_i2c_write(struct usb3hdcap *hdcap, u8 addr, u8 reg, u8 val)
{
	u8 buf[3];
	u16 wvalue;
	int len;
	int ret;

	if (mcu_use_gateway(addr)) {
		buf[0] = addr;
		buf[1] = reg;
		buf[2] = val;
		wvalue = 0x5066;
		len = 3;
	} else {
		buf[0] = reg;
		buf[1] = val;
		wvalue = addr | 0x5000;
		len = 2;
	}

	mutex_lock(&hdcap->mcu_lock);
	ret = vendor_out(hdcap, REQ_I2C, wvalue, 0, buf, len);
	mutex_unlock(&hdcap->mcu_lock);
	return ret;
}

static int mcu_i2c_read(struct usb3hdcap *hdcap, u8 addr, u8 reg)
{
	u8 tx[3] = { addr | 1, 1, reg };
	u8 val;
	int ret;

	mutex_lock(&hdcap->mcu_lock);

	/* send target addr, rx length, and register */
	ret = vendor_out(hdcap, REQ_I2C, 0x5066, 0, tx, 3);
	if (ret < 0)
		goto out;

	/* Retrieve the result */
	ret = vendor_in(hdcap, REQ_I2C, 0x5066, 0, &val, 1);
	if (ret < 0) {
		dev_err(hdcap->dev, "%s 0x%02x reg 0x%02x: %d\n",
			__func__, addr, reg, ret);
		goto out;
	}
	ret = val;

out:
	mutex_unlock(&hdcap->mcu_lock);
	return ret;
}

int u3hc_i2c_write(struct usb3hdcap *hdcap, u8 addr, u8 reg, u8 val)
{
	if (addr == ADDR_MST3367 && reg == 0x00)
		hdcap->mst_current_bank = val;

	if (hdcap->has_mcu) {
		if (addr == ADDR_MST3367 && reg != 0x00)
			mcu_i2c_write(hdcap, ADDR_MST3367, 0x00, hdcap->mst_current_bank);
		return mcu_i2c_write(hdcap, addr, reg, val);
	}
	return vendor_out(hdcap, REQ_I2C, addr, reg, &val, 1);
}

int u3hc_i2c_read(struct usb3hdcap *hdcap, u8 addr, u8 reg)
{
	u8 val;
	int ret;

	if (hdcap->has_mcu)
		return mcu_i2c_read(hdcap, addr, reg);

	ret = vendor_in(hdcap, REQ_I2C, addr, reg, &val, 1);
	if (ret < 0) {
		dev_err(hdcap->dev, "%s 0x%02x reg 0x%02x: %d\n",
			__func__, addr, reg, ret);
		return ret;
	}

	return val;
}

int u3hc_i2c_rmw(struct usb3hdcap *hdcap, u8 addr, u8 reg, u8 mask, u8 bits)
{
	int val = u3hc_i2c_read(hdcap, addr, reg);

	if (val < 0)
		return val;
	return u3hc_i2c_write(hdcap, addr, reg, (val & mask) | bits);
}

/* ------------------------------------------------------------------ */
/* I2C adapter for the TW9900 and MST3367 sub-devices                 */
/* ------------------------------------------------------------------ */

static int usb3hdcap_smbus_xfer(struct i2c_adapter *adap, u16 addr,
				unsigned short flags, char read_write,
				u8 command, int size,
				union i2c_smbus_data *data)
{
	struct usb3hdcap *hdcap = i2c_get_adapdata(adap);
	int ret;

	if (!hdcap->usb_dev)
		return -ENODEV;

	if (size != I2C_SMBUS_BYTE_DATA)
		return -EOPNOTSUPP;

	if (read_write == I2C_SMBUS_WRITE)
		return u3hc_i2c_write(hdcap, addr << 1, command, data->byte);

	ret = u3hc_i2c_read(hdcap, addr << 1, command);
	if (ret < 0)
		return ret;

	data->byte = ret;
	return 0;
}

static u32 usb3hdcap_i2c_functionality(struct i2c_adapter *adap)
{
	return I2C_FUNC_SMBUS_BYTE_DATA;
}

static const struct i2c_algorithm usb3hdcap_i2c_algo = {
	.smbus_xfer = usb3hdcap_smbus_xfer,
	.functionality = usb3hdcap_i2c_functionality,
};

static int usb3hdcap_i2c_register(struct usb3hdcap *hdcap)
{
	hdcap->i2c_adap.owner = THIS_MODULE;
	hdcap->i2c_adap.algo = &usb3hdcap_i2c_algo;
	hdcap->i2c_adap.dev.parent = hdcap->dev;
	strscpy(hdcap->i2c_adap.name, "usb3hdcap", sizeof(hdcap->i2c_adap.name));
	i2c_set_adapdata(&hdcap->i2c_adap, hdcap);

	return i2c_add_adapter(&hdcap->i2c_adap);
}

/* CheckIsMCUExist() */
static void usb3hdcap_probe_mcu(struct usb3hdcap *hdcap)
{
	u8 tx[5] = { 0xab, 0x03, 0x12, 0x34, 0x57 };
	u8 rx[3] = {};
	int k, ret;

	hdcap->has_mcu = 0;

	/* Assert CPLD GPIO 0x39 to wake MCU? */
	vendor_out(hdcap, REQ_GPIO, 0xc039, 0, NULL, 0);
	vendor_out(hdcap, REQ_GPIO, 0x4134, 0, NULL, 0);

	/* Poll GPIO 0x39 until MCU signals ready */
	for (k = 0; k < 50; k++) {
		msleep(20);
		ret = vendor_in(hdcap, REQ_GPIO, 0x39, 0, rx, 1);
		if (ret >= 0 && rx[0] == 1)
			break;
	}
	dev_dbg(hdcap->dev, "MCU freed, wait count=%d\n", k);

	/* repeatedly send {0x12, 0x34, 0x57} until response received */
	for (k = 0; k < 200; k++) {
		ret = vendor_out(hdcap, REQ_I2C, 0x5066, 0, tx, sizeof(tx));
		if (ret < 0)
			return;

		memset(rx, 0, sizeof(rx));
		ret = vendor_in(hdcap, REQ_I2C, 0x5066, 0, rx, 3);
		if (ret < 0)
			return;

		if (rx[0] == 'Q' && rx[1] == 0x10) {
			hdcap->has_mcu = 1;
			dev_info(hdcap->dev,
				 "Nuvoton NUC100 MCU detected after %d tries\n",
				 k + 1);
			return;
		}

		/* still starting up, ask again in 100 ms */
		if (rx[0] != 0x33 || rx[1] != 0x44 || rx[2] != 0x55)
			break;
		msleep(100);
	}

	if (k == 200)
		dev_warn(hdcap->dev, "MCU never became ready\n");
	else
		dev_info(hdcap->dev,
			 "Unrecognized MCU probe response: %02x %02x %02x\n",
			 rx[0], rx[1], rx[2]);
}

/* Device-level init + GPIO pin state? shared between all inputs */
static int usb3hdcap_device_init(struct usb3hdcap *hdcap)
{
	bool is_xcapture =
		le16_to_cpu(hdcap->usb_dev->descriptor.idProduct) == XCAPTURE1_PID;

	if (is_xcapture) {
		/*
		 * XCAPTURE-1: The Windows driver reads REQ_INIT and
		 * sends this when the read fails or returns non-zero, purpose unknown
		 */
		u8 unk_ec[] = {
			0xb8, 0x22, 0xb1, 0xd2, 0x03, 0xc0, 0xff, 0x00, 0x00, 0xca,
		};
		u8 state = 0;

		if (vendor_in(hdcap, REQ_INIT, 0x0000, 0, &state, 1) < 0 || state)
			vendor_out(hdcap, REQ_UNK_EC, 0x0000, 0,
				   unk_ec, sizeof(unk_ec));
	}

	vendor_out(hdcap, REQ_INIT,   0x0000, 0, NULL, 0);
	vendor_out(hdcap, REQ_UNK_C7, 0x0064, 0, NULL, 0);
	/* Windows driver does this but is always fails? */
	/* vendor_out(hdcap, 0xc5, 0x0000, 0, NULL, 0); */

	/*
	 * just replay what the windows driver does:
	 *	FUN_14022e3f4(param_1,0x402d);
	 *	FUN_14022e3f4(param_1,0x12d);
	 *	FUN_140001220(0x32);
	 *	FUN_14022e3f4(param_1,0x2d);
	 *	FUN_140001220(0x32);
	 *	FUN_14022e3f4(param_1,0x12d);
	 *	FUN_140001220(0x32);
	 *	FUN_14022e3f4(param_1,0x802d);
	 */

	vendor_out(hdcap, REQ_GPIO, 0x402d, 0, NULL, 0);
	vendor_out(hdcap, REQ_GPIO, 0x012d, 0, NULL, 0);
	msleep(50);
	vendor_out(hdcap, REQ_GPIO, 0x002d, 0, NULL, 0);
	msleep(50);
	vendor_out(hdcap, REQ_GPIO, 0x012d, 0, NULL, 0);
	msleep(50);
	vendor_out(hdcap, REQ_GPIO, 0x802d, 0, NULL, 0);

	if (!hdcap->has_mcu && is_xcapture)
		usb3hdcap_probe_mcu(hdcap);

	return 0;
}

/*
 * Route the current input and make it the current standard/timings.
 * Fall back to a default if there is no signal.
 * Only fails if the hardware can't be set up.
 */
static int usb3hdcap_hw_init(struct usb3hdcap *hdcap)
{
	usb3hdcap_cs53l21_init(hdcap);

	switch (hdcap->input) {
	case INPUT_HDMI:
		return usb3hdcap_hdmi_init(hdcap);
	case INPUT_COMPONENT:
		return usb3hdcap_component_init(hdcap);
	case INPUT_COMPOSITE:
	case INPUT_SVIDEO:
	default:
		return usb3hdcap_composite_init(hdcap);
	}
}

/* ------------------------------------------------------------------ */
/* V4L2 ioctls                                                        */
/* ------------------------------------------------------------------ */

static int usb3hdcap_querycap(struct file *file, void *priv,
			      struct v4l2_capability *cap)
{
	struct usb3hdcap *hdcap = video_drvdata(file);

	strscpy(cap->driver, "usb3hdcap", sizeof(cap->driver));
	strscpy(cap->card, hdcap->has_mcu ?
		"Micomsoft XCAPTURE-1" : "StarTech USB3HDCAP",
		sizeof(cap->card));
	usb_make_path(hdcap->usb_dev, cap->bus_info, sizeof(cap->bus_info));
	return 0;
}

static int usb3hdcap_enum_input(struct file *file, void *priv,
				struct v4l2_input *i)
{
	struct usb3hdcap *hdcap = video_drvdata(file);

	if (i->index > INPUT_HDMI)
		return -EINVAL;

	i->type = V4L2_INPUT_TYPE_CAMERA;
	/* as of the last S_INPUT, QUERYSTD or QUERY_DV_TIMINGS */
	if (i->index == hdcap->input && hdcap->no_signal)
		i->status = V4L2_IN_ST_NO_SIGNAL;
	switch (i->index) {
	case INPUT_COMPOSITE:
		strscpy(i->name, "Composite", sizeof(i->name));
		i->std = USB3HDCAP_V4L2_STDS;
		i->capabilities = V4L2_IN_CAP_STD;
		break;
	case INPUT_SVIDEO:
		strscpy(i->name, "S-Video", sizeof(i->name));
		i->std = USB3HDCAP_V4L2_STDS;
		i->capabilities = V4L2_IN_CAP_STD;
		break;
	case INPUT_COMPONENT:
		strscpy(i->name, "Component", sizeof(i->name));
		i->std = 0;
		i->capabilities = V4L2_IN_CAP_DV_TIMINGS;
		break;
	case INPUT_HDMI:
		strscpy(i->name, "HDMI", sizeof(i->name));
		i->std = 0;
		i->capabilities = V4L2_IN_CAP_DV_TIMINGS;
		break;
	}
	return 0;
}

static int usb3hdcap_enum_fmt_vid_cap(struct file *file, void  *priv,
				      struct v4l2_fmtdesc *f)
{
	if (f->index > 0)
		return -EINVAL;

	f->pixelformat = V4L2_PIX_FMT_YUYV;
	return 0;
}

static int usb3hdcap_fmt_vid_cap(struct file *file, void *priv,
				 struct v4l2_format *f)
{
	struct usb3hdcap *hdcap = video_drvdata(file);

	f->fmt.pix.width = hdcap->width;
	f->fmt.pix.height = hdcap->height;
	f->fmt.pix.pixelformat = V4L2_PIX_FMT_YUYV;
	f->fmt.pix.field = hdcap->interlaced ?
		V4L2_FIELD_ALTERNATE : V4L2_FIELD_NONE;
	f->fmt.pix.bytesperline = hdcap->bpl;
	f->fmt.pix.sizeimage = hdcap->bpl * hdcap->height;
	if (hdcap->input == INPUT_COMPOSITE || hdcap->input == INPUT_SVIDEO ||
	    hdcap->mst_bt601)
		f->fmt.pix.colorspace = V4L2_COLORSPACE_SMPTE170M;
	else
		f->fmt.pix.colorspace = V4L2_COLORSPACE_REC709;

	return 0;
}

static int usb3hdcap_g_std(struct file *file, void *priv, v4l2_std_id *norm)
{
	struct usb3hdcap *hdcap = video_drvdata(file);

	if (!(hdcap->input == INPUT_COMPOSITE || hdcap->input == INPUT_SVIDEO))
		return -ENODATA;

	*norm = hdcap->std;
	return 0;
}

static int usb3hdcap_s_std(struct file *file, void *priv, v4l2_std_id norm)
{
	struct usb3hdcap *hdcap = video_drvdata(file);

	if (!(hdcap->input == INPUT_COMPOSITE || hdcap->input == INPUT_SVIDEO))
		return -ENODATA;

	if (!(norm & USB3HDCAP_V4L2_STDS))
		return -EINVAL;

	if (norm == hdcap->std)
		return 0;

	if (vb2_is_busy(&hdcap->vb2q))
		return -EBUSY;

	return usb3hdcap_composite_set_std(hdcap, norm);
}

static int usb3hdcap_querystd(struct file *file, void *priv, v4l2_std_id *norm)
{
	struct usb3hdcap *hdcap = video_drvdata(file);
	int ret;

	if (!(hdcap->input == INPUT_COMPOSITE || hdcap->input == INPUT_SVIDEO))
		return -ENODATA;

	ret = usb3hdcap_composite_querystd(hdcap, norm);
	if (ret < 0)
		return ret;

	hdcap->no_signal = *norm == V4L2_STD_UNKNOWN;
	return 0;
}

/* ------------------------------------------------------------------ */
/* DV timings (HDMI + HD component)                                   */
/* ------------------------------------------------------------------ */

static unsigned int usb3hdcap_mst3367_pad(struct usb3hdcap *hdcap)
{
	return hdcap->input == INPUT_HDMI ?
		MST3367_PAD_HDMI : MST3367_PAD_COMPONENT;
}

static bool usb3hdcap_component_timings_supported(const struct v4l2_dv_timings *t,
						  void *handle)
{
	struct usb3hdcap *hdcap = handle;
	struct v4l2_enum_dv_timings e = { .pad = MST3367_PAD_COMPONENT };

	while (!v4l2_subdev_call(hdcap->sd_mst3367, pad, enum_dv_timings, &e)) {
		if (v4l2_match_dv_timings(t, &e.timings, 0, false))
			return true;
		e.index++;
	}
	return false;
}

static bool usb3hdcap_hdmi_timings_supported(const struct v4l2_dv_timings *t,
					     void *handle)
{
	/* The 4:2:2 line conversion works on two-pixel groups */
	return !(t->bt.width & 1);
}

static int usb3hdcap_g_dv_timings(struct file *file, void *priv,
				  struct v4l2_dv_timings *timings)
{
	struct usb3hdcap *hdcap = video_drvdata(file);

	if (!(hdcap->input == INPUT_COMPONENT || hdcap->input == INPUT_HDMI))
		return -ENODATA;

	*timings = hdcap->timings;
	return 0;
}

static int usb3hdcap_s_dv_timings(struct file *file, void *priv,
				  struct v4l2_dv_timings *timings)
{
	struct usb3hdcap *hdcap = video_drvdata(file);
	struct v4l2_dv_timings_cap cap = {};
	bool valid;
	int ret;

	if (!(hdcap->input == INPUT_COMPONENT || hdcap->input == INPUT_HDMI))
		return -ENODATA;

	cap.pad = usb3hdcap_mst3367_pad(hdcap);
	ret = v4l2_subdev_call(hdcap->sd_mst3367, pad, dv_timings_cap, &cap);
	if (ret < 0)
		return ret;

	if (hdcap->input == INPUT_COMPONENT)
		valid = v4l2_valid_dv_timings(timings, &cap,
					      usb3hdcap_component_timings_supported,
					      hdcap);
	else
		valid = v4l2_valid_dv_timings(timings, &cap,
					      usb3hdcap_hdmi_timings_supported,
					      NULL);

	if (!valid)
		return -ERANGE;

	if (v4l2_match_dv_timings(timings, &hdcap->timings, 0, false))
		return 0;

	if (vb2_is_busy(&hdcap->vb2q))
		return -EBUSY;

	return usb3hdcap_hd_set_timings(hdcap, timings);
}

static int usb3hdcap_enum_dv_timings(struct file *file, void *priv,
				     struct v4l2_enum_dv_timings *timings)
{
	struct usb3hdcap *hdcap = video_drvdata(file);
	int ret;

	if (!(hdcap->input == INPUT_COMPONENT || hdcap->input == INPUT_HDMI))
		return -ENODATA;

	timings->pad = usb3hdcap_mst3367_pad(hdcap);
	ret = v4l2_subdev_call(hdcap->sd_mst3367, pad, enum_dv_timings, timings);
	timings->pad = 0;
	return ret;
}

static int usb3hdcap_dv_timings_cap(struct file *file, void *priv,
				    struct v4l2_dv_timings_cap *cap)
{
	struct usb3hdcap *hdcap = video_drvdata(file);
	int ret;

	/* if you're not on HDMI/component, DV timings are not supported */
	if (!(hdcap->input == INPUT_COMPONENT || hdcap->input == INPUT_HDMI))
		return -ENODATA;

	cap->pad = usb3hdcap_mst3367_pad(hdcap);
	ret = v4l2_subdev_call(hdcap->sd_mst3367, pad, dv_timings_cap, cap);
	cap->pad = 0;
	return ret;
}

static int usb3hdcap_query_dv_timings(struct file *file, void *priv,
				      struct v4l2_dv_timings *timings)
{
	struct usb3hdcap *hdcap = video_drvdata(file);
	int ret;

	if (!(hdcap->input == INPUT_COMPONENT || hdcap->input == INPUT_HDMI))
		return -ENODATA;

	ret = v4l2_subdev_call(hdcap->sd_mst3367, pad, query_dv_timings, 0,
			       timings);
	hdcap->no_signal = ret < 0;
	return ret;
}

static void usb3hdcap_activate_ctrls(struct usb3hdcap *hdcap,
				     enum usb3hdcap_input input)
{
	bool is_tw9900 = input == INPUT_COMPOSITE || input == INPUT_SVIDEO;

	v4l2_ctrl_activate(hdcap->ctrl_brightness, is_tw9900);
	v4l2_ctrl_activate(hdcap->ctrl_contrast, is_tw9900);
	v4l2_ctrl_activate(hdcap->ctrl_saturation, is_tw9900);
	v4l2_ctrl_activate(hdcap->ctrl_hue, is_tw9900);
	v4l2_ctrl_activate(hdcap->ctrl_sharpness, is_tw9900);
}

static int usb3hdcap_g_input(struct file *file, void *priv, unsigned int *i)
{
	struct usb3hdcap *hdcap = video_drvdata(file);

	*i = hdcap->input;
	return 0;
}

/* Everything that selecting an input changes */
struct usb3hdcap_input_state {
	enum usb3hdcap_input input;
	v4l2_std_id std;
	struct v4l2_dv_timings timings;
	bool no_signal;
	bool mst_bt601;
	int width;
	int height;
	int interlaced;
	int bpl;
};

static void usb3hdcap_save_input(struct usb3hdcap *hdcap,
				 struct usb3hdcap_input_state *state)
{
	state->input = hdcap->input;
	state->std = hdcap->std;
	state->timings = hdcap->timings;
	state->no_signal = hdcap->no_signal;
	state->mst_bt601 = hdcap->mst_bt601;
	state->width = hdcap->width;
	state->height = hdcap->height;
	state->interlaced = hdcap->interlaced;
	state->bpl = hdcap->bpl;
}

static void usb3hdcap_restore_input(struct usb3hdcap *hdcap,
				    const struct usb3hdcap_input_state *state)
{
	hdcap->input = state->input;
	hdcap->std = state->std;
	hdcap->timings = state->timings;
	hdcap->no_signal = state->no_signal;
	hdcap->mst_bt601 = state->mst_bt601;
	hdcap->width = state->width;
	hdcap->height = state->height;
	hdcap->interlaced = state->interlaced;
	hdcap->bpl = state->bpl;
}

static int usb3hdcap_init_input(struct usb3hdcap *hdcap)
{
	int ret;

	ret = usb3hdcap_hw_init(hdcap);
	hdcap->hw_inited = !ret;
	if (ret < 0)
		return ret;

	usb3hdcap_activate_ctrls(hdcap, hdcap->input);

	if (hdcap->input == INPUT_COMPOSITE || hdcap->input == INPUT_SVIDEO)
		hdcap->video_dev.tvnorms = USB3HDCAP_V4L2_STDS;
	else
		hdcap->video_dev.tvnorms = 0;

	return 0;
}

static int usb3hdcap_s_input(struct file *file, void *priv, unsigned int i)
{
	struct usb3hdcap *hdcap = video_drvdata(file);
	struct usb3hdcap_input_state old;
	int ret;

	if (i > INPUT_HDMI)
		return -EINVAL;
	if (vb2_is_busy(&hdcap->vb2q))
		return i == hdcap->input ? 0 : -EBUSY;

	usb3hdcap_save_input(hdcap, &old);
	hdcap->input = i;

	ret = usb3hdcap_init_input(hdcap);
	if (ret < 0) {
		/* the hardware is in an unknown state, STREAMON will fail */
		usb3hdcap_restore_input(hdcap, &old);
		return ret;
	}

	return 0;
}

static int usb3hdcap_enum_framesizes(struct file *file, void *priv,
				     struct v4l2_frmsizeenum *fsize)
{
	struct usb3hdcap *hdcap = video_drvdata(file);

	if (fsize->index > 0)
		return -EINVAL;
	if (fsize->pixel_format != V4L2_PIX_FMT_YUYV)
		return -EINVAL;

	fsize->type = V4L2_FRMSIZE_TYPE_DISCRETE;
	fsize->discrete.width = hdcap->width;
	fsize->discrete.height = hdcap->height;
	return 0;
}

static void fill_timeperframe(struct usb3hdcap *hdcap, struct v4l2_fract *tf)
{
	/*
	 * using the frame rate here even for interlaced, spec isn't super
	 * clear on what to do, but adv7180.c does it this way
	 */

	if (hdcap->input == INPUT_COMPONENT || hdcap->input == INPUT_HDMI) {
		const struct v4l2_bt_timings *bt = &hdcap->timings.bt;
		u32 htotal = V4L2_DV_BT_FRAME_WIDTH(bt);
		u32 vtotal = V4L2_DV_BT_FRAME_HEIGHT(bt);

		tf->numerator = htotal * vtotal;
		tf->denominator = (u32)bt->pixelclock;
		v4l2_simplify_fraction(&tf->numerator, &tf->denominator, 8, 333);
	} else if (hdcap->std & V4L2_STD_625_50) {
		tf->numerator = 1;
		tf->denominator = 25;
	} else {
		tf->numerator = 1001;
		tf->denominator = 30000;
	}
}

static int usb3hdcap_g_parm(struct file *file, void *priv,
			    struct v4l2_streamparm *sp)
{
	struct usb3hdcap *hdcap = video_drvdata(file);

	if (sp->type != V4L2_BUF_TYPE_VIDEO_CAPTURE)
		return -EINVAL;

	sp->parm.capture.capability = V4L2_CAP_TIMEPERFRAME;
	fill_timeperframe(hdcap, &sp->parm.capture.timeperframe);
	sp->parm.capture.readbuffers = 4;
	return 0;
}

static int usb3hdcap_s_parm(struct file *file, void *priv,
			    struct v4l2_streamparm *sp)
{
	struct usb3hdcap *hdcap = video_drvdata(file);

	if (sp->type != V4L2_BUF_TYPE_VIDEO_CAPTURE)
		return -EINVAL;

	/* fixed framerate - just report what we have */
	sp->parm.capture.capability = V4L2_CAP_TIMEPERFRAME;
	fill_timeperframe(hdcap, &sp->parm.capture.timeperframe);
	sp->parm.capture.readbuffers = 4;
	return 0;
}

static int usb3hdcap_enum_frameintervals(struct file *file, void *priv,
					 struct v4l2_frmivalenum *fival)
{
	struct usb3hdcap *hdcap = video_drvdata(file);

	if (fival->index > 0)
		return -EINVAL;
	if (fival->pixel_format != V4L2_PIX_FMT_YUYV)
		return -EINVAL;
	if (fival->width != hdcap->width || fival->height != hdcap->height)
		return -EINVAL;

	fival->type = V4L2_FRMIVAL_TYPE_DISCRETE;
	fill_timeperframe(hdcap, &fival->discrete);
	return 0;
}

static int usb3hdcap_log_status(struct file *file, void *priv)
{
	struct usb3hdcap *hdcap = video_drvdata(file);

	dev_info(hdcap->dev,
		 "status: iso_cbs=%u iso_bytes=%lu markers=%u frames=%u ",
		 hdcap->iso_cb_count, hdcap->iso_bytes,
		 hdcap->markers_found, hdcap->frames_delivered);
	dev_info(hdcap->dev,
		 "parse_len=%d frame_line=%d synced=%d was_blanking=%d ",
		 hdcap->parse_len, hdcap->frame_line,
		 hdcap->synced, hdcap->was_blanking);
	dev_info(hdcap->dev, "cur_buf=%p\n", hdcap->cur_buf);
	return 0;
}

static const struct v4l2_ioctl_ops usb3hdcap_ioctl_ops = {
	.vidioc_querycap = usb3hdcap_querycap,
	.vidioc_enum_input = usb3hdcap_enum_input,
	.vidioc_enum_fmt_vid_cap = usb3hdcap_enum_fmt_vid_cap,
	.vidioc_g_fmt_vid_cap = usb3hdcap_fmt_vid_cap,
	.vidioc_try_fmt_vid_cap = usb3hdcap_fmt_vid_cap,
	.vidioc_s_fmt_vid_cap = usb3hdcap_fmt_vid_cap,
	.vidioc_g_std = usb3hdcap_g_std,
	.vidioc_s_std = usb3hdcap_s_std,
	.vidioc_querystd = usb3hdcap_querystd,
	.vidioc_g_dv_timings = usb3hdcap_g_dv_timings,
	.vidioc_s_dv_timings = usb3hdcap_s_dv_timings,
	.vidioc_enum_dv_timings = usb3hdcap_enum_dv_timings,
	.vidioc_dv_timings_cap = usb3hdcap_dv_timings_cap,
	.vidioc_query_dv_timings = usb3hdcap_query_dv_timings,
	.vidioc_g_input = usb3hdcap_g_input,
	.vidioc_s_input = usb3hdcap_s_input,
	.vidioc_g_parm = usb3hdcap_g_parm,
	.vidioc_s_parm = usb3hdcap_s_parm,
	.vidioc_enum_framesizes = usb3hdcap_enum_framesizes,
	.vidioc_enum_frameintervals = usb3hdcap_enum_frameintervals,
	.vidioc_log_status = usb3hdcap_log_status,

	.vidioc_reqbufs = vb2_ioctl_reqbufs,
	.vidioc_prepare_buf = vb2_ioctl_prepare_buf,
	.vidioc_querybuf = vb2_ioctl_querybuf,
	.vidioc_create_bufs = vb2_ioctl_create_bufs,
	.vidioc_qbuf = vb2_ioctl_qbuf,
	.vidioc_dqbuf = vb2_ioctl_dqbuf,
	.vidioc_expbuf = vb2_ioctl_expbuf,
	.vidioc_streamon = vb2_ioctl_streamon,
	.vidioc_streamoff = vb2_ioctl_streamoff,

	.vidioc_subscribe_event = v4l2_ctrl_subscribe_event,
	.vidioc_unsubscribe_event = v4l2_event_unsubscribe,
};

static int usb3hdcap_open(struct file *file)
{
	struct usb3hdcap *hdcap = video_drvdata(file);
	int ret;

	if (mutex_lock_interruptible(&hdcap->lock))
		return -ERESTARTSYS;

	if (!hdcap->usb_dev) {
		ret = -ENODEV;
		goto unlock;
	}

	ret = v4l2_fh_open(file);
	if (ret < 0)
		goto unlock;

	/* For applications that never call S_INPUT... */
	if (v4l2_fh_is_singular_file(file) && !hdcap->hw_inited)
		usb3hdcap_init_input(hdcap);

unlock:
	mutex_unlock(&hdcap->lock);
	return ret;
}

static const struct v4l2_file_operations usb3hdcap_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = video_ioctl2,
	.mmap = vb2_fop_mmap,
	.open = usb3hdcap_open,
	.release = vb2_fop_release,
	.read = vb2_fop_read,
	.poll = vb2_fop_poll,
};

static void usb3hdcap_notify(struct v4l2_subdev *sd, unsigned int notification,
			     void *arg)
{
	struct usb3hdcap *hdcap = container_of(sd->v4l2_dev,
		struct usb3hdcap, v4l2_dev);

	switch (notification) {
	case MST3367_HOTPLUG:
		usb3hdcap_hdmi_hotplug(hdcap, *(bool *)arg);
		break;
	default:
		break;
	}
}

static void usb3hdcap_release(struct v4l2_device *v4l2_dev)
{
	struct usb3hdcap *hdcap = container_of(v4l2_dev,
		struct usb3hdcap, v4l2_dev);

	v4l2_ctrl_handler_free(&hdcap->ctrl);
	v4l2_device_unregister(&hdcap->v4l2_dev);
	i2c_del_adapter(&hdcap->i2c_adap);
	kfree(hdcap);
}

static int video_init(struct usb3hdcap *hdcap)
{
	int ret;

	mutex_init(&hdcap->lock);
	mutex_init(&hdcap->mcu_lock);
	spin_lock_init(&hdcap->buflock);
	INIT_LIST_HEAD(&hdcap->bufs);

	hdcap->vb2q.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	hdcap->vb2q.io_modes = VB2_MMAP | VB2_DMABUF | VB2_READ;
	hdcap->vb2q.drv_priv = hdcap;
	hdcap->vb2q.buf_struct_size = sizeof(struct hdcap_buf);
	hdcap->vb2q.ops = &usb3hdcap_vb2_ops;
	hdcap->vb2q.mem_ops = &vb2_vmalloc_memops;
	hdcap->vb2q.timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
	hdcap->vb2q.min_queued_buffers = 2;
	hdcap->vb2q.lock = &hdcap->lock;
	ret = vb2_queue_init(&hdcap->vb2q);
	if (ret < 0) {
		dev_warn(hdcap->dev, "Could not initialize videobuf2 queue\n");
		return ret;
	}

	/* 5 controls inherited from tw9900.c */
	v4l2_ctrl_handler_init(&hdcap->ctrl, 5);
	ret = hdcap->ctrl.error;
	if (ret < 0) {
		dev_warn(hdcap->dev, "Could not initialize controls\n");
		goto v4l2_fail;
	}

	hdcap->v4l2_dev.ctrl_handler = &hdcap->ctrl;
	hdcap->v4l2_dev.release = usb3hdcap_release;
	hdcap->v4l2_dev.notify = usb3hdcap_notify;
	ret = v4l2_device_register(hdcap->dev, &hdcap->v4l2_dev);
	if (ret < 0) {
		dev_warn(hdcap->dev, "Could not register v4l2 device\n");
		goto v4l2_fail;
	}

	usb3hdcap_device_init(hdcap);

	ret = usb3hdcap_i2c_register(hdcap);
	if (ret < 0) {
		dev_warn(hdcap->dev, "Could not register I2C adapter\n");
		goto vdev_fail;
	}

	ret = usb3hdcap_composite_register(hdcap);
	if (ret < 0)
		goto subdev_fail;

	ret = usb3hdcap_hdmi_register(hdcap);
	if (ret < 0)
		goto subdev_fail;

	strscpy(hdcap->video_dev.name, "usb3hdcap", sizeof(hdcap->video_dev.name));
	hdcap->video_dev.v4l2_dev = &hdcap->v4l2_dev;
	hdcap->video_dev.release = video_device_release_empty;
	hdcap->video_dev.fops = &usb3hdcap_fops;
	hdcap->video_dev.ioctl_ops = &usb3hdcap_ioctl_ops;
	hdcap->video_dev.tvnorms = USB3HDCAP_V4L2_STDS;
	hdcap->video_dev.queue = &hdcap->vb2q;
	hdcap->video_dev.lock = &hdcap->lock;
	hdcap->video_dev.device_caps = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_READWRITE |
				  V4L2_CAP_STREAMING;
	video_set_drvdata(&hdcap->video_dev, hdcap);
	ret = video_register_device(&hdcap->video_dev, VFL_TYPE_VIDEO, -1);
	if (ret < 0) {
		dev_warn(hdcap->dev, "Could not register video device\n");
		goto subdev_fail;
	}

	dev_info(hdcap->dev, "%s: registered as %s\n",
		 __func__, video_device_node_name(&hdcap->video_dev));

	return 0;

subdev_fail:
	v4l2_device_unregister(&hdcap->v4l2_dev);
	i2c_del_adapter(&hdcap->i2c_adap);
	goto v4l2_fail;

vdev_fail:
	v4l2_device_unregister(&hdcap->v4l2_dev);

v4l2_fail:
	v4l2_ctrl_handler_free(&hdcap->ctrl);
	return ret;
}

static int usb3hdcap_probe(struct usb_interface *intf,
			   const struct usb_device_id *id)
{
	struct device *dev;
	struct usb3hdcap *hdcap;
	int ret, is_xcapture;

	/* not using the interrupt interface, just data */
	if (intf->cur_altsetting->desc.bInterfaceNumber != 0)
		return -ENODEV;

	/* none, Mult=0 for SD, Mult=1 for HD */
	if (intf->num_altsetting != 3)
		return -ENODEV;

	dev = &intf->dev;

	hdcap = kzalloc_obj(*hdcap, GFP_KERNEL);
	if (!hdcap)
		return -ENOMEM;

	hdcap->dev = dev;
	hdcap->usb_dev = usb_get_dev(interface_to_usbdev(intf));
	hdcap->input = INPUT_COMPOSITE;
	hdcap->std = V4L2_STD_NTSC;
	hdcap->width = SD_WIDTH;
	hdcap->height = NTSC_HEIGHT / 2;
	hdcap->bpl = DEFAULT_BPL;

	usb_set_intfdata(intf, hdcap);

	ret = video_init(hdcap);
	if (ret < 0)
		goto video_fail;

	ret = usb3hdcap_audio_init(hdcap);
	if (ret < 0)
		dev_warn(dev, "audio init failed: %d (continuing without audio)\n", ret);

	is_xcapture = le16_to_cpu(hdcap->usb_dev->descriptor.idProduct) == XCAPTURE1_PID;
	dev_info(dev, "%s USB 3.0 HD Video Capture Device",
		 is_xcapture ? "Micomsoft XCAPTURE-1" : "StarTech USB3HDCAP");

	return 0;

video_fail:
	usb_set_intfdata(intf, NULL);
	usb_put_dev(hdcap->usb_dev);
	kfree(hdcap);
	return ret;
}

static void usb3hdcap_disconnect(struct usb_interface *intf)
{
	struct usb3hdcap *hdcap = usb_get_intfdata(intf);

	usb_set_intfdata(intf, NULL);

	if (!hdcap)
		return;

	vb2_video_unregister_device(&hdcap->video_dev);
	usb3hdcap_audio_free(hdcap);
	v4l2_device_disconnect(&hdcap->v4l2_dev);

	mutex_lock(&hdcap->lock);
	i2c_lock_bus(&hdcap->i2c_adap, I2C_LOCK_ROOT_ADAPTER);
	usb_put_dev(hdcap->usb_dev);
	hdcap->usb_dev = NULL;
	i2c_unlock_bus(&hdcap->i2c_adap, I2C_LOCK_ROOT_ADAPTER);
	mutex_unlock(&hdcap->lock);

	/* hdcap is freed by usb3hdcap_release when last user closes fd */
	v4l2_device_put(&hdcap->v4l2_dev);
}

static const struct usb_device_id usb3hdcap_id_table[] = {
	{ USB_DEVICE(USB3HDCAP_VID, USB3HDCAP_PID) },
	{ USB_DEVICE(USB3HDCAP_VID, XCAPTURE1_PID) },
	{ },
};
MODULE_DEVICE_TABLE(usb, usb3hdcap_id_table);

MODULE_AUTHOR("Matthew Laux <matthew.laux@gmail.com>");
MODULE_DESCRIPTION("StarTech USB3HDCAP Driver");
MODULE_LICENSE("GPL");

static struct usb_driver usb3hdcap_usb_driver = {
	.name = "usb3hdcap",
	.id_table = usb3hdcap_id_table,
	.probe = usb3hdcap_probe,
	.disconnect = usb3hdcap_disconnect,
};
module_usb_driver(usb3hdcap_usb_driver);
