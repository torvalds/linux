// SPDX-License-Identifier: GPL-2.0
/*
 * Razer PWM PC Fan Controller driver
 *
 * Based on a userspace C# driver by Evan Mulawski, a kernel driver
 * derived from it by SlimRG, and partly on code from the OpenRazer project.
 *
 * Copyright (C) 2026 Victor Chernyakin <chernyakin.victor.j@outlook.com>
 *
 * As with all Razer device drivers, this driver was developed by reverse
 * engineering Razer's config program Synapse. The controller's protocol
 * is still not 100% understood, hence some fields here have funny
 * names like "always_1".
 *
 * This driver was developed against firmware version 1.1.0.0. If you're seeing
 * issues, one thing to check is whether your firmware version differs.
 */

#include <linux/cleanup.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/hid.h>
#include <linux/hwmon.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pm.h>
#include <linux/usb.h>

#define RAZER_PWM_CHANNEL_COUNT		8

#define RAZER_PWM_STATUS_BUSY		0x01
#define RAZER_PWM_STATUS_SUCCESS	0x02
#define RAZER_PWM_STATUS_ERROR		0x03
#define RAZER_PWM_STATUS_TIMEDOUT	0x04
#define RAZER_PWM_STATUS_INVALID	0x05

#define RAZER_PWM_CMD(_command, _payload_len)	\
	.command = cpu_to_be16(_command),	\
	.payload_len = (_payload_len)

#define RAZER_PWM_CMD_GET_SERIAL_NUMBER		RAZER_PWM_CMD(0x0082, 16)
#define RAZER_PWM_CMD_GET_FIRMWARE_VERSION	RAZER_PWM_CMD(0x0087,  4)
#define RAZER_PWM_CMD_GET_FAN_INFO		RAZER_PWM_CMD(0x00B5, 80)
#define RAZER_PWM_CMD_SET_CHANNEL_MODE		RAZER_PWM_CMD(0x0D02,  4)
#define RAZER_PWM_CMD_SET_DUTY_CYCLE		RAZER_PWM_CMD(0x0D0D,  3)
#define RAZER_PWM_CMD_GET_RPM			RAZER_PWM_CMD(0x0D81,  6)

#define RAZER_PWM_CHANNEL_MODE_MANUAL		0x04
#define RAZER_PWM_CHANNEL_MODE_QUIET		0x05
#define RAZER_PWM_CHANNEL_MODE_NORMAL		0x06
#define RAZER_PWM_CHANNEL_MODE_PERFORMANCE	0x07

#define RAZER_PWM_FAN_TYPE_NOT_PRESENT	0
#define RAZER_PWM_FAN_TYPE_4WIRE	1
#define RAZER_PWM_FAN_TYPE_3WIRE	2

struct razer_pwm_firmware_version {
	u8 major;
	u8 minor;
	u8 patch;
	u8 hotfix;
};

struct __packed razer_pwm_report {
	u8 report_id;
	u8 status;
	u8 sequence_number;
	__be16 remaining_count;
	u8 protocol_type;
	u8 payload_len;
	__be16 command;
	union {
		u8 payload[80];

		char serial_number[16]; /* ASCII string, null terminated. */

		struct razer_pwm_firmware_version firmware_version;

		struct __packed {
			u8 always_5; /* Is this why the channels below are + 5? */
			u8 always_8; /* The number of channels? */
			u8 fan_type[RAZER_PWM_CHANNEL_COUNT];
			u8 unused[70];
		} fan_info;

		struct __packed {
			u8 always_1;
			u8 channel_plus_5;
			u8 percent;
			u8 unused[77];
		} set_duty_cycle;

		struct __packed {
			u8 always_1;
			u8 channel_plus_5;
			u8 mode;
			u8 unused[77];
		} set_channel_mode;

		struct __packed {
			u8 always_1;
			u8 channel_plus_5;
			__be32 rpm;
			u8 unused[74];
		} get_rpm;
	};
	u8 checksum;
	u8 reserved;
};

static_assert(sizeof(struct razer_pwm_report) == 91);

struct razer_pwm_dev {
	__dma_from_device_group_begin();
	struct razer_pwm_report report;
	__dma_from_device_group_end();
	struct hid_device *hdev;
	struct device *hwmon_dev;
	struct dentry *debugfs;
	char serial_number[16];
	struct razer_pwm_firmware_version firmware_version;
	u8 cached_pwm[RAZER_PWM_CHANNEL_COUNT]; /* [0, 255] */
	bool cached_pwm_might_be_stale[RAZER_PWM_CHANNEL_COUNT];
	u8 fan_type[RAZER_PWM_CHANNEL_COUNT];
	u8 current_sequence_number;
};

