// SPDX-License-Identifier: MIT
/*
 * Copyright © 2023 Intel Corporation
 */

#include <linux/device.h>
#include <linux/jiffies.h>
#include <linux/kobject.h>
#include <linux/limits.h>
#include <linux/pci.h>
#include <linux/sysfs.h>

#include "regs/xe_regs.h"
#include "xe_device.h"
#include "xe_device_sysfs.h"
#include "xe_mmio.h"
#include "xe_pcode_api.h"
#include "xe_pcode.h"
#include "xe_pm.h"
#include "xe_shrinker.h"

/**
 * DOC: Xe device sysfs
 * Xe driver requires exposing certain tunable knobs controlled by user space for
 * each graphics device. Considering this, we need to add sysfs attributes at device
 * level granularity.
 * These sysfs attributes will be available under pci device kobj directory.
 *
 * vram_d3cold_threshold - Report/change vram used threshold(in MB) below
 * which vram save/restore is permissible during runtime D3cold entry/exit.
 *
 * lb_fan_control_version - Fan control version provisioned by late binding.
 * Exposed only if supported by the device.
 *
 * lb_voltage_regulator_version - Voltage regulator version provisioned by late
 * binding. Exposed only if supported by the device.
 *
 * tjmax_fan_control_enable - Report/change firmware TjMax fan control, which
 * forces maximum fan PWM as SoC temperature approaches TjMax or GDDR/VR
 * temperature approaches its thermal maximum. Exposed on devices with fan
 * control support, except SR-IOV VFs.
 *
 * shrinker_non_purgeable_seeks - Report/change the cost, relative to
 * purgeable buffer objects, of recreating non-purgeable buffer objects
 * reclaimed by the shrinker. Higher values reduce reclaim pressure on
 * non-purgeable buffer objects. Valid values are 1 to 64. Defaults to
 * CONFIG_DRM_XE_SHRINKER_NON_PURGEABLE_SEEKS.
 *
 * userptr_repin_timeout_ms - Report/change the overall time, in
 * milliseconds, a userptr repin is retried, with all locks dropped between
 * the attempts, when the CPU mappings keep changing during the repin. The
 * time is measured from the first repin attempt after an invalidation. When
 * it expires the repin fails with -EBUSY. Zero means retry indefinitely.
 * Valid values are 0 to INT_MAX (capped by MAX_JIFFY_OFFSET). The value is
 * read each time the timeout is checked, so a change takes effect
 * immediately. Defaults to 10000 on single-node systems and 30000 on
 * multi-node NUMA systems.
 *
 * shrinker_min_age_ms - Report/change the minimum time, in ms, since a BO was
 * last moved to TT or bumped on the LRU by an exec before the shrinker may
 * back it up. BOs evicted to system memory are never protected. Defaults to
 * CONFIG_DRM_XE_SHRINKER_MIN_AGE_MS, 0 disables. This applies at every
 * reclaim priority, so a non-zero value can lead to OOM.
 */

static ssize_t
vram_d3cold_threshold_show(struct device *dev,
			   struct device_attribute *attr, char *buf)
{
	struct pci_dev *pdev = to_pci_dev(dev);
	struct xe_device *xe = pdev_to_xe_device(pdev);

	return sysfs_emit(buf, "%d\n", xe->d3cold.vram_threshold);
}

static ssize_t
vram_d3cold_threshold_store(struct device *dev, struct device_attribute *attr,
			    const char *buff, size_t count)
{
	struct pci_dev *pdev = to_pci_dev(dev);
	struct xe_device *xe = pdev_to_xe_device(pdev);
	u32 vram_d3cold_threshold;
	int ret;

	ret = kstrtou32(buff, 0, &vram_d3cold_threshold);
	if (ret)
		return ret;

	drm_dbg(&xe->drm, "vram_d3cold_threshold: %u\n", vram_d3cold_threshold);

	guard(xe_pm_runtime)(xe);
	ret = xe_pm_set_vram_threshold(xe, vram_d3cold_threshold);

	return ret ?: count;
}

