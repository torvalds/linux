// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2025 ARM Limited. All rights reserved. */

#include <linux/bits.h>
#include <linux/nvmem-consumer.h>
#include <linux/platform_device.h>
#include <linux/wordpart.h>

#include <drm/drm_print.h>

#include "panthor_device.h"
#include "panthor_gpu.h"
#include "panthor_gpu_discover_regs.h"
#include "panthor_gpu_regs.h"
#include "panthor_hw.h"
#include "panthor_pwr.h"
#include "panthor_pwr_regs.h"

#define GPU_PROD_ID_MAKE(arch_major, prod_major) \
	(((arch_major) << 24) | (prod_major))

/** struct panthor_hw_entry - HW arch major to panthor_hw binding entry */
struct panthor_hw_entry {
	/** @arch_min: Minimum supported architecture major value (inclusive) */
	u8 arch_min;

	/** @arch_max: Maximum supported architecture major value (inclusive) */
	u8 arch_max;

	/** @hwdev: Pointer to panthor_hw structure */
	struct panthor_hw *hwdev;
};

static struct panthor_hw panthor_hw_arch_v10 = {
	.ops = {
		.soft_reset = panthor_gpu_soft_reset,
		.l2_power_off = panthor_gpu_l2_power_off,
		.l2_power_on = panthor_gpu_l2_power_on,
		.power_changed_off = panthor_gpu_power_changed_off,
		.power_changed_on = panthor_gpu_power_changed_on,
	},
	.regs = {
		.gpu_control = {
			.offset = 0x0,
		},
		.mcu_control = {
			.offset = 0x700,
		},
		.mmu_as_control = {
			.offset = 0x2400,
			.stride = 0x40,
		},
	},
};

static struct panthor_hw panthor_hw_arch_v14 = {
	.ops = {
		.soft_reset = panthor_pwr_reset_soft,
		.l2_power_off = panthor_pwr_l2_power_off,
		.l2_power_on = panthor_pwr_l2_power_on,
	},
	.regs = {
		.gpu_control = {
			.offset = 0x0,
		},
		.mcu_control = {
			.offset = 0x700,
		},
		.pwr_control = {
			.offset = 0x800,
		},
		.mmu_as_control = {
			.offset = 0x2400,
			.stride = 0x40,
		},
	},
};

static struct panthor_hw panthor_hw_arch_v15 = {
	.ops = {
		.soft_reset = panthor_pwr_reset_soft,
		.l2_power_off = panthor_pwr_l2_power_off,
		.l2_power_on = panthor_pwr_l2_power_on,
	},
	.regs = {
		.gpu_control = {
			.offset = 0x3000,
		},
		.mcu_control = {
			.offset = 0x3100,
		},
		.pwr_control = {
			.offset = 0x3800,
		},
		.mmu_as_control = {
			.offset = 0x2800,
			.stride = 0x80,
		},
	},
};

static struct panthor_hw_entry panthor_hw_match[] = {
	{
		.arch_min = 10,
		.arch_max = 13,
		.hwdev = &panthor_hw_arch_v10,
	},
	{
		.arch_min = 14,
		.arch_max = 14,
		.hwdev = &panthor_hw_arch_v14,
	},
	{
		.arch_min = 15,
		.arch_max = 15,
		.hwdev = &panthor_hw_arch_v15,
	}
};

static int panthor_hw_set_power_tracing(struct device *dev, void *data)
{
	struct panthor_device *ptdev = dev_get_drvdata(dev);

	if (!ptdev)
		return -ENODEV;

	if (!ptdev->hw)
		return 0;

	if (data) {
		if (ptdev->hw->ops.power_changed_on)
			return ptdev->hw->ops.power_changed_on(ptdev);
	} else {
		if (ptdev->hw->ops.power_changed_off)
			ptdev->hw->ops.power_changed_off(ptdev);
	}

	return 0;
}

