// SPDX-License-Identifier: GPL-2.0
/*
 * DAMON sysfs Interface
 */

#include <linux/sched.h>
#include <linux/slab.h>

#include "sysfs-common.h"

/*
 * init region directory
 */

struct damon_sysfs_region {
	struct kobject kobj;
	struct damon_addr_range ar;
};

static struct damon_sysfs_region *damon_sysfs_region_alloc(void)
{
	return kzalloc_obj(struct damon_sysfs_region);
}

static ssize_t start_show(struct kobject *kobj, struct kobj_attribute *attr,
		char *buf)
{
	struct damon_sysfs_region *region = container_of(kobj,
			struct damon_sysfs_region, kobj);

	return sysfs_emit(buf, "%lu\n", region->ar.start);
}

static ssize_t start_store(struct kobject *kobj, struct kobj_attribute *attr,
		const char *buf, size_t count)
{
	struct damon_sysfs_region *region = container_of(kobj,
			struct damon_sysfs_region, kobj);
	int err = kstrtoul(buf, 0, &region->ar.start);

	return err ? err : count;
}

static ssize_t end_show(struct kobject *kobj, struct kobj_attribute *attr,
		char *buf)
{
	struct damon_sysfs_region *region = container_of(kobj,
			struct damon_sysfs_region, kobj);

	return sysfs_emit(buf, "%lu\n", region->ar.end);
}

static ssize_t end_store(struct kobject *kobj, struct kobj_attribute *attr,
		const char *buf, size_t count)
{
	struct damon_sysfs_region *region = container_of(kobj,
			struct damon_sysfs_region, kobj);
	int err = kstrtoul(buf, 0, &region->ar.end);

	return err ? err : count;
}

static void damon_sysfs_region_release(struct kobject *kobj)
{
	kfree(container_of(kobj, struct damon_sysfs_region, kobj));
}

static struct kobj_attribute damon_sysfs_region_start_attr =
		__ATTR_RW_MODE(start, 0600);

static struct kobj_attribute damon_sysfs_region_end_attr =
		__ATTR_RW_MODE(end, 0600);

static struct attribute *damon_sysfs_region_attrs[] = {
	&damon_sysfs_region_start_attr.attr,
	&damon_sysfs_region_end_attr.attr,
	NULL,
};
ATTRIBUTE_GROUPS(damon_sysfs_region);

static const struct kobj_type damon_sysfs_region_ktype = {
	.release = damon_sysfs_region_release,
	.sysfs_ops = &kobj_sysfs_ops,
	.default_groups = damon_sysfs_region_groups,
};

/*
 * init_regions directory
 */

struct damon_sysfs_regions {
	struct kobject kobj;
	struct damon_sysfs_region **regions_arr;
	int nr;
};

static struct damon_sysfs_regions *damon_sysfs_regions_alloc(void)
{
	return kzalloc_obj(struct damon_sysfs_regions);
}

static void damon_sysfs_regions_rm_dirs(struct damon_sysfs_regions *regions)
{
	struct damon_sysfs_region **regions_arr = regions->regions_arr;
	int i;

	for (i = 0; i < regions->nr; i++) {
		kobject_del(&regions_arr[i]->kobj);
		kobject_put(&regions_arr[i]->kobj);
	}
	regions->nr = 0;
	kfree(regions_arr);
	regions->regions_arr = NULL;
}

static int damon_sysfs_regions_add_dirs(struct damon_sysfs_regions *regions,
		int nr_regions)
{
	struct damon_sysfs_region **regions_arr, *region;
	int err, i;

	damon_sysfs_regions_rm_dirs(regions);
	if (!nr_regions)
		return 0;

	regions_arr = kmalloc_objs(*regions_arr, nr_regions,
				   GFP_KERNEL | __GFP_NOWARN);
	if (!regions_arr)
		return -ENOMEM;
	regions->regions_arr = regions_arr;

	for (i = 0; i < nr_regions; i++) {
		region = damon_sysfs_region_alloc();
		if (!region) {
			damon_sysfs_regions_rm_dirs(regions);
			return -ENOMEM;
		}

		err = kobject_init_and_add(&region->kobj,
				&damon_sysfs_region_ktype, &regions->kobj,
				"%d", i);
		if (err) {
			kobject_put(&region->kobj);
			damon_sysfs_regions_rm_dirs(regions);
			return err;
		}

		regions_arr[i] = region;
		regions->nr++;
	}
	return 0;
}

static ssize_t nr_regions_show(struct kobject *kobj,
		struct kobj_attribute *attr, char *buf)
{
	struct damon_sysfs_regions *regions = container_of(kobj,
			struct damon_sysfs_regions, kobj);

	return sysfs_emit(buf, "%d\n", regions->nr);
}

static ssize_t nr_regions_store(struct kobject *kobj,
		struct kobj_attribute *attr, const char *buf, size_t count)
{
	struct damon_sysfs_regions *regions;
	int nr, err = kstrtoint(buf, 0, &nr);

	if (err)
		return err;
	if (nr < 0)
		return -EINVAL;

	regions = container_of(kobj, struct damon_sysfs_regions, kobj);

	if (!mutex_trylock(&damon_sysfs_lock))
		return -EBUSY;
	err = damon_sysfs_regions_add_dirs(regions, nr);
	mutex_unlock(&damon_sysfs_lock);
	if (err)
		return err;

	return count;
}

static void damon_sysfs_regions_release(struct kobject *kobj)
{
	kfree(container_of(kobj, struct damon_sysfs_regions, kobj));
}

static struct kobj_attribute damon_sysfs_regions_nr_attr =
		__ATTR_RW_MODE(nr_regions, 0600);

static struct attribute *damon_sysfs_regions_attrs[] = {
	&damon_sysfs_regions_nr_attr.attr,
	NULL,
};
ATTRIBUTE_GROUPS(damon_sysfs_regions);

static const struct kobj_type damon_sysfs_regions_ktype = {
	.release = damon_sysfs_regions_release,
	.sysfs_ops = &kobj_sysfs_ops,
	.default_groups = damon_sysfs_regions_groups,
};

/*
 * target directory
 */

struct damon_sysfs_target {
	struct kobject kobj;
	struct damon_sysfs_regions *regions;
	int pid;
	bool obsolete;
};

static struct damon_sysfs_target *damon_sysfs_target_alloc(void)
{
	return kzalloc_obj(struct damon_sysfs_target);
}

static int damon_sysfs_target_add_dirs(struct damon_sysfs_target *target)
{
	struct damon_sysfs_regions *regions = damon_sysfs_regions_alloc();
	int err;

	if (!regions)
		return -ENOMEM;

	err = kobject_init_and_add(&regions->kobj, &damon_sysfs_regions_ktype,
			&target->kobj, "regions");
	if (err)
		kobject_put(&regions->kobj);
	else
		target->regions = regions;
	return err;
}

static void damon_sysfs_target_rm_dirs(struct damon_sysfs_target *target)
{
	damon_sysfs_regions_rm_dirs(target->regions);
	kobject_put(&target->regions->kobj);
}

static ssize_t pid_target_show(struct kobject *kobj,
		struct kobj_attribute *attr, char *buf)
{
	struct damon_sysfs_target *target = container_of(kobj,
			struct damon_sysfs_target, kobj);

	return sysfs_emit(buf, "%d\n", target->pid);
}

static ssize_t pid_target_store(struct kobject *kobj,
		struct kobj_attribute *attr, const char *buf, size_t count)
{
	struct damon_sysfs_target *target = container_of(kobj,
			struct damon_sysfs_target, kobj);
	int err = kstrtoint(buf, 0, &target->pid);

	if (err)
		return -EINVAL;
	return count;
}

static ssize_t obsolete_target_show(struct kobject *kobj,
		struct kobj_attribute *attr, char *buf)
{
	struct damon_sysfs_target *target = container_of(kobj,
			struct damon_sysfs_target, kobj);

	return sysfs_emit(buf, "%c\n", target->obsolete ? 'Y' : 'N');
}

static ssize_t obsolete_target_store(struct kobject *kobj,
		struct kobj_attribute *attr, const char *buf, size_t count)
{
	struct damon_sysfs_target *target = container_of(kobj,
			struct damon_sysfs_target, kobj);
	bool obsolete;
	int err = kstrtobool(buf, &obsolete);

	if (err)
		return err;
	target->obsolete = obsolete;
	return count;
}

static void damon_sysfs_target_release(struct kobject *kobj)
{
	kfree(container_of(kobj, struct damon_sysfs_target, kobj));
}

static struct kobj_attribute damon_sysfs_target_pid_attr =
		__ATTR_RW_MODE(pid_target, 0600);

static struct kobj_attribute damon_sysfs_target_obsolete_attr =
		__ATTR_RW_MODE(obsolete_target, 0600);

static struct attribute *damon_sysfs_target_attrs[] = {
	&damon_sysfs_target_pid_attr.attr,
	&damon_sysfs_target_obsolete_attr.attr,
	NULL,
};
ATTRIBUTE_GROUPS(damon_sysfs_target);

static const struct kobj_type damon_sysfs_target_ktype = {
	.release = damon_sysfs_target_release,
	.sysfs_ops = &kobj_sysfs_ops,
	.default_groups = damon_sysfs_target_groups,
};

/*
 * targets directory
 */

struct damon_sysfs_targets {
	struct kobject kobj;
	struct damon_sysfs_target **targets_arr;
	int nr;
};

static struct damon_sysfs_targets *damon_sysfs_targets_alloc(void)
{
	return kzalloc_obj(struct damon_sysfs_targets);
}

static void damon_sysfs_targets_rm_dirs(struct damon_sysfs_targets *targets)
{
	struct damon_sysfs_target **targets_arr = targets->targets_arr;
	int i;

	for (i = 0; i < targets->nr; i++) {
		damon_sysfs_target_rm_dirs(targets_arr[i]);
		kobject_del(&targets_arr[i]->kobj);
		kobject_put(&targets_arr[i]->kobj);
	}
	targets->nr = 0;
	kfree(targets_arr);
	targets->targets_arr = NULL;
}

static int damon_sysfs_targets_add_dirs(struct damon_sysfs_targets *targets,
		int nr_targets)
{
	struct damon_sysfs_target **targets_arr, *target;
	int err, i;

	damon_sysfs_targets_rm_dirs(targets);
	if (!nr_targets)
		return 0;

	targets_arr = kmalloc_objs(*targets_arr, nr_targets,
				   GFP_KERNEL | __GFP_NOWARN);
	if (!targets_arr)
		return -ENOMEM;
	targets->targets_arr = targets_arr;

	for (i = 0; i < nr_targets; i++) {
		target = damon_sysfs_target_alloc();
		if (!target) {
			damon_sysfs_targets_rm_dirs(targets);
			return -ENOMEM;
		}

		err = kobject_init_and_add(&target->kobj,
				&damon_sysfs_target_ktype, &targets->kobj,
				"%d", i);
		if (err)
			goto out;

		err = damon_sysfs_target_add_dirs(target);
		if (err)
			goto del_out;

		targets_arr[i] = target;
		targets->nr++;
	}
	return 0;

del_out:
	kobject_del(&target->kobj);
out:
	damon_sysfs_targets_rm_dirs(targets);
	kobject_put(&target->kobj);
	return err;
}

static ssize_t nr_targets_show(struct kobject *kobj,
		struct kobj_attribute *attr, char *buf)
{
	struct damon_sysfs_targets *targets = container_of(kobj,
			struct damon_sysfs_targets, kobj);

	return sysfs_emit(buf, "%d\n", targets->nr);
}

static ssize_t nr_targets_store(struct kobject *kobj,
		struct kobj_attribute *attr, const char *buf, size_t count)
{
	struct damon_sysfs_targets *targets;
	int nr, err = kstrtoint(buf, 0, &nr);

	if (err)
		return err;
	if (nr < 0)
		return -EINVAL;

	targets = container_of(kobj, struct damon_sysfs_targets, kobj);

	if (!mutex_trylock(&damon_sysfs_lock))
		return -EBUSY;
	err = damon_sysfs_targets_add_dirs(targets, nr);
	mutex_unlock(&damon_sysfs_lock);
	if (err)
		return err;

	return count;
}

static void damon_sysfs_targets_release(struct kobject *kobj)
{
	kfree(container_of(kobj, struct damon_sysfs_targets, kobj));
}

static struct kobj_attribute damon_sysfs_targets_nr_attr =
		__ATTR_RW_MODE(nr_targets, 0600);

static struct attribute *damon_sysfs_targets_attrs[] = {
	&damon_sysfs_targets_nr_attr.attr,
	NULL,
};
ATTRIBUTE_GROUPS(damon_sysfs_targets);

static const struct kobj_type damon_sysfs_targets_ktype = {
	.release = damon_sysfs_targets_release,
	.sysfs_ops = &kobj_sysfs_ops,
	.default_groups = damon_sysfs_targets_groups,
};

/*
 * intervals goal directory
 */

struct damon_sysfs_intervals_goal {
	struct kobject kobj;
	unsigned long access_bp;
	unsigned long aggrs;
	unsigned long min_sample_us;
	unsigned long max_sample_us;
};

static struct damon_sysfs_intervals_goal *damon_sysfs_intervals_goal_alloc(
		unsigned long access_bp, unsigned long aggrs,
		unsigned long min_sample_us, unsigned long max_sample_us)
{
	struct damon_sysfs_intervals_goal *goal = kmalloc_obj(*goal);

	if (!goal)
		return NULL;

	goal->kobj = (struct kobject){};
	goal->access_bp = access_bp;
	goal->aggrs = aggrs;
	goal->min_sample_us = min_sample_us;
	goal->max_sample_us = max_sample_us;
	return goal;
}

static ssize_t access_bp_show(struct kobject *kobj,
		struct kobj_attribute *attr, char *buf)
{
	struct damon_sysfs_intervals_goal *goal = container_of(kobj,
			struct damon_sysfs_intervals_goal, kobj);

	return sysfs_emit(buf, "%lu\n", goal->access_bp);
}

