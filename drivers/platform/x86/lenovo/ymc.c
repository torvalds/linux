// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * lenovo-ymc.c - Lenovo Yoga Mode Control driver
 *
 * Copyright © 2022 Gergo Koteles <soyer@irl.hu>
 * Copyright © 2026 Rong Zhang <i@rong.moe>
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/cleanup.h>
#include <linux/container_of.h>
#include <linux/dmi.h>
#include <linux/input.h>
#include <linux/input/sparse-keymap.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/pm.h>
#include <linux/wmi.h>
#include "ideapad-laptop.h"
#include "wmi-events.h"
#include "wmi-helpers.h"

#define LENOVO_YMC_QUERY_GUID	"09B0EE6E-C3FD-4243-8DA1-7911FF80BB8C"

#define LENOVO_YMC_QUERY_INSTANCE 0
#define LENOVO_YMC_QUERY_METHOD 0x01

#define LENOVO_YMC_STATE_MASK GENMASK(7, 0)

static bool force;
module_param(force, bool, 0444);
MODULE_PARM_DESC(force, "Force loading on boards without a convertible DMI chassis-type");

static const struct dmi_system_id lenovo_ymc_nosupport_dmi_table[] = {
	{
		/*
		 * Yoga Book 9 14IAH10: SW_TABLET_MODE is reported by the
		 * yb9-kbdock driver.  Suppress lenovo-ymc on this machine to
		 * avoid userspace seeing two input nodes that both advertise
		 * the SW_TABLET_MODE capability.
		 */
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "LENOVO"),
			DMI_MATCH(DMI_PRODUCT_NAME, "83KJ"),
		},
	},
	{ }
};

static const struct dmi_system_id allowed_chasis_types_dmi_table[] = {
	{
		.matches = {
			DMI_EXACT_MATCH(DMI_CHASSIS_TYPE, "31" /* Convertible */),
		},
	},
	{
		.matches = {
			DMI_EXACT_MATCH(DMI_CHASSIS_TYPE, "32" /* Detachable */),
		},
	},
	{ }
};

struct lenovo_ymc_private {
	struct wmi_device *wdev;
	struct input_dev *input_dev;
	struct mutex mutex; /* Protects event handling. */
	struct notifier_block nb;
};

static const struct key_entry lenovo_ymc_keymap[] = {
	/* Ignore the uninitialized state */
	{ KE_IGNORE,	YMC_POSTURE_UNKNOWN },
	{ KE_SW,	YMC_POSTURE_LAPTOP,		{ .sw = { SW_TABLET_MODE, 0 } } },
	{ KE_SW,	YMC_POSTURE_TABLET,		{ .sw = { SW_TABLET_MODE, 1 } } },
	{ KE_SW,	YMC_POSTURE_DRAWING_BOARD,	{ .sw = { SW_TABLET_MODE, 1 } } },
	{ KE_SW,	YMC_POSTURE_TENT,		{ .sw = { SW_TABLET_MODE, 1 } } },
	{ KE_END },
};

static void lenovo_ymc_refresh(struct lenovo_ymc_private *priv, u32 code)
{
	struct wmi_device *wdev = priv->wdev;
	u32 input = 0, output;
	int ret;

	guard(mutex)(&priv->mutex);

	ret = lwmi_dev_evaluate_int(wdev, LENOVO_YMC_QUERY_INSTANCE, LENOVO_YMC_QUERY_METHOD,
				    (unsigned char *)&input, sizeof(input), &output);
	if (ret)
		dev_warn(&wdev->dev, "Failed to invoke query method: %d\n", ret);
	else
		code = output;

	/* strip upper bits (e.g. 0x50000) on newer devices */
	code = FIELD_GET(LENOVO_YMC_STATE_MASK, code);

	if (!sparse_keymap_report_event(priv->input_dev, code, 1, true))
		dev_warn(&wdev->dev, "Unknown key %d pressed\n", code);

	ideapad_laptop_call_notifier(IDEAPAD_LAPTOP_YMC_EVENT, &code);
}

