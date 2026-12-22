// SPDX-License-Identifier: MIT
/*
 * Copyright © 2022 Intel Corporation
 */

#include "xe_debugfs.h"

#include <linux/array_size.h>
#include <linux/bits.h>
#include <linux/debugfs.h>
#include <linux/fault-inject.h>
#include <linux/string_helpers.h>

#include <drm/drm_debugfs.h>
#include <drm/drm_file.h>
#include <drm/drm_print.h>

#include "regs/xe_pmt.h"
#include "xe_bo.h"
#include "xe_device.h"
#include "xe_force_wake.h"
#include "xe_gt.h"
#include "xe_gt_debugfs.h"
#include "xe_hw_engine.h"
#include "xe_pagefault.h"
#include "xe_pcode.h"
#include "xe_pm.h"
#include "xe_printk.h"
#include "xe_psmi.h"
#include "xe_pxp_debugfs.h"
#include "xe_sriov.h"
#include "xe_sriov_pf_debugfs.h"
#include "xe_sriov_vf.h"
#include "xe_step.h"
#include "xe_sysctrl_debugfs.h"
#include "xe_tile_debugfs.h"
#include "xe_ttm_vram_mgr.h"
#include "xe_vsec.h"
#include "xe_wa.h"
#include "xe_wedge.h"

#ifdef CONFIG_DRM_XE_DEBUG
#include "xe_bo_evict.h"
#include "xe_migrate.h"
#include "xe_vm.h"
#endif

DECLARE_FAULT_ATTR(gt_reset_failure);
DECLARE_FAULT_ATTR(inject_csc_hw_error);
DECLARE_FAULT_ATTR(wedge_cold_reset);
DECLARE_FAULT_ATTR(inject_mempage_offline);

static bool csc_hw_error_available(struct xe_device *xe)
{
	return !IS_SRIOV_VF(xe) && xe->info.platform == XE_BATTLEMAGE;
}

static bool is_crescent_island_pf(struct xe_device *xe)
{
	return !IS_SRIOV_VF(xe) && xe->info.platform == XE_CRESCENTISLAND;
}

/*
 * Fault injection table.  Each entry registers a debugfs attribute; add a
 * matching FAULT_ACTION() below for every entry added here.
 */
static struct {
	const char *name;
	struct fault_attr *attr;
	bool (*is_visible)(struct xe_device *xe);
} xe_fault_inject_entry[] = {
	{ .name = "fail_gt_reset",
	  .attr = &gt_reset_failure },
	{ .name = "inject_csc_hw_error",
	  .attr = &inject_csc_hw_error,
	  .is_visible = csc_hw_error_available },
	{ .name = "wedge_cold_reset",
	  .attr = &wedge_cold_reset },
	{ .name = "inject_mempage_offline",
	  .attr = &inject_mempage_offline,
	  .is_visible = is_crescent_island_pf },
};

/*
 * FAULT_ACTION(name, fault_attr) - generate xe_fault_<name>() accessor.
 * Add one entry per row in xe_fault_inject_entry[].
 */
#define FAULT_ACTION(name, fault_attr)			\
bool xe_fault_##name(void)				\
{							\
	return should_fail(&(fault_attr), 1);		\
}

FAULT_ACTION(gt_reset, gt_reset_failure)
FAULT_ACTION(csc_hw_error, inject_csc_hw_error)
FAULT_ACTION(wedge_cold_reset, wedge_cold_reset)
FAULT_ACTION(mempage_offline, inject_mempage_offline)

static ssize_t inject_mempage_offline_trigger(struct file *f,
					      const char __user *ubuf,
					      size_t size, loff_t *pos)
{
	struct xe_device *xe = file_inode(f)->i_private;
	struct xe_tile *tile = xe_device_get_root_tile(xe);
	struct xe_vram_region *vr = tile->mem.vram;
	u64 pfn;
	int ret;

	if (!vr)
		return -ENODEV;

	ret = kstrtou64_from_user(ubuf, size, 0, &pfn);
	if (ret)
		return ret;

	if (!xe_fault_mempage_offline())
		return size;

	xe_warn(xe, "Page offlining test interface accessed. Notice: Offlined or reserved memory pages cannot be reclaimed dynamically. A driver rebind (unbind and bind loop) is required post-test to clean up.\n");
	if (pfn == 0)
		return xe_ttm_vram_inject_fault(xe) ?: size;

	/* User provided PFN - convert to DPA and inject */
	return xe_ttm_vram_handle_addr_fault(xe, pfn << PAGE_SHIFT, false) ?: size;
}