static DEVICE_ATTR_RW(vram_d3cold_threshold);

static struct attribute *vram_attrs[] = {
	&dev_attr_vram_d3cold_threshold.attr,
	NULL
};

static const struct attribute_group vram_attr_group = {
	.attrs = vram_attrs,
};

static ssize_t
lb_fan_control_version_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct xe_device *xe = pdev_to_xe_device(to_pci_dev(dev));
	struct xe_tile *root = xe_device_get_root_tile(xe);
	u32 cap = 0, ver_low = FAN_TABLE, ver_high = FAN_TABLE;
	u16 major = 0, minor = 0, hotfix = 0, build = 0;
	int ret;

	guard(xe_pm_runtime)(xe);

	ret = xe_pcode_read(root, PCODE_MBOX(PCODE_LATE_BINDING, GET_CAPABILITY_STATUS, 0),
			    &cap, NULL);
	if (ret)
		return ret;

	if (REG_FIELD_GET(V1_FAN_PROVISIONED, cap)) {
		ret = xe_pcode_read(root, PCODE_MBOX(PCODE_LATE_BINDING, GET_VERSION_LOW, 0),
				    &ver_low, NULL);
		if (ret)
			return ret;

		ret = xe_pcode_read(root, PCODE_MBOX(PCODE_LATE_BINDING, GET_VERSION_HIGH, 0),
				    &ver_high, NULL);
		if (ret)
			return ret;

		major = REG_FIELD_GET(MAJOR_VERSION_MASK, ver_low);
		minor = REG_FIELD_GET(MINOR_VERSION_MASK, ver_low);
		hotfix = REG_FIELD_GET(HOTFIX_VERSION_MASK, ver_high);
		build = REG_FIELD_GET(BUILD_VERSION_MASK, ver_high);
	}

	return sysfs_emit(buf, "%u.%u.%u.%u\n", major, minor, hotfix, build);
}
static DEVICE_ATTR_ADMIN_RO(lb_fan_control_version);

static ssize_t
lb_voltage_regulator_version_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct xe_device *xe = pdev_to_xe_device(to_pci_dev(dev));
	struct xe_tile *root = xe_device_get_root_tile(xe);
	u32 cap = 0, ver_low = VR_CONFIG, ver_high = VR_CONFIG;
	u16 major = 0, minor = 0, hotfix = 0, build = 0;
	int ret;

	guard(xe_pm_runtime)(xe);

	ret = xe_pcode_read(root, PCODE_MBOX(PCODE_LATE_BINDING, GET_CAPABILITY_STATUS, 0),
			    &cap, NULL);
	if (ret)
		return ret;

	if (REG_FIELD_GET(VR_PARAMS_PROVISIONED, cap)) {
		ret = xe_pcode_read(root, PCODE_MBOX(PCODE_LATE_BINDING, GET_VERSION_LOW, 0),
				    &ver_low, NULL);
		if (ret)
			return ret;

		ret = xe_pcode_read(root, PCODE_MBOX(PCODE_LATE_BINDING, GET_VERSION_HIGH, 0),
				    &ver_high, NULL);
		if (ret)
			return ret;

		major = REG_FIELD_GET(MAJOR_VERSION_MASK, ver_low);
		minor = REG_FIELD_GET(MINOR_VERSION_MASK, ver_low);
		hotfix = REG_FIELD_GET(HOTFIX_VERSION_MASK, ver_high);
		build = REG_FIELD_GET(BUILD_VERSION_MASK, ver_high);
	}

	return sysfs_emit(buf, "%u.%u.%u.%u\n", major, minor, hotfix, build);
}
static DEVICE_ATTR_ADMIN_RO(lb_voltage_regulator_version);

static struct attribute *late_bind_attrs[] = {
	&dev_attr_lb_fan_control_version.attr,
	&dev_attr_lb_voltage_regulator_version.attr,
	NULL
};