static int lenovo_ymc_notify(struct notifier_block *nb, unsigned long action, void *data)
{
	struct lenovo_ymc_private *priv = container_of(nb, struct lenovo_ymc_private, nb);
	const u32 *p = data;

	switch (action) {
	case LWMI_EVENT_YOGA_MODE_CHANGE:
		lenovo_ymc_refresh(priv, *p);
		return NOTIFY_OK;
	default:
		return NOTIFY_DONE;
	}
}

static int lenovo_ymc_resume(struct device *dev)
{
	struct lenovo_ymc_private *priv = dev_get_drvdata(dev);

	lenovo_ymc_refresh(priv, YMC_POSTURE_UNKNOWN);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(lenovo_ymc_pm_ops, NULL, lenovo_ymc_resume);

static int lenovo_ymc_probe(struct wmi_device *wdev, const void *ctx)
{
	struct lenovo_ymc_private *priv;
	struct input_dev *input_dev;
	int err;

	if (dmi_check_system(lenovo_ymc_nosupport_dmi_table))
		return -ENODEV;

	if (!dmi_check_system(allowed_chasis_types_dmi_table)) {
		if (force)
			dev_info(&wdev->dev, "Force loading Lenovo YMC support\n");
		else
			return -ENODEV;
	}

	priv = devm_kzalloc_obj(&wdev->dev, *priv);
	if (!priv)
		return -ENOMEM;

	input_dev = devm_input_allocate_device(&wdev->dev);
	if (!input_dev)
		return -ENOMEM;

	err = devm_mutex_init(&wdev->dev, &priv->mutex);
	if (err)
		return err;

	input_dev->name = "Lenovo Yoga Tablet Mode Control switch";
	input_dev->phys = LENOVO_YMC_QUERY_GUID "/input0";
	input_dev->id.bustype = BUS_HOST;
	input_dev->dev.parent = &wdev->dev;
	err = sparse_keymap_setup(input_dev, lenovo_ymc_keymap, NULL);
	if (err) {
		dev_err(&wdev->dev,
			"Could not set up input device keymap: %d\n", err);
		return err;
	}

	err = input_register_device(input_dev);
	if (err) {
		dev_err(&wdev->dev,
			"Could not register input device: %d\n", err);
		return err;
	}

	priv->wdev = wdev;
	priv->input_dev = input_dev;
	priv->nb.notifier_call = lenovo_ymc_notify;
	dev_set_drvdata(&wdev->dev, priv);

	err = devm_lwmi_events_register_notifier(&wdev->dev, &priv->nb);
	if (err) {
		dev_err(&wdev->dev, "Could not register YMC events notifier: %d\n", err);
		return err;
	}

	/* Report the state for the first time on probe */
	lenovo_ymc_refresh(priv, YMC_POSTURE_UNKNOWN);
	return 0;
}

static const struct wmi_device_id lenovo_ymc_wmi_id_table[] = {
	{ .guid_string = LENOVO_YMC_QUERY_GUID },
	{ }
};
MODULE_DEVICE_TABLE(wmi, lenovo_ymc_wmi_id_table);

static struct wmi_driver lenovo_ymc_driver = {
	.driver = {
		.name = "lenovo-ymc",
		.pm = pm_sleep_ptr(&lenovo_ymc_pm_ops),
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
	},
	.id_table = lenovo_ymc_wmi_id_table,
	.probe = lenovo_ymc_probe,
	.no_singleton = true,
};

module_wmi_driver(lenovo_ymc_driver);

MODULE_AUTHOR("Gergo Koteles <soyer@irl.hu>");
MODULE_AUTHOR("Rong Zhang <i@rong.moe>");
MODULE_DESCRIPTION("Lenovo Yoga Mode Control driver");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("IDEAPAD_LAPTOP");
MODULE_IMPORT_NS("LENOVO_WMI_EVENTS");
MODULE_IMPORT_NS("LENOVO_WMI_HELPERS");