int panthor_hw_power_status_register(void)
{
	struct device_driver *drv;
	int ret;

	drv = driver_find("panthor", &platform_bus_type);
	if (!drv)
		return -ENODEV;

	ret = driver_for_each_device(drv, NULL, (void *)true,
				     panthor_hw_set_power_tracing);

	return ret;
}

void panthor_hw_power_status_unregister(void)
{
	struct device_driver *drv;
	int ret;

	drv = driver_find("panthor", &platform_bus_type);
	if (!drv)
		return;

	ret = driver_for_each_device(drv, NULL, NULL, panthor_hw_set_power_tracing);

	/*
	 * Ideally, it'd be possible to ask driver_for_each_device to hand us
	 * another "start" to keep going after the failing device, but it
	 * doesn't do that. Minor inconvenience in what is probably a bad day
	 * on the computer already though.
	 */
	if (ret)
		pr_warn("Couldn't mask power IRQ for at least one device: %pe\n",
			ERR_PTR(ret));
}

static char *get_gpu_model_name(struct panthor_device *ptdev)
{
	const struct panthor_gpu_id *gpu_id = &ptdev->gpu_id;
	const u32 product_id = GPU_PROD_ID_MAKE(gpu_id->arch_major,
						gpu_id->prod_major);
	const bool ray_intersection = !!(ptdev->gpu_info.gpu_features &
					 GPU_FEATURES_RAY_INTERSECTION);
	const bool neural_present = !!(ptdev->gpu_info.gpu_features &
				       GPU_FEATURES_NX);
	const u8 shader_core_count = hweight64(ptdev->gpu_info.shader_present);

	switch (product_id) {
	case GPU_PROD_ID_MAKE(10, 2):
		return "Mali-G710";
	case GPU_PROD_ID_MAKE(10, 3):
		return "Mali-G510";
	case GPU_PROD_ID_MAKE(10, 4):
		return "Mali-G310";
	case GPU_PROD_ID_MAKE(10, 7):
		return "Mali-G610";
	case GPU_PROD_ID_MAKE(11, 2):
		if (shader_core_count >= 10 && ray_intersection)
			return "Mali-G715-Immortalis";
		else if (shader_core_count >= 7)
			return "Mali-G715";

		fallthrough;
	case GPU_PROD_ID_MAKE(11, 3):
		return "Mali-G615";
	case GPU_PROD_ID_MAKE(12, 0):
		if (shader_core_count >= 10 && ray_intersection)
			return "Mali-G720-Immortalis";
		else if (shader_core_count >= 6)
			return "Mali-G720";

		fallthrough;
	case GPU_PROD_ID_MAKE(12, 1):
		return "Mali-G620";
	case GPU_PROD_ID_MAKE(13, 0):
		if (shader_core_count >= 10 && ray_intersection)
			return "Mali-G925-Immortalis";
		else if (shader_core_count >= 6)
			return "Mali-G725";

		fallthrough;
	case GPU_PROD_ID_MAKE(13, 1):
		return "Mali-G625";
	case GPU_PROD_ID_MAKE(14, 0):
		return "Mali-G1-Ultra";
	case GPU_PROD_ID_MAKE(14, 1):
		return "Mali-G1-Premium";
	case GPU_PROD_ID_MAKE(14, 3):
		return "Mali-G1-Pro";
	case GPU_PROD_ID_MAKE(15, 0):
		return "Mali-G2-Ultra-NX";
	case GPU_PROD_ID_MAKE(15, 1):
		if (neural_present)
			return "Mali-G2-Premium-NX";

		return "Mali-G2-Premium";
	case GPU_PROD_ID_MAKE(15, 3):
		if (neural_present)
			return "Mali-G2-Pro-NX";

		return "Mali-G2-Pro";
	}

	return "(Unknown Mali GPU)";
}