static const struct file_operations inject_mempage_offline_fops = {
	.owner = THIS_MODULE,
	.write = inject_mempage_offline_trigger,
};

static void xe_fault_inject_debugfs_register(struct xe_device *xe,
					     struct dentry *root)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(xe_fault_inject_entry); i++) {
		if (xe_fault_inject_entry[i].is_visible &&
		    !xe_fault_inject_entry[i].is_visible(xe))
			continue;

		fault_create_debugfs_attr(xe_fault_inject_entry[i].name, root,
					  xe_fault_inject_entry[i].attr);
	}

	if (is_crescent_island_pf(xe)) {
		debugfs_create_file("inject_mempage_offline_trigger", 0200,
				    root, xe, &inject_mempage_offline_fops);
	}
}

static void read_residency_counter(struct xe_device *xe, u32 offset, const char *name,
				   struct drm_printer *p)
{
	u64 residency = 0;
	u32 guid;
	int ret;

	ret = xe_vsec_get_guid(xe, &guid);
	if (ret) {
		drm_warn(&xe->drm, "PMT device is not available: %d\n", ret);
		return;
	}

	ret = xe_pmt_telem_read(xe->drm.dev, guid, &residency, offset, sizeof(residency));
	if (ret != sizeof(residency)) {
		drm_warn(&xe->drm, "%s counter failed to read, ret %d\n", name, ret);
		return;
	}

	drm_printf(p, "%s : %llu\n", name, residency);
}

static struct xe_device *node_to_xe(struct drm_info_node *node)
{
	return to_xe_device(node->minor->dev);
}

static void print_engine_class_mask(struct drm_printer *p, u16 mask)
{
	if (!mask) {
		drm_printf(p, " none\n");
		return;
	}

	for (enum xe_engine_class ec = 0; ec < XE_ENGINE_CLASS_MAX; ec++) {
		if (mask & BIT(ec))
			drm_printf(p, " %s", xe_hw_engine_class_to_str(ec));
	}
	drm_printf(p, "\n");
}

static void print_engine_mask(struct drm_printer *p, struct xe_gt *gt, u64 mask)
{
	struct xe_hw_engine *hwe;
	enum xe_hw_engine_id id;

	if (!mask) {
		drm_printf(p, " none\n");
		return;
	}

	for_each_hw_engine(hwe, gt, id) {
		if (mask & BIT_ULL(id))
			drm_printf(p, " %s", hwe->name);
	}
	drm_printf(p, "\n");
}