static ssize_t access_bp_store(struct kobject *kobj,
		struct kobj_attribute *attr, const char *buf, size_t count)
{
	struct damon_sysfs_intervals_goal *goal = container_of(kobj,
			struct damon_sysfs_intervals_goal, kobj);
	unsigned long nr;
	int err = kstrtoul(buf, 0, &nr);

	if (err)
		return err;

	goal->access_bp = nr;
	return count;
}

static ssize_t aggrs_show(struct kobject *kobj,
		struct kobj_attribute *attr, char *buf)
{
	struct damon_sysfs_intervals_goal *goal = container_of(kobj,
			struct damon_sysfs_intervals_goal, kobj);

	return sysfs_emit(buf, "%lu\n", goal->aggrs);
}

static ssize_t aggrs_store(struct kobject *kobj,
		struct kobj_attribute *attr, const char *buf, size_t count)
{
	struct damon_sysfs_intervals_goal *goal = container_of(kobj,
			struct damon_sysfs_intervals_goal, kobj);
	unsigned long nr;
	int err = kstrtoul(buf, 0, &nr);

	if (err)
		return err;

	goal->aggrs = nr;
	return count;
}

static ssize_t min_sample_us_show(struct kobject *kobj,
		struct kobj_attribute *attr, char *buf)
{
	struct damon_sysfs_intervals_goal *goal = container_of(kobj,
			struct damon_sysfs_intervals_goal, kobj);

	return sysfs_emit(buf, "%lu\n", goal->min_sample_us);
}

static ssize_t min_sample_us_store(struct kobject *kobj,
		struct kobj_attribute *attr, const char *buf, size_t count)
{
	struct damon_sysfs_intervals_goal *goal = container_of(kobj,
			struct damon_sysfs_intervals_goal, kobj);
	unsigned long nr;
	int err = kstrtoul(buf, 0, &nr);

	if (err)
		return err;

	goal->min_sample_us = nr;
	return count;
}

static ssize_t max_sample_us_show(struct kobject *kobj,
		struct kobj_attribute *attr, char *buf)
{
	struct damon_sysfs_intervals_goal *goal = container_of(kobj,
			struct damon_sysfs_intervals_goal, kobj);

	return sysfs_emit(buf, "%lu\n", goal->max_sample_us);
}

static ssize_t max_sample_us_store(struct kobject *kobj,
		struct kobj_attribute *attr, const char *buf, size_t count)
{
	struct damon_sysfs_intervals_goal *goal = container_of(kobj,
			struct damon_sysfs_intervals_goal, kobj);
	unsigned long nr;
	int err = kstrtoul(buf, 0, &nr);

	if (err)
		return err;

	goal->max_sample_us = nr;
	return count;
}

static void damon_sysfs_intervals_goal_release(struct kobject *kobj)
{
	kfree(container_of(kobj, struct damon_sysfs_intervals_goal, kobj));
}

static struct kobj_attribute damon_sysfs_intervals_goal_access_bp_attr =
		__ATTR_RW_MODE(access_bp, 0600);

static struct kobj_attribute damon_sysfs_intervals_goal_aggrs_attr =
		__ATTR_RW_MODE(aggrs, 0600);

static struct kobj_attribute damon_sysfs_intervals_goal_min_sample_us_attr =
		__ATTR_RW_MODE(min_sample_us, 0600);

static struct kobj_attribute damon_sysfs_intervals_goal_max_sample_us_attr =
		__ATTR_RW_MODE(max_sample_us, 0600);

static struct attribute *damon_sysfs_intervals_goal_attrs[] = {
	&damon_sysfs_intervals_goal_access_bp_attr.attr,
	&damon_sysfs_intervals_goal_aggrs_attr.attr,
	&damon_sysfs_intervals_goal_min_sample_us_attr.attr,
	&damon_sysfs_intervals_goal_max_sample_us_attr.attr,
	NULL,
};
ATTRIBUTE_GROUPS(damon_sysfs_intervals_goal);

static const struct kobj_type damon_sysfs_intervals_goal_ktype = {
	.release = damon_sysfs_intervals_goal_release,
	.sysfs_ops = &kobj_sysfs_ops,
	.default_groups = damon_sysfs_intervals_goal_groups,
};

/*
 * intervals directory
 */

struct damon_sysfs_intervals {
	struct kobject kobj;
	unsigned long sample_us;
	unsigned long aggr_us;
	unsigned long update_us;
	struct damon_sysfs_intervals_goal *intervals_goal;
};

static struct damon_sysfs_intervals *damon_sysfs_intervals_alloc(
		unsigned long sample_us, unsigned long aggr_us,
		unsigned long update_us)
{
	struct damon_sysfs_intervals *intervals = kmalloc_obj(*intervals);

	if (!intervals)
		return NULL;

	intervals->kobj = (struct kobject){};
	intervals->sample_us = sample_us;
	intervals->aggr_us = aggr_us;
	intervals->update_us = update_us;
	return intervals;
}

static int damon_sysfs_intervals_add_dirs(struct damon_sysfs_intervals *intervals)
{
	struct damon_sysfs_intervals_goal *goal;
	int err;

	goal = damon_sysfs_intervals_goal_alloc(0, 0, 0, 0);
	if (!goal)
		return -ENOMEM;

	err = kobject_init_and_add(&goal->kobj,
			&damon_sysfs_intervals_goal_ktype, &intervals->kobj,
			"intervals_goal");
	if (err) {
		kobject_put(&goal->kobj);
		intervals->intervals_goal = NULL;
		return err;
	}
	intervals->intervals_goal = goal;
	return 0;
}

static void damon_sysfs_intervals_rm_dirs(struct damon_sysfs_intervals *intervals)
{
	kobject_put(&intervals->intervals_goal->kobj);
}

static ssize_t sample_us_show(struct kobject *kobj,
		struct kobj_attribute *attr, char *buf)
{
	struct damon_sysfs_intervals *intervals = container_of(kobj,
			struct damon_sysfs_intervals, kobj);

	return sysfs_emit(buf, "%lu\n", intervals->sample_us);
}

static ssize_t sample_us_store(struct kobject *kobj,
		struct kobj_attribute *attr, const char *buf, size_t count)
{
	struct damon_sysfs_intervals *intervals = container_of(kobj,
			struct damon_sysfs_intervals, kobj);
	unsigned long us;
	int err = kstrtoul(buf, 0, &us);

	if (err)
		return err;

	intervals->sample_us = us;
	return count;
}

static ssize_t aggr_us_show(struct kobject *kobj, struct kobj_attribute *attr,
		char *buf)
{
	struct damon_sysfs_intervals *intervals = container_of(kobj,
			struct damon_sysfs_intervals, kobj);

	return sysfs_emit(buf, "%lu\n", intervals->aggr_us);
}

static ssize_t aggr_us_store(struct kobject *kobj, struct kobj_attribute *attr,
		const char *buf, size_t count)
{
	struct damon_sysfs_intervals *intervals = container_of(kobj,
			struct damon_sysfs_intervals, kobj);
	unsigned long us;
	int err = kstrtoul(buf, 0, &us);

	if (err)
		return err;

	intervals->aggr_us = us;
	return count;
}

static ssize_t update_us_show(struct kobject *kobj,
		struct kobj_attribute *attr, char *buf)
{
	struct damon_sysfs_intervals *intervals = container_of(kobj,
			struct damon_sysfs_intervals, kobj);

	return sysfs_emit(buf, "%lu\n", intervals->update_us);
}

static ssize_t update_us_store(struct kobject *kobj,
		struct kobj_attribute *attr, const char *buf, size_t count)
{
	struct damon_sysfs_intervals *intervals = container_of(kobj,
			struct damon_sysfs_intervals, kobj);
	unsigned long us;
	int err = kstrtoul(buf, 0, &us);

	if (err)
		return err;

	intervals->update_us = us;
	return count;
}

static void damon_sysfs_intervals_release(struct kobject *kobj)
{
	kfree(container_of(kobj, struct damon_sysfs_intervals, kobj));
}

static struct kobj_attribute damon_sysfs_intervals_sample_us_attr =
		__ATTR_RW_MODE(sample_us, 0600);

static struct kobj_attribute damon_sysfs_intervals_aggr_us_attr =
		__ATTR_RW_MODE(aggr_us, 0600);

static struct kobj_attribute damon_sysfs_intervals_update_us_attr =
		__ATTR_RW_MODE(update_us, 0600);

static struct attribute *damon_sysfs_intervals_attrs[] = {
	&damon_sysfs_intervals_sample_us_attr.attr,
	&damon_sysfs_intervals_aggr_us_attr.attr,
	&damon_sysfs_intervals_update_us_attr.attr,
	NULL,
};
ATTRIBUTE_GROUPS(damon_sysfs_intervals);

static const struct kobj_type damon_sysfs_intervals_ktype = {
	.release = damon_sysfs_intervals_release,
	.sysfs_ops = &kobj_sysfs_ops,
	.default_groups = damon_sysfs_intervals_groups,
};

/*
 * prep directory
 */

struct damon_sysfs_prep {
	struct kobject kobj;
	enum damon_prep_action action;
};

static struct damon_sysfs_prep *damon_sysfs_prep_alloc(void)
{
	struct damon_sysfs_prep *prep;

	prep = kzalloc_obj(struct damon_sysfs_prep);
	if (!prep)
		return prep;
	prep->action = DAMON_PREP_SET_PGIDLE;
	return prep;
}

struct damon_sysfs_prep_action_name {
	const enum damon_prep_action action;
	const char *name;
};

static const struct damon_sysfs_prep_action_name
damon_sysfs_prep_action_names[] = {
	{
		.action = DAMON_PREP_SET_PGIDLE,
		.name = "set_pgidle",
	},
};

static ssize_t prep_action_show(struct kobject *kobj,
		struct kobj_attribute *attr, char *buf)
{
	struct damon_sysfs_prep *prep = container_of(kobj,
			struct damon_sysfs_prep, kobj);
	int i;

	for (i = 0; i < ARRAY_SIZE(damon_sysfs_prep_action_names); i++) {
		const struct damon_sysfs_prep_action_name *action_name;

		action_name = &damon_sysfs_prep_action_names[i];
		if (action_name->action == prep->action)
			return sysfs_emit(buf, "%s\n", action_name->name);
	}
	return -EINVAL;
}

static ssize_t prep_action_store(struct kobject *kobj,
		struct kobj_attribute *attr, const char *buf, size_t count)
{
	struct damon_sysfs_prep *prep = container_of(kobj,
			struct damon_sysfs_prep, kobj);
	ssize_t ret = -EINVAL;
	int i;

	for (i = 0; i < ARRAY_SIZE(damon_sysfs_prep_action_names); i++) {
		const struct damon_sysfs_prep_action_name *action_name;

		action_name = &damon_sysfs_prep_action_names[i];
		if (sysfs_streq(buf, action_name->name)) {
			if (!mutex_trylock(&damon_sysfs_lock))
				return -EBUSY;
			prep->action = action_name->action;
			mutex_unlock(&damon_sysfs_lock);
			ret = count;
			break;
		}
	}
	return ret;
}

static void damon_sysfs_prep_release(struct kobject *kobj)
{
	struct damon_sysfs_prep *prep = container_of(kobj,
			struct damon_sysfs_prep, kobj);

	kfree(prep);
}

static struct kobj_attribute damon_sysfs_prep_prep_action_attr =
		__ATTR_RW_MODE(prep_action, 0600);

static struct attribute *damon_sysfs_prep_attrs[] = {
	&damon_sysfs_prep_prep_action_attr.attr,
	NULL,
};
ATTRIBUTE_GROUPS(damon_sysfs_prep);

static const struct kobj_type damon_sysfs_prep_ktype = {
	.release = damon_sysfs_prep_release,
	.sysfs_ops = &kobj_sysfs_ops,
	.default_groups = damon_sysfs_prep_groups,
};

/*
 * preps directory
 */

struct damon_sysfs_preps {
	struct kobject kobj;
	struct damon_sysfs_prep **preps_arr;
	int nr;
};

static struct damon_sysfs_preps *damon_sysfs_preps_alloc(void)
{
	return kzalloc_obj(struct damon_sysfs_preps);
}

static void damon_sysfs_preps_rm_dirs(struct damon_sysfs_preps *preps)
{
	struct damon_sysfs_prep **preps_arr = preps->preps_arr;
	int i;

	for (i = 0; i < preps->nr; i++) {
		kobject_del(&preps_arr[i]->kobj);
		kobject_put(&preps_arr[i]->kobj);
	}
	preps->nr = 0;
	kfree(preps_arr);
	preps->preps_arr = NULL;
}

static int damon_sysfs_preps_add_dirs(struct damon_sysfs_preps *preps,
		int nr_preps)
{
	struct damon_sysfs_prep **preps_arr, *prep;
	int err, i;

	damon_sysfs_preps_rm_dirs(preps);
	if (!nr_preps)
		return 0;

	preps_arr = kmalloc_objs(*preps_arr, nr_preps,
				   GFP_KERNEL | __GFP_NOWARN);
	if (!preps_arr)
		return -ENOMEM;
	preps->preps_arr = preps_arr;

	for (i = 0; i < nr_preps; i++) {
		prep = damon_sysfs_prep_alloc();
		if (!prep) {
			damon_sysfs_preps_rm_dirs(preps);
			return -ENOMEM;
		}

		err = kobject_init_and_add(&prep->kobj,
				&damon_sysfs_prep_ktype, &preps->kobj, "%d",
				i);
		if (err) {
			kobject_put(&prep->kobj);
			damon_sysfs_preps_rm_dirs(preps);
			return err;
		}

		preps_arr[i] = prep;
		preps->nr++;
	}
	return 0;
}

static ssize_t nr_preps_show(struct kobject *kobj, struct kobj_attribute *attr,
		char *buf)
{
	struct damon_sysfs_preps *preps = container_of(kobj,
			struct damon_sysfs_preps, kobj);

	return sysfs_emit(buf, "%d\n", preps->nr);
}

