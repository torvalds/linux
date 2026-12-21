// SPDX-License-Identifier: GPL-2.0-only
/*
 *  HID driver for HP devices
 *
 *  Supports HyperX Cloud III Wireless headsets.
 *
 *  Copyright (c) 2026 Sofia Schneider
 */

#include <linux/hid.h>
#include <linux/module.h>
#include <linux/power_supply.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/usb.h>
#include <linux/workqueue.h>

#include "hid-ids.h"

#define HYPERX_POLL_INTERVAL_MS (2 * 60 * 1000)

#define HYPERX_REPORT_ID 0x66
#define HYPERX_PACKET_SIZE 62

#define HYPERX_CMD_GET_CONNECTED 0x82
#define HYPERX_CMD_GET_BATTERY 0x89
#define HYPERX_CMD_GET_CHARGING 0x8A

#define HYPERX_RESP_CONNECTED 0x0B
#define HYPERX_RESP_CHARGING 0x0C
#define HYPERX_RESP_BATTERY 0x0D

#define HYPERX_PREFIX "HP, Inc "

struct hp_headset_device {
	struct hid_device *hdev;
	struct power_supply *battery;
	struct power_supply_desc battery_desc;

	/* Protects battery, battery_level, is_charging, and is_connected */
	spinlock_t lock;
	u8 battery_level;
	bool is_charging;
	bool is_connected;

	struct delayed_work poll_work;
	struct work_struct battery_work;
};

static const enum power_supply_property hp_headset_battery_props[] = {
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_SCOPE,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_MODEL_NAME,
	POWER_SUPPLY_PROP_MANUFACTURER,
};

static int hp_headset_battery_get_property(struct power_supply *psy, enum power_supply_property psp,
					   union power_supply_propval *val)
{
	struct hp_headset_device *drvdata = power_supply_get_drvdata(psy);
	unsigned long flags;
	int ret = 0;

	spin_lock_irqsave(&drvdata->lock, flags);

	switch (psp) {
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = 1;
		break;
	case POWER_SUPPLY_PROP_ONLINE:
		val->intval = drvdata->is_connected ? 1 : 0;
		break;
	case POWER_SUPPLY_PROP_CAPACITY:
		val->intval = drvdata->battery_level;
		break;
	case POWER_SUPPLY_PROP_SCOPE:
		val->intval = POWER_SUPPLY_SCOPE_DEVICE;
		break;
	case POWER_SUPPLY_PROP_STATUS:
		if (!drvdata->is_connected)
			val->intval = POWER_SUPPLY_STATUS_UNKNOWN;
		else if (drvdata->is_charging)
			val->intval = POWER_SUPPLY_STATUS_CHARGING;
		else if (drvdata->battery_level == 100)
			val->intval = POWER_SUPPLY_STATUS_FULL;
		else
			val->intval = POWER_SUPPLY_STATUS_DISCHARGING;
		break;
	case POWER_SUPPLY_PROP_MODEL_NAME:
		val->strval = drvdata->hdev->name;
		while (str_has_prefix(val->strval, HYPERX_PREFIX))
			val->strval += strlen(HYPERX_PREFIX);
		break;
	case POWER_SUPPLY_PROP_MANUFACTURER:
		val->strval = "HyperX";
		break;

	default:
		ret = -EINVAL;
		break;
	}

	spin_unlock_irqrestore(&drvdata->lock, flags);
	return ret;
}