static int info(struct seq_file *m, void *data)
{
	struct xe_device *xe = node_to_xe(m->private);
	struct drm_printer p = drm_seq_file_printer(m);
	struct xe_gt *gt;
	u8 id;

	guard(xe_pm_runtime)(xe);

	drm_printf(&p, "graphics_verx100 %d\n", xe->info.graphics_verx100);
	drm_printf(&p, "media_verx100 %d\n", xe->info.media_verx100);
	drm_printf(&p, "stepping G:%s M:%s B:%s\n",
		   xe_step_name(xe->info.step.graphics),
		   xe_step_name(xe->info.step.media),
		   xe_step_name(xe->info.step.basedie));
	drm_printf(&p, "is_dgfx %s\n", str_yes_no(xe->info.is_dgfx));
	drm_printf(&p, "platform %d\n", xe->info.platform);
	drm_printf(&p, "subplatform %d\n",
		   xe->info.subplatform > XE_SUBPLATFORM_NONE ? xe->info.subplatform : 0);
	drm_printf(&p, "devid 0x%x\n", xe->info.devid);
	drm_printf(&p, "revid %d\n", xe->info.revid);
	drm_printf(&p, "tile_count %d\n", xe->info.tile_count);
	drm_printf(&p, "vm_max_level %d\n", xe->info.vm_max_level);
	drm_printf(&p, "has_flat_ccs %s\n", str_yes_no(xe->info.has_flat_ccs));
	drm_printf(&p, "has_usm %s\n", str_yes_no(xe->info.has_usm));
	drm_printf(&p, "skip_guc_pc %s\n", str_yes_no(xe->info.skip_guc_pc));
	drm_printf(&p, "multi_lrc_engine_classes");
	print_engine_class_mask(&p, xe->info.multi_lrc_mask);
	for_each_gt(gt, xe, id) {
		drm_printf(&p, "gt%d force wake %d\n", id,
			   xe_force_wake_ref(gt_to_fw(gt), XE_FW_GT));
		drm_printf(&p, "gt%d engines", id);
		print_engine_mask(&p, gt, gt->info.engine_mask);
		drm_printf(&p, "gt%d multi_queue_engine_classes", id);
		print_engine_class_mask(&p, gt->info.multi_queue_engine_class_mask);
	}

	return 0;
}

static int sriov_info(struct seq_file *m, void *data)
{
	struct xe_device *xe = node_to_xe(m->private);
	struct drm_printer p = drm_seq_file_printer(m);

	xe_sriov_print_info(xe, &p);
	return 0;
}

static int pagefault_info(struct seq_file *m, void *data)
{
	struct xe_device *xe = node_to_xe(m->private);
	struct drm_printer p = drm_seq_file_printer(m);

	xe_pagefault_print_info(xe, &p);
	return 0;
}

static int workarounds(struct xe_device *xe, struct drm_printer *p)
{
	guard(xe_pm_runtime)(xe);
	xe_wa_device_dump(xe, p);

	return 0;
}

static int workaround_info(struct seq_file *m, void *data)
{
	struct xe_device *xe = node_to_xe(m->private);
	struct drm_printer p = drm_seq_file_printer(m);

	workarounds(xe, &p);
	return 0;
}

static int pcode_info(struct seq_file *m, void *data)
{
	struct xe_device *xe = node_to_xe(m->private);
	struct drm_printer p = drm_seq_file_printer(m);
	struct xe_pcode_version version;
	int ret = 0;

	ret = xe_get_pcode_version(xe, &version);
	if (ret)
		return ret;

	drm_printf(&p, "pcode version: %u.%u.%u\n", version.major,
		   version.minor, version.engg);
	return 0;
}

static int dgfx_pkg_residencies_show(struct seq_file *m, void *data)
{
	struct xe_device *xe;
	struct drm_printer p;

	xe = node_to_xe(m->private);
	p = drm_seq_file_printer(m);
	guard(xe_pm_runtime)(xe);

	static const struct {
		u32 offset;
		const char *name;
	} residencies[] = {
		{BMG_G2_RESIDENCY_OFFSET, "Package G2"},
		{BMG_G6_RESIDENCY_OFFSET, "Package G6"},
		{BMG_G7_RESIDENCY_OFFSET, "Package G7"},
		{BMG_G8_RESIDENCY_OFFSET, "Package G8"},
		{BMG_G10_RESIDENCY_OFFSET, "Package G10"},
		{BMG_MODS_RESIDENCY_OFFSET, "Package ModS"}
	};

	for (int i = 0; i < ARRAY_SIZE(residencies); i++)
		read_residency_counter(xe, residencies[i].offset, residencies[i].name, &p);

	return 0;
}