static ssize_t nr_preps_store(struct kobject *kobj,
		struct kobj_attribute *attr, const char *buf, size_t count)
{
	struct damon_sysfs_preps *preps;
	int nr, err = kstrtoint(buf, 0, &nr);

	if (err)
		return err;
	if (nr < 0)
		return -EINVAL;

	preps = container_of(kobj, struct damon_sysfs_preps, kobj);

	if (!mutex_trylock(&damon_sysfs_lock))
		return -EBUSY;
	err = damon_sysfs_preps_add_dirs(preps, nr);
	mutex_unlock(&damon_sysfs_lock);
	if (err)
		return err;

	return count;
}

static void damon_sysfs_preps_release(struct kobject *kobj)
{
	kfree(container_of(kobj, struct damon_sysfs_preps, kobj));
}

static struct kobj_attribute damon_sysfs_preps_nr_attr =
		__ATTR_RW_MODE(nr_preps, 0600);

static struct attribute *damon_sysfs_preps_attrs[] = {
	&damon_sysfs_preps_nr_attr.attr,
	NULL,
};
ATTRIBUTE_GROUPS(damon_sysfs_preps);

static const struct kobj_type damon_sysfs_preps_ktype = {
	.release = damon_sysfs_preps_release,
	.sysfs_ops = &kobj_sysfs_ops,
	.default_groups = damon_sysfs_preps_groups,
};

/*
 * filter directory
 */

struct damon_sysfs_filter {
	struct kobject kobj;
	enum damon_filter_type type;
	bool matching;
	bool allow;
	char *path;
	unsigned long range_min;
	unsigned long range_max;
	enum damon_report_type report_type;
};

static struct damon_sysfs_filter *damon_sysfs_filter_alloc(void)
{
	return kzalloc_obj(struct damon_sysfs_filter);
}

struct damon_sysfs_filter_type_name {
	enum damon_filter_type type;
	char *name;
};

static const struct damon_sysfs_filter_type_name
damon_sysfs_filter_type_names[] = {
	{
		.type = DAMON_FILTER_TYPE_ANON,
		.name = "anon",
	},
	{
		.type = DAMON_FILTER_TYPE_MEMCG,
		.name = "memcg",
	},
	{
		.type = DAMON_FILTER_TYPE_PGIDLE_UNSET,
		.name = "pgidle_unset",
	},
	{
		.type = DAMON_FILTER_TYPE_PGIDLE_SET,
		.name = "pgidle_set",
	},
	{
		.type = DAMON_FILTER_TYPE_HUGEPAGE_SIZE,
		.name = "hugepage_size",
	},
	{
		.type = DAMON_FILTER_TYPE_ACTIVE,
		.name = "active",
	},
	{
		.type = DAMON_FILTER_TYPE_REPORT_MADE,
		.name = "report_made",
	},
};

static ssize_t type_show(struct kobject *kobj,
		struct kobj_attribute *attr, char *buf)
{
	struct damon_sysfs_filter *filter = container_of(kobj,
			struct damon_sysfs_filter, kobj);
	int i;

	for (i = 0; i < ARRAY_SIZE(damon_sysfs_filter_type_names); i++) {
		const struct damon_sysfs_filter_type_name *type_name;

		type_name = &damon_sysfs_filter_type_names[i];
		if (type_name->type == filter->type)
			return sysfs_emit(buf, "%s\n", type_name->name);
	}
	return -EINVAL;
}

static ssize_t type_store(struct kobject *kobj,
		struct kobj_attribute *attr, const char *buf, size_t count)
{
	struct damon_sysfs_filter *filter = container_of(kobj,
			struct damon_sysfs_filter, kobj);
	ssize_t ret = -EINVAL;
	int i;

	for (i = 0; i < ARRAY_SIZE(damon_sysfs_filter_type_names); i++) {
		const struct damon_sysfs_filter_type_name *type_name;

		type_name = &damon_sysfs_filter_type_names[i];
		if (sysfs_streq(buf, type_name->name)) {
			filter->type = type_name->type;
			ret = count;
			break;
		}
	}
	return ret;
}

static ssize_t matching_show(struct kobject *kobj,
		struct kobj_attribute *attr, char *buf)
{
	struct damon_sysfs_filter *filter = container_of(kobj,
			struct damon_sysfs_filter, kobj);

	return sysfs_emit(buf, "%c\n", filter->matching ? 'Y' : 'N');
}

static ssize_t matching_store(struct kobject *kobj,
		struct kobj_attribute *attr, const char *buf, size_t count)
{
	struct damon_sysfs_filter *filter = container_of(kobj,
			struct damon_sysfs_filter, kobj);
	bool matching;
	int err = kstrtobool(buf, &matching);

	if (err)
		return err;

	filter->matching = matching;
	return count;
}

static ssize_t allow_show(struct kobject *kobj,
		struct kobj_attribute *attr, char *buf)
{
	struct damon_sysfs_filter *filter = container_of(kobj,
			struct damon_sysfs_filter, kobj);

	return sysfs_emit(buf, "%c\n", filter->allow ? 'Y' : 'N');
}

static ssize_t allow_store(struct kobject *kobj,
		struct kobj_attribute *attr, const char *buf, size_t count)
{
	struct damon_sysfs_filter *filter = container_of(kobj,
			struct damon_sysfs_filter, kobj);
	bool allow;
	int err = kstrtobool(buf, &allow);

	if (err)
		return err;

	filter->allow = allow;
	return count;
}

static ssize_t path_show(struct kobject *kobj,
		struct kobj_attribute *attr, char *buf)
{
	struct damon_sysfs_filter *filter = container_of(kobj,
			struct damon_sysfs_filter, kobj);
	int len;

	if (!mutex_trylock(&damon_sysfs_lock))
		return -EBUSY;
	len = sysfs_emit(buf, "%s\n", filter->path ? filter->path : "");
	mutex_unlock(&damon_sysfs_lock);
	return len;
}

static ssize_t path_store(struct kobject *kobj,
		struct kobj_attribute *attr, const char *buf, size_t count)
{
	struct damon_sysfs_filter *filter = container_of(kobj,
			struct damon_sysfs_filter, kobj);
	char *path = kmalloc_objs(*path, size_add(count, 1));

	if (!path)
		return -ENOMEM;
	strscpy(path, buf, size_add(count, 1));
	if (!mutex_trylock(&damon_sysfs_lock)) {
		kfree(path);
		return -EBUSY;
	}
	kfree(filter->path);
	filter->path = path;
	mutex_unlock(&damon_sysfs_lock);
	return count;
}

static ssize_t min_show(struct kobject *kobj,
		struct kobj_attribute *attr, char *buf)
{
	struct damon_sysfs_filter *filter = container_of(kobj,
			struct damon_sysfs_filter, kobj);

	return sysfs_emit(buf, "%lu\n", filter->range_min);
}

static ssize_t min_store(struct kobject *kobj,
		struct kobj_attribute *attr, const char *buf, size_t count)
{
	struct damon_sysfs_filter *filter = container_of(kobj,
			struct damon_sysfs_filter, kobj);
	int err = kstrtoul(buf, 0, &filter->range_min);

	return err ? err : count;
}

static ssize_t max_show(struct kobject *kobj,
		struct kobj_attribute *attr, char *buf)
{
	struct damon_sysfs_filter *filter = container_of(kobj,
			struct damon_sysfs_filter, kobj);

	return sysfs_emit(buf, "%lu\n", filter->range_max);
}

static ssize_t max_store(struct kobject *kobj,
		struct kobj_attribute *attr, const char *buf, size_t count)
{
	struct damon_sysfs_filter *filter = container_of(kobj,
			struct damon_sysfs_filter, kobj);
	int err = kstrtoul(buf, 0, &filter->range_max);

	return err ? err : count;
}

struct damon_sysfs_report_type_name {
	enum damon_report_type type;
	char *name;
};

static const struct damon_sysfs_report_type_name
damon_sysfs_report_type_names[] = {
	{
		.type = DAMON_REPORT_TYPE_USER_REPORT,
		.name = "user_report",
	},
};

static ssize_t filter_report_type_show(struct kobject *kobj,
		struct kobj_attribute *attr, char *buf)
{
	struct damon_sysfs_filter *filter = container_of(kobj,
			struct damon_sysfs_filter, kobj);
	int i;

	for (i = 0; i < ARRAY_SIZE(damon_sysfs_report_type_names); i++) {
		const struct damon_sysfs_report_type_name *type_name;

		type_name = &damon_sysfs_report_type_names[i];
		if (type_name->type == filter->report_type)
			return sysfs_emit(buf, "%s\n", type_name->name);
	}
	return -EINVAL;
}

static ssize_t filter_report_type_store(struct kobject *kobj,
		struct kobj_attribute *attr, const char *buf, size_t count)
{
	struct damon_sysfs_filter *filter = container_of(kobj,
			struct damon_sysfs_filter, kobj);
	ssize_t ret = -EINVAL;
	int i;

	for (i = 0; i < ARRAY_SIZE(damon_sysfs_report_type_names); i++) {
		const struct damon_sysfs_report_type_name *type_name;

		type_name = &damon_sysfs_report_type_names[i];
		if (sysfs_streq(buf, type_name->name)) {
			filter->report_type = type_name->type;
			ret = count;
			break;
		}
	}
	return ret;
}

static void damon_sysfs_filter_release(struct kobject *kobj)
{
	struct damon_sysfs_filter *filter = container_of(kobj,
			struct damon_sysfs_filter, kobj);

	kfree(filter->path);
	kfree(filter);
}

static struct kobj_attribute damon_sysfs_filter_type_attr =
		__ATTR_RW_MODE(type, 0600);

static struct kobj_attribute damon_sysfs_filter_matching_attr =
		__ATTR_RW_MODE(matching, 0600);

static struct kobj_attribute damon_sysfs_filter_allow_attr =
		__ATTR_RW_MODE(allow, 0600);

static struct kobj_attribute damon_sysfs_filter_path_attr =
		__ATTR_RW_MODE(path, 0600);

static struct kobj_attribute damon_sysfs_filter_min_attr =
		__ATTR_RW_MODE(min, 0600);

static struct kobj_attribute damon_sysfs_filter_max_attr =
		__ATTR_RW_MODE(max, 0600);

static struct kobj_attribute damon_sysfs_filter_filter_report_type_attr =
		__ATTR_RW_MODE(filter_report_type, 0600);

static struct attribute *damon_sysfs_filter_attrs[] = {
	&damon_sysfs_filter_type_attr.attr,
	&damon_sysfs_filter_matching_attr.attr,
	&damon_sysfs_filter_allow_attr.attr,
	&damon_sysfs_filter_path_attr.attr,
	&damon_sysfs_filter_min_attr.attr,
	&damon_sysfs_filter_max_attr.attr,
	&damon_sysfs_filter_filter_report_type_attr.attr,
	NULL,
};
ATTRIBUTE_GROUPS(damon_sysfs_filter);

static const struct kobj_type damon_sysfs_filter_ktype = {
	.release = damon_sysfs_filter_release,
	.sysfs_ops = &kobj_sysfs_ops,
	.default_groups = damon_sysfs_filter_groups,
};

/*
 * filters directory
 */

struct damon_sysfs_filters {
	struct kobject kobj;
	struct damon_sysfs_filter **filters_arr;
	int nr;
};

static struct damon_sysfs_filters *damon_sysfs_filters_alloc(void)
{
	return kzalloc_obj(struct damon_sysfs_filters);
}

static void damon_sysfs_filters_rm_dirs(struct damon_sysfs_filters *filters)
{
	struct damon_sysfs_filter **filters_arr = filters->filters_arr;
	int i;

	for (i = 0; i < filters->nr; i++) {
		kobject_del(&filters_arr[i]->kobj);
		kobject_put(&filters_arr[i]->kobj);
	}
	filters->nr = 0;
	kfree(filters_arr);
	filters->filters_arr = NULL;
}

static int damon_sysfs_filters_add_dirs(
		struct damon_sysfs_filters *filters, int nr_filters)
{
	struct damon_sysfs_filter **filters_arr, *filter;
	int err, i;

	damon_sysfs_filters_rm_dirs(filters);
	if (!nr_filters)
		return 0;

	filters_arr = kmalloc_objs(*filters_arr, nr_filters,
				   GFP_KERNEL | __GFP_NOWARN);
	if (!filters_arr)
		return -ENOMEM;
	filters->filters_arr = filters_arr;

	for (i = 0; i < nr_filters; i++) {
		filter = damon_sysfs_filter_alloc();
		if (!filter) {
			damon_sysfs_filters_rm_dirs(filters);
			return -ENOMEM;
		}

		err = kobject_init_and_add(&filter->kobj,
				&damon_sysfs_filter_ktype, &filters->kobj,
				"%d", i);
		if (err) {
			kobject_put(&filter->kobj);
			damon_sysfs_filters_rm_dirs(filters);
			return err;
		}

		filters_arr[i] = filter;
		filters->nr++;
	}
	return 0;
}

static ssize_t nr_filters_show(struct kobject *kobj,
		struct kobj_attribute *attr, char *buf)
{
	struct damon_sysfs_filters *filters = container_of(kobj,
			struct damon_sysfs_filters, kobj);

	return sysfs_emit(buf, "%d\n", filters->nr);
}

static ssize_t nr_filters_store(struct kobject *kobj,
		struct kobj_attribute *attr, const char *buf, size_t count)
{
	struct damon_sysfs_filters *filters;
	int nr, err = kstrtoint(buf, 0, &nr);

	if (err)
		return err;
	if (nr < 0)
		return -EINVAL;

	filters = container_of(kobj, struct damon_sysfs_filters, kobj);

	if (!mutex_trylock(&damon_sysfs_lock))
		return -EBUSY;
	err = damon_sysfs_filters_add_dirs(filters, nr);
	mutex_unlock(&damon_sysfs_lock);
	if (err)
		return err;

	return count;
}

static void damon_sysfs_filters_release(struct kobject *kobj)
{
	kfree(container_of(kobj, struct damon_sysfs_filters, kobj));
}

static struct kobj_attribute damon_sysfs_filters_nr_attr =
		__ATTR_RW_MODE(nr_filters, 0600);