static umode_t late_bind_attr_is_visible(struct kobject *kobj,
					 struct attribute *attr, int n)
{
	struct device *dev = kobj_to_dev(kobj);
	struct xe_device *xe = pdev_to_xe_device(to_pci_dev(dev));
	struct xe_tile *root = xe_device_get_root_tile(xe);
	u32 cap = 0;
	int ret;

	ret = xe_pcode_read(root, PCODE_MBOX(PCODE_LATE_BINDING, GET_CAPABILITY_STATUS, 0),
			    &cap, NULL);
	if (ret)
		return 0;

	if (attr == &dev_attr_lb_fan_control_version.attr &&
	    REG_FIELD_GET(V1_FAN_SUPPORTED, cap))
		return attr->mode;
	if (attr == &dev_attr_lb_voltage_regulator_version.attr &&
	    REG_FIELD_GET(VR_PARAMS_SUPPORTED, cap))
		return attr->mode;

	return 0;
}

static const struct attribute_group late_bind_attr_group = {
	.attrs = late_bind_attrs,
	.is_visible = late_bind_attr_is_visible,
};

static ssize_t
tjmax_fan_control_enable_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct xe_device *xe = pdev_to_xe_device(to_pci_dev(dev));
	u32 val = 0;
	int ret;

	guard(xe_pm_runtime)(xe);
	ret = xe_pcode_read(xe_device_get_root_tile(xe),
			    PCODE_MBOX(FAN_SPEED_CONTROL, FSC_READ_TJMAX_FAN_CONTROL_MODE, 0),
			    &val, NULL);
	drm_dbg(&xe->drm, "pcode READ_TJMAX_FAN_CONTROL_MODE: val %#x, ret %d\n",
		ret ? 0 : val, ret);

	return ret ?: sysfs_emit(buf, "%u\n", !!(val & TJMAX_FAN_CONTROL_ENABLE));
}

static ssize_t
tjmax_fan_control_enable_store(struct device *dev, struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct xe_device *xe = pdev_to_xe_device(to_pci_dev(dev));
	u32 val;
	int ret;

	ret = kstrtou32(buf, 0, &val);
	if (ret)
		return ret;
	if (val > 1)
		return -EINVAL;

	guard(xe_pm_runtime)(xe);
	ret = xe_pcode_write(xe_device_get_root_tile(xe),
			     PCODE_MBOX(FAN_SPEED_CONTROL, FSC_WRITE_TJMAX_FAN_CONTROL_MODE, 0),
			     val);
	drm_dbg(&xe->drm, "pcode WRITE_TJMAX_FAN_CONTROL_MODE: val %u, ret %d\n", val, ret);

	return ret ?: count;
}
static DEVICE_ATTR_RW(tjmax_fan_control_enable);

static struct attribute *fan_control_attrs[] = {
	&dev_attr_tjmax_fan_control_enable.attr,
	NULL
};

static const struct attribute_group fan_control_attr_group = {
	.attrs = fan_control_attrs,
};