static int dgfx_pcie_link_residencies_show(struct seq_file *m, void *data)
{
	struct xe_device *xe;
	struct drm_printer p;

	xe = node_to_xe(m->private);
	p = drm_seq_file_printer(m);
	guard(xe_pm_runtime)(xe);

	static const struct {
		u32 offset;
		const char *name;
	} residencies[] = {
		{BMG_PCIE_LINK_L0_RESIDENCY_OFFSET, "PCIE LINK L0 RESIDENCY"},
		{BMG_PCIE_LINK_L1_RESIDENCY_OFFSET, "PCIE LINK L1 RESIDENCY"},
		{BMG_PCIE_LINK_L1_2_RESIDENCY_OFFSET, "PCIE LINK L1.2 RESIDENCY"}
	};

	for (int i = 0; i < ARRAY_SIZE(residencies); i++)
		read_residency_counter(xe, residencies[i].offset, residencies[i].name, &p);

	return 0;
}

static const struct drm_info_list debugfs_list[] = {
	{"info", info, 0},
	{ .name = "sriov_info", .show = sriov_info, },
	{ .name = "workarounds", .show = workaround_info, },
	{ .name = "pagefault_info", .show = pagefault_info, },
};

static const struct drm_info_list pcode_info_debugfs[] = {
	{ .name = "pcode_info", .show = pcode_info, },
};

static const struct drm_info_list debugfs_residencies[] = {
	{ .name = "dgfx_pkg_residencies", .show = dgfx_pkg_residencies_show, },
	{ .name = "dgfx_pcie_link_residencies", .show = dgfx_pcie_link_residencies_show, },
};

static int forcewake_open(struct inode *inode, struct file *file)
{
	struct xe_device *xe = inode->i_private;
	struct xe_gt *gt;
	u8 id, last_gt;
	unsigned int fw_ref;

	xe_pm_runtime_get(xe);
	for_each_gt(gt, xe, id) {
		last_gt = id;

		fw_ref = xe_force_wake_get(gt_to_fw(gt), XE_FORCEWAKE_ALL);
		if (!xe_force_wake_ref_has_domain(fw_ref, XE_FORCEWAKE_ALL))
			goto err_fw_get;
	}

	return 0;

err_fw_get:
	for_each_gt(gt, xe, id) {
		if (id < last_gt)
			xe_force_wake_put(gt_to_fw(gt), XE_FORCEWAKE_ALL);
		else if (id == last_gt)
			xe_force_wake_put(gt_to_fw(gt), fw_ref);
		else
			break;
	}

	xe_pm_runtime_put(xe);
	return -ETIMEDOUT;
}

static int forcewake_release(struct inode *inode, struct file *file)
{
	struct xe_device *xe = inode->i_private;
	struct xe_gt *gt;
	u8 id;

	for_each_gt(gt, xe, id)
		xe_force_wake_put(gt_to_fw(gt), XE_FORCEWAKE_ALL);
	xe_pm_runtime_put(xe);

	return 0;
}

static const struct file_operations forcewake_all_fops = {
	.owner = THIS_MODULE,
	.open = forcewake_open,
	.release = forcewake_release,
};

static ssize_t wedged_mode_show(struct file *f, char __user *ubuf,
				size_t size, loff_t *pos)
{
	struct xe_device *xe = file_inode(f)->i_private;
	char buf[32];
	int len = 0;

	len = scnprintf(buf, sizeof(buf), "%d\n", xe->wedged.mode);

	return simple_read_from_buffer(ubuf, size, pos, buf, len);
}

static ssize_t wedged_mode_set(struct file *f, const char __user *ubuf,
			       size_t size, loff_t *pos)
{
	struct xe_device *xe = file_inode(f)->i_private;
	u32 wedged_mode;
	ssize_t ret;

	ret = kstrtouint_from_user(ubuf, size, 0, &wedged_mode);
	if (ret)
		return ret;

	ret = xe_wedge_set_mode(xe, wedged_mode);
	if (ret)
		return ret;

	return size;
}

static const struct file_operations wedged_mode_fops = {
	.owner = THIS_MODULE,
	.read = wedged_mode_show,
	.write = wedged_mode_set,
};

static ssize_t page_reclaim_hw_assist_show(struct file *f, char __user *ubuf,
					   size_t size, loff_t *pos)
{
	struct xe_device *xe = file_inode(f)->i_private;
	char buf[8];
	int len;

	len = scnprintf(buf, sizeof(buf), "%d\n", xe->info.has_page_reclaim_hw_assist);
	return simple_read_from_buffer(ubuf, size, pos, buf, len);
}

