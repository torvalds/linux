// SPDX-License-Identifier: GPL-2.0+
/*
 *  HID to Linux Input mapping
 *
 *  Copyright (c) 2022 José Expósito <jose.exposito89@gmail.com>
 */

#include <kunit/test.h>

static void hid_test_input_update_battery_charge_status(struct kunit *test)
{
	struct hid_battery *bat;
	bool handled;

	bat = kunit_kzalloc(test, sizeof(*bat), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, bat);

	handled = hidinput_update_battery_charge_status(bat, HID_DG_HEIGHT, 0);
	KUNIT_EXPECT_FALSE(test, handled);
	KUNIT_EXPECT_EQ(test, bat->charge_status, POWER_SUPPLY_STATUS_UNKNOWN);

	handled = hidinput_update_battery_charge_status(bat, HID_BAT_CHARGING, 0);
	KUNIT_EXPECT_TRUE(test, handled);
	KUNIT_EXPECT_EQ(test, bat->charge_status, POWER_SUPPLY_STATUS_DISCHARGING);

	handled = hidinput_update_battery_charge_status(bat, HID_BAT_CHARGING, 1);
	KUNIT_EXPECT_TRUE(test, handled);
	KUNIT_EXPECT_EQ(test, bat->charge_status, POWER_SUPPLY_STATUS_CHARGING);
}

static void hid_test_input_get_battery_property(struct kunit *test)
{
	struct power_supply *psy;
	struct hid_battery *bat;
	struct hid_device *dev;
	union power_supply_propval val;
	int ret;

	dev = kunit_kzalloc(test, sizeof(*dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);

	bat = kunit_kzalloc(test, sizeof(*bat), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, bat);
	bat->dev = dev;
	bat->avoid_query = true;

	psy = kunit_kzalloc(test, sizeof(*psy), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, psy);
	psy->drv_data = bat;

	bat->status = HID_BATTERY_UNKNOWN;
	bat->charge_status = POWER_SUPPLY_STATUS_CHARGING;
	ret = hidinput_get_battery_property(psy, POWER_SUPPLY_PROP_STATUS, &val);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, val.intval, POWER_SUPPLY_STATUS_UNKNOWN);

	bat->status = HID_BATTERY_REPORTED;
	bat->charge_status = POWER_SUPPLY_STATUS_CHARGING;
	ret = hidinput_get_battery_property(psy, POWER_SUPPLY_PROP_STATUS, &val);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, val.intval, POWER_SUPPLY_STATUS_CHARGING);

	bat->status = HID_BATTERY_REPORTED;
	bat->charge_status = POWER_SUPPLY_STATUS_DISCHARGING;
	ret = hidinput_get_battery_property(psy, POWER_SUPPLY_PROP_STATUS, &val);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, val.intval, POWER_SUPPLY_STATUS_DISCHARGING);
}

static void hid_test_input_calc_abs_res_twist(struct kunit *test)
{
	struct hid_field field = {
		.logical_minimum = 0,
		.logical_maximum = 3599,
		.physical_minimum = 0,
		.physical_maximum = 3599,
		.unit = 0x14, /* Degrees */
		.unit_exponent = -1,
	};

	/* 0..3599 over 0..359.9 degrees -> ~573 units/radian */
	KUNIT_EXPECT_EQ(test, hidinput_calc_abs_res(&field, ABS_TWIST), 573);

	/* 0..359 over 0..359 degrees -> ~57 units/radian */
	field.logical_maximum = 359;
	field.physical_maximum = 359;
	field.unit_exponent = 0;
	KUNIT_EXPECT_EQ(test, hidinput_calc_abs_res(&field, ABS_TWIST), 57);

	/* 0..628 over 0..6.28 radians -> 100 units/radian */
	field.logical_maximum = 628;
	field.physical_maximum = 628;
	field.unit = 0x12; /* Radians */
	field.unit_exponent = -2;
	KUNIT_EXPECT_EQ(test, hidinput_calc_abs_res(&field, ABS_TWIST), 100);

	/* Linear unit (centimeters) is invalid for ABS_TWIST */
	field.unit = 0x11;
	KUNIT_EXPECT_EQ(test, hidinput_calc_abs_res(&field, ABS_TWIST), 0);
}

static void hid_test_input_configure_twist_usage(struct kunit *test)
{
	struct hid_device *dev;
	struct hid_driver *drv;
	struct hid_input *hidinput;
	struct input_dev *input;
	struct hid_field *field;
	struct hid_usage *usage;

	dev = kunit_kzalloc(test, sizeof(*dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);

	drv = kunit_kzalloc(test, sizeof(*drv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, drv);
	dev->driver = drv;

	input = kunit_kzalloc(test, sizeof(*input), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, input);
	input->absinfo = kunit_kcalloc(test, ABS_CNT, sizeof(*input->absinfo), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, input->absinfo);
	input_set_drvdata(input, dev);

	hidinput = kunit_kzalloc(test, sizeof(*hidinput), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, hidinput);
	hidinput->input = input;

	field = kunit_kzalloc(test, sizeof(*field), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, field);
	field->report_count = 1;
	field->logical_minimum = 0;
	field->logical_maximum = 3599;
	field->physical_minimum = 0;
	field->physical_maximum = 3599;
	field->unit = 0x14; /* Degrees */
	field->unit_exponent = -1;
	field->usages_priorities = kunit_kzalloc(test, sizeof(int), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, field->usages_priorities);

	usage = kunit_kzalloc(test, sizeof(*usage), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, usage);
	usage->hid = HID_DG_TWIST;

	hidinput_configure_usage(hidinput, field, usage, 0);

	KUNIT_EXPECT_EQ(test, usage->type, EV_ABS);
	KUNIT_EXPECT_EQ(test, usage->code, ABS_TWIST);
	KUNIT_EXPECT_TRUE(test, test_bit(EV_ABS, input->evbit));
	KUNIT_EXPECT_TRUE(test, test_bit(ABS_TWIST, input->absbit));
	KUNIT_EXPECT_EQ(test, input_abs_get_min(input, ABS_TWIST), 0);
	KUNIT_EXPECT_EQ(test, input_abs_get_max(input, ABS_TWIST), 3599);
	KUNIT_EXPECT_EQ(test, input_abs_get_res(input, ABS_TWIST), 573);
}

static struct kunit_case hid_input_tests[] = {
	KUNIT_CASE(hid_test_input_update_battery_charge_status),
	KUNIT_CASE(hid_test_input_get_battery_property),
	KUNIT_CASE(hid_test_input_calc_abs_res_twist),
	KUNIT_CASE(hid_test_input_configure_twist_usage),
	{ }
};

static struct kunit_suite hid_input_test_suite = {
	.name = "hid_input",
	.test_cases = hid_input_tests,
};

kunit_test_suite(hid_input_test_suite);

MODULE_DESCRIPTION("HID input KUnit tests");
MODULE_LICENSE("GPL");
MODULE_AUTHOR("José Expósito <jose.exposito89@gmail.com>");