static struct attribute *damon_sysfs_filters_attrs[] = {
	&damon_sysfs_filters_nr_attr.attr,
	NULL,
};
ATTRIBUTE_GROUPS(damon_sysfs_filters);

static const struct kobj_type damon_sysfs_filters_ktype = {
	.release = damon_sysfs_filters_release,
	.sysfs_ops = &kobj_sysfs_ops,
	.default_groups = damon_sysfs_filters_groups,
};

/*
 * probe directory
 */

struct damon_sysfs_probe {
	struct kobject kobj;
	unsigned int weight;
	struct damon_sysfs_preps *preps;
	struct damon_sysfs_filters *filters;
};

static struct damon_sysfs_probe *damon_sysfs_probe_alloc(void)
{
	return kzalloc_obj(struct damon_sysfs_probe);
}

static int damon_sysfs_probe_add_dirs(struct damon_sysfs_probe *probe)
{
	struct damon_sysfs_preps *preps;
	struct damon_sysfs_filters *filters;
	int err;

	preps = damon_sysfs_preps_alloc();
	if (!preps)
		return -ENOMEM;
	probe->preps = preps;

	err = kobject_init_and_add(&preps->kobj, &damon_sysfs_preps_ktype,
			&probe->kobj, "preps");
	if (err)
		goto put_preps_out;

	filters = damon_sysfs_filters_alloc();
	if (!filters) {
		err = -ENOMEM;
		goto del_preps_out;
	}
	probe->filters = filters;

	err = kobject_init_and_add(&filters->kobj, &damon_sysfs_filters_ktype,
			&probe->kobj, "filters");
	if (err)
		goto put_filters_out;
	return err;

put_filters_out:
	kobject_put(&filters->kobj);
	probe->filters = NULL;
del_preps_out:
	kobject_del(&preps->kobj);
put_preps_out:
	kobject_put(&preps->kobj);
	probe->preps = NULL;
	return err;
}

static void damon_sysfs_probe_rm_dirs(struct damon_sysfs_probe *probe)
{
	if (probe->preps) {
		damon_sysfs_preps_rm_dirs(probe->preps);
		kobject_put(&probe->preps->kobj);
	}
	if (probe->filters) {
		damon_sysfs_filters_rm_dirs(probe->filters);
		kobject_put(&probe->filters->kobj);
	}
}

static ssize_t weight_show(struct kobject *kobj, struct kobj_attribute *attr,
		char *buf)
{
	struct damon_sysfs_probe *probe = container_of(kobj,
			struct damon_sysfs_probe, kobj);

	return sysfs_emit(buf, "%u\n", probe->weight);
}

static ssize_t weight_store(struct kobject *kobj,
		struct kobj_attribute *attr, const char *buf, size_t count)
{
	struct damon_sysfs_probe *probe = container_of(kobj,
			struct damon_sysfs_probe, kobj);
	int err = kstrtouint(buf, 0, &probe->weight);

	return err ? err : count;
}

static void damon_sysfs_probe_release(struct kobject *kobj)
{
	kfree(container_of(kobj, struct damon_sysfs_probe, kobj));
}

static struct kobj_attribute damon_sysfs_probe_weight_attr =
		__ATTR_RW_MODE(weight, 0600);

static struct attribute *damon_sysfs_probe_attrs[] = {
	&damon_sysfs_probe_weight_attr.attr,
	NULL,
};
ATTRIBUTE_GROUPS(damon_sysfs_probe);

static const struct kobj_type damon_sysfs_probe_ktype = {
	.release = damon_sysfs_probe_release,
	.sysfs_ops = &kobj_sysfs_ops,
	.default_groups = damon_sysfs_probe_groups,
};

/*
 * probes directory
 */

struct damon_sysfs_probes {
	struct kobject kobj;
	struct damon_sysfs_probe **probes_arr;
	int nr;
};

static struct damon_sysfs_probes *damon_sysfs_probes_alloc(void)
{
	return kzalloc_obj(struct damon_sysfs_probes);
}

static void damon_sysfs_probes_rm_dirs(
		struct damon_sysfs_probes *probes)
{
	struct damon_sysfs_probe **probes_arr = probes->probes_arr;
	int i;

	for (i = 0; i < probes->nr; i++) {
		damon_sysfs_probe_rm_dirs(probes_arr[i]);
		kobject_del(&probes_arr[i]->kobj);
		kobject_put(&probes_arr[i]->kobj);
	}
	probes->nr = 0;
	kfree(probes_arr);
	probes->probes_arr = NULL;
}

static int damon_sysfs_probes_add_dirs(
		struct damon_sysfs_probes *probes, int nr_probes)
{
	struct damon_sysfs_probe **probes_arr, *probe;
	int err, i;

	damon_sysfs_probes_rm_dirs(probes);
	if (!nr_probes)
		return 0;

	probes_arr = kmalloc_objs(*probes_arr, nr_probes,
				   GFP_KERNEL | __GFP_NOWARN);
	if (!probes_arr)
		return -ENOMEM;
	probes->probes_arr = probes_arr;

	for (i = 0; i < nr_probes; i++) {
		probe = damon_sysfs_probe_alloc();
		if (!probe) {
			damon_sysfs_probes_rm_dirs(probes);
			return -ENOMEM;
		}

		err = kobject_init_and_add(&probe->kobj,
				&damon_sysfs_probe_ktype, &probes->kobj,
				"%d", i);
		if (err) {
			kobject_put(&probe->kobj);
			damon_sysfs_probes_rm_dirs(probes);
			return err;
		}

		err = damon_sysfs_probe_add_dirs(probe);
		if (err) {
			kobject_del(&probe->kobj);
			kobject_put(&probe->kobj);
			damon_sysfs_probes_rm_dirs(probes);
			return err;
		}

		probes_arr[i] = probe;
		probes->nr++;
	}
	return 0;
}

static ssize_t nr_probes_show(struct kobject *kobj,
		struct kobj_attribute *attr, char *buf)
{
	struct damon_sysfs_probes *probes = container_of(kobj,
			struct damon_sysfs_probes, kobj);

	return sysfs_emit(buf, "%d\n", probes->nr);
}

static ssize_t nr_probes_store(struct kobject *kobj,
		struct kobj_attribute *attr, const char *buf, size_t count)
{
	struct damon_sysfs_probes *probes;
	int nr, err = kstrtoint(buf, 0, &nr);

	if (err)
		return err;
	if (nr < 0)
		return -EINVAL;

	probes = container_of(kobj, struct damon_sysfs_probes, kobj);

	if (!mutex_trylock(&damon_sysfs_lock))
		return -EBUSY;
	err = damon_sysfs_probes_add_dirs(probes, nr);
	mutex_unlock(&damon_sysfs_lock);
	if (err)
		return err;

	return count;
}

static void damon_sysfs_probes_release(struct kobject *kobj)
{
	kfree(container_of(kobj, struct damon_sysfs_probes, kobj));
}

static struct kobj_attribute damon_sysfs_probes_nr_probes =
		__ATTR_RW_MODE(nr_probes, 0600);

static struct attribute *damon_sysfs_probes_attrs[] = {
	&damon_sysfs_probes_nr_probes.attr,
	NULL,
};
ATTRIBUTE_GROUPS(damon_sysfs_probes);

static const struct kobj_type damon_sysfs_probes_ktype = {
	.release = damon_sysfs_probes_release,
	.sysfs_ops = &kobj_sysfs_ops,
	.default_groups = damon_sysfs_probes_groups,
};

/*
 * monitoring_attrs directory
 */

struct damon_sysfs_attrs {
	struct kobject kobj;
	struct damon_sysfs_intervals *intervals;
	struct damon_sysfs_ul_range *nr_regions_range;
	struct damon_sysfs_probes *probes;
};

static struct damon_sysfs_attrs *damon_sysfs_attrs_alloc(void)
{
	struct damon_sysfs_attrs *attrs = kmalloc_obj(*attrs);

	if (!attrs)
		return NULL;
	attrs->kobj = (struct kobject){};
	return attrs;
}

static int damon_sysfs_attrs_add_dirs(struct damon_sysfs_attrs *attrs)
{
	struct damon_sysfs_intervals *intervals;
	struct damon_sysfs_ul_range *nr_regions_range;
	struct damon_sysfs_probes *probes;
	int err;

	intervals = damon_sysfs_intervals_alloc(5000, 100000, 60000000);
	if (!intervals)
		return -ENOMEM;

	err = kobject_init_and_add(&intervals->kobj,
			&damon_sysfs_intervals_ktype, &attrs->kobj,
			"intervals");
	if (err)
		goto put_intervals_out;
	err = damon_sysfs_intervals_add_dirs(intervals);
	if (err)
		goto put_intervals_out;
	attrs->intervals = intervals;

	nr_regions_range = damon_sysfs_ul_range_alloc(10, 1000);
	if (!nr_regions_range) {
		err = -ENOMEM;
		goto rmdir_put_intervals_out;
	}

	err = kobject_init_and_add(&nr_regions_range->kobj,
			&damon_sysfs_ul_range_ktype, &attrs->kobj,
			"nr_regions");
	if (err)
		goto put_nr_regions_intervals_out;
	attrs->nr_regions_range = nr_regions_range;

	probes = damon_sysfs_probes_alloc();
	if (!probes) {
		err = -ENOMEM;
		goto put_nr_regions_intervals_out;
	}
	err = kobject_init_and_add(&probes->kobj,
			&damon_sysfs_probes_ktype, &attrs->kobj, "probes");
	if (err)
		goto put_probes_out;
	attrs->probes = probes;
	return 0;

put_probes_out:
	kobject_put(&probes->kobj);
	attrs->probes = NULL;
put_nr_regions_intervals_out:
	kobject_put(&nr_regions_range->kobj);
	attrs->nr_regions_range = NULL;
rmdir_put_intervals_out:
	damon_sysfs_intervals_rm_dirs(intervals);
put_intervals_out:
	kobject_put(&intervals->kobj);
	attrs->intervals = NULL;
	return err;
}

static void damon_sysfs_attrs_rm_dirs(struct damon_sysfs_attrs *attrs)
{
	kobject_put(&attrs->nr_regions_range->kobj);
	damon_sysfs_intervals_rm_dirs(attrs->intervals);
	kobject_put(&attrs->intervals->kobj);
	damon_sysfs_probes_rm_dirs(attrs->probes);
	kobject_put(&attrs->probes->kobj);
}

static void damon_sysfs_attrs_release(struct kobject *kobj)
{
	kfree(container_of(kobj, struct damon_sysfs_attrs, kobj));
}

static struct attribute *damon_sysfs_attrs_attrs[] = {
	NULL,
};
ATTRIBUTE_GROUPS(damon_sysfs_attrs);

static const struct kobj_type damon_sysfs_attrs_ktype = {
	.release = damon_sysfs_attrs_release,
	.sysfs_ops = &kobj_sysfs_ops,
	.default_groups = damon_sysfs_attrs_groups,
};

/*
 * context directory
 */

struct damon_sysfs_ops_name {
	enum damon_ops_id ops_id;
	char *name;
};

static const struct damon_sysfs_ops_name damon_sysfs_ops_names[] = {
	{
		.ops_id = DAMON_OPS_VADDR,
		.name = "vaddr",
	},
	{
		.ops_id = DAMON_OPS_FVADDR,
		.name = "fvaddr",
	},
	{
		.ops_id = DAMON_OPS_PADDR,
		.name = "paddr",
	},
};

struct damon_sysfs_context {
	struct kobject kobj;
	enum damon_ops_id ops_id;
	unsigned long addr_unit;
	struct damon_sysfs_attrs *attrs;
	struct damon_sysfs_targets *targets;
	struct damon_sysfs_schemes *schemes;
	bool pause;
};

static struct damon_sysfs_context *damon_sysfs_context_alloc(
		enum damon_ops_id ops_id)
{
	struct damon_sysfs_context *context = kmalloc_obj(*context);

	if (!context)
		return NULL;
	context->kobj = (struct kobject){};
	context->ops_id = ops_id;
	context->addr_unit = 1;
	context->pause = false;
	return context;
}

static int damon_sysfs_context_set_attrs(struct damon_sysfs_context *context)
{
	struct damon_sysfs_attrs *attrs = damon_sysfs_attrs_alloc();
	int err;

	if (!attrs)
		return -ENOMEM;
	err = kobject_init_and_add(&attrs->kobj, &damon_sysfs_attrs_ktype,
			&context->kobj, "monitoring_attrs");
	if (err)
		goto out;
	err = damon_sysfs_attrs_add_dirs(attrs);
	if (err)
		goto out;
	context->attrs = attrs;
	return 0;

out:
	kobject_put(&attrs->kobj);
	return err;
}

static int damon_sysfs_context_set_targets(struct damon_sysfs_context *context)
{
	struct damon_sysfs_targets *targets = damon_sysfs_targets_alloc();
	int err;

	if (!targets)
		return -ENOMEM;
	err = kobject_init_and_add(&targets->kobj, &damon_sysfs_targets_ktype,
			&context->kobj, "targets");
	if (err) {
		kobject_put(&targets->kobj);
		return err;
	}
	context->targets = targets;
	return 0;
}

static int damon_sysfs_context_set_schemes(struct damon_sysfs_context *context)
{
	struct damon_sysfs_schemes *schemes = damon_sysfs_schemes_alloc();
	int err;

	if (!schemes)
		return -ENOMEM;
	err = kobject_init_and_add(&schemes->kobj, &damon_sysfs_schemes_ktype,
			&context->kobj, "schemes");
	if (err) {
		kobject_put(&schemes->kobj);
		return err;
	}
	context->schemes = schemes;
	return 0;
}

static int damon_sysfs_context_add_dirs(struct damon_sysfs_context *context)
{
	int err;

	err = damon_sysfs_context_set_attrs(context);
	if (err)
		return err;

	err = damon_sysfs_context_set_targets(context);
	if (err)
		goto rmdir_put_attrs_out;

	err = damon_sysfs_context_set_schemes(context);
	if (err)
		goto put_targets_attrs_out;
	return 0;

put_targets_attrs_out:
	kobject_put(&context->targets->kobj);
	context->targets = NULL;
rmdir_put_attrs_out:
	damon_sysfs_attrs_rm_dirs(context->attrs);
	kobject_put(&context->attrs->kobj);
	context->attrs = NULL;
	return err;
}