static int overload_shader_present(struct panthor_device *ptdev)
{
	u64 contents;
	int ret;

	ret = nvmem_cell_read_variable_le_u64(ptdev->base.dev, "shader-present",
					      &contents);
	if (!ret)
		ptdev->gpu_info.shader_present = contents;
	else if (ret == -ENOENT || ret == -EOPNOTSUPP)
		return 0;
	else
		return dev_err_probe(ptdev->base.dev, ret,
				     "Failed to read shader-present nvmem cell\n");

	return 0;
}

static void panthor_gpu_info_v10_init(struct panthor_device *ptdev)
{
	unsigned int i;

	void __iomem *gpu_iomem = ptdev->iomem + ptdev->hw->regs.gpu_control.offset;

	ptdev->gpu_info.csf_id = gpu_read(gpu_iomem, GPU_CSF_ID);
	ptdev->gpu_info.gpu_rev = gpu_read(gpu_iomem, GPU_REVID);
	ptdev->gpu_info.core_features = gpu_read(gpu_iomem, GPU_CORE_FEATURES);
	ptdev->gpu_info.l2_features = gpu_read(gpu_iomem, GPU_L2_FEATURES);
	ptdev->gpu_info.tiler_features = gpu_read(gpu_iomem, GPU_TILER_FEATURES);
	ptdev->gpu_info.mem_features = gpu_read(gpu_iomem, GPU_MEM_FEATURES);
	ptdev->gpu_info.mmu_features = gpu_read(gpu_iomem, GPU_MMU_FEATURES);
	ptdev->gpu_info.thread_features = gpu_read(gpu_iomem, GPU_THREAD_FEATURES);
	ptdev->gpu_info.max_threads = gpu_read(gpu_iomem, GPU_THREAD_MAX_THREADS);
	ptdev->gpu_info.thread_max_workgroup_size =
		gpu_read(gpu_iomem, GPU_THREAD_MAX_WORKGROUP_SIZE);
	ptdev->gpu_info.thread_max_barrier_size =
		gpu_read(gpu_iomem, GPU_THREAD_MAX_BARRIER_SIZE);
	ptdev->gpu_info.coherency_features = gpu_read(gpu_iomem, GPU_COHERENCY_FEATURES);
	for (i = 0; i < 4; i++)
		ptdev->gpu_info.texture_features[i] =
			gpu_read(gpu_iomem, GPU_TEXTURE_FEATURES(i));

	ptdev->gpu_info.as_present = gpu_read(gpu_iomem, GPU_AS_PRESENT);

	/* Introduced in arch 11.x */
	ptdev->gpu_info.gpu_features = gpu_read64(gpu_iomem, GPU_FEATURES);

	if (panthor_hw_has_pwr_ctrl(ptdev)) {
		void __iomem *pwr_iomem = ptdev->iomem + ptdev->hw->regs.pwr_control.offset;

		/* Introduced in arch 14.x */
		ptdev->gpu_info.l2_present = gpu_read64(pwr_iomem, PWR_L2_PRESENT);
		ptdev->gpu_info.tiler_present = gpu_read64(pwr_iomem, PWR_TILER_PRESENT);
		ptdev->gpu_info.shader_present = gpu_read64(pwr_iomem, PWR_SHADER_PRESENT);
	} else {
		ptdev->gpu_info.shader_present = gpu_read64(gpu_iomem, GPU_SHADER_PRESENT);
		ptdev->gpu_info.tiler_present = gpu_read64(gpu_iomem, GPU_TILER_PRESENT);
		ptdev->gpu_info.l2_present = gpu_read64(gpu_iomem, GPU_L2_PRESENT);
	}
}