/**
 * DOC: PCIe Gen5 Limitations
 *
 * Default link speed of discrete GPUs is determined by configuration parameters
 * stored in their flash memory, which are subject to override through user
 * initiated firmware updates. It has been observed that devices configured with
 * PCIe Gen5 as their default link speed can come across link quality issues due
 * to host or motherboard limitations and may have to auto-downgrade their link
 * to PCIe Gen4 speed when faced with unstable link at Gen5, which makes
 * firmware updates rather risky on such setups. It is required to ensure that
 * the device is capable of auto-downgrading its link to PCIe Gen4 speed before
 * pushing the firmware image with PCIe Gen5 as default configuration. This can
 * be done by reading ``auto_link_downgrade_capable`` sysfs entry, which will
 * denote if the device is capable of auto-downgrading its link to PCIe Gen4
 * speed with boolean output value of ``0`` or ``1``, meaning `incapable` or
 * `capable` respectively.
 *
 * .. code-block:: shell
 *
 *    $ cat /sys/bus/pci/devices/<bdf>/auto_link_downgrade_capable
 *
 * Pushing the firmware image with PCIe Gen5 as default configuration on a auto
 * link downgrade incapable device and facing link instability due to host or
 * motherboard limitations can result in driver failing to bind to the device,
 * making further firmware updates impossible with RMA being the only last
 * resort.
 *
 * Link downgrade status of auto link downgrade capable devices is available
 * through ``auto_link_downgrade_status`` sysfs entry with boolean output value
 * of ``0`` or ``1``, where ``0`` means no auto-downgrading was required during
 * link training (which is the optimal scenario) and ``1`` means the device has
 * auto-downgraded its link to PCIe Gen4 speed due to unstable Gen5 link.
 *
 * .. code-block:: shell
 *
 *    $ cat /sys/bus/pci/devices/<bdf>/auto_link_downgrade_status
 */

static ssize_t
auto_link_downgrade_capable_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct pci_dev *pdev = to_pci_dev(dev);
	struct xe_device *xe = pdev_to_xe_device(pdev);
	u32 cap, val;

	guard(xe_pm_runtime)(xe);
	val = xe_mmio_read32(xe_root_tile_mmio(xe), BMG_PCIE_CAP);

	cap = REG_FIELD_GET(LINK_DOWNGRADE, val);
	return sysfs_emit(buf, "%u\n", cap == DOWNGRADE_CAPABLE);
}
static DEVICE_ATTR_ADMIN_RO(auto_link_downgrade_capable);

static ssize_t
auto_link_downgrade_status_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct pci_dev *pdev = to_pci_dev(dev);
	struct xe_device *xe = pdev_to_xe_device(pdev);
	/* default the auto_link_downgrade status to 0 */
	u32 val = 0;
	int ret;

	guard(xe_pm_runtime)(xe);
	ret = xe_pcode_read(xe_device_get_root_tile(xe),
			    PCODE_MBOX(DGFX_PCODE_STATUS, DGFX_GET_INIT_STATUS, 0),
			    &val, NULL);

	return ret ?: sysfs_emit(buf, "%u\n", REG_FIELD_GET(DGFX_LINK_DOWNGRADE_STATUS, val));
}
static DEVICE_ATTR_ADMIN_RO(auto_link_downgrade_status);

static struct attribute *auto_link_downgrade_attrs[] = {
	&dev_attr_auto_link_downgrade_capable.attr,
	&dev_attr_auto_link_downgrade_status.attr,
	NULL
};

static const struct attribute_group auto_link_downgrade_attr_group = {
	.attrs = auto_link_downgrade_attrs,
};

/**
 * DOC: Device Unique ID
 *
 * On supported platforms, Xe driver exposes a unique 64-bit GPU SOC
 * device identifier through the 'device_uid' sysfs entry.
 *
 * See Documentation/ABI/testing/sysfs-driver-intel-xe-gpu for the ABI
 * specification.
 */

static ssize_t
device_uid_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct pci_dev *pdev = to_pci_dev(dev);
	struct xe_device *xe = pdev_to_xe_device(pdev);

	return sysfs_emit(buf, "0x%016llx\n", xe->device_uid);
}
static DEVICE_ATTR_ADMIN_RO(device_uid);

static struct attribute *device_uid_attrs[] = {
	&dev_attr_device_uid.attr,
	NULL
};

static const struct attribute_group device_uid_attr_group = {
	.attrs = device_uid_attrs,
};

static ssize_t
shrinker_non_purgeable_seeks_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct xe_device *xe = pdev_to_xe_device(to_pci_dev(dev));

	return sysfs_emit(buf, "%d\n",
			  xe_shrinker_non_purgeable_seeks(xe->mem.shrinker));
}

