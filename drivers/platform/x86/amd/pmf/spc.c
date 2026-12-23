// SPDX-License-Identifier: GPL-2.0
/*
 * AMD Platform Management Framework Driver - Smart PC Capabilities
 *
 * Copyright (c) 2023, Advanced Micro Devices, Inc.
 * All Rights Reserved.
 *
 * Authors: Shyam Sundar S K <Shyam-sundar.S-k@amd.com>
 *          Patil Rajesh Reddy <Patil.Reddy@amd.com>
 */

#include <acpi/button.h>
#include <linux/amd-pmf.h>
#include <linux/amd-pmf-io.h>
#include <linux/array_size.h>
#include <linux/cleanup.h>
#include <linux/io.h>
#include <linux/limits.h>
#include <linux/math64.h>
#include <linux/minmax.h>
#include <linux/power_supply.h>
#include <linux/units.h>
#include "pmf.h"

/*
 * The metrics table reports C0 residency per CCX, while the enabled cores
 * are reported per core type. Core types 0-2 belong to CCX0 and type 3
 * to CCX1.
 */
static const u8 core_type_to_ccx[AMD_PMF_METRIC_CORE_TYPE_MAX] = { 0, 0, 0, 1 };

#ifdef CONFIG_AMD_PMF_DEBUG
void amd_pmf_dump_ta_inputs_v2(struct amd_pmf_dev *dev, struct ta_pmf_enact_table_v2 *in)
{
	int i;

	dev_dbg(dev->dev, "==== TA v2 inputs START ====\n");
	dev_dbg(dev->dev, "Slider State: %s\n",
		amd_pmf_get_slider_position(in->ev_info.power_slider));
	dev_dbg(dev->dev, "Power Source: %s\n", amd_pmf_source_as_str(in->ev_info.power_source));
	dev_dbg(dev->dev, "Battery Percentage: %u\n", in->ev_info.bat_percentage);
	dev_dbg(dev->dev, "Designed Battery Capacity: %u\n", in->ev_info.bat_design);
	dev_dbg(dev->dev, "Fully Charged Capacity: %u\n", in->ev_info.full_charge_capacity);
	dev_dbg(dev->dev, "Drain Rate: %d\n", in->ev_info.drain_rate);
	dev_dbg(dev->dev, "Socket Power: %u\n", in->ev_info.socket_power);
	dev_dbg(dev->dev, "Skin Temperature: %u\n", in->ev_info.skin_temperature);
	dev_dbg(dev->dev, "Avg C0 Residency: %u\n", in->ev_info.avg_c0residency);
	dev_dbg(dev->dev, "Max C0 Residency: %u\n", in->ev_info.max_c0residency);
	dev_dbg(dev->dev, "GFX Busy: %u\n", in->ev_info.gfx_busy);
	dev_dbg(dev->dev, "LID State: %s\n", in->ev_info.lid_state ? "close" : "open");
	dev_dbg(dev->dev, "User Presence: %s\n", in->ev_info.user_present ? "Present" : "Away");
	dev_dbg(dev->dev, "Ambient Light: %u\n", in->ev_info.ambient_light);
	dev_dbg(dev->dev, "Platform type: %s\n",
		amd_pmf_get_platform_type(in->ev_info.platform_type));
	dev_dbg(dev->dev, "Laptop placement: %s\n",
		amd_pmf_get_laptop_placement(in->ev_info.device_state));
	for (i = 0; i < ARRAY_SIZE(custom_bios_inputs_ext); i++)
		dev_dbg(dev->dev, "Custom BIOS input%d: %u\n", i + 1,
			amd_pmf_get_ta_custom_bios_inputs_v2(in, i));
	dev_dbg(dev->dev, "==== TA v2 inputs END ====\n");
}