static ssize_t page_reclaim_hw_assist_set(struct file *f, const char __user *ubuf,
					  size_t size, loff_t *pos)
{
	struct xe_device *xe = file_inode(f)->i_private;
	bool val;
	ssize_t ret;

	ret = kstrtobool_from_user(ubuf, size, &val);
	if (ret)
		return ret;

	xe->info.has_page_reclaim_hw_assist = val;

	return size;
}

static const struct file_operations page_reclaim_hw_assist_fops = {
	.owner = THIS_MODULE,
	.read = page_reclaim_hw_assist_show,
	.write = page_reclaim_hw_assist_set,
};

static ssize_t atomic_svm_timeslice_ms_show(struct file *f, char __user *ubuf,
					    size_t size, loff_t *pos)
{
	struct xe_device *xe = file_inode(f)->i_private;
	char buf[32];
	int len = 0;

	len = scnprintf(buf, sizeof(buf), "%d\n", xe->atomic_svm_timeslice_ms);

	return simple_read_from_buffer(ubuf, size, pos, buf, len);
}

static ssize_t atomic_svm_timeslice_ms_set(struct file *f,
					   const char __user *ubuf,
					   size_t size, loff_t *pos)
{
	struct xe_device *xe = file_inode(f)->i_private;
	u32 atomic_svm_timeslice_ms;
	ssize_t ret;

	ret = kstrtouint_from_user(ubuf, size, 0, &atomic_svm_timeslice_ms);
	if (ret)
		return ret;

	xe->atomic_svm_timeslice_ms = atomic_svm_timeslice_ms;

	return size;
}

static const struct file_operations atomic_svm_timeslice_ms_fops = {
	.owner = THIS_MODULE,
	.read = atomic_svm_timeslice_ms_show,
	.write = atomic_svm_timeslice_ms_set,
};

static ssize_t min_run_period_lr_ms_show(struct file *f, char __user *ubuf,
					 size_t size, loff_t *pos)
{
	struct xe_device *xe = file_inode(f)->i_private;
	char buf[32];
	int len = 0;

	len = scnprintf(buf, sizeof(buf), "%d\n", xe->min_run_period_lr_ms);

	return simple_read_from_buffer(ubuf, size, pos, buf, len);
}

static ssize_t min_run_period_lr_ms_set(struct file *f, const char __user *ubuf,
					size_t size, loff_t *pos)
{
	struct xe_device *xe = file_inode(f)->i_private;
	u32 min_run_period_lr_ms;
	ssize_t ret;

	ret = kstrtouint_from_user(ubuf, size, 0, &min_run_period_lr_ms);
	if (ret)
		return ret;

	xe->min_run_period_lr_ms = min_run_period_lr_ms;

	return size;
}

static const struct file_operations min_run_period_lr_ms_fops = {
	.owner = THIS_MODULE,
	.read = min_run_period_lr_ms_show,
	.write = min_run_period_lr_ms_set,
};

static ssize_t min_run_period_pf_ms_show(struct file *f, char __user *ubuf,
					 size_t size, loff_t *pos)
{
	struct xe_device *xe = file_inode(f)->i_private;
	char buf[32];
	int len = 0;

	len = scnprintf(buf, sizeof(buf), "%d\n", xe->min_run_period_pf_ms);

	return simple_read_from_buffer(ubuf, size, pos, buf, len);
}

static ssize_t min_run_period_pf_ms_set(struct file *f, const char __user *ubuf,
					size_t size, loff_t *pos)
{
	struct xe_device *xe = file_inode(f)->i_private;
	u32 min_run_period_pf_ms;
	ssize_t ret;

	ret = kstrtouint_from_user(ubuf, size, 0, &min_run_period_pf_ms);
	if (ret)
		return ret;

	xe->min_run_period_pf_ms = min_run_period_pf_ms;

	return size;
}

static const struct file_operations min_run_period_pf_ms_fops = {
	.owner = THIS_MODULE,
	.read = min_run_period_pf_ms_show,
	.write = min_run_period_pf_ms_set,
};