static ssize_t
shrinker_non_purgeable_seeks_store(struct device *dev,
				   struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct xe_device *xe = pdev_to_xe_device(to_pci_dev(dev));
	unsigned int seeks;
	int ret;

	ret = kstrtouint(buf, 0, &seeks);
	if (ret)
		return ret;

	ret = xe_shrinker_set_non_purgeable_seeks(xe->mem.shrinker, seeks);

	return ret ?: count;
}

static DEVICE_ATTR_RW(shrinker_non_purgeable_seeks);

static ssize_t
shrinker_min_age_ms_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	struct xe_device *xe = pdev_to_xe_device(to_pci_dev(dev));

	return sysfs_emit(buf, "%u\n", xe_shrinker_min_age_ms(xe->mem.shrinker));
}

static ssize_t
shrinker_min_age_ms_store(struct device *dev, struct device_attribute *attr,
			  const char *buff, size_t count)
{
	struct xe_device *xe = pdev_to_xe_device(to_pci_dev(dev));
	unsigned int ms;
	int ret;

	ret = kstrtouint(buff, 0, &ms);
	if (ret)
		return ret;

	xe_shrinker_set_min_age_ms(xe->mem.shrinker, ms);

	return count;
}

static DEVICE_ATTR_RW(shrinker_min_age_ms);

static struct attribute *shrinker_attrs[] = {
	&dev_attr_shrinker_non_purgeable_seeks.attr,
	&dev_attr_shrinker_min_age_ms.attr,
	NULL
};

static const struct attribute_group shrinker_attr_group = {
	.attrs = shrinker_attrs,
};

static ssize_t
userptr_repin_timeout_ms_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	struct xe_device *xe = pdev_to_xe_device(to_pci_dev(dev));

	return sysfs_emit(buf, "%u\n", READ_ONCE(xe->userptr_repin_timeout_ms));
}

static ssize_t
userptr_repin_timeout_ms_store(struct device *dev,
			       struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct xe_device *xe = pdev_to_xe_device(to_pci_dev(dev));
	u32 val;
	int ret;

	ret = kstrtou32(buf, 0, &val);
	if (ret)
		return ret;

	if (val > INT_MAX || msecs_to_jiffies(val) >= MAX_JIFFY_OFFSET)
		return -EINVAL;

	WRITE_ONCE(xe->userptr_repin_timeout_ms, val);

	return count;
}

static DEVICE_ATTR_RW(userptr_repin_timeout_ms);

static struct attribute *userptr_attrs[] = {
	&dev_attr_userptr_repin_timeout_ms.attr,
	NULL
};

static const struct attribute_group userptr_attr_group = {
	.attrs = userptr_attrs,
};

int xe_device_sysfs_init(struct xe_device *xe)
{
	struct device *dev = xe->drm.dev;
	int ret;

	ret = devm_device_add_group(dev, &shrinker_attr_group);
	if (ret)
		return ret;

	ret = devm_device_add_group(dev, &userptr_attr_group);
	if (ret)
		return ret;

	if (xe->d3cold.capable) {
		ret = devm_device_add_group(dev, &vram_attr_group);
		if (ret)
			return ret;
	}

	if (xe->info.platform == XE_BATTLEMAGE && !IS_SRIOV_VF(xe)) {
		ret = devm_device_add_group(dev, &auto_link_downgrade_attr_group);
		if (ret)
			return ret;

		ret = devm_device_add_group(dev, &late_bind_attr_group);
		if (ret)
			return ret;
	}

	if (xe->info.has_device_uid) {
		ret = devm_device_add_group(dev, &device_uid_attr_group);
		if (ret)
			return ret;
	}

	if (xe->info.has_fan_control && !IS_SRIOV_VF(xe) &&
	    IS_REACHABLE(CONFIG_HWMON)) {
		ret = devm_device_add_group(dev, &fan_control_attr_group);
		if (ret)
			return ret;
	}

	return 0;
}