static void damon_sysfs_context_rm_dirs(struct damon_sysfs_context *context)
{
	damon_sysfs_attrs_rm_dirs(context->attrs);
	kobject_put(&context->attrs->kobj);
	damon_sysfs_targets_rm_dirs(context->targets);
	kobject_put(&context->targets->kobj);
	damon_sysfs_schemes_rm_dirs(context->schemes);
	kobject_put(&context->schemes->kobj);
}

static ssize_t avail_operations_show(struct kobject *kobj,
		struct kobj_attribute *attr, char *buf)
{
	int len = 0;
	int i;

	for (i = 0; i < ARRAY_SIZE(damon_sysfs_ops_names); i++) {
		const struct damon_sysfs_ops_name *ops_name;

		ops_name = &damon_sysfs_ops_names[i];
		if (!damon_is_registered_ops(ops_name->ops_id))
			continue;
		len += sysfs_emit_at(buf, len, "%s\n", ops_name->name);
	}
	return len;
}

static ssize_t operations_show(struct kobject *kobj,
		struct kobj_attribute *attr, char *buf)
{
	struct damon_sysfs_context *context = container_of(kobj,
			struct damon_sysfs_context, kobj);
	int i;

	for (i = 0; i < ARRAY_SIZE(damon_sysfs_ops_names); i++) {
		const struct damon_sysfs_ops_name *ops_name;

		ops_name = &damon_sysfs_ops_names[i];
		if (ops_name->ops_id == context->ops_id)
			return sysfs_emit(buf, "%s\n", ops_name->name);
	}
	return -EINVAL;
}

static ssize_t operations_store(struct kobject *kobj,
		struct kobj_attribute *attr, const char *buf, size_t count)
{
	struct damon_sysfs_context *context = container_of(kobj,
			struct damon_sysfs_context, kobj);
	int i;

	for (i = 0; i < ARRAY_SIZE(damon_sysfs_ops_names); i++) {
		const struct damon_sysfs_ops_name *ops_name;

		ops_name = &damon_sysfs_ops_names[i];
		if (sysfs_streq(buf, ops_name->name)) {
			context->ops_id = ops_name->ops_id;
			return count;
		}
	}
	return -EINVAL;
}

static ssize_t addr_unit_show(struct kobject *kobj,
		struct kobj_attribute *attr, char *buf)
{
	struct damon_sysfs_context *context = container_of(kobj,
			struct damon_sysfs_context, kobj);

	return sysfs_emit(buf, "%lu\n", context->addr_unit);
}

static ssize_t addr_unit_store(struct kobject *kobj,
		struct kobj_attribute *attr, const char *buf, size_t count)
{
	struct damon_sysfs_context *context = container_of(kobj,
			struct damon_sysfs_context, kobj);
	unsigned long input_addr_unit;
	int err = kstrtoul(buf, 0, &input_addr_unit);

	if (err)
		return err;
	if (!input_addr_unit)
		return -EINVAL;

	context->addr_unit = input_addr_unit;
	return count;
}

static ssize_t pause_show(struct kobject *kobj, struct kobj_attribute *attr,
		char *buf)
{
	struct damon_sysfs_context *context = container_of(kobj,
			struct damon_sysfs_context, kobj);

	return sysfs_emit(buf, "%c\n", context->pause ? 'Y' : 'N');
}

static ssize_t pause_store(struct kobject *kobj, struct kobj_attribute *attr,
		const char *buf, size_t count)
{
	struct damon_sysfs_context *context = container_of(kobj,
			struct damon_sysfs_context, kobj);
	bool pause;
	int err = kstrtobool(buf, &pause);

	if (err)
		return err;
	context->pause = pause;
	return count;
}


static void damon_sysfs_context_release(struct kobject *kobj)
{
	kfree(container_of(kobj, struct damon_sysfs_context, kobj));
}

static struct kobj_attribute damon_sysfs_context_avail_operations_attr =
		__ATTR_RO_MODE(avail_operations, 0400);

static struct kobj_attribute damon_sysfs_context_operations_attr =
		__ATTR_RW_MODE(operations, 0600);

static struct kobj_attribute damon_sysfs_context_addr_unit_attr =
		__ATTR_RW_MODE(addr_unit, 0600);

static struct kobj_attribute damon_sysfs_context_pause_attr =
		__ATTR_RW_MODE(pause, 0600);

static struct attribute *damon_sysfs_context_attrs[] = {
	&damon_sysfs_context_avail_operations_attr.attr,
	&damon_sysfs_context_operations_attr.attr,
	&damon_sysfs_context_addr_unit_attr.attr,
	&damon_sysfs_context_pause_attr.attr,
	NULL,
};
ATTRIBUTE_GROUPS(damon_sysfs_context);

static const struct kobj_type damon_sysfs_context_ktype = {
	.release = damon_sysfs_context_release,
	.sysfs_ops = &kobj_sysfs_ops,
	.default_groups = damon_sysfs_context_groups,
};

/*
 * contexts directory
 */

struct damon_sysfs_contexts {
	struct kobject kobj;
	struct damon_sysfs_context **contexts_arr;
	int nr;
};

static struct damon_sysfs_contexts *damon_sysfs_contexts_alloc(void)
{
	return kzalloc_obj(struct damon_sysfs_contexts);
}

static void damon_sysfs_contexts_rm_dirs(struct damon_sysfs_contexts *contexts)
{
	struct damon_sysfs_context **contexts_arr = contexts->contexts_arr;
	int i;

	for (i = 0; i < contexts->nr; i++) {
		damon_sysfs_context_rm_dirs(contexts_arr[i]);
		kobject_del(&contexts_arr[i]->kobj);
		kobject_put(&contexts_arr[i]->kobj);
	}
	contexts->nr = 0;
	kfree(contexts_arr);
	contexts->contexts_arr = NULL;
}

static int damon_sysfs_contexts_add_dirs(struct damon_sysfs_contexts *contexts,
		int nr_contexts)
{
	struct damon_sysfs_context **contexts_arr, *context;
	int err, i;

	damon_sysfs_contexts_rm_dirs(contexts);
	if (!nr_contexts)
		return 0;

	contexts_arr = kmalloc_objs(*contexts_arr, nr_contexts,
				    GFP_KERNEL | __GFP_NOWARN);
	if (!contexts_arr)
		return -ENOMEM;
	contexts->contexts_arr = contexts_arr;

	for (i = 0; i < nr_contexts; i++) {
		context = damon_sysfs_context_alloc(DAMON_OPS_VADDR);
		if (!context) {
			damon_sysfs_contexts_rm_dirs(contexts);
			return -ENOMEM;
		}

		err = kobject_init_and_add(&context->kobj,
				&damon_sysfs_context_ktype, &contexts->kobj,
				"%d", i);
		if (err)
			goto out;

		err = damon_sysfs_context_add_dirs(context);
		if (err)
			goto del_out;

		contexts_arr[i] = context;
		contexts->nr++;
	}
	return 0;

del_out:
	kobject_del(&context->kobj);
out:
	damon_sysfs_contexts_rm_dirs(contexts);
	kobject_put(&context->kobj);
	return err;
}

static ssize_t nr_contexts_show(struct kobject *kobj,
		struct kobj_attribute *attr, char *buf)
{
	struct damon_sysfs_contexts *contexts = container_of(kobj,
			struct damon_sysfs_contexts, kobj);

	return sysfs_emit(buf, "%d\n", contexts->nr);
}

static ssize_t nr_contexts_store(struct kobject *kobj,
		struct kobj_attribute *attr, const char *buf, size_t count)
{
	struct damon_sysfs_contexts *contexts;
	int nr, err;

	err = kstrtoint(buf, 0, &nr);
	if (err)
		return err;
	/* TODO: support multiple contexts per kdamond */
	if (nr < 0 || 1 < nr)
		return -EINVAL;

	contexts = container_of(kobj, struct damon_sysfs_contexts, kobj);
	if (!mutex_trylock(&damon_sysfs_lock))
		return -EBUSY;
	err = damon_sysfs_contexts_add_dirs(contexts, nr);
	mutex_unlock(&damon_sysfs_lock);
	if (err)
		return err;

	return count;
}

static void damon_sysfs_contexts_release(struct kobject *kobj)
{
	kfree(container_of(kobj, struct damon_sysfs_contexts, kobj));
}

static struct kobj_attribute damon_sysfs_contexts_nr_attr
		= __ATTR_RW_MODE(nr_contexts, 0600);

static struct attribute *damon_sysfs_contexts_attrs[] = {
	&damon_sysfs_contexts_nr_attr.attr,
	NULL,
};
ATTRIBUTE_GROUPS(damon_sysfs_contexts);

static const struct kobj_type damon_sysfs_contexts_ktype = {
	.release = damon_sysfs_contexts_release,
	.sysfs_ops = &kobj_sysfs_ops,
	.default_groups = damon_sysfs_contexts_groups,
};

/*
 * kdamond directory
 */

struct damon_sysfs_kdamond {
	struct kobject kobj;
	struct damon_sysfs_contexts *contexts;
	struct damon_ctx *damon_ctx;
	unsigned int refresh_ms;
	unsigned long next_refresh_jiffies;
};

static struct damon_sysfs_kdamond *damon_sysfs_kdamond_alloc(void)
{
	return kzalloc_obj(struct damon_sysfs_kdamond);
}

static int damon_sysfs_kdamond_add_dirs(struct damon_sysfs_kdamond *kdamond)
{
	struct damon_sysfs_contexts *contexts;
	int err;

	contexts = damon_sysfs_contexts_alloc();
	if (!contexts)
		return -ENOMEM;

	err = kobject_init_and_add(&contexts->kobj,
			&damon_sysfs_contexts_ktype, &kdamond->kobj,
			"contexts");
	if (err) {
		kobject_put(&contexts->kobj);
		return err;
	}
	kdamond->contexts = contexts;

	return err;
}

static void damon_sysfs_kdamond_rm_dirs(struct damon_sysfs_kdamond *kdamond)
{
	damon_sysfs_contexts_rm_dirs(kdamond->contexts);
	kobject_put(&kdamond->contexts->kobj);
}

/*
 * enum damon_sysfs_cmd - Commands for a specific kdamond.
 */
enum damon_sysfs_cmd {
	/* @DAMON_SYSFS_CMD_ON: Turn the kdamond on. */
	DAMON_SYSFS_CMD_ON,
	/* @DAMON_SYSFS_CMD_OFF: Turn the kdamond off. */
	DAMON_SYSFS_CMD_OFF,
	/* @DAMON_SYSFS_CMD_COMMIT: Update kdamond inputs. */
	DAMON_SYSFS_CMD_COMMIT,
	/*
	 * @DAMON_SYSFS_CMD_COMMIT_SCHEMES_QUOTA_GOALS: Commit the quota goals
	 * to DAMON.
	 */
	DAMON_SYSFS_CMD_COMMIT_SCHEMES_QUOTA_GOALS,
	/*
	 * @DAMON_SYSFS_CMD_UPDATE_SCHEMES_STATS: Update scheme stats sysfs
	 * files.
	 */
	DAMON_SYSFS_CMD_UPDATE_SCHEMES_STATS,
	/*
	 * @DAMON_SYSFS_CMD_UPDATE_SCHEMES_TRIED_BYTES: Update
	 * tried_regions/total_bytes sysfs files for each scheme.
	 */
	DAMON_SYSFS_CMD_UPDATE_SCHEMES_TRIED_BYTES,
	/*
	 * @DAMON_SYSFS_CMD_UPDATE_SCHEMES_TRIED_REGIONS: Update schemes tried
	 * regions
	 */
	DAMON_SYSFS_CMD_UPDATE_SCHEMES_TRIED_REGIONS,
	/*
	 * @DAMON_SYSFS_CMD_CLEAR_SCHEMES_TRIED_REGIONS: Clear schemes tried
	 * regions
	 */
	DAMON_SYSFS_CMD_CLEAR_SCHEMES_TRIED_REGIONS,
	/*
	 * @DAMON_SYSFS_CMD_UPDATE_SCHEMES_EFFECTIVE_QUOTAS: Update the
	 * effective size quota of the scheme in bytes.
	 */
	DAMON_SYSFS_CMD_UPDATE_SCHEMES_EFFECTIVE_QUOTAS,
	/*
	 * @DAMON_SYSFS_CMD_UPDATE_TUNED_INTERVALS: Update the tuned monitoring
	 * intervals.
	 */
	DAMON_SYSFS_CMD_UPDATE_TUNED_INTERVALS,
};

struct damon_sysfs_cmd_name {
	enum damon_sysfs_cmd cmd;
	char *name;
};

static const struct damon_sysfs_cmd_name damon_sysfs_cmd_names[] = {
	{
		.cmd = DAMON_SYSFS_CMD_ON,
		.name = "on",
	},
	{
		.cmd = DAMON_SYSFS_CMD_OFF,
		.name = "off",
	},
	{
		.cmd = DAMON_SYSFS_CMD_COMMIT,
		.name = "commit",
	},
	{
		.cmd = DAMON_SYSFS_CMD_COMMIT_SCHEMES_QUOTA_GOALS,
		.name = "commit_schemes_quota_goals",
	},
	{
		.cmd = DAMON_SYSFS_CMD_UPDATE_SCHEMES_STATS,
		.name = "update_schemes_stats",
	},
	{
		.cmd = DAMON_SYSFS_CMD_UPDATE_SCHEMES_TRIED_BYTES,
		.name = "update_schemes_tried_bytes",
	},
	{
		.cmd = DAMON_SYSFS_CMD_UPDATE_SCHEMES_TRIED_REGIONS,
		.name = "update_schemes_tried_regions",
	},
	{
		.cmd = DAMON_SYSFS_CMD_CLEAR_SCHEMES_TRIED_REGIONS,
		.name = "clear_schemes_tried_regions",
	},
	{
		.cmd = DAMON_SYSFS_CMD_UPDATE_SCHEMES_EFFECTIVE_QUOTAS,
		.name = "update_schemes_effective_quotas",
	},
	{
		.cmd = DAMON_SYSFS_CMD_UPDATE_TUNED_INTERVALS,
		.name = "update_tuned_intervals",
	},
};