void amd_pmf_dump_ta_inputs(struct amd_pmf_dev *dev, struct ta_pmf_enact_table *in)
{
	int i;

	dev_dbg(dev->dev, "==== TA inputs START ====\n");
	dev_dbg(dev->dev, "Slider State: %s\n",
		amd_pmf_get_slider_position(in->ev_info.power_slider));
	dev_dbg(dev->dev, "Power Source: %s\n", amd_pmf_source_as_str(in->ev_info.power_source));
	dev_dbg(dev->dev, "Battery Percentage: %u\n", in->ev_info.bat_percentage);
	dev_dbg(dev->dev, "Designed Battery Capacity: %u\n", in->ev_info.bat_design);
	dev_dbg(dev->dev, "Fully Charged Capacity: %u\n", in->ev_info.full_charge_capacity);
	dev_dbg(dev->dev, "Drain Rate: %d\n", in->ev_info.drain_rate);
	dev_dbg(dev->dev, "Socket Power: %u\n", in->ev_info.socket_power);
	dev_dbg(dev->dev, "Skin Temperature: %u\n", in->ev_info.skin_temperature);
	dev_dbg(dev->dev, "Avg C0 Residency: %u\n", in->ev_info.avg_c0residency);
	dev_dbg(dev->dev, "Max C0 Residency: %u\n", in->ev_info.max_c0residency);
	dev_dbg(dev->dev, "GFX Busy: %u\n", in->ev_info.gfx_busy);
	dev_dbg(dev->dev, "LID State: %s\n", in->ev_info.lid_state ? "close" : "open");
	dev_dbg(dev->dev, "User Presence: %s\n", in->ev_info.user_present ? "Present" : "Away");
	dev_dbg(dev->dev, "Ambient Light: %d\n", in->ev_info.ambient_light);
	dev_dbg(dev->dev, "Platform type: %s\n",
		amd_pmf_get_platform_type(in->ev_info.platform_type));
	dev_dbg(dev->dev, "Laptop placement: %s\n",
		amd_pmf_get_laptop_placement(in->ev_info.device_state));
	for (i = 0; i < ARRAY_SIZE(custom_bios_inputs); i++)
		dev_dbg(dev->dev, "Custom BIOS input%d: %u\n", i + 1,
			amd_pmf_get_ta_custom_bios_inputs(in, i));
	dev_dbg(dev->dev, "==== TA inputs END ====\n");
}
#endif

static void amd_pmf_set_ta_custom_bios_input_v2(struct ta_pmf_enact_table_v2 *in,
						int index, u32 value)
{
	switch (index) {
	case 0 ... 1:
		in->ev_info.bios_input_1[index] = value;
		break;
	case 2 ... 9:
		in->ev_info.bios_input_2[index - 2] = value;
		break;
	case 10 ... 19:
		in->ev_info.bios_input_3[index - 10] = value;
		break;
	}
}

/*
 * This helper function sets the appropriate BIOS input value in the TA enact
 * table based on the provided index. We need this approach because the custom
 * BIOS input array is not continuous, due to the existing TA structure layout.
 */
static void amd_pmf_set_ta_custom_bios_input(struct ta_pmf_enact_table *in, int index, u32 value)
{
	switch (index) {
	case 0 ... 1:
		in->ev_info.bios_input_1[index] = value;
		break;
	case 2 ... 9:
		in->ev_info.bios_input_2[index - 2] = value;
		break;
	default:
		return;
	}
}

static void amd_pmf_update_bios_inputs_v2(struct amd_pmf_dev *pdev,
					  struct pmf_bios_input_entry *data,
					  struct ta_pmf_enact_table_v2 *in)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(custom_bios_inputs_ext); i++) {
		if (!(data->preq & custom_bios_inputs_ext[i].bit_mask))
			continue;
		amd_pmf_set_ta_custom_bios_input_v2(in, i, data->val[i]);
		pdev->cb_prev.custom_bios_inputs[i] = data->val[i];
		dev_dbg(pdev->dev, "Custom BIOS Input[%d]: %u\n", i, data->val[i]);
	}
}

static void amd_pmf_update_bios_inputs(struct amd_pmf_dev *pdev, struct pmf_bios_input_entry *data,
				       const struct amd_pmf_pb_bitmap *inputs,
				       struct ta_pmf_enact_table *in)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(custom_bios_inputs); i++) {
		if (!(data->preq & inputs[i].bit_mask))
			continue;
		amd_pmf_set_ta_custom_bios_input(in, i, data->val[i]);
		pdev->cb_prev.custom_bios_inputs[i] = data->val[i];
		dev_dbg(pdev->dev, "Custom BIOS Input[%d]: %u\n", i, data->val[i]);
	}
}

static void amd_pmf_get_custom_bios_inputs_v2(struct amd_pmf_dev *pdev,
					      struct ta_pmf_enact_table_v2 *in)
{
	struct pmf_cbi_ring_buffer *rb = &pdev->cbi_buf;
	unsigned int i;

	guard(mutex)(&pdev->cbi_mutex);

	for (i = 0; i < ARRAY_SIZE(custom_bios_inputs_ext); i++)
		amd_pmf_set_ta_custom_bios_input_v2(in, i, pdev->cb_prev.custom_bios_inputs[i]);

	if (CIRC_CNT(rb->head, rb->tail, CUSTOM_BIOS_INPUT_RING_ENTRIES) == 0)
		return;