static ssize_t disable_late_binding_show(struct file *f, char __user *ubuf,
					 size_t size, loff_t *pos)
{
	struct xe_device *xe = file_inode(f)->i_private;
	struct xe_late_bind *late_bind = &xe->late_bind;
	char buf[32];
	int len;

	len = scnprintf(buf, sizeof(buf), "%d\n", late_bind->disable);

	return simple_read_from_buffer(ubuf, size, pos, buf, len);
}

static ssize_t disable_late_binding_set(struct file *f, const char __user *ubuf,
					size_t size, loff_t *pos)
{
	struct xe_device *xe = file_inode(f)->i_private;
	struct xe_late_bind *late_bind = &xe->late_bind;
	bool val;
	int ret;

	ret = kstrtobool_from_user(ubuf, size, &val);
	if (ret)
		return ret;

	late_bind->disable = val;
	return size;
}

static const struct file_operations disable_late_binding_fops = {
	.owner = THIS_MODULE,
	.read = disable_late_binding_show,
	.write = disable_late_binding_set,
};

#ifdef CONFIG_DRM_XE_DEBUG_PAGE_SIZE
static const char * const page_size_alloc_mode_names[] = {
	[XE_PAGE_SIZE_ALLOC_CTRL_MODE_NONE]    = "none",
	[XE_PAGE_SIZE_ALLOC_CTRL_MODE_ONLY_2M] = "only_2m",
	[XE_PAGE_SIZE_ALLOC_CTRL_MODE_ONLY_1G] = "only_1g",
	[XE_PAGE_SIZE_ALLOC_CTRL_MODE_MIXED]   = "mixed",
};

static ssize_t page_size_alloc_mode_show(struct file *f, char __user *ubuf,
					 size_t size, loff_t *pos)
{
	struct xe_device *xe = file_inode(f)->i_private;
	char buf[32];
	int len;
	enum xe_page_size_alloc_ctrl_mode mode;

	mode = READ_ONCE(xe->page_size_alloc_ctrl.mode);
	if (mode >= ARRAY_SIZE(page_size_alloc_mode_names) ||
	    !page_size_alloc_mode_names[mode])
		len = scnprintf(buf, sizeof(buf), "unknown\n");
	else
		len = scnprintf(buf, sizeof(buf), "%s\n",
				page_size_alloc_mode_names[mode]);
	return simple_read_from_buffer(ubuf, size, pos, buf, len);
}

static ssize_t page_size_alloc_mode_set(struct file *f, const char __user *ubuf,
					size_t size, loff_t *pos)
{
	struct xe_device *xe = file_inode(f)->i_private;
	int ret;
	char buf[32];
	int mode;

	if (*pos)
		return -ESPIPE;

	if (size > sizeof(buf) - 1)
		return -EINVAL;

	ret = simple_write_to_buffer(buf, sizeof(buf) - 1, pos, ubuf, size);
	if (ret < 0)
		return ret;
	buf[ret] = '\0';

	mode = sysfs_match_string(page_size_alloc_mode_names, buf);
	if (mode < 0)
		return mode;

	mutex_lock(&xe->page_size_alloc_ctrl.lock);
	if (mode == XE_PAGE_SIZE_ALLOC_CTRL_MODE_MIXED)
		xe->page_size_alloc_ctrl.cur_index = 0;
	WRITE_ONCE(xe->page_size_alloc_ctrl.mode,
		   (enum xe_page_size_alloc_ctrl_mode)mode);
	mutex_unlock(&xe->page_size_alloc_ctrl.lock);

	return size;
}

static const struct file_operations page_size_alloc_mode_fops = {
	.owner = THIS_MODULE,
	.read = page_size_alloc_mode_show,
	.write = page_size_alloc_mode_set,
};
#endif