static ssize_t state_show(struct kobject *kobj, struct kobj_attribute *attr,
		char *buf)
{
	struct damon_sysfs_kdamond *kdamond = container_of(kobj,
			struct damon_sysfs_kdamond, kobj);
	struct damon_ctx *ctx;
	bool running = false;
	enum damon_sysfs_cmd cmd;
	int i;

	if (!mutex_trylock(&damon_sysfs_lock))
		return -EBUSY;

	ctx = kdamond->damon_ctx;
	if (ctx)
		running = damon_is_running(ctx);

	mutex_unlock(&damon_sysfs_lock);

	cmd = running ? DAMON_SYSFS_CMD_ON : DAMON_SYSFS_CMD_OFF;
	for (i = 0; i < ARRAY_SIZE(damon_sysfs_cmd_names); i++) {
		const struct damon_sysfs_cmd_name *cmd_name;

		cmd_name = &damon_sysfs_cmd_names[i];
		if (cmd_name->cmd == cmd)
			return sysfs_emit(buf, "%s\n", cmd_name->name);
	}
	return -EINVAL;
}

static int damon_sysfs_set_attrs(struct damon_ctx *ctx,
		struct damon_sysfs_attrs *sys_attrs)
{
	struct damon_sysfs_intervals *sys_intervals = sys_attrs->intervals;
	struct damon_sysfs_intervals_goal *sys_goal =
		sys_intervals->intervals_goal;
	struct damon_sysfs_ul_range *sys_nr_regions =
		sys_attrs->nr_regions_range;
	struct damon_attrs attrs = {
		.sample_interval = sys_intervals->sample_us,
		.aggr_interval = sys_intervals->aggr_us,
		.intervals_goal = {
			.access_bp = sys_goal->access_bp,
			.aggrs = sys_goal->aggrs,
			.min_sample_us = sys_goal->min_sample_us,
			.max_sample_us = sys_goal->max_sample_us},
		.ops_update_interval = sys_intervals->update_us,
		.min_nr_regions = sys_nr_regions->min,
		.max_nr_regions = sys_nr_regions->max,
	};
	return damon_set_attrs(ctx, &attrs);
}

static int damon_sysfs_set_preps(struct damon_probe *probe,
		struct damon_sysfs_preps *sys_preps)
{
	int i;

	for (i = 0; i < sys_preps->nr; i++) {
		struct damon_sysfs_prep *sys_prep = sys_preps->preps_arr[i];
		struct damon_prep *prep;

		prep = damon_new_prep(sys_prep->action);
		if (!prep)
			return -ENOMEM;
		damon_add_prep(probe, prep);
	}
	return 0;
}

static int damon_sysfs_set_filters(struct damon_probe *probe,
		struct damon_sysfs_filters *sys_filters)
{
	int i;

	for (i = 0; i < sys_filters->nr; i++) {
		struct damon_sysfs_filter *sys_filter =
			sys_filters->filters_arr[i];
		struct damon_filter *filter;

		filter = damon_new_filter(sys_filter->type,
				sys_filter->matching,
				sys_filter->allow);
		if (!filter)
			return -ENOMEM;
		if (filter->type == DAMON_FILTER_TYPE_MEMCG) {
			int err;

			err = damon_sysfs_memcg_path_to_id(
					sys_filter->path,
					&filter->memcg_id);
			if (err) {
				damon_destroy_filter(filter);
				return err;
			}
		} else if (filter->type == DAMON_FILTER_TYPE_HUGEPAGE_SIZE) {
			filter->range_min = sys_filter->range_min;
			filter->range_max = sys_filter->range_max;
		} else if (filter->type == DAMON_FILTER_TYPE_REPORT_MADE) {
			filter->report_type = sys_filter->report_type;
		}
		damon_add_filter(probe, filter);
	}
	return 0;
}

static int damon_sysfs_set_probe(struct damon_probe *probe,
		struct damon_sysfs_probe *sys_probe)
{
	struct damon_sysfs_filters *sys_filters;
	struct damon_sysfs_preps *sys_preps;
	int err;

	sys_preps = sys_probe->preps;
	if (sys_preps) {
		err = damon_sysfs_set_preps(probe, sys_preps);
		if (err)
			return err;
	}
	sys_filters = sys_probe->filters;
	if (!sys_filters)
		return 0;
	return damon_sysfs_set_filters(probe, sys_filters);
}

static int damon_sysfs_set_probes(struct damon_ctx *ctx,
		struct damon_sysfs_probes *sys_probes)
{
	int i, err;

	for (i = 0; i < sys_probes->nr; i++) {
		struct damon_sysfs_probe *sys_probe;
		struct damon_probe *p;

		p = damon_new_probe();
		if (!p)
			return -ENOMEM;
		damon_add_probe(ctx, p);
		sys_probe = sys_probes->probes_arr[i];
		p->weight = sys_probe->weight;
		err = damon_sysfs_set_probe(p, sys_probe);
		if (err)
			return err;
	}
	return 0;
}

static int damon_sysfs_set_regions(struct damon_target *t,
		struct damon_sysfs_regions *sysfs_regions,
		unsigned long min_region_sz)
{
	struct damon_addr_range *ranges = kmalloc_objs(*ranges,
						       sysfs_regions->nr,
						       GFP_KERNEL | __GFP_NOWARN);
	int i, err = -EINVAL;

	if (!ranges)
		return -ENOMEM;
	for (i = 0; i < sysfs_regions->nr; i++) {
		struct damon_sysfs_region *sys_region =
			sysfs_regions->regions_arr[i];

		ranges[i].start = sys_region->ar.start;
		ranges[i].end = sys_region->ar.end;
		if (i == 0)
			continue;
		if (ranges[i - 1].end > ranges[i].start)
			goto out;
	}
	err = damon_set_regions(t, ranges, sysfs_regions->nr, min_region_sz);
out:
	kfree(ranges);
	return err;

}

static int damon_sysfs_add_target(struct damon_sysfs_target *sys_target,
		struct damon_ctx *ctx)
{
	struct damon_target *t = damon_new_target();

	if (!t)
		return -ENOMEM;
	damon_add_target(ctx, t);
	if (damon_target_has_pid(ctx)) {
		/* caller will destroy targets */
		if (damon_set_target_pid(t, sys_target->pid))
			return -EINVAL;
	}
	t->obsolete = sys_target->obsolete;
	return damon_sysfs_set_regions(t, sys_target->regions,
			ctx->min_region_sz);
}

static int damon_sysfs_add_targets(struct damon_ctx *ctx,
		struct damon_sysfs_targets *sysfs_targets)
{
	int i, err;

	/* Multiple physical address space monitoring targets makes no sense */
	if (!damon_target_has_pid(ctx) && sysfs_targets->nr > 1)
		return -EINVAL;

	for (i = 0; i < sysfs_targets->nr; i++) {
		struct damon_sysfs_target *st = sysfs_targets->targets_arr[i];

		err = damon_sysfs_add_target(st, ctx);
		if (err)
			return err;
	}
	return 0;
}

/*
 * damon_sysfs_upd_schemes_stats() - Update schemes stats sysfs files.
 * @data:	The kobject wrapper that associated to the kdamond thread.
 *
 * This function reads the schemes stats of specific kdamond and update the
 * related values for sysfs files.  This function should be called from DAMON
 * worker thread,to safely access the DAMON contexts-internal data.  Caller
 * should also ensure holding ``damon_syfs_lock``, and ->damon_ctx of @data is
 * not NULL but a valid pointer, to safely access DAMON sysfs variables.
 */
static int damon_sysfs_upd_schemes_stats(void *data)
{
	struct damon_sysfs_kdamond *kdamond = data;
	struct damon_ctx *ctx = kdamond->damon_ctx;

	damon_sysfs_schemes_update_stats(
			kdamond->contexts->contexts_arr[0]->schemes, ctx);
	return 0;
}

static inline bool damon_sysfs_kdamond_running(
		struct damon_sysfs_kdamond *kdamond)
{
	return kdamond->damon_ctx &&
		damon_is_running(kdamond->damon_ctx);
}

static int damon_sysfs_apply_inputs(struct damon_ctx *ctx,
		struct damon_sysfs_context *sys_ctx)
{
	enum damon_ops_id ops_id;
	int err;

	ops_id = READ_ONCE(sys_ctx->ops_id);
	err = damon_select_ops(ctx, ops_id);
	if (err)
		return err;
	ctx->addr_unit = READ_ONCE(sys_ctx->addr_unit);
	/* addr_unit is respected by only DAMON_OPS_PADDR */
	if (ops_id == DAMON_OPS_PADDR)
		ctx->min_region_sz = max(
				DAMON_MIN_REGION_SZ / ctx->addr_unit, 1);
	ctx->pause = sys_ctx->pause;
	err = damon_sysfs_set_attrs(ctx, sys_ctx->attrs);
	if (err)
		return err;
	err = damon_sysfs_set_probes(ctx, sys_ctx->attrs->probes);
	if (err)
		return err;
	err = damon_sysfs_add_targets(ctx, sys_ctx->targets);
	if (err)
		return err;
	return damon_sysfs_add_schemes(ctx, sys_ctx->schemes);
}

static struct damon_ctx *damon_sysfs_build_ctx(
		struct damon_sysfs_context *sys_ctx);

/*
 * damon_sysfs_commit_input() - Commit user inputs to a running kdamond.
 * @kdamond:	The kobject wrapper for the associated kdamond.
 *
 * Returns error if the sysfs input is wrong.
 */
static int damon_sysfs_commit_input(void *data)
{
	struct damon_sysfs_kdamond *kdamond = data;
	struct damon_ctx *param_ctx;
	int err;

	if (!damon_sysfs_kdamond_running(kdamond))
		return -EINVAL;
	/* TODO: Support multiple contexts per kdamond */
	if (kdamond->contexts->nr != 1)
		return -EINVAL;

	param_ctx = damon_sysfs_build_ctx(kdamond->contexts->contexts_arr[0]);
	if (IS_ERR(param_ctx))
		return PTR_ERR(param_ctx);
	err = damon_commit_ctx(kdamond->damon_ctx, param_ctx);
	damon_destroy_ctx(param_ctx);
	return err;
}

static int damon_sysfs_commit_schemes_quota_goals(void *data)
{
	struct damon_sysfs_kdamond *sysfs_kdamond = data;
	struct damon_ctx *ctx;
	struct damon_sysfs_context *sysfs_ctx;

	if (!damon_sysfs_kdamond_running(sysfs_kdamond))
		return -EINVAL;
	/* TODO: Support multiple contexts per kdamond */
	if (sysfs_kdamond->contexts->nr != 1)
		return -EINVAL;

	ctx = sysfs_kdamond->damon_ctx;
	sysfs_ctx = sysfs_kdamond->contexts->contexts_arr[0];
	return damos_sysfs_set_quota_scores(sysfs_ctx->schemes, ctx);
}

/*
 * damon_sysfs_upd_schemes_effective_quotas() - Update schemes effective quotas
 * sysfs files.
 * @data:	The kobject wrapper that associated to the kdamond thread.
 *
 * This function reads the schemes' effective quotas of specific kdamond and
 * update the related values for sysfs files.  This function should be called
 * from DAMON callbacks while holding ``damon_syfs_lock``, to safely access the
 * DAMON contexts-internal data and DAMON sysfs variables.
 */
static int damon_sysfs_upd_schemes_effective_quotas(void *data)
{
	struct damon_sysfs_kdamond *kdamond = data;
	struct damon_ctx *ctx = kdamond->damon_ctx;

	damos_sysfs_update_effective_quotas(
			kdamond->contexts->contexts_arr[0]->schemes, ctx);
	return 0;
}

static int damon_sysfs_upd_tuned_intervals(void *data)
{
	struct damon_sysfs_kdamond *kdamond = data;
	struct damon_ctx *ctx = kdamond->damon_ctx;

	kdamond->contexts->contexts_arr[0]->attrs->intervals->sample_us =
		ctx->attrs.sample_interval;
	kdamond->contexts->contexts_arr[0]->attrs->intervals->aggr_us =
		ctx->attrs.aggr_interval;
	return 0;
}

static struct damon_ctx *damon_sysfs_build_ctx(
		struct damon_sysfs_context *sys_ctx)
{
	struct damon_ctx *ctx = damon_new_ctx();
	int err;

	if (!ctx)
		return ERR_PTR(-ENOMEM);

	err = damon_sysfs_apply_inputs(ctx, sys_ctx);
	if (err) {
		damon_destroy_ctx(ctx);
		return ERR_PTR(err);
	}

	return ctx;
}

static int damon_sysfs_repeat_call_fn(void *data)
{
	struct damon_sysfs_kdamond *sysfs_kdamond = data;

	if (!sysfs_kdamond->refresh_ms)
		return 0;
	if (time_before(jiffies, sysfs_kdamond->next_refresh_jiffies))
		return 0;
	sysfs_kdamond->next_refresh_jiffies = jiffies +
		msecs_to_jiffies(sysfs_kdamond->refresh_ms);

	if (!mutex_trylock(&damon_sysfs_lock))
		return 0;
	if (sysfs_kdamond->contexts->nr != 1)
		goto out;
	damon_sysfs_upd_tuned_intervals(sysfs_kdamond);
	damon_sysfs_upd_schemes_stats(sysfs_kdamond);
	damon_sysfs_upd_schemes_effective_quotas(sysfs_kdamond);
out:
	mutex_unlock(&damon_sysfs_lock);
	return 0;
}