static u8 razer_pwm_compute_checksum(const struct razer_pwm_report *report)
{
	u8 checksum = 0;

	/* Not all the report's bytes participate in the checksum. */
	for (int i = 3; i < 89; i++)
		checksum ^= ((const u8 *)report)[i];

	return checksum;
}

static int razer_pwm_send_report(struct razer_pwm_dev *d)
{
	unsigned long timeout;
	int ret;

	++d->current_sequence_number;
	d->current_sequence_number %= 32;

	d->report.sequence_number = d->current_sequence_number;
	d->report.checksum = razer_pwm_compute_checksum(&d->report);

	ret = hid_hw_raw_request(d->hdev, 0, (u8 *)&d->report, sizeof(d->report),
				 HID_FEATURE_REPORT, HID_REQ_SET_REPORT);
	if (ret < 0)
		return ret;
	if (ret != sizeof(d->report))
		return -EIO;

	timeout = jiffies + msecs_to_jiffies(500);
	for (;;) {
		/* Synapse seems to use approximately this delay. */
		fsleep(10 * USEC_PER_MSEC);

		ret = hid_hw_raw_request(d->hdev, 0,
					 (u8 *)&d->report, sizeof(d->report),
					 HID_FEATURE_REPORT, HID_REQ_GET_REPORT);
		if (ret < 0)
			return ret;
		if (ret != sizeof(d->report))
			return -EIO;

		if (d->report.checksum != razer_pwm_compute_checksum(&d->report))
			return -EIO;

		if (d->report.sequence_number != d->current_sequence_number ||
		    d->report.status == RAZER_PWM_STATUS_BUSY) {
			if (time_after(jiffies, timeout))
				return -ETIMEDOUT;

			continue;
		}

		switch (d->report.status) {
		case RAZER_PWM_STATUS_SUCCESS:
			return 0;
		case RAZER_PWM_STATUS_TIMEDOUT:
			return -ETIMEDOUT;
		case RAZER_PWM_STATUS_INVALID:
			return -EINVAL;
		default:
			return -EIO;
		}
	}
}

static int razer_pwm_set_pwm(struct razer_pwm_dev *d, u8 channel, u8 val)
{
	int ret;

	d->cached_pwm_might_be_stale[channel] = true;

	d->report = (struct razer_pwm_report) {
		RAZER_PWM_CMD_SET_CHANNEL_MODE,
		.set_channel_mode = {
			.always_1 = 1,
			.channel_plus_5 = channel + 5,
			.mode = RAZER_PWM_CHANNEL_MODE_MANUAL,
		},
	};
	ret = razer_pwm_send_report(d);
	if (ret)
		return ret;

	/*
	 * The controller's firmware refuses to set any duty cycle lower
	 * than 33% (it rounds up any lower values to 33%, expect of course for
	 * the value 0, which disables the fan). Reflect that behaviour here.
	 */
	if (val != 0)
		val = umax(val, 255 / 3);

	d->report = (struct razer_pwm_report) {
		RAZER_PWM_CMD_SET_DUTY_CYCLE,
		.set_duty_cycle = {
			.always_1 = 1,
			.channel_plus_5 = channel + 5,
			.percent = DIV_ROUND_CLOSEST(val * 100, 255),
		},
	};
	ret = razer_pwm_send_report(d);
	if (ret)
		return ret;

	d->cached_pwm_might_be_stale[channel] = false;
	d->cached_pwm[channel] = val;
	return 0;
}

static int razer_pwm_hwmon_read(struct device *dev, enum hwmon_sensor_types type,
				u32 attr, int channel, long *val)
{
	struct razer_pwm_dev *d = dev_get_drvdata(dev);
	int ret;

	switch (type) {
	case hwmon_fan:
		switch (attr) {
		case hwmon_fan_input:
			d->report = (struct razer_pwm_report) {
				RAZER_PWM_CMD_GET_RPM,
				.get_rpm = {
					.always_1 = 1,
					.channel_plus_5 = channel + 5,
				},
			};
			ret = razer_pwm_send_report(d);
			if (ret)
				return ret;

			*val = be32_to_cpu(d->report.get_rpm.rpm);
			return 0;
		default:
			return -EOPNOTSUPP;
		}
	case hwmon_pwm:
		switch (attr) {
		case hwmon_pwm_input:
			if (d->cached_pwm_might_be_stale[channel])
				return -ENODATA;

			*val = d->cached_pwm[channel];
			return 0;
		default:
			return -EOPNOTSUPP;
		}
	default:
		return -EOPNOTSUPP;
	}
}

static int razer_pwm_hwmon_write(struct device *dev, enum hwmon_sensor_types type,
				 u32 attr, int channel, long val)
{
	struct razer_pwm_dev *d = dev_get_drvdata(dev);

	switch (type) {
	case hwmon_pwm:
		switch (attr) {
		case hwmon_pwm_input:
			if (val < 0 || val > 255)
				return -EINVAL;

			return razer_pwm_set_pwm(d, channel, val);
		default:
			return -EOPNOTSUPP;
		}
	default:
		return -EOPNOTSUPP;
	}
}