static void panthor_gpu_info_v15_init(struct panthor_device *ptdev)
{
	void __iomem *pwr_iomem = ptdev->iomem + ptdev->hw->regs.pwr_control.offset;
	u64 texture_features;
	u32 as_count;

	ptdev->gpu_info.gpu_rev_wide = gpu_read64(ptdev->iomem, DISCOVER_REVIDR);
	ptdev->gpu_info.l2_features_wide = gpu_read64(ptdev->iomem, DISCOVER_L2_FEATURES);

	texture_features = gpu_read64(ptdev->iomem, DISCOVER_TEXTURE_FEATURES);
	ptdev->gpu_info.texture_features[0] = lower_32_bits(texture_features);
	ptdev->gpu_info.texture_features[1] = upper_32_bits(texture_features);

	ptdev->gpu_info.thread_features = gpu_read(ptdev->iomem, DISCOVER_THREAD_FEATURES);
	ptdev->gpu_info.max_threads = gpu_read(ptdev->iomem, DISCOVER_THREAD_MAX_THREADS);
	ptdev->gpu_info.thread_num_active_granularity =
		gpu_read(ptdev->iomem, DISCOVER_THREAD_NUM_ACTIVE_GRANULARITY);

	/* The upper 32-bits of following registers do not contain any information (yet) */
	ptdev->gpu_info.gpu_features = gpu_read64(ptdev->iomem, DISCOVER_GPU_FEATURES);
	ptdev->gpu_info.mem_features = gpu_read(ptdev->iomem, DISCOVER_MEM_FEATURES);
	ptdev->gpu_info.mmu_features = gpu_read(ptdev->iomem, DISCOVER_MMU_FEATURES);
	ptdev->gpu_info.coherency_features = gpu_read(ptdev->iomem, DISCOVER_AMBA_FEATURES);
	ptdev->gpu_info.tiler_features = gpu_read(ptdev->iomem, DISCOVER_TILER_FEATURES);
	ptdev->gpu_info.core_features = gpu_read(ptdev->iomem, DISCOVER_CORE_FEATURES);

	/* AS_PRESENT register removed on v15+ create virtual mask from MMU_FEATURES.AS_COUNT */
	as_count = MMU_FEATURES_AS_COUNT(ptdev->gpu_info.mmu_features);
	if (as_count)
		ptdev->gpu_info.as_present = GENMASK(as_count - 1, 0);

	ptdev->gpu_info.l2_present = gpu_read64(pwr_iomem, PWR_L2_PRESENT);
	ptdev->gpu_info.tiler_present = gpu_read64(pwr_iomem, PWR_TILER_PRESENT);
	ptdev->gpu_info.shader_present = gpu_read64(pwr_iomem, PWR_SHADER_PRESENT);
}

static int panthor_gpu_info_init(struct panthor_device *ptdev)
{
	if (panthor_hw_has_gpu_discover(ptdev))
		panthor_gpu_info_v15_init(ptdev);
	else
		panthor_gpu_info_v10_init(ptdev);

	return overload_shader_present(ptdev);
}

static int panthor_hw_info_init(struct panthor_device *ptdev)
{
	u64 l2_features;
	u32 prod_id, major, minor, status;
	int ret;

	ret = panthor_gpu_info_init(ptdev);
	if (ret)
		return ret;

	/*
	 * The logged 'id' contains four 4-bit architecture and product fields
	 * in pre-v15 GPUs. In v15+ GPUs, this is now four 8-bit fields.
	 * Preserve the pre-v15 format for compatibility. Tools decoding these
	 * fields must handle the wider format for v15+ GPUs.
	 */
	if (ptdev->gpu_id.arch_major < 15)
		prod_id = upper_16_bits(ptdev->gpu_info.gpu_id);
	else
		prod_id = upper_32_bits(ptdev->gpu_info.gpu_id_wide);

	major = ptdev->gpu_id.ver_major;
	minor = ptdev->gpu_id.ver_minor;
	status = ptdev->gpu_id.ver_status;
	l2_features = panthor_hw_get_l2_features(ptdev);

	drm_info(&ptdev->base, "%s id 0x%x major 0x%x minor 0x%x status 0x%x",
		 get_gpu_model_name(ptdev), prod_id, major, minor, status);

	drm_info(&ptdev->base,
		 "Features: L2:%#llx Tiler:%#x Mem:%#x MMU:%#x AS:%#x",
		 l2_features,
		 ptdev->gpu_info.tiler_features,
		 ptdev->gpu_info.mem_features,
		 ptdev->gpu_info.mmu_features,
		 ptdev->gpu_info.as_present);

	drm_info(&ptdev->base,
		 "shader_present=0x%0llx l2_present=0x%0llx tiler_present=0x%0llx",
		 ptdev->gpu_info.shader_present, ptdev->gpu_info.l2_present,
		 ptdev->gpu_info.tiler_present);

	return 0;
}