static int damon_sysfs_turn_damon_on(struct damon_sysfs_kdamond *kdamond)
{
	struct damon_ctx *ctx;
	struct damon_call_control *repeat_call_control;
	int err;

	if (damon_sysfs_kdamond_running(kdamond))
		return -EBUSY;
	/* TODO: support multiple contexts per kdamond */
	if (kdamond->contexts->nr != 1)
		return -EINVAL;

	if (kdamond->damon_ctx)
		damon_destroy_ctx(kdamond->damon_ctx);
	kdamond->damon_ctx = NULL;

	repeat_call_control = kmalloc_obj(*repeat_call_control);
	if (!repeat_call_control)
		return -ENOMEM;

	ctx = damon_sysfs_build_ctx(kdamond->contexts->contexts_arr[0]);
	if (IS_ERR(ctx)) {
		kfree(repeat_call_control);
		return PTR_ERR(ctx);
	}
	err = damon_start(&ctx, 1, false);
	if (err) {
		kfree(repeat_call_control);
		damon_destroy_ctx(ctx);
		return err;
	}
	kdamond->damon_ctx = ctx;

	kdamond->next_refresh_jiffies = jiffies +
		msecs_to_jiffies(kdamond->refresh_ms);

	repeat_call_control->fn = damon_sysfs_repeat_call_fn;
	repeat_call_control->data = kdamond;
	repeat_call_control->repeat = true;
	repeat_call_control->dealloc_on_cancel = true;
	err = damon_call(ctx, repeat_call_control);
	if (err)
		kfree(repeat_call_control);
	return err;
}

static int damon_sysfs_turn_damon_off(struct damon_sysfs_kdamond *kdamond)
{
	if (!kdamond->damon_ctx)
		return -EINVAL;
	damon_stop(&kdamond->damon_ctx, 1);
	/*
	 * To allow users show final monitoring results of already turned-off
	 * DAMON, we free kdamond->damon_ctx in next
	 * damon_sysfs_turn_damon_on(), or kdamonds_nr_store()
	 */
	return 0;
}

static int damon_sysfs_damon_call(int (*fn)(void *data),
		struct damon_sysfs_kdamond *kdamond)
{
	struct damon_call_control call_control = {};
	int err;

	if (!kdamond->damon_ctx)
		return -EINVAL;
	call_control.fn = fn;
	call_control.data = kdamond;
	err = damon_call(kdamond->damon_ctx, &call_control);
	return err ? err : call_control.return_code;
}

struct damon_sysfs_schemes_walk_data {
	struct damon_sysfs_kdamond *sysfs_kdamond;
	bool total_bytes_only;
};

/* populate the region directory */
static void damon_sysfs_schemes_tried_regions_upd_one(void *data, struct damon_ctx *ctx,
		struct damon_target *t, struct damon_region *r,
		struct damos *s, unsigned long sz_filter_passed)
{
	struct damon_sysfs_schemes_walk_data *walk_data = data;
	struct damon_sysfs_kdamond *sysfs_kdamond = walk_data->sysfs_kdamond;

	damos_sysfs_populate_region_dir(
			sysfs_kdamond->contexts->contexts_arr[0]->schemes,
			ctx, t, r, s, walk_data->total_bytes_only,
			sz_filter_passed);
}

static int damon_sysfs_update_schemes_tried_regions(
		struct damon_sysfs_kdamond *sysfs_kdamond, bool total_bytes_only)
{
	struct damon_sysfs_schemes_walk_data walk_data = {
		.sysfs_kdamond = sysfs_kdamond,
		.total_bytes_only = total_bytes_only,
	};
	struct damos_walk_control control = {
		.walk_fn = damon_sysfs_schemes_tried_regions_upd_one,
		.data = &walk_data,
	};
	struct damon_ctx *ctx = sysfs_kdamond->damon_ctx;

	if (!ctx)
		return -EINVAL;

	damon_sysfs_schemes_clear_regions(
			sysfs_kdamond->contexts->contexts_arr[0]->schemes);
	return damos_walk(ctx, &control);
}

/*
 * damon_sysfs_handle_cmd() - Handle a command for a specific kdamond.
 * @cmd:	The command to handle.
 * @kdamond:	The kobject wrapper for the associated kdamond.
 *
 * This function handles a DAMON sysfs command for a kdamond.
 *
 * Return: 0 on success, negative error code otherwise.
 */
static int damon_sysfs_handle_cmd(enum damon_sysfs_cmd cmd,
		struct damon_sysfs_kdamond *kdamond)
{
	if (cmd != DAMON_SYSFS_CMD_OFF && kdamond->contexts->nr != 1)
		return -EINVAL;

	switch (cmd) {
	case DAMON_SYSFS_CMD_ON:
		return damon_sysfs_turn_damon_on(kdamond);
	case DAMON_SYSFS_CMD_OFF:
		return damon_sysfs_turn_damon_off(kdamond);
	case DAMON_SYSFS_CMD_COMMIT:
		return damon_sysfs_damon_call(
				damon_sysfs_commit_input, kdamond);
	case DAMON_SYSFS_CMD_COMMIT_SCHEMES_QUOTA_GOALS:
		return damon_sysfs_damon_call(
				damon_sysfs_commit_schemes_quota_goals,
				kdamond);
	case DAMON_SYSFS_CMD_UPDATE_SCHEMES_STATS:
		return damon_sysfs_damon_call(
				damon_sysfs_upd_schemes_stats, kdamond);
	case DAMON_SYSFS_CMD_UPDATE_SCHEMES_TRIED_BYTES:
		return damon_sysfs_update_schemes_tried_regions(kdamond, true);
	case DAMON_SYSFS_CMD_UPDATE_SCHEMES_TRIED_REGIONS:
		return damon_sysfs_update_schemes_tried_regions(kdamond, false);
	case DAMON_SYSFS_CMD_CLEAR_SCHEMES_TRIED_REGIONS:
		return damon_sysfs_schemes_clear_regions(
			kdamond->contexts->contexts_arr[0]->schemes);
	case DAMON_SYSFS_CMD_UPDATE_SCHEMES_EFFECTIVE_QUOTAS:
		return damon_sysfs_damon_call(
				damon_sysfs_upd_schemes_effective_quotas,
				kdamond);
	case DAMON_SYSFS_CMD_UPDATE_TUNED_INTERVALS:
		return damon_sysfs_damon_call(
				damon_sysfs_upd_tuned_intervals, kdamond);
	default:
		return -EINVAL;
	}
}

static ssize_t state_store(struct kobject *kobj, struct kobj_attribute *attr,
		const char *buf, size_t count)
{
	struct damon_sysfs_kdamond *kdamond = container_of(kobj,
			struct damon_sysfs_kdamond, kobj);
	ssize_t ret = -EINVAL;
	int i;

	if (!mutex_trylock(&damon_sysfs_lock))
		return -EBUSY;
	for (i = 0; i < ARRAY_SIZE(damon_sysfs_cmd_names); i++) {
		const struct damon_sysfs_cmd_name *cmd_name;

		cmd_name = &damon_sysfs_cmd_names[i];
		if (sysfs_streq(buf, cmd_name->name)) {
			ret = damon_sysfs_handle_cmd(cmd_name->cmd, kdamond);
			break;
		}
	}
	mutex_unlock(&damon_sysfs_lock);
	if (!ret)
		ret = count;
	return ret;
}

static ssize_t pid_show(struct kobject *kobj,
		struct kobj_attribute *attr, char *buf)
{
	struct damon_sysfs_kdamond *kdamond = container_of(kobj,
			struct damon_sysfs_kdamond, kobj);
	struct damon_ctx *ctx;
	int pid = -1;

	if (!mutex_trylock(&damon_sysfs_lock))
		return -EBUSY;
	ctx = kdamond->damon_ctx;
	if (!ctx)
		goto out;

	pid = damon_kdamond_pid(ctx);
	if (pid < 0)
		pid = -1;
out:
	mutex_unlock(&damon_sysfs_lock);
	return sysfs_emit(buf, "%d\n", pid);
}

static ssize_t refresh_ms_show(struct kobject *kobj,
		struct kobj_attribute *attr, char *buf)
{
	struct damon_sysfs_kdamond *kdamond = container_of(kobj,
			struct damon_sysfs_kdamond, kobj);

	return sysfs_emit(buf, "%u\n", kdamond->refresh_ms);
}

static ssize_t refresh_ms_store(struct kobject *kobj,
		struct kobj_attribute *attr, const char *buf, size_t count)
{
	struct damon_sysfs_kdamond *kdamond = container_of(kobj,
			struct damon_sysfs_kdamond, kobj);
	unsigned int nr;
	int err = kstrtouint(buf, 0, &nr);

	if (err)
		return err;

	kdamond->refresh_ms = nr;
	return count;
}

static void damon_sysfs_kdamond_release(struct kobject *kobj)
{
	struct damon_sysfs_kdamond *kdamond = container_of(kobj,
			struct damon_sysfs_kdamond, kobj);

	if (kdamond->damon_ctx)
		damon_destroy_ctx(kdamond->damon_ctx);
	kfree(kdamond);
}

static struct kobj_attribute damon_sysfs_kdamond_state_attr =
		__ATTR_RW_MODE(state, 0600);

static struct kobj_attribute damon_sysfs_kdamond_pid_attr =
		__ATTR_RO_MODE(pid, 0400);

static struct kobj_attribute damon_sysfs_kdamond_refresh_ms_attr =
		__ATTR_RW_MODE(refresh_ms, 0600);

static struct attribute *damon_sysfs_kdamond_attrs[] = {
	&damon_sysfs_kdamond_state_attr.attr,
	&damon_sysfs_kdamond_pid_attr.attr,
	&damon_sysfs_kdamond_refresh_ms_attr.attr,
	NULL,
};
ATTRIBUTE_GROUPS(damon_sysfs_kdamond);

static const struct kobj_type damon_sysfs_kdamond_ktype = {
	.release = damon_sysfs_kdamond_release,
	.sysfs_ops = &kobj_sysfs_ops,
	.default_groups = damon_sysfs_kdamond_groups,
};

/*
 * kdamonds directory
 */

struct damon_sysfs_kdamonds {
	struct kobject kobj;
	struct damon_sysfs_kdamond **kdamonds_arr;
	int nr;
};

static struct damon_sysfs_kdamonds *damon_sysfs_kdamonds_alloc(void)
{
	return kzalloc_obj(struct damon_sysfs_kdamonds);
}

static void damon_sysfs_kdamonds_rm_dirs(struct damon_sysfs_kdamonds *kdamonds)
{
	struct damon_sysfs_kdamond **kdamonds_arr = kdamonds->kdamonds_arr;
	int i;

	for (i = 0; i < kdamonds->nr; i++) {
		damon_sysfs_kdamond_rm_dirs(kdamonds_arr[i]);
		kobject_del(&kdamonds_arr[i]->kobj);
		kobject_put(&kdamonds_arr[i]->kobj);
	}
	kdamonds->nr = 0;
	kfree(kdamonds_arr);
	kdamonds->kdamonds_arr = NULL;
}

static bool damon_sysfs_kdamonds_busy(struct damon_sysfs_kdamond **kdamonds,
		int nr_kdamonds)
{
	int i;

	for (i = 0; i < nr_kdamonds; i++) {
		if (damon_sysfs_kdamond_running(kdamonds[i]))
			return true;
	}

	return false;
}

static int damon_sysfs_kdamonds_add_dirs(struct damon_sysfs_kdamonds *kdamonds,
		int nr_kdamonds)
{
	struct damon_sysfs_kdamond **kdamonds_arr, *kdamond;
	int err, i;

	if (damon_sysfs_kdamonds_busy(kdamonds->kdamonds_arr, kdamonds->nr))
		return -EBUSY;

	damon_sysfs_kdamonds_rm_dirs(kdamonds);
	if (!nr_kdamonds)
		return 0;

	kdamonds_arr = kmalloc_objs(*kdamonds_arr, nr_kdamonds,
				    GFP_KERNEL | __GFP_NOWARN);
	if (!kdamonds_arr)
		return -ENOMEM;
	kdamonds->kdamonds_arr = kdamonds_arr;

	for (i = 0; i < nr_kdamonds; i++) {
		kdamond = damon_sysfs_kdamond_alloc();
		if (!kdamond) {
			damon_sysfs_kdamonds_rm_dirs(kdamonds);
			return -ENOMEM;
		}

		err = kobject_init_and_add(&kdamond->kobj,
				&damon_sysfs_kdamond_ktype, &kdamonds->kobj,
				"%d", i);
		if (err)
			goto out;

		err = damon_sysfs_kdamond_add_dirs(kdamond);
		if (err)
			goto del_out;

		kdamonds_arr[i] = kdamond;
		kdamonds->nr++;
	}
	return 0;

del_out:
	kobject_del(&kdamond->kobj);
out:
	damon_sysfs_kdamonds_rm_dirs(kdamonds);
	kobject_put(&kdamond->kobj);
	return err;
}

static ssize_t nr_kdamonds_show(struct kobject *kobj,
		struct kobj_attribute *attr, char *buf)
{
	struct damon_sysfs_kdamonds *kdamonds = container_of(kobj,
			struct damon_sysfs_kdamonds, kobj);

	return sysfs_emit(buf, "%d\n", kdamonds->nr);
}

static ssize_t nr_kdamonds_store(struct kobject *kobj,
		struct kobj_attribute *attr, const char *buf, size_t count)
{
	struct damon_sysfs_kdamonds *kdamonds;
	int nr, err;

	err = kstrtoint(buf, 0, &nr);
	if (err)
		return err;
	if (nr < 0)
		return -EINVAL;

	kdamonds = container_of(kobj, struct damon_sysfs_kdamonds, kobj);

	if (!mutex_trylock(&damon_sysfs_lock))
		return -EBUSY;
	err = damon_sysfs_kdamonds_add_dirs(kdamonds, nr);
	mutex_unlock(&damon_sysfs_lock);
	if (err)
		return err;

	return count;
}

static void damon_sysfs_kdamonds_release(struct kobject *kobj)
{
	kfree(container_of(kobj, struct damon_sysfs_kdamonds, kobj));
}

static struct kobj_attribute damon_sysfs_kdamonds_nr_attr =
		__ATTR_RW_MODE(nr_kdamonds, 0600);