static int hp_headset_send_command(struct hp_headset_device *drvdata, u8 command)
{
	struct hid_device *hdev = drvdata->hdev;
	u8 *buf;
	int ret;

	buf = kzalloc(HYPERX_PACKET_SIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	buf[0] = HYPERX_REPORT_ID;
	buf[1] = command;

	ret = hid_hw_raw_request(hdev, HYPERX_REPORT_ID, buf, HYPERX_PACKET_SIZE, HID_OUTPUT_REPORT,
				 HID_REQ_SET_REPORT);

	if (ret < 0)
		hid_err(hdev, "hw_raw_request failed (command 0x%02x)\n", command);

	kfree(buf);
	return ret;
}

static void hp_headset_poll_work(struct work_struct *work)
{
	struct hp_headset_device *drvdata =
		container_of(work, struct hp_headset_device, poll_work.work);

	hp_headset_send_command(drvdata, HYPERX_CMD_GET_CONNECTED);
	hp_headset_send_command(drvdata, HYPERX_CMD_GET_BATTERY);
	hp_headset_send_command(drvdata, HYPERX_CMD_GET_CHARGING);

	schedule_delayed_work(&drvdata->poll_work, msecs_to_jiffies(HYPERX_POLL_INTERVAL_MS));
}

static void hp_headset_set_wireless_status(struct hid_device *hdev, bool connected)
{
	struct usb_interface *intf;

	if (!hid_is_usb(hdev))
		return;

	intf = to_usb_interface(hdev->dev.parent);
	usb_set_wireless_status(intf, connected ?
					      USB_WIRELESS_STATUS_CONNECTED :
					      USB_WIRELESS_STATUS_DISCONNECTED);
}

static void hp_headset_battery_work(struct work_struct *work)
{
	struct hp_headset_device *drvdata =
		container_of(work, struct hp_headset_device, battery_work);
	struct power_supply_config battery_cfg = { .drv_data = drvdata };
	struct power_supply *ps;
	unsigned long flags;
	bool connected;

	spin_lock_irqsave(&drvdata->lock, flags);
	connected = drvdata->is_connected;
	ps = drvdata->battery;
	spin_unlock_irqrestore(&drvdata->lock, flags);

	hp_headset_set_wireless_status(drvdata->hdev, connected);

	if (connected && !ps) {
		ps = power_supply_register(&drvdata->hdev->dev,
					   &drvdata->battery_desc,
					   &battery_cfg);
		if (IS_ERR(ps)) {
			hid_err(drvdata->hdev, "power_supply_register failed\n");
			return;
		}

		power_supply_powers(ps, &drvdata->hdev->dev);

		spin_lock_irqsave(&drvdata->lock, flags);
		drvdata->battery = ps;
		spin_unlock_irqrestore(&drvdata->lock, flags);

		power_supply_changed(ps);
	} else if (!connected && ps) {
		spin_lock_irqsave(&drvdata->lock, flags);
		drvdata->battery = NULL;
		spin_unlock_irqrestore(&drvdata->lock, flags);

		power_supply_unregister(ps);
	}
}

static void
hp_headset_parse_battery_event(struct hp_headset_device *drvdata, u8 *data)
{
	unsigned long flags;
	u8 state1 = data[2];
	u8 state2 = data[3];
	u8 level = data[4];

	/* Battery event is invalid if both states are 0 */
	if (state1 == 0 && state2 == 0)
		return;

	spin_lock_irqsave(&drvdata->lock, flags);

	if (drvdata->battery_level != level) {
		drvdata->battery_level = level;

		if (drvdata->battery)
			power_supply_changed(drvdata->battery);
	}

	spin_unlock_irqrestore(&drvdata->lock, flags);
}

static void
hp_headset_parse_charging_event(struct hp_headset_device *drvdata, u8 *data)
{
	unsigned long flags;
	bool charging = (data[2] == 1);

	spin_lock_irqsave(&drvdata->lock, flags);

	if (drvdata->is_charging != charging) {
		drvdata->is_charging = charging;

		if (drvdata->battery)
			power_supply_changed(drvdata->battery);
	}

	spin_unlock_irqrestore(&drvdata->lock, flags);
}

static void
hp_headset_parse_connected_event(struct hp_headset_device *drvdata, u8 *data)
{
	unsigned long flags;
	bool state_changed = false;
	bool connected = (data[2] == 1);

	spin_lock_irqsave(&drvdata->lock, flags);

	if (drvdata->is_connected != connected) {
		drvdata->is_connected = connected;
		state_changed = true;
	}

	spin_unlock_irqrestore(&drvdata->lock, flags);

	/*
	 * When the headset powers on and connects, the firmware automatically
	 * sends unsolicited battery (0x0D) and charging (0x0C) reports right
	 * after the connection report, so no explicit poll is needed here.
	 */
	if (state_changed)
		schedule_work(&drvdata->battery_work);
}

static int hp_probe(struct hid_device *hdev, const struct hid_device_id *id)
{
	struct hp_headset_device *drvdata;
	struct power_supply *ps;
	unsigned long flags;
	int ret;

	drvdata = devm_kzalloc(&hdev->dev, sizeof(*drvdata), GFP_KERNEL);
	if (!drvdata)
		return -ENOMEM;
	drvdata->hdev = hdev;
	drvdata->is_connected = false;
	drvdata->is_charging = false;
	drvdata->battery_level = 100;
	spin_lock_init(&drvdata->lock);
	hid_set_drvdata(hdev, drvdata);

	drvdata->battery_desc.type = POWER_SUPPLY_TYPE_BATTERY;
	drvdata->battery_desc.properties = hp_headset_battery_props;
	drvdata->battery_desc.num_properties = ARRAY_SIZE(hp_headset_battery_props);
	drvdata->battery_desc.get_property = hp_headset_battery_get_property;
	drvdata->battery_desc.name = devm_kasprintf(&hdev->dev, GFP_KERNEL,
						    "hp_headset_battery_%s",
						    strlen(hdev->uniq) ?
						    hdev->uniq : dev_name(&hdev->dev));
	if (!drvdata->battery_desc.name)
		return -ENOMEM;

	INIT_DELAYED_WORK(&drvdata->poll_work, hp_headset_poll_work);
	INIT_WORK(&drvdata->battery_work, hp_headset_battery_work);

	ret = hid_parse(hdev);
	if (ret) {
		hid_err(hdev, "parse failed\n");
		return ret;
	}

	hp_headset_set_wireless_status(hdev, false);

	ret = hid_hw_start(hdev, HID_CONNECT_DEFAULT);
	if (ret) {
		hid_err(hdev, "hw_start failed\n");
		goto err_cleanup_battery;
	}

	ret = hid_hw_open(hdev);
	if (ret) {
		hid_err(hdev, "hw_open failed\n");
		goto err_stop_hw;
	}

	schedule_delayed_work(&drvdata->poll_work, 0);

	return 0;

err_stop_hw:
	hid_hw_stop(hdev);
err_cleanup_battery:
	cancel_work_sync(&drvdata->battery_work);

	spin_lock_irqsave(&drvdata->lock, flags);
	ps = drvdata->battery;
	drvdata->battery = NULL;
	spin_unlock_irqrestore(&drvdata->lock, flags);

	if (ps)
		power_supply_unregister(ps);

	return ret;
}

static int hp_raw_event(struct hid_device *hdev, struct hid_report *report, u8 *data, int size)
{
	struct hp_headset_device *drvdata = hid_get_drvdata(hdev);

	if (size < 5 || data[0] != HYPERX_REPORT_ID)
		return 0;

	switch (data[1]) {
	case HYPERX_CMD_GET_CONNECTED:
	case HYPERX_RESP_CONNECTED:
		hp_headset_parse_connected_event(drvdata, data);
		break;

	case HYPERX_CMD_GET_BATTERY:
	case HYPERX_RESP_BATTERY:
		hp_headset_parse_battery_event(drvdata, data);
		break;

	case HYPERX_CMD_GET_CHARGING:
	case HYPERX_RESP_CHARGING:
		hp_headset_parse_charging_event(drvdata, data);
		break;

	default:
		break;
	}

	return 0;
}

static void hp_remove(struct hid_device *hdev)
{
	struct hp_headset_device *drvdata = hid_get_drvdata(hdev);
	struct power_supply *ps;
	unsigned long flags;

	cancel_delayed_work_sync(&drvdata->poll_work);

	hid_hw_close(hdev);
	hid_hw_stop(hdev);

	cancel_work_sync(&drvdata->battery_work);

	spin_lock_irqsave(&drvdata->lock, flags);
	ps = drvdata->battery;
	drvdata->battery = NULL;
	spin_unlock_irqrestore(&drvdata->lock, flags);

	if (ps)
		power_supply_unregister(ps);
}

static const struct hid_device_id hp_devices[] = {
	{ HID_USB_DEVICE(USB_VENDOR_ID_HP, USB_DEVICE_ID_HP_HYPERX_CLOUD_III_WIRELESS) },
	{}
};
MODULE_DEVICE_TABLE(hid, hp_devices);

static struct hid_driver hp_driver = {
	.name = "hp",
	.id_table = hp_devices,
	.probe = hp_probe,
	.raw_event = hp_raw_event,
	.remove = hp_remove,
};
module_hid_driver(hp_driver);

MODULE_AUTHOR("Sofia Schneider <sofia@schn.dev>");
MODULE_DESCRIPTION("HP HID driver");
MODULE_LICENSE("GPL");