	/* If no active custom BIOS input pending request, do not consume further work */
	if (!rb->data[rb->tail].preq)
		goto out_rbadvance;

	if (!pdev->smart_pc_enabled)
		return;

	amd_pmf_update_bios_inputs_v2(pdev, &rb->data[rb->tail], in);

out_rbadvance:
	rb->tail = (rb->tail + 1) & (CUSTOM_BIOS_INPUT_RING_ENTRIES - 1);
}

static void amd_pmf_get_custom_bios_inputs(struct amd_pmf_dev *pdev,
					   struct ta_pmf_enact_table *in)
{
	struct pmf_cbi_ring_buffer *rb = &pdev->cbi_buf;
	unsigned int i;

	guard(mutex)(&pdev->cbi_mutex);

	for (i = 0; i < ARRAY_SIZE(custom_bios_inputs); i++)
		amd_pmf_set_ta_custom_bios_input(in, i, pdev->cb_prev.custom_bios_inputs[i]);

	if (CIRC_CNT(rb->head, rb->tail, CUSTOM_BIOS_INPUT_RING_ENTRIES) == 0)
		return;

	/* If no active custom BIOS input pending request, do not consume further work */
	if (!rb->data[rb->tail].preq)
		goto out_rbadvance;

	if (!pdev->smart_pc_enabled)
		return;

	switch (pdev->pmf_if_version) {
	case PMF_IF_V1:
		if (!is_apmf_bios_input_notifications_supported(pdev))
			return;
		amd_pmf_update_bios_inputs(pdev, &rb->data[rb->tail], custom_bios_inputs_v1, in);
		break;
	case PMF_IF_V2:
		amd_pmf_update_bios_inputs(pdev, &rb->data[rb->tail], custom_bios_inputs, in);
		break;
	default:
		break;
	}

out_rbadvance:
	rb->tail = (rb->tail + 1) & (CUSTOM_BIOS_INPUT_RING_ENTRIES - 1);
}

static void amd_pmf_get_c0_residency_v2(struct amd_pmf_metrics_v3 *curr,
					struct amd_pmf_metrics_v3 *prev,
					struct ta_pmf_enact_table_v2 *in)
{
	u32 curr_counter = curr->iod.counter_acc;
	u32 prev_counter = prev->iod.counter_acc;
	int active_cores = 0, core, type;
	u64 sum_of_avgs = 0;
	u32 local_max = 0;

	if (!curr_counter) {
		in->ev_info.avg_c0residency = 0;
		in->ev_info.max_c0residency = 0;
		return;
	}

	for (type = 0; type < ARRAY_SIZE(core_type_to_ccx); type++) {
		u8 ccx = core_type_to_ccx[type];

		for (core = 0; core < AMD_PMF_NUM_MAX_CORES; core++) {
			u32 core_avg;
			u64 avg_acc;

			/* Skip cores which are not enabled */
			if (!curr->iod.cclk_core_enabled[type][core])
				continue;

			avg_acc = amd_pmf_avg_acc_metric(curr_counter, prev_counter,
							 curr->ccx[ccx].core_c0[core],
							 prev->ccx[ccx].core_c0[core]);
			core_avg = amd_pmf_q10_acc_to_int(avg_acc);
			sum_of_avgs += core_avg;
			active_cores++;

			local_max = max(core_avg, local_max);
		}
	}

	in->ev_info.avg_c0residency = active_cores ? div_u64(sum_of_avgs, active_cores) : 0;
	in->ev_info.max_c0residency = local_max;
}

static void amd_pmf_get_c0_residency(u16 *core_res, size_t size, struct ta_pmf_enact_table *in)
{
	u16 max, avg = 0;
	int i;

	/* Get the avg and max C0 residency of all the cores */
	max = *core_res;
	for (i = 0; i < size; i++) {
		avg += core_res[i];
		if (core_res[i] > max)
			max = core_res[i];
	}
	avg = DIV_ROUND_CLOSEST(avg, size);
	in->ev_info.avg_c0residency = avg;
	in->ev_info.max_c0residency = max;
}