static umode_t razer_pwm_hwmon_is_visible(const void *drvdata,
					  enum hwmon_sensor_types type,
					  u32 attr, int channel)
{
	const struct razer_pwm_dev *d = drvdata;

	switch (type) {
	case hwmon_fan:
		switch (attr) {
		case hwmon_fan_input:
			switch (d->fan_type[channel]) {
			case RAZER_PWM_FAN_TYPE_3WIRE:
			case RAZER_PWM_FAN_TYPE_4WIRE:
				return 0444;
			default:
				return 0;
			}
		default:
			return 0;
		}
	case hwmon_pwm:
		switch (attr) {
		case hwmon_pwm_input:
			switch (d->fan_type[channel]) {
			case RAZER_PWM_FAN_TYPE_4WIRE:
				return 0644;
			default:
				return 0;
			}
		default:
			return 0;
		}
	default:
		return 0;
	}
}

#ifdef CONFIG_DEBUG_FS

static int firmware_version_show(struct seq_file *seqf, void *unused)
{
	struct razer_pwm_dev *d = seqf->private;

	seq_printf(seqf, "%u.%u.%u.%u\n",
		   d->firmware_version.major, d->firmware_version.minor,
		   d->firmware_version.patch, d->firmware_version.hotfix);

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(firmware_version);

static int serial_number_show(struct seq_file *seqf, void *unused)
{
	struct razer_pwm_dev *d = seqf->private;

	seq_printf(seqf, "%.*s\n", (int)sizeof(d->serial_number), d->serial_number);

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(serial_number);

static void razer_pwm_debugfs_init(struct razer_pwm_dev *d)
{
	char dir_name[64];
	int ret;

	d->report = (struct razer_pwm_report) {
		RAZER_PWM_CMD_GET_FIRMWARE_VERSION,
	};
	ret = razer_pwm_send_report(d);
	if (ret)
		return;

	d->firmware_version = d->report.firmware_version;

	d->report = (struct razer_pwm_report) {
		RAZER_PWM_CMD_GET_SERIAL_NUMBER,
	};
	ret = razer_pwm_send_report(d);
	if (ret)
		return;

	memcpy(d->serial_number, d->report.serial_number, sizeof(d->serial_number));

	scnprintf(dir_name, sizeof(dir_name), "razer_pwm_pc_fan_controller-%s",
		  dev_name(&d->hdev->dev));
	d->debugfs = debugfs_create_dir(dir_name, NULL);

	debugfs_create_file("serial_number", 0444, d->debugfs, d, &serial_number_fops);
	debugfs_create_file("firmware_version", 0444, d->debugfs, d, &firmware_version_fops);
}

#else

static void razer_pwm_debugfs_init(struct razer_pwm_dev *d) {}

#endif /* CONFIG_DEBUG_FS */

static const struct hwmon_ops razer_pwm_hwmon_ops = {
	.is_visible = razer_pwm_hwmon_is_visible,
	.read = razer_pwm_hwmon_read,
	.write = razer_pwm_hwmon_write,
};

static const struct hwmon_channel_info *const razer_pwm_hwmon_info[] = {
	HWMON_CHANNEL_INFO(fan,
			   HWMON_F_INPUT, HWMON_F_INPUT,
			   HWMON_F_INPUT, HWMON_F_INPUT,
			   HWMON_F_INPUT, HWMON_F_INPUT,
			   HWMON_F_INPUT, HWMON_F_INPUT),
	HWMON_CHANNEL_INFO(pwm,
			   HWMON_PWM_INPUT, HWMON_PWM_INPUT,
			   HWMON_PWM_INPUT, HWMON_PWM_INPUT,
			   HWMON_PWM_INPUT, HWMON_PWM_INPUT,
			   HWMON_PWM_INPUT, HWMON_PWM_INPUT),
	NULL
};

static const struct hwmon_chip_info razer_pwm_chip_info = {
	.ops = &razer_pwm_hwmon_ops,
	.info = razer_pwm_hwmon_info,
};

static void __razer_pwm_resume(struct razer_pwm_dev *d)
{
	for (int channel = 0; channel < RAZER_PWM_CHANNEL_COUNT; channel++) {
		if (d->fan_type[channel] == RAZER_PWM_FAN_TYPE_4WIRE)
			(void)razer_pwm_set_pwm(d, channel, d->cached_pwm[channel]);
	}
}

/*
 * Serializes hid_get/set_drvdata() and razer_pwm_resume() against
 * razer_pwm_probe() and razer_pwm_remove(), since hid_driver_resume() and
 * hid_driver_reset_resume() do not hold hdev's device or input locks.
 * Ideally, this serialization should be implemented in the HID bus itself,
 * but for now we handle it here in the driver.
 */
static DEFINE_MUTEX(razer_pwm_pm_lock);

static int razer_pwm_resume(struct hid_device *hdev)
{
	struct razer_pwm_dev *d;

	/*
	 * hid_hw_power() can trigger a resume before probe finishes
	 * registering hwmon_dev, and remove can run concurrently with resume.
	 */
	guard(mutex)(&razer_pwm_pm_lock);

	d = hid_get_drvdata(hdev);
	if (!d)
		return 0;

	guard(hwmon_lock)(d->hwmon_dev);

	__razer_pwm_resume(d);

	return 0;
}

static int razer_pwm_probe(struct hid_device *hdev, const struct hid_device_id *id)
{
	struct usb_interface *intf;
	struct razer_pwm_dev *d;
	int ret;

	if (!hid_is_usb(hdev))
		return -ENODEV;

	intf = to_usb_interface(hdev->dev.parent);
	if (intf->cur_altsetting->desc.bInterfaceNumber != 0)
		return -ENODEV;

	d = devm_kzalloc_obj(&hdev->dev, *d);
	if (!d)
		return -ENOMEM;

	d->hdev = hdev;

	ret = hid_parse(hdev);
	if (ret)
		return ret;

	/*
	 * We keep the controller fully powered for as long as the driver
	 * is bound, because fans are important for system health and should
	 * not be suspended as long as the system is running.
	 */
	ret = hid_hw_power(hdev, PM_HINT_FULLON);
	if (ret)
		return ret;

	ret = hid_hw_start(hdev, HID_CONNECT_DRIVER);
	if (ret)
		goto err_hid_hw_power;

	d->report = (struct razer_pwm_report) {
		RAZER_PWM_CMD_GET_FAN_INFO,
	};
	ret = razer_pwm_send_report(d);
	if (ret)
		goto err_hid_hw_stop;

	memcpy(d->fan_type, d->report.fan_info.fan_type, sizeof(d->fan_type));

	/* Set fans to 50% by default. */
	memset(d->cached_pwm, 127, sizeof(d->cached_pwm));
	__razer_pwm_resume(d);

	razer_pwm_debugfs_init(d);

	d->hwmon_dev = hwmon_device_register_with_info(&hdev->dev,
						       "razer_pwm_pc_fan_controller",
						       d,
						       &razer_pwm_chip_info,
						       NULL);
	if (IS_ERR(d->hwmon_dev)) {
		ret = PTR_ERR(d->hwmon_dev);
		goto err_remove_debugfs;
	}

	scoped_guard(mutex, &razer_pwm_pm_lock)
		hid_set_drvdata(hdev, d);

	return 0;

err_remove_debugfs:
	debugfs_remove_recursive(d->debugfs);
err_hid_hw_stop:
	hid_hw_stop(hdev);
err_hid_hw_power:
	hid_hw_power(hdev, PM_HINT_NORMAL);
	return ret;
}

static void razer_pwm_remove(struct hid_device *hdev)
{
	struct razer_pwm_dev *d;

	scoped_guard(mutex, &razer_pwm_pm_lock) {
		d = hid_get_drvdata(hdev);
		hid_set_drvdata(hdev, NULL);
	}

	hwmon_device_unregister(d->hwmon_dev);
	debugfs_remove_recursive(d->debugfs);
	hid_hw_stop(hdev);
	hid_hw_power(hdev, PM_HINT_NORMAL);
}

static const struct hid_device_id razer_pwm_table[] = {
	{ HID_USB_DEVICE(0x1532, 0x0F3C) },
	{ }
};
MODULE_DEVICE_TABLE(hid, razer_pwm_table);

static struct hid_driver razer_pwm_driver = {
	.name = "razer_pwm_pc_fan_controller",
	.id_table = razer_pwm_table,
	.probe = razer_pwm_probe,
	.remove = razer_pwm_remove,
	.resume = pm_ptr(razer_pwm_resume),
	.reset_resume = pm_ptr(razer_pwm_resume),
};

static int __init razer_pwm_init(void)
{
	return hid_register_driver(&razer_pwm_driver);
}

static void __exit razer_pwm_exit(void)
{
	hid_unregister_driver(&razer_pwm_driver);
}

/* When compiled into the kernel, initialize after the HID bus. */
late_initcall(razer_pwm_init);
module_exit(razer_pwm_exit);

MODULE_AUTHOR("Victor Chernyakin <chernyakin.victor.j@outlook.com>");
MODULE_DESCRIPTION("Razer PWM PC Fan Controller driver");
MODULE_LICENSE("GPL");