void xe_debugfs_register(struct xe_device *xe)
{
	struct ttm_device *bdev = &xe->ttm;
	struct drm_minor *minor = xe->drm.primary;
	struct dentry *root = minor->debugfs_root;
	struct ttm_resource_manager *man;
	struct xe_tile *tile;
	struct xe_gt *gt;
	u8 tile_id;
	u8 id;

	drm_debugfs_create_files(debugfs_list,
				 ARRAY_SIZE(debugfs_list),
				 root, minor);

	/*
	 * Residencies and Pcode version read from PMT is currently only supported on CRI and BMG
	 * platforms in PF mode.  Both platforms support the necessary telemetry read mechanism
	 * and have a fixed offsets for the required data.
	 * Attempting this access on other platforms must be verified before enabling support.
	 */
	if (!IS_SRIOV_VF(xe) &&
	    (xe->info.platform == XE_CRESCENTISLAND || xe->info.platform == XE_BATTLEMAGE)) {
		drm_debugfs_create_files(debugfs_residencies,
					 ARRAY_SIZE(debugfs_residencies),
					 root, minor);

		drm_debugfs_create_files(pcode_info_debugfs,
					 ARRAY_SIZE(pcode_info_debugfs),
					 root, minor);
	}

	debugfs_create_file("forcewake_all", 0400, root, xe,
			    &forcewake_all_fops);

	debugfs_create_file("wedged_mode", 0600, root, xe,
			    &wedged_mode_fops);

	debugfs_create_file("atomic_svm_timeslice_ms", 0600, root, xe,
			    &atomic_svm_timeslice_ms_fops);

	debugfs_create_file("min_run_period_lr_ms", 0600, root, xe,
			    &min_run_period_lr_ms_fops);

	debugfs_create_file("min_run_period_pf_ms", 0600, root, xe,
			    &min_run_period_pf_ms_fops);

	debugfs_create_file("disable_late_binding", 0600, root, xe,
			    &disable_late_binding_fops);

#ifdef CONFIG_DRM_XE_DEBUG_PAGE_SIZE
	/*
	 * Expose a debugfs knob to control user BO page-size allocation:
	 * "none"    - default behavior
	 * "only_2m" - force 2M page allocations
	 * "only_1g" - force 1G page allocations
	 * "mixed"   - select 4K, 64K, 2M, and 1G in round-robin order
	 */
	if (xe_debug_page_size_supported(xe))
		debugfs_create_file("page_size_alloc_mode", 0600, root, xe,
				    &page_size_alloc_mode_fops);
#endif
	/*
	 * Don't expose page reclaim configuration file if not supported by the
	 * hardware initially.
	 */
	if (xe->info.has_page_reclaim_hw_assist)
		debugfs_create_file("page_reclaim_hw_assist", 0600, root, xe,
				    &page_reclaim_hw_assist_fops);

	man = ttm_manager_type(bdev, XE_PL_TT);
	ttm_resource_manager_create_debugfs(man, root, "gtt_mm");

	man = ttm_manager_type(bdev, XE_PL_STOLEN);
	if (man)
		ttm_resource_manager_create_debugfs(man, root, "stolen_mm");

	xe_ttm_vram_debugfs_init(xe, root);

	for_each_tile(tile, xe, tile_id)
		xe_tile_debugfs_register(tile);

	for_each_gt(gt, xe, id)
		xe_gt_debugfs_register(gt);

	xe_pxp_debugfs_register(xe->pxp);

	xe_psmi_debugfs_register(xe);

	xe_fault_inject_debugfs_register(xe, root);

	if (xe->info.has_sysctrl)
		xe_sysctrl_debugfs_register(&xe->sc, root);

	if (IS_SRIOV_PF(xe))
		xe_sriov_pf_debugfs_register(xe, root);
	else if (IS_SRIOV_VF(xe))
		xe_sriov_vf_debugfs_register(xe, root);
}

/*
 * Per-client "bo_numa" file: Report the NUMA node distribution of the
 * system pages backing a single bo.
 *
 * The file implements a request-response protocol: write() takes a GEM
 * handle, valid for the client, and takes a snapshot of the bo's page
 * distribution under the bo's dma_resv lock. Subsequent read()s return
 * that snapshot. Once the snapshot has been completely read, it is
 * discarded and a new handle may be written. Until then, writes return
 * -EBUSY, so that a pending snapshot is never replaced before it is
 * consumed.
 *
 * See xe_bo_print_numa_info() for the snapshot contents.
 */