static void amd_pmf_get_smu_info_v2(struct amd_pmf_dev *dev, struct ta_pmf_enact_table_v2 *in)
{
	struct amd_pmf_metrics_iod *curr, *prev;
	u64 val;
	int ret;

	guard(mutex)(&dev->metrics_mutex);

	ret = amd_pmf_get_metrics_table_log_sample(dev);
	if (ret)
		return;

	memcpy_fromio(&dev->mtable_v3, dev->metrics_table_virt, sizeof(dev->mtable_v3));

	if (!dev->smartpc_metrics_have_prev) {
		dev->smartpc_metrics_have_prev = true;
		goto out_update_prev;
	}

	curr = &dev->mtable_v3.iod;
	prev = &dev->smartpc_prev_metrics.iod;

	val = amd_pmf_avg_acc_metric(curr->counter_acc, prev->counter_acc,
				     curr->apu_power_acc, prev->apu_power_acc);
	val += amd_pmf_avg_acc_metric(curr->counter_acc, prev->counter_acc,
				      curr->dgpu_power_acc, prev->dgpu_power_acc);
	/* Q10 watts to milliwatts, socket_power is wider than the u16 helpers */
	in->ev_info.socket_power = min(DIV_U64_ROUND_CLOSEST(val * MILLIWATT_PER_WATT, 1024),
				       U32_MAX);

	val = amd_pmf_avg_acc_metric(curr->counter_acc, prev->counter_acc,
				     curr->stt_apu_skin_temp_acc, prev->stt_apu_skin_temp_acc);
	/* Q10 degrees C to centidegrees, as on the earlier platforms */
	in->ev_info.skin_temperature = DIV_U64_ROUND_CLOSEST(val * 100, 1024);

	val = amd_pmf_avg_acc_metric(curr->counter_acc, prev->counter_acc,
				     curr->gfx_busy_acc, prev->gfx_busy_acc);
	in->ev_info.gfx_busy = amd_pmf_q10_acc_to_int(val);

	amd_pmf_get_c0_residency_v2(&dev->mtable_v3, &dev->smartpc_prev_metrics, in);

out_update_prev:
	memcpy(&dev->smartpc_prev_metrics, &dev->mtable_v3, sizeof(dev->smartpc_prev_metrics));
}

static void amd_pmf_get_smu_info(struct amd_pmf_dev *dev, struct ta_pmf_enact_table *in)
{
	/* Get the updated metrics table data */
	memset(dev->buf, 0, dev->mtable_size);
	amd_pmf_send_cmd(dev, SET_TRANSFER_TABLE, SET_CMD, METRICS_TABLE_ID, NULL);

	switch (dev->cpu_id) {
	case AMD_CPU_ID_PS:
		memcpy(&dev->m_table, dev->buf, dev->mtable_size);
		in->ev_info.socket_power = dev->m_table.apu_power + dev->m_table.dgpu_power;
		in->ev_info.skin_temperature = dev->m_table.skin_temp;
		in->ev_info.gfx_busy = dev->m_table.avg_gfx_activity;
		amd_pmf_get_c0_residency(dev->m_table.avg_core_c0residency,
					 ARRAY_SIZE(dev->m_table.avg_core_c0residency), in);
		break;
	case PCI_DEVICE_ID_AMD_1AH_M20H_ROOT:
	case PCI_DEVICE_ID_AMD_1AH_M60H_ROOT:
		memcpy(&dev->m_table_v2, dev->buf, dev->mtable_size);
		in->ev_info.socket_power = dev->m_table_v2.apu_power + dev->m_table_v2.dgpu_power;
		in->ev_info.skin_temperature = dev->m_table_v2.skin_temp;
		in->ev_info.gfx_busy = dev->m_table_v2.gfx_activity;
		amd_pmf_get_c0_residency(dev->m_table_v2.core_c0residency,
					 ARRAY_SIZE(dev->m_table_v2.core_c0residency), in);
		break;
	default:
		dev_err(dev->dev, "Unsupported CPU id: 0x%x", dev->cpu_id);
	}
}

static const char * const pmf_battery_supply_name[] = {
	"BATT",
	"BAT0",
};

static int amd_pmf_get_battery_prop(enum power_supply_property prop)
{
	union power_supply_propval value;
	struct power_supply *psy;
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(pmf_battery_supply_name); i++) {
		psy = power_supply_get_by_name(pmf_battery_supply_name[i]);
		if (!psy)
			continue;

		ret = power_supply_get_property(psy, prop, &value);
		power_supply_put(psy);
		return ret ? ret : value.intval;
	}

	return -ENODEV;
}