static int panthor_hw_bind_device(struct panthor_device *ptdev)
{
	struct panthor_hw *hdev = NULL;
	const u32 arch_major = ptdev->gpu_id.arch_major;
	int i = 0;

	for (i = 0; i < ARRAY_SIZE(panthor_hw_match); i++) {
		struct panthor_hw_entry *entry = &panthor_hw_match[i];

		if (arch_major >= entry->arch_min && arch_major <= entry->arch_max) {
			hdev = entry->hwdev;
			break;
		}
	}

	if (!hdev)
		return -EOPNOTSUPP;

	ptdev->hw = hdev;

	return 0;
}

static int panthor_hw_gpu_id_init(struct panthor_device *ptdev)
{
	struct panthor_gpu_id *gpu_id = &ptdev->gpu_id;
	u32 gpu_id32 = gpu_read(ptdev->iomem, GPU_ID);

	if (!gpu_id32)
		return -ENXIO;

	if (GPU_ARCH_MAJOR(gpu_id32) == GPU_WIDE_COMPAT) {
		/*
		 * GPU_DISCOVER register block always starts at offset zero,
		 * so does the GPU_CONTROL register block on pre-v15 GPUs.
		 */
		void __iomem *discover = ptdev->iomem;
		u64 gpu_id64 = gpu_read64(discover, GPU_ID_WIDE);

		if (!gpu_id64)
			return -ENXIO;

		ptdev->gpu_info.gpu_id_wide = gpu_id64;

		gpu_id->arch_major = GPU_WIDE_ARCH_MAJOR(gpu_id64);
		gpu_id->arch_minor = GPU_WIDE_ARCH_MINOR(gpu_id64);
		gpu_id->arch_rev = GPU_WIDE_ARCH_REV(gpu_id64);
		gpu_id->prod_major = GPU_WIDE_PROD_MAJOR(gpu_id64);
		gpu_id->ver_major = GPU_WIDE_VER_MAJOR(gpu_id64);
		gpu_id->ver_minor = GPU_WIDE_VER_MINOR(gpu_id64);
		gpu_id->ver_status = GPU_WIDE_VER_STATUS(gpu_id64);
	} else {
		ptdev->gpu_info.gpu_id = gpu_id32;

		gpu_id->arch_major = GPU_ARCH_MAJOR(gpu_id32);
		gpu_id->arch_minor = GPU_ARCH_MINOR(gpu_id32);
		gpu_id->arch_rev = GPU_ARCH_REV(gpu_id32);
		gpu_id->prod_major = GPU_PROD_MAJOR(gpu_id32);
		gpu_id->ver_major = GPU_VER_MAJOR(gpu_id32);
		gpu_id->ver_minor = GPU_VER_MINOR(gpu_id32);
		gpu_id->ver_status = GPU_VER_STATUS(gpu_id32);
	}

	return 0;
}

int panthor_hw_init(struct panthor_device *ptdev)
{
	int ret = 0;

	ret = panthor_hw_gpu_id_init(ptdev);
	if (ret)
		return ret;

	ret = panthor_hw_bind_device(ptdev);
	if (ret)
		return ret;

	return panthor_hw_info_init(ptdev);
}