struct bo_numa_snapshot {
	/* Serializes reads and writes on the open file. */
	struct mutex lock;
	/* The pending formatted snapshot, or NULL if none. */
	char *buf;
	/* Length of the formatted snapshot. */
	size_t len;
};

static int bo_numa_open(struct inode *inode, struct file *f)
{
	struct bo_numa_snapshot *snap;

	snap = kzalloc_obj(*snap, GFP_KERNEL_ACCOUNT);
	if (!snap)
		return -ENOMEM;

	mutex_init(&snap->lock);
	f->private_data = snap;

	return nonseekable_open(inode, f);
}

static int bo_numa_release(struct inode *inode, struct file *f)
{
	struct bo_numa_snapshot *snap = f->private_data;

	kvfree(snap->buf);
	mutex_destroy(&snap->lock);
	kfree(snap);

	return 0;
}

static ssize_t bo_numa_read(struct file *f, char __user *ubuf, size_t size,
			    loff_t *pos)
{
	struct bo_numa_snapshot *snap = f->private_data;
	ssize_t ret = 0;

	mutex_lock(&snap->lock);
	if (snap->buf) {
		ret = simple_read_from_buffer(ubuf, size, pos, snap->buf,
					      snap->len);
		if (*pos >= snap->len) {
			kvfree(snap->buf);
			snap->buf = NULL;
		}
	}
	mutex_unlock(&snap->lock);

	return ret;
}

static ssize_t bo_numa_write(struct file *f, const char __user *ubuf,
			     size_t size, loff_t *pos)
{
	struct drm_file *file = file_inode(f)->i_private;
	struct bo_numa_snapshot *snap = f->private_data;
	struct drm_print_iterator iter;
	struct drm_printer p;
	size_t bufsize = PAGE_SIZE / 2;
	char *buf = NULL;
	u32 handle;
	int ret;

	ret = kstrtou32_from_user(ubuf, size, 0, &handle);
	if (ret)
		return ret;

	ret = mutex_lock_interruptible(&snap->lock);
	if (ret)
		return ret;

	if (snap->buf) {
		ret = -EBUSY;
		goto out_unlock;
	}

	/*
	 * Retry with a larger buffer until the snapshot fits. The coredump
	 * printer is used as a generic bounded buffer printer, and reports
	 * when its buffer is full.
	 */
	do {
		kvfree(buf);
		bufsize *= 2;
		buf = kvzalloc(bufsize, GFP_KERNEL_ACCOUNT);
		if (!buf) {
			ret = -ENOMEM;
			goto out_unlock;
		}

		iter = (struct drm_print_iterator) {
			.data = buf,
			.remain = bufsize,
		};
		p = drm_coredump_printer(&iter);
		ret = xe_bo_print_numa_info(file, handle, &p);
		if (ret)
			goto out_free;
	} while (drm_coredump_printer_is_full(&p));

	snap->buf = buf;
	snap->len = bufsize - iter.remain;
	*pos = 0;
	buf = NULL;

out_free:
	kvfree(buf);
out_unlock:
	mutex_unlock(&snap->lock);

	return ret ?: size;
}

static const struct file_operations bo_numa_fops = {
	.owner = THIS_MODULE,
	.open = bo_numa_open,
	.release = bo_numa_release,
	.read = bo_numa_read,
	.write = bo_numa_write,
};

/**
 * xe_debugfs_client_add() - Add xe-specific per-client debugfs files
 * @file: The drm_file of the client.
 *
 * Populate the drm core per-client debugfs directory with xe-specific
 * files. The files are removed by the drm core together with the
 * directory when @file is released.
 */
void xe_debugfs_client_add(struct drm_file *file)
{
	if (IS_ERR_OR_NULL(file->debugfs_client))
		return;

	debugfs_create_file("bo_numa", 0600, file->debugfs_client, file,
			    &bo_numa_fops);
}