static int amd_pmf_get_battery_info(struct amd_pmf_dev *dev, struct ta_pmf_enact_table *in)
{
	int val;

	val = amd_pmf_get_battery_prop(POWER_SUPPLY_PROP_PRESENT);
	if (val < 0)
		return val;
	if (val != 1)
		return -ENODEV;

	in->ev_info.bat_percentage = amd_pmf_get_battery_prop(POWER_SUPPLY_PROP_CAPACITY);
	/* all values in mWh metrics */
	in->ev_info.bat_design = amd_pmf_get_battery_prop(POWER_SUPPLY_PROP_ENERGY_FULL_DESIGN) /
		MILLIWATT_PER_WATT;
	in->ev_info.full_charge_capacity = amd_pmf_get_battery_prop(POWER_SUPPLY_PROP_ENERGY_FULL) /
		MILLIWATT_PER_WATT;
	in->ev_info.drain_rate = amd_pmf_get_battery_prop(POWER_SUPPLY_PROP_POWER_NOW) /
		MILLIWATT_PER_WATT;

	return 0;
}

static int amd_pmf_get_slider_info(struct amd_pmf_dev *dev, struct ta_pmf_enact_table *in)
{
	int val;

	switch (dev->current_profile) {
	case PLATFORM_PROFILE_PERFORMANCE:
	case PLATFORM_PROFILE_BALANCED_PERFORMANCE:
		val = AMD_PMF_TA_BEST_PERFORMANCE;
		break;
	case PLATFORM_PROFILE_BALANCED:
		val = AMD_PMF_TA_BETTER_PERFORMANCE;
		break;
	case PLATFORM_PROFILE_LOW_POWER:
	case PLATFORM_PROFILE_QUIET:
		val = AMD_PMF_TA_BEST_BATTERY;
		break;
	default:
		dev_err(dev->dev, "Unknown Platform Profile.\n");
		return -EOPNOTSUPP;
	}
	in->ev_info.power_slider = val;

	return 0;
}

static void amd_pmf_get_sensor_info(struct amd_pmf_dev *dev, struct ta_pmf_enact_table *in)
{
	struct amd_sfh_info sfh_info;

	/* Get the latest information from SFH */
	in->ev_info.user_present = false;

	/* Get ALS data */
	if (!amd_get_sfh_info(&sfh_info, MT_ALS))
		in->ev_info.ambient_light = sfh_info.ambient_light;
	else
		dev_dbg(dev->dev, "ALS is not enabled/detected\n");

	/* get HPD data */
	if (!amd_get_sfh_info(&sfh_info, MT_HPD)) {
		if (sfh_info.user_present == SFH_USER_PRESENT)
			in->ev_info.user_present = true;
	} else {
		dev_dbg(dev->dev, "HPD is not enabled/detected\n");
	}

	/* Get SRA (Secondary Accelerometer) data */
	if (!amd_get_sfh_info(&sfh_info, MT_SRA)) {
		in->ev_info.platform_type = sfh_info.platform_type;
		in->ev_info.device_state = sfh_info.laptop_placement;
	} else {
		dev_dbg(dev->dev, "SRA is not enabled/detected\n");
	}
}

void amd_pmf_populate_ta_inputs_v2(struct amd_pmf_dev *dev, struct ta_pmf_enact_table_v2 *in)
{
	struct ta_pmf_enact_table tmp = { };

	in->ev_info.lid_state = !acpi_lid_open();
	in->ev_info.power_source = amd_pmf_get_power_source();

	amd_pmf_get_battery_info(dev, &tmp);
	amd_pmf_get_slider_info(dev, &tmp);
	amd_pmf_get_sensor_info(dev, &tmp);

	in->ev_info.bat_percentage = tmp.ev_info.bat_percentage;
	in->ev_info.bat_design = tmp.ev_info.bat_design;
	in->ev_info.full_charge_capacity = tmp.ev_info.full_charge_capacity;
	in->ev_info.drain_rate = tmp.ev_info.drain_rate;
	in->ev_info.power_slider = tmp.ev_info.power_slider;
	in->ev_info.user_present = tmp.ev_info.user_present;
	in->ev_info.ambient_light = tmp.ev_info.ambient_light;
	in->ev_info.platform_type = tmp.ev_info.platform_type;
	in->ev_info.device_state = tmp.ev_info.device_state;

	amd_pmf_get_smu_info_v2(dev, in);
	amd_pmf_get_custom_bios_inputs_v2(dev, in);
}

void amd_pmf_populate_ta_inputs(struct amd_pmf_dev *dev, struct ta_pmf_enact_table *in)
{
	/* TA side lid open is 1 and close is 0, hence the ! here */
	in->ev_info.lid_state = !acpi_lid_open();
	in->ev_info.power_source = amd_pmf_get_power_source();
	amd_pmf_get_smu_info(dev, in);
	amd_pmf_get_battery_info(dev, in);
	amd_pmf_get_slider_info(dev, in);
	amd_pmf_get_sensor_info(dev, in);
	amd_pmf_get_custom_bios_inputs(dev, in);
}