static struct attribute *damon_sysfs_kdamonds_attrs[] = {
	&damon_sysfs_kdamonds_nr_attr.attr,
	NULL,
};
ATTRIBUTE_GROUPS(damon_sysfs_kdamonds);

static const struct kobj_type damon_sysfs_kdamonds_ktype = {
	.release = damon_sysfs_kdamonds_release,
	.sysfs_ops = &kobj_sysfs_ops,
	.default_groups = damon_sysfs_kdamonds_groups,
};

/* producer dir */

struct damon_sysfs_producer {
	struct kobject kobj;
	enum damon_report_type report_type;
	bool enabled;
	struct damon_addr_range addr_range;
};

static struct damon_sysfs_producer *damon_sysfs_producer_alloc(void)
{
	return kzalloc_obj(struct damon_sysfs_producer);
}

static ssize_t report_type_show(struct kobject *kobj,
		struct kobj_attribute *attr, char *buf)
{
	struct damon_sysfs_producer *producer = container_of(kobj,
			struct damon_sysfs_producer, kobj);
	int i;

	for (i = 0; i < ARRAY_SIZE(damon_sysfs_report_type_names); i++) {
		const struct damon_sysfs_report_type_name *type_name;

		type_name = &damon_sysfs_report_type_names[i];
		if (type_name->type == producer->report_type)
			return sysfs_emit(buf, "%s\n", type_name->name);
	}
	return -EINVAL;
}

static ssize_t report_type_store(struct kobject *kobj,
		struct kobj_attribute *attr, const char *buf, size_t count)
{
	struct damon_sysfs_producer *producer = container_of(kobj,
			struct damon_sysfs_producer, kobj);
	ssize_t ret = -EINVAL;
	int i;

	for (i = 0; i < ARRAY_SIZE(damon_sysfs_report_type_names); i++) {
		const struct damon_sysfs_report_type_name *type_name;

		type_name = &damon_sysfs_report_type_names[i];
		if (sysfs_streq(buf, type_name->name)) {
			producer->report_type = type_name->type;
			ret = count;
			break;
		}
	}
	return ret;
}

static ssize_t producer_state_show(struct kobject *kobj,
		struct kobj_attribute *attr, char *buf)
{
	struct damon_sysfs_producer *producer = container_of(kobj,
			struct damon_sysfs_producer, kobj);

	return sysfs_emit(buf, "%s\n", producer->enabled ? "on" : "off");
}

static ssize_t producer_state_store(struct kobject *kobj,
		struct kobj_attribute *attr, const char *buf, size_t count)
{
	struct damon_sysfs_producer *producer = container_of(kobj,
			struct damon_sysfs_producer, kobj);
	struct damon_report report;
	int err;

	if (sysfs_streq(buf, "on")) {
		producer->enabled = true;
	} else if (sysfs_streq(buf, "off")) {
		producer->enabled = false;
	} else if (sysfs_streq(buf, "submit")) {
		if (!producer->enabled)
			return -EINVAL;
		if (producer->report_type != DAMON_REPORT_TYPE_USER_REPORT)
			return -EINVAL;
		report.type = DAMON_REPORT_TYPE_USER_REPORT;
		report.addr_range = producer->addr_range;
		err = damon_submit_report(&report);
		if (err)
			return err;
	} else {
		return -EINVAL;
	}
	return count;
}

static ssize_t addr_start_show(struct kobject *kobj,
		struct kobj_attribute *attr, char *buf)
{
	struct damon_sysfs_producer *producer = container_of(kobj,
			struct damon_sysfs_producer, kobj);

	return sysfs_emit(buf, "%lu\n", producer->addr_range.start);
}

static ssize_t addr_start_store(struct kobject *kobj,
		struct kobj_attribute *attr, const char *buf, size_t count)
{
	struct damon_sysfs_producer *producer = container_of(kobj,
			struct damon_sysfs_producer, kobj);
	int err = kstrtoul(buf, 0, &producer->addr_range.start);

	return err ? err : count;
}

static ssize_t addr_end_show(struct kobject *kobj,
		struct kobj_attribute *attr, char *buf)
{
	struct damon_sysfs_producer *producer = container_of(kobj,
			struct damon_sysfs_producer, kobj);

	return sysfs_emit(buf, "%lu\n", producer->addr_range.end);
}

static ssize_t addr_end_store(struct kobject *kobj,
		struct kobj_attribute *attr, const char *buf, size_t count)
{
	struct damon_sysfs_producer *producer = container_of(kobj,
			struct damon_sysfs_producer, kobj);
	int err = kstrtoul(buf, 0, &producer->addr_range.end);

	return err ? err : count;
}

static void damon_sysfs_producer_release(struct kobject *kobj)
{
	struct damon_sysfs_producer *producer = container_of(kobj,
			struct damon_sysfs_producer, kobj);
	kfree(producer);
}

static struct kobj_attribute damon_sysfs_producer_report_type_attr =
		__ATTR_RW_MODE(report_type, 0600);
static struct kobj_attribute damon_sysfs_producer_producer_state_type_attr =
		__ATTR_RW_MODE(producer_state, 0600);
static struct kobj_attribute damon_sysfs_producer_addr_start_type_attr =
		__ATTR_RW_MODE(addr_start, 0600);
static struct kobj_attribute damon_sysfs_producer_addr_end_type_attr =
		__ATTR_RW_MODE(addr_end, 0600);

static struct attribute *damon_sysfs_producer_attrs[] = {
	&damon_sysfs_producer_report_type_attr.attr,
	&damon_sysfs_producer_producer_state_type_attr.attr,
	&damon_sysfs_producer_addr_start_type_attr.attr,
	&damon_sysfs_producer_addr_end_type_attr.attr,
	NULL,
};
ATTRIBUTE_GROUPS(damon_sysfs_producer);

static const struct kobj_type damon_sysfs_producer_ktype = {
	.release = damon_sysfs_producer_release,
	.sysfs_ops = &kobj_sysfs_ops,
	.default_groups = damon_sysfs_producer_groups,
};

/* producers dir */

struct damon_sysfs_producers {
	struct kobject kobj;
	struct damon_sysfs_producer **producers_arr;
	int nr;
};

static struct damon_sysfs_producers *damon_sysfs_producers_alloc(void)
{
	return kzalloc_obj(struct damon_sysfs_producers);
}

static void damon_sysfs_producers_rm_dirs(
		struct damon_sysfs_producers *producers)
{
	struct damon_sysfs_producer **producers_arr = producers->producers_arr;
	int i;

	for (i = 0; i < producers->nr; i++) {
		kobject_del(&producers_arr[i]->kobj);
		kobject_put(&producers_arr[i]->kobj);
	}
	producers->nr = 0;
	kfree(producers_arr);
	producers->producers_arr = NULL;
}

static int damon_sysfs_producers_add_dirs(
		struct damon_sysfs_producers *producers, int nr_producers)
{
	struct damon_sysfs_producer **producers_arr, *producer;
	int err, i;

	damon_sysfs_producers_rm_dirs(producers);
	if (!nr_producers)
		return 0;

	producers_arr = kmalloc_objs(*producers_arr, nr_producers,
			GFP_KERNEL | __GFP_NOWARN);
	if (!producers_arr)
		return -ENOMEM;
	producers->producers_arr = producers_arr;

	for (i = 0; i < nr_producers; i++) {
		producer = damon_sysfs_producer_alloc();
		if (!producer) {
			damon_sysfs_producers_rm_dirs(producers);
			return -ENOMEM;
		}

		err = kobject_init_and_add(&producer->kobj,
				&damon_sysfs_producer_ktype, &producers->kobj,
				"%d", i);
		if (err) {
			kobject_put(&producer->kobj);
			damon_sysfs_producers_rm_dirs(producers);
			return err;
		}

		producers_arr[i] = producer;
		producers->nr++;
	}
	return 0;
}

static ssize_t nr_producers_show(struct kobject *kobj,
		struct kobj_attribute *attr, char *buf)
{
	struct damon_sysfs_producers *producers = container_of(kobj,
			struct damon_sysfs_producers, kobj);

	return sysfs_emit(buf, "%d\n", producers->nr);
}

static ssize_t nr_producers_store(struct kobject *kobj,
		struct kobj_attribute *attr, const char *buf, size_t count)
{
	struct damon_sysfs_producers *producers;
	int nr, err = kstrtoint(buf, 0, &nr);

	if (err)
		return err;
	if (nr < 0)
		return -EINVAL;

	producers = container_of(kobj, struct damon_sysfs_producers, kobj);

	if (!mutex_trylock(&damon_sysfs_lock))
		return -EBUSY;
	err = damon_sysfs_producers_add_dirs(producers, nr);
	mutex_unlock(&damon_sysfs_lock);
	if (err)
		return err;

	return count;
}

static void damon_sysfs_producers_release(struct kobject *kobj)
{
	kfree(container_of(kobj, struct damon_sysfs_producers, kobj));
}

static struct kobj_attribute damon_sysfs_producers_nr_attr =
__ATTR_RW_MODE(nr_producers, 0600);

static struct attribute *damon_sysfs_producers_attrs[] = {
	&damon_sysfs_producers_nr_attr.attr,
	NULL,
};
ATTRIBUTE_GROUPS(damon_sysfs_producers);

static const struct kobj_type damon_sysfs_producers_ktype = {
	.release = damon_sysfs_producers_release,
	.sysfs_ops = &kobj_sysfs_ops,
	.default_groups = damon_sysfs_producers_groups,
};

/* reports dir */

struct damon_sysfs_reports {
	struct kobject kobj;
	struct damon_sysfs_producers *producers;
};

static struct damon_sysfs_reports *damon_sysfs_reports_alloc(void)
{
	return kzalloc_obj(struct damon_sysfs_reports);
}

static int damon_sysfs_reports_add_dirs(struct damon_sysfs_reports *reports)
{
	struct damon_sysfs_producers *producers;
	int err;

	producers = damon_sysfs_producers_alloc();
	if (!producers)
		return -ENOMEM;
	reports->producers = producers;

	err = kobject_init_and_add(&producers->kobj,
			&damon_sysfs_producers_ktype, &reports->kobj,
			"producers");
	if (err)
		goto put_producers_out;
	return err;

put_producers_out:
	kobject_put(&producers->kobj);
	reports->producers = NULL;
	return err;
}

static void damon_sysfs_reports_release(struct kobject *kobj)
{
	kfree(container_of(kobj, struct damon_sysfs_reports, kobj));
}

static struct attribute *damon_sysfs_reports_attrs[] = {
	NULL,
};
ATTRIBUTE_GROUPS(damon_sysfs_reports);

static const struct kobj_type damon_sysfs_reports_ktype = {
	.release = damon_sysfs_reports_release,
	.sysfs_ops = &kobj_sysfs_ops,
	.default_groups = damon_sysfs_reports_groups,
};

/*
 * damon user interface directory
 */

struct damon_sysfs_ui_dir {
	struct kobject kobj;
	struct damon_sysfs_kdamonds *kdamonds;
	struct damon_sysfs_reports *reports;
};

static struct damon_sysfs_ui_dir *damon_sysfs_ui_dir_alloc(void)
{
	return kzalloc_obj(struct damon_sysfs_ui_dir);
}

static int damon_sysfs_ui_dir_add_dirs(struct damon_sysfs_ui_dir *ui_dir)
{
	struct damon_sysfs_kdamonds *kdamonds;
	struct damon_sysfs_reports *reports;
	int err;

	kdamonds = damon_sysfs_kdamonds_alloc();
	if (!kdamonds)
		return -ENOMEM;

	err = kobject_init_and_add(&kdamonds->kobj,
			&damon_sysfs_kdamonds_ktype, &ui_dir->kobj,
			"kdamonds");
	if (err)
		goto put_kdamonds_out;
	ui_dir->kdamonds = kdamonds;

	reports = damon_sysfs_reports_alloc();
	if (!reports) {
		err = -ENOMEM;
		goto put_kdamonds_out;
	}
	ui_dir->reports = reports;

	err = kobject_init_and_add(&reports->kobj, &damon_sysfs_reports_ktype,
			&ui_dir->kobj, "reports");
	if (err)
		goto put_reports_out;
	err = damon_sysfs_reports_add_dirs(reports);
	if (err)
		goto put_reports_out;
	return err;

put_reports_out:
	kobject_put(&reports->kobj);
	ui_dir->reports = NULL;
put_kdamonds_out:
	kobject_put(&kdamonds->kobj);
	ui_dir->kdamonds = NULL;
	return err;
}

static void damon_sysfs_ui_dir_release(struct kobject *kobj)
{
	kfree(container_of(kobj, struct damon_sysfs_ui_dir, kobj));
}

static struct attribute *damon_sysfs_ui_dir_attrs[] = {
	NULL,
};
ATTRIBUTE_GROUPS(damon_sysfs_ui_dir);

static const struct kobj_type damon_sysfs_ui_dir_ktype = {
	.release = damon_sysfs_ui_dir_release,
	.sysfs_ops = &kobj_sysfs_ops,
	.default_groups = damon_sysfs_ui_dir_groups,
};

static int __init damon_sysfs_init(void)
{
	struct kobject *damon_sysfs_root;
	struct damon_sysfs_ui_dir *admin;
	int err;

	damon_sysfs_root = kobject_create_and_add("damon", mm_kobj);
	if (!damon_sysfs_root)
		return -ENOMEM;

	admin = damon_sysfs_ui_dir_alloc();
	if (!admin) {
		kobject_put(damon_sysfs_root);
		return -ENOMEM;
	}
	err = kobject_init_and_add(&admin->kobj, &damon_sysfs_ui_dir_ktype,
			damon_sysfs_root, "admin");
	if (err)
		goto out;
	err = damon_sysfs_ui_dir_add_dirs(admin);
	if (err)
		goto out;
	return 0;

out:
	kobject_put(&admin->kobj);
	kobject_put(damon_sysfs_root);
	return err;
}
subsys_initcall(damon_sysfs_init);

#include "tests/sysfs-kunit.h"
