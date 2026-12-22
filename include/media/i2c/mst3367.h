/* SPDX-License-Identifier: GPL-2.0 */
/*
 * MStar MST3367 HDMI receiver and component ADC
 */

#ifndef _MEDIA_I2C_MST3367_H_
#define _MEDIA_I2C_MST3367_H_

enum mst3367_pads {
	MST3367_PAD_HDMI,
	MST3367_PAD_COMPONENT,
	MST3367_PAD_SOURCE,
	MST3367_NUM_PADS,
};

/* Inputs for the s_routing video op */
#define MST3367_INPUT_HDMI	MST3367_PAD_HDMI
#define MST3367_INPUT_COMPONENT	MST3367_PAD_COMPONENT
#define MST3367_INPUT_NONE	MST3367_NUM_PADS

/*
 * Notification sent with v4l2_subdev_notify() before the receiver changes its
 * hotplug detect output, for bridge devices to use. The argument is a bool *
 */
#define MST3367_HOTPLUG		1

#endif
