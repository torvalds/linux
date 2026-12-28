// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright 2020-2021 Amazon.com, Inc. or its affiliates. All Rights Reserved.
 */

/**
 * DOC: Enclave lifetime management driver for Nitro Enclaves (NE).
 * Nitro is a hypervisor that has been developed by Amazon.
 */

#include <linux/anon_inodes.h>
#include <linux/bitops.h>
#include <linux/bsearch.h>
#include <linux/build_bug.h>
#include <linux/capability.h>
#include <linux/cma.h>
#include <linux/cpu.h>
#include <linux/cpumask.h>
#include <linux/cred.h>
#include <linux/device.h>
#include <linux/dma-map-ops.h>
#include <linux/eventfd.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/highmem.h>
#include <linux/hugetlb.h>
#include <linux/ioctl.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/kstrtox.h>
#include <linux/limits.h>
#include <linux/list.h>
#include <linux/miscdevice.h>
#include <linux/minmax.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/nitro_enclaves.h>
#include <linux/nodemask.h>
#include <linux/numa.h>
#include <linux/pci.h>
#include <linux/poll.h>
#include <linux/preempt.h>
#include <linux/range.h>
#include <linux/sched/mm.h>
#include <linux/sched/user.h>
#include <linux/slab.h>
#include <linux/stddef.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/types.h>
#include <linux/uaccess.h>
#include <linux/uio.h>
#include <linux/xarray.h>
#include <uapi/linux/vm_sockets.h>

#include "ne_misc_dev.h"
#include "ne_pci_dev.h"

/**
 * NE_CPUS_SIZE - Size for max 128 CPUs, for now, in a cpu-list string, comma
 *		  separated. The NE CPU pool may include CPUs from more than
 *		  one NUMA node.
 */
#define NE_CPUS_SIZE		(512)

/**
 * NE_EA_IOCTL() - Mask the size and direction bits out of an ioctl command, so
 *		   that an Extensible Argument ioctl matches whatever size of
 *		   argument the caller passed. The direction bits go with them,
 *		   so a caller that spells the command _IOW(), _IOR() or
 *		   _IOWR() reaches the same handler, and the handler decides
 *		   what it reads and writes.
 * @cmd:	The ioctl command to mask.
 */
#define NE_EA_IOCTL(cmd)	((cmd) & ~(IOC_INOUT | IOCSIZE_MASK))

/*
 * NE_NUMA_ANY reaches the core allocator as a node id, so the uapi spelling
 * and the kernel one have to agree.
 */
static_assert(NE_NUMA_ANY == NUMA_NO_NODE);

/*
 * User space and the driver have to lay the ioctl interface structs out the
 * same way. A size assert does not catch two members of the same width swapped
 * for each other, so assert the offsets as well.
 */
static_assert(sizeof(struct ne_vq_info) == 8);
static_assert(offsetof(struct ne_vq_info, msix_vector) == 0);
static_assert(offsetof(struct ne_vq_info, notify_index) == 2);
static_assert(offsetof(struct ne_vq_info, msix_entry) == 4);
static_assert(offsetof(struct ne_vq_info, doorbell_offset) == 6);

static_assert(sizeof(struct ne_shm_region) == 8);
static_assert(offsetof(struct ne_shm_region, fd) == 0);
static_assert(offsetof(struct ne_shm_region, shm_id) == 4);
static_assert(offsetof(struct ne_shm_region, reserved) == 5);

static_assert(sizeof(struct ne_add_device_args) == 688);
static_assert(offsetof(struct ne_add_device_args, flags) == 0);
static_assert(offsetof(struct ne_add_device_args, device_type) == 4);
static_assert(offsetof(struct ne_add_device_args, num_vqs) == 8);
static_assert(offsetof(struct ne_add_device_args, config_size) == 12);
static_assert(offsetof(struct ne_add_device_args, num_shm_regions) == 16);
static_assert(offsetof(struct ne_add_device_args, padding) == 20);
static_assert(offsetof(struct ne_add_device_args, device_features) == 24);
static_assert(offsetof(struct ne_add_device_args, device_config) == 88);
static_assert(offsetof(struct ne_add_device_args, shm_regions_ptr) == 152);
static_assert(offsetof(struct ne_add_device_args, device_uid) == 160);
static_assert(offsetof(struct ne_add_device_args, vq_info) == 168);
static_assert(offsetof(struct ne_add_device_args, info_notify_index) == 680);
static_assert(offsetof(struct ne_add_device_args, padding2) == 684);

static_assert(sizeof(struct ne_notify_eventfd) == 8);
static_assert(offsetof(struct ne_notify_eventfd, fd) == 0);
static_assert(offsetof(struct ne_notify_eventfd, notify_index) == 4);

static_assert(sizeof(struct ne_vring_call) == 8);
static_assert(offsetof(struct ne_vring_call, fd) == 0);
static_assert(offsetof(struct ne_vring_call, doorbell_offset) == 4);
static_assert(offsetof(struct ne_vring_call, reserved) == 6);

static_assert(sizeof(struct ne_update_device_config) == 24);
static_assert(offsetof(struct ne_update_device_config, device_uid) == 0);
static_assert(offsetof(struct ne_update_device_config, config_addr) == 8);
static_assert(offsetof(struct ne_update_device_config, config_size) == 16);
static_assert(offsetof(struct ne_update_device_config, config_offset) == 20);

static_assert(sizeof(struct ne_create_vm_args) == 16);
static_assert(offsetof(struct ne_create_vm_args, flags) == 0);
static_assert(offsetof(struct ne_create_vm_args, slot_uid) == 8);

static_assert(sizeof(struct ne_add_any_vcpu_args) == 8);
static_assert(offsetof(struct ne_add_any_vcpu_args, numa_node) == 0);
static_assert(offsetof(struct ne_add_any_vcpu_args, vcpu_id) == 4);

static_assert(sizeof(struct ne_alloc_memory_args) == 16);
static_assert(offsetof(struct ne_alloc_memory_args, size) == 0);
static_assert(offsetof(struct ne_alloc_memory_args, nid) == 8);
static_assert(offsetof(struct ne_alloc_memory_args, flags) == 12);

static_assert(sizeof(struct ne_add_memory_region_args) == 8);
static_assert(offsetof(struct ne_add_memory_region_args, fd) == 0);
static_assert(offsetof(struct ne_add_memory_region_args, flags) == 4);

static_assert(sizeof(struct ne_set_info_page_args) == 8);
static_assert(offsetof(struct ne_set_info_page_args, fd) == 0);
static_assert(offsetof(struct ne_set_info_page_args, flags) == 4);

static_assert(sizeof(struct ne_image_load_info) == 16);
static_assert(offsetof(struct ne_image_load_info, flags) == 0);
static_assert(offsetof(struct ne_image_load_info, memory_offset) == 8);

static_assert(sizeof(struct ne_user_memory_region) == 24);
static_assert(offsetof(struct ne_user_memory_region, flags) == 0);
static_assert(offsetof(struct ne_user_memory_region, memory_size) == 8);
static_assert(offsetof(struct ne_user_memory_region, userspace_addr) == 16);

static_assert(sizeof(struct ne_enclave_start_info) == 16);
static_assert(offsetof(struct ne_enclave_start_info, flags) == 0);
static_assert(offsetof(struct ne_enclave_start_info, enclave_cid) == 8);

static_assert(sizeof(struct ne_caps) == 64);
static_assert(offsetof(struct ne_caps, struct_size) == 0);
static_assert(offsetof(struct ne_caps, abi_version) == 4);
static_assert(offsetof(struct ne_caps, caps) == 8);
static_assert(offsetof(struct ne_caps, supported_matched_flags) == 16);
static_assert(offsetof(struct ne_caps, max_devices) == 24);
static_assert(offsetof(struct ne_caps, max_vqs_per_device) == 28);
static_assert(offsetof(struct ne_caps, max_config_size) == 32);
static_assert(offsetof(struct ne_caps, max_config_update_size) == 36);
static_assert(offsetof(struct ne_caps, info_page_size) == 40);
static_assert(offsetof(struct ne_caps, info_page_align) == 48);
static_assert(offsetof(struct ne_caps, hypervisor_matched_flags) == 56);

/**
 * NE_EIF_LOAD_OFFSET - The offset where to copy the Enclave Image Format (EIF)
 *			image in enclave memory.
 */
#define NE_EIF_LOAD_OFFSET	(8 * 1024UL * 1024UL)

/**
 * NE_MIN_ENCLAVE_MEM_SIZE - The minimum memory size an enclave can be launched
 *			     with.
 */
#define NE_MIN_ENCLAVE_MEM_SIZE	(64 * 1024UL * 1024UL)

/**
 * NE_MIN_MEM_REGION_SIZE - The minimum size of an enclave memory region.
 */
#define NE_MIN_MEM_REGION_SIZE	(2 * 1024UL * 1024UL)

/**
 * NE_ZERO_SPAN_PAGES - The most one span of the zeroing walk covers.
 */
#define NE_ZERO_SPAN_PAGES	(1024UL)

/**
 * NE_WRITE_SPAN_PAGES - The most one span of the write walk copies.
 */
#define NE_WRITE_SPAN_PAGES	(1024UL)

/**
 * NE_PARENT_VM_CID - The CID for the vsock device of the primary / parent VM.
 */
#define NE_PARENT_VM_CID	(3)

static long ne_ioctl(struct file *file, unsigned int cmd, unsigned long arg);

/*
 * Handed to an enclave as ne_enclave.id once it has a slot, so that an
 * NE_ALLOC_MEMORY allocation names the enclave it was made for without holding
 * a reference on it. A 64-bit counter does not come round again, so an id names
 * one enclave for the lifetime of the driver.
 */
static atomic64_t ne_enclave_seq = ATOMIC64_INIT(0);

static int ne_add_memory_region_ioctl(struct ne_enclave *ne_enclave,
				      struct ne_add_memory_region_args *args);
static int ne_alloc_memory_ioctl(struct ne_enclave *ne_enclave,
				 struct ne_alloc_memory_args *args);
static int ne_set_info_page_ioctl(struct ne_enclave *ne_enclave,
				  struct ne_set_info_page_args *args);
static int ne_add_device_ioctl(struct ne_enclave *ne_enclave,
			       struct ne_add_device_args *args,
			       const struct ne_shm_region *shm_regions);
static int ne_update_device_config_ioctl(struct ne_enclave *ne_enclave,
					 struct ne_update_device_config *args);
static const struct file_operations ne_fops = {
	.owner		= THIS_MODULE,
	.llseek		= noop_llseek,
	.unlocked_ioctl	= ne_ioctl,
	.compat_ioctl	= compat_ptr_ioctl,
};

/*
 * TODO: Update logic to create new sysfs entries instead of using
 * a kernel parameter e.g. if multiple sysfs files needed.
 */
static int ne_set_kernel_param(const char *val, const struct kernel_param *kp);
static void ne_free_kernel_param(void *arg);

static const struct kernel_param_ops ne_cpu_pool_ops = {
	.get	= param_get_string,
	.set	= ne_set_kernel_param,
	.free	= ne_free_kernel_param,
};

static char ne_cpus[NE_CPUS_SIZE];
static struct kparam_string ne_cpus_arg = {
	.maxlen	= sizeof(ne_cpus),
	.string	= ne_cpus,
};

module_param_cb(ne_cpus, &ne_cpu_pool_ops, &ne_cpus_arg, 0644);
/* https://www.kernel.org/doc/html/latest/admin-guide/kernel-parameters.html#cpu-lists */
MODULE_PARM_DESC(ne_cpus, "<cpu-list> - CPU pool used for Nitro Enclaves");

/*
 * The parameter a value from the kernel command line is kept in until ne_init()
 * builds its pool. Nothing else writes ne_cpus, so it is set whenever ne_cpus
 * holds a value, and no sysfs write can reach the setter before ne_init() runs.
 */
static const struct kernel_param *ne_cpus_kp;

/**
 * struct ne_cpu_pool - CPU pool used for Nitro Enclaves.
 * @avail_threads_per_core:	Available full CPU cores to be dedicated to
 *				enclave(s). Each cpumask in the array holds the
 *				threads of one core in the pool that are not set
 *				for created enclave(s). Slots are handed out as
 *				cores are discovered and carry no meaning
 *				outside the driver.
 * @mutex:			Mutex for the access to the NE CPU pool.
 * @nr_parent_vm_cores :	The size of the available threads per core array,
 *				one slot per full CPU core in the pool. Counted
 *				from the pool rather than derived from a thread
 *				count, so a machine whose cores do not all have
 *				the same number of threads is sized correctly.
 * @numa_node:			NUMA node of the CPUs in the pool, or
 *				NUMA_NO_NODE if the pool spans multiple nodes or
 *				no pool is set up.
 * @core_nid:			The NUMA node of each core slot, indexed the
 *				same way as @avail_threads_per_core. Every slot
 *				holds a core, so every entry names a node. A slot
 *				keeps its node after its core is handed to an
 *				enclave, because ne_get_cpu_from_cpu_pool()
 *				still reads it when it reuses a sibling of that
 *				core. Read while
 *				the pool CPUs are still online, before
 *				ne_setup_cpu_pool() offlines them, because
 *				cpu_to_node() is not documented to answer for an
 *				offline CPU.
 * @core_cpus:			The threads of each core slot, indexed the same
 *				way as @avail_threads_per_core. Unlike that
 *				array it does not change while the pool is set
 *				up, so it names the SMT siblings of a pool CPU
 *				while the CPU is offline and
 *				topology_sibling_cpumask() no longer names them.
 * @node_cpus:			The threads of the pool on each NUMA node, indexed
 *				by node id and sized by nr_node_ids. It partitions
 *				@total_cpus: a thread sits in the entry of the node
 *				its core was on while that core was still online,
 *				which is the node @core_nid records for the same
 *				core. NULL if no pool is set up.
 * @total_cpus:			Every CPU thread in the pool, as parsed from
 *				ne_cpus. Empty if no pool is set up.
 * @used_cpus:			The subset of @total_cpus that enclaves hold.
 *				A whole core enters when an enclave takes it
 *				and leaves when the enclave is freed, in
 *				the same two places that move the core out of
 *				and back into @avail_threads_per_core.
 * @nr_enclaves:			How many enclaves were created from the pool and
 *				have not been freed yet, whether or not they are
 *				on the list of a device. The pool is not replaced
 *				while any is, so the cores an enclave gives back
 *				go back to the pool they came from.
 */
struct ne_cpu_pool {
	cpumask_var_t	*avail_threads_per_core;
	struct mutex	mutex;
	unsigned int	nr_parent_vm_cores;
	int		numa_node;
	int		*core_nid;
	cpumask_var_t	*core_cpus;
	cpumask_var_t	*node_cpus;
	struct cpumask	total_cpus;
	struct cpumask	used_cpus;
	unsigned int	nr_enclaves;
};

static struct ne_cpu_pool ne_cpu_pool = {
	.mutex = __MUTEX_INITIALIZER(ne_cpu_pool.mutex),
};

/*
 * cpu_pool/ sysfs group on the Nitro Enclaves misc device: report the CPU
 * pool occupancy.
 *
 *   /sys/devices/virtual/misc/nitro_enclaves/cpu_pool/{total,used,avail}
 *
 * The three files are CPU-list strings rendered from the pool masks under the
 * pool mutex. avail is what is left of total once used is taken out of it, so
 * a read has nothing to work out that the allocator has not already decided.
 * They are binary attributes sized the way the per-node CPU lists under
 * /sys/devices/system/node are, because a CPU list naming every thread of a
 * large pool does not fit in the single page a device attribute is handed.
 */

static ssize_t total_read(struct file *file, struct kobject *kobj,
			  const struct bin_attribute *attr, char *buf,
			  loff_t off, size_t count)
{
	ssize_t n;

	mutex_lock(&ne_cpu_pool.mutex);
	n = cpumap_print_list_to_buf(buf, &ne_cpu_pool.total_cpus, off, count);
	mutex_unlock(&ne_cpu_pool.mutex);

	return n;
}

static const BIN_ATTR_RO(total, CPULIST_FILE_MAX_BYTES);

static ssize_t used_read(struct file *file, struct kobject *kobj,
			 const struct bin_attribute *attr, char *buf,
			 loff_t off, size_t count)
{
	ssize_t n;

	mutex_lock(&ne_cpu_pool.mutex);
	n = cpumap_print_list_to_buf(buf, &ne_cpu_pool.used_cpus, off, count);
	mutex_unlock(&ne_cpu_pool.mutex);

	return n;
}

static const BIN_ATTR_RO(used, CPULIST_FILE_MAX_BYTES);

static ssize_t avail_read(struct file *file, struct kobject *kobj,
			  const struct bin_attribute *attr, char *buf,
			  loff_t off, size_t count)
{
	cpumask_var_t avail;
	ssize_t n;

	if (!alloc_cpumask_var(&avail, GFP_KERNEL))
		return -ENOMEM;

	mutex_lock(&ne_cpu_pool.mutex);
	cpumask_andnot(avail, &ne_cpu_pool.total_cpus, &ne_cpu_pool.used_cpus);
	mutex_unlock(&ne_cpu_pool.mutex);

	n = cpumap_print_list_to_buf(buf, avail, off, count);

	free_cpumask_var(avail);

	return n;
}

static const BIN_ATTR_RO(avail, CPULIST_FILE_MAX_BYTES);

static const struct bin_attribute *const ne_cpu_pool_bin_attrs[] = {
	&bin_attr_total,
	&bin_attr_used,
	&bin_attr_avail,
	NULL,
};

static const struct attribute_group ne_cpu_pool_group = {
	.bin_attrs	= ne_cpu_pool_bin_attrs,
};

/*
 * cpu_pool/nodeX/ sysfs groups on the Nitro Enclaves misc device: the three
 * files above, over the threads of one NUMA node.
 *
 *   /sys/devices/virtual/misc/nitro_enclaves/cpu_pool/nodeX/{total,used,avail}
 *
 * One directory per node that was online when the device was probed, each
 * holding the same three attributes. The node id is in the directory's name
 * and is read back out of it, so the three attributes are shared rather than
 * made per node. A node the pool holds nothing on reads empty in all three.
 */

/**
 * enum ne_cpu_pool_view - Which view of a node's pool threads to render.
 * @NE_CPU_POOL_TOTAL:	Every pool thread of the node.
 * @NE_CPU_POOL_USED:	The ones enclaves hold.
 * @NE_CPU_POOL_AVAIL:	The rest.
 */
enum ne_cpu_pool_view {
	NE_CPU_POOL_TOTAL,
	NE_CPU_POOL_USED,
	NE_CPU_POOL_AVAIL,
};

/**
 * ne_cpu_pool_node_read() - Render one view of one node's pool threads.
 * @kobj:	The nodeX directory the read came through.
 * @view:	Which of the three views to render.
 * @buf:	Buffer to render the CPU list into.
 * @off:	Offset into the CPU list to render from.
 * @count:	Bytes of the CPU list to render.
 *
 * The node's threads come from the partition of the pool recorded while the
 * pool's CPUs were online, so this answers for CPUs the driver has offlined.
 *
 * Context: Process context.
 * Return:
 * * Number of bytes rendered.
 * * Negative return value on failure.
 */
static ssize_t ne_cpu_pool_node_read(struct kobject *kobj,
				     enum ne_cpu_pool_view view, char *buf,
				     loff_t off, size_t count)
{
	cpumask_var_t threads;
	ssize_t n;
	int nid = 0;

	if (kstrtoint(kobject_name(kobj) + strlen("node"), 10, &nid))
		return -EINVAL;

	if (nid < 0 || (unsigned int)nid >= nr_node_ids)
		return -EINVAL;

	if (!alloc_cpumask_var(&threads, GFP_KERNEL))
		return -ENOMEM;

	mutex_lock(&ne_cpu_pool.mutex);

	if (!ne_cpu_pool.node_cpus) {
		cpumask_clear(threads);
	} else {
		cpumask_copy(threads, ne_cpu_pool.node_cpus[nid]);

		if (view == NE_CPU_POOL_USED)
			cpumask_and(threads, threads, &ne_cpu_pool.used_cpus);
		else if (view == NE_CPU_POOL_AVAIL)
			cpumask_andnot(threads, threads,
				       &ne_cpu_pool.used_cpus);
	}

	mutex_unlock(&ne_cpu_pool.mutex);

	n = cpumap_print_list_to_buf(buf, threads, off, count);

	free_cpumask_var(threads);

	return n;
}

static ssize_t node_total_read(struct file *file, struct kobject *kobj,
			       const struct bin_attribute *attr, char *buf,
			       loff_t off, size_t count)
{
	return ne_cpu_pool_node_read(kobj, NE_CPU_POOL_TOTAL, buf, off, count);
}

static const struct bin_attribute bin_attr_node_total =
	__BIN_ATTR(total, 0444, node_total_read, NULL, CPULIST_FILE_MAX_BYTES);

static ssize_t node_used_read(struct file *file, struct kobject *kobj,
			      const struct bin_attribute *attr, char *buf,
			      loff_t off, size_t count)
{
	return ne_cpu_pool_node_read(kobj, NE_CPU_POOL_USED, buf, off, count);
}

static const struct bin_attribute bin_attr_node_used =
	__BIN_ATTR(used, 0444, node_used_read, NULL, CPULIST_FILE_MAX_BYTES);

static ssize_t node_avail_read(struct file *file, struct kobject *kobj,
			       const struct bin_attribute *attr, char *buf,
			       loff_t off, size_t count)
{
	return ne_cpu_pool_node_read(kobj, NE_CPU_POOL_AVAIL, buf, off, count);
}

static const struct bin_attribute bin_attr_node_avail =
	__BIN_ATTR(avail, 0444, node_avail_read, NULL, CPULIST_FILE_MAX_BYTES);

static const struct bin_attribute *const ne_cpu_pool_node_bin_attrs[] = {
	&bin_attr_node_total,
	&bin_attr_node_used,
	&bin_attr_node_avail,
	NULL,
};

static const struct attribute_group ne_cpu_pool_node_group = {
	.bin_attrs	= ne_cpu_pool_node_bin_attrs,
};

static struct kobject *ne_cpu_pool_kobj;
static struct kobject **ne_cpu_pool_node_kobj;

static const struct attribute_group *ne_groups[] = {
	&ne_slot_pool_group,
	NULL,
};

static struct miscdevice ne_misc_dev = {
	.minor	= MISC_DYNAMIC_MINOR,
	.name	= "nitro_enclaves",
	.fops	= &ne_fops,
	.mode	= 0660,
	.groups	= ne_groups,
};

struct ne_devs ne_devs = {
	.ne_misc_dev	= &ne_misc_dev,
	.lock		= __RWSEM_INITIALIZER(ne_devs.lock),
};

/**
 * ne_cpu_pool_sysfs_exit() - Take down the cpu_pool sysfs tree.
 * @void:	No parameters provided.
 *
 * Idempotent, so the setup path can call it on a tree it built part of.
 *
 * Context: Process context.
 */
void ne_cpu_pool_sysfs_exit(void)
{
	unsigned int nid = 0;

	if (ne_cpu_pool_node_kobj) {
		for (nid = 0; nid < nr_node_ids; nid++) {
			if (!ne_cpu_pool_node_kobj[nid])
				continue;

			sysfs_remove_group(ne_cpu_pool_node_kobj[nid],
					   &ne_cpu_pool_node_group);
			kobject_put(ne_cpu_pool_node_kobj[nid]);
			ne_cpu_pool_node_kobj[nid] = NULL;
		}

		kfree(ne_cpu_pool_node_kobj);
		ne_cpu_pool_node_kobj = NULL;
	}

	if (ne_cpu_pool_kobj) {
		sysfs_remove_group(ne_cpu_pool_kobj, &ne_cpu_pool_group);
		kobject_put(ne_cpu_pool_kobj);
		ne_cpu_pool_kobj = NULL;
	}
}

/**
 * ne_cpu_pool_sysfs_init() - Build the cpu_pool sysfs tree.
 * @void:	No parameters provided.
 *
 * The pool-wide files hang on a kobject of their own rather than on a named
 * attribute group of the misc device, because the per-node directories are
 * kobjects and a kobject takes a kobject as its parent. So this runs once the
 * misc device is registered and its kobject exists.
 *
 * A directory is made for each node that is online now. A node that comes
 * online later has no directory, and the pool cannot take a thread of it
 * either: ne_setup_cpu_pool() refuses a CPU that is offline.
 *
 * Context: Process context.
 * Return:
 * * 0 on success.
 * * Negative return value on failure.
 */
int ne_cpu_pool_sysfs_init(void)
{
	unsigned int nid = 0;
	int rc = -ENOMEM;

	ne_cpu_pool_kobj = kobject_create_and_add("cpu_pool",
						  &ne_misc_dev.this_device->kobj);
	if (!ne_cpu_pool_kobj)
		return -ENOMEM;

	rc = sysfs_create_group(ne_cpu_pool_kobj, &ne_cpu_pool_group);
	if (rc < 0)
		goto sysfs_exit;

	ne_cpu_pool_node_kobj = kzalloc_objs(*ne_cpu_pool_node_kobj,
					     nr_node_ids);
	if (!ne_cpu_pool_node_kobj) {
		rc = -ENOMEM;

		goto sysfs_exit;
	}

	for_each_online_node(nid) {
		char name[16];

		snprintf(name, sizeof(name), "node%u", nid);

		ne_cpu_pool_node_kobj[nid] =
			kobject_create_and_add(name, ne_cpu_pool_kobj);
		if (!ne_cpu_pool_node_kobj[nid]) {
			rc = -ENOMEM;

			goto sysfs_exit;
		}

		rc = sysfs_create_group(ne_cpu_pool_node_kobj[nid],
					&ne_cpu_pool_node_group);
		if (rc < 0)
			goto sysfs_exit;
	}

	return 0;

sysfs_exit:
	ne_cpu_pool_sysfs_exit();

	return rc;
}

/**
 * struct ne_phys_contig_mem_regions - Contiguous physical memory regions.
 * @num:	The number of regions that currently has.
 * @regions:	The array of physical memory regions.
 */
struct ne_phys_contig_mem_regions {
	unsigned long num;
	struct range  *regions;
};

/**
 * ne_free_core_slots() - Free an array of cpumasks that holds the threads of
 *			  full CPU cores.
 * @threads_per_core:	The array with one cpumask per full CPU core.
 * @core_nid:		The array with the NUMA node of each core slot.
 * @node_cpus:		The array with the pool threads of each NUMA node, sized
 *			by nr_node_ids.
 * @core_cpus:		The array with all threads of each core slot.
 * @nr_cores:		The size of the arrays not sized by nr_node_ids.
 *
 * Context: Process context.
 */
static void ne_free_core_slots(cpumask_var_t *threads_per_core, int *core_nid,
			       cpumask_var_t *node_cpus, cpumask_var_t *core_cpus,
			       unsigned int nr_cores)
{
	unsigned int i = 0;
	unsigned int nid = 0;

	if (threads_per_core) {
		for (i = 0; i < nr_cores; i++)
			free_cpumask_var(threads_per_core[i]);

		kfree(threads_per_core);
	}

	if (core_cpus) {
		for (i = 0; i < nr_cores; i++)
			free_cpumask_var(core_cpus[i]);

		kfree(core_cpus);
	}

	if (node_cpus) {
		for (nid = 0; nid < nr_node_ids; nid++)
			free_cpumask_var(node_cpus[nid]);

		kfree(node_cpus);
	}

	kfree(core_nid);
}

/**
 * ne_online_core_slots() - Online the CPUs of an array of full CPU cores.
 * @threads_per_core:	The array with one cpumask per full CPU core.
 * @nr_cores:		The size of the array.
 *
 * Context: Process context. No driver lock may be held: add_cpu() takes
 *	    device_hotplug_lock.
 */
static void ne_online_core_slots(cpumask_var_t *threads_per_core, unsigned int nr_cores)
{
	unsigned int cpu = 0;
	unsigned int i = 0;
	int rc = -EINVAL;

	for (i = 0; i < nr_cores; i++)
		for_each_cpu(cpu, threads_per_core[i]) {
			rc = add_cpu(cpu);
			if (rc != 0)
				pr_err("%s: CPU %d is not onlined [rc=%d]\n",
				       ne_misc_dev.name, cpu, rc);
		}
}

/**
 * ne_detach_cpu_pool() - Take the CPU pool out of the driver's view.
 * @threads_per_core:	Returns the array with one cpumask per core of the pool.
 * @core_nid:		Returns the array with the NUMA node of each core slot.
 * @node_cpus:		Returns the array with the pool threads of each NUMA node.
 * @core_cpus:		Returns the array with all threads of each core slot.
 * @nr_cores:		Returns the size of the arrays not sized by nr_node_ids.
 *
 * The caller owns the returned arrays: it onlines the CPUs and frees the
 * arrays once no reader can see the pool anymore.
 *
 * Context: Process context.
 */
static void ne_detach_cpu_pool(cpumask_var_t **threads_per_core, int **core_nid,
			       cpumask_var_t **node_cpus, cpumask_var_t **core_cpus,
			       unsigned int *nr_cores)
{
	mutex_lock(&ne_cpu_pool.mutex);

	*threads_per_core = ne_cpu_pool.avail_threads_per_core;
	*core_nid = ne_cpu_pool.core_nid;
	*node_cpus = ne_cpu_pool.node_cpus;
	*core_cpus = ne_cpu_pool.core_cpus;
	*nr_cores = ne_cpu_pool.nr_parent_vm_cores;

	ne_cpu_pool.avail_threads_per_core = NULL;
	ne_cpu_pool.core_nid = NULL;
	ne_cpu_pool.node_cpus = NULL;
	ne_cpu_pool.core_cpus = NULL;
	ne_cpu_pool.nr_parent_vm_cores = 0;
	ne_cpu_pool.numa_node = NUMA_NO_NODE;
	cpumask_clear(&ne_cpu_pool.total_cpus);
	cpumask_clear(&ne_cpu_pool.used_cpus);

	mutex_unlock(&ne_cpu_pool.mutex);
}

/**
 * ne_build_core_slots() - Group the CPU pool into full cores and give each one
 *			   a slot of the NE CPU pool arrays.
 * @cpu_pool:	The CPU pool as parsed out of the ne_cpus parameter.
 * @slots:	Returns the array with one cpumask per core of the pool.
 * @nids:	Returns the array with the NUMA node of each core slot.
 * @nodes:	Returns the array with the pool threads of each NUMA node.
 * @cores:	Returns the array with all threads of each core slot.
 * @nr_cores:	Returns the size of the arrays not sized by nr_node_ids.
 *
 * The slots preserve the CPU topology of the pool once its CPUs are offlined.
 * topology_core_id() is package-local on x86, so two cores in different
 * packages report the same id and would share a slot. The per-CPU sibling
 * cpumask identifies a core on the architectures this driver builds for, so
 * walk that instead: once to count the cores the pool holds, and once to hand
 * each of them the next free slot. Counting first sizes the arrays to the pool,
 * so the walk has a slot for every core it finds.
 *
 * Context: Process context. This function is called with the CPU hotplug read
 *	    lock held.
 * Return:
 * * 0 on success.
 * * Negative return value on failure.
 */
static int ne_build_core_slots(const struct cpumask *cpu_pool,
			       cpumask_var_t **slots, int **nids,
			       cpumask_var_t **nodes, cpumask_var_t **cores,
			       unsigned int *nr_cores)
{
	unsigned int cpu = 0;
	unsigned int cpu_sibling = 0;
	unsigned int i = 0;
	unsigned int next_core_idx = 0;
	unsigned int nid = 0;
	unsigned int nr = 0;
	cpumask_var_t *threads_per_core = NULL;
	int *core_nid = NULL;
	cpumask_var_t *node_cpus = NULL;
	cpumask_var_t *core_cpus = NULL;
	cpumask_var_t processed;
	int core_node = 0;
	int rc = -ENOMEM;

	if (!zalloc_cpumask_var(&processed, GFP_KERNEL))
		return -ENOMEM;

	for_each_cpu(cpu, cpu_pool) {
		if (cpumask_test_cpu(cpu, processed))
			continue;

		cpumask_or(processed, processed, topology_sibling_cpumask(cpu));

		nr++;
	}

	threads_per_core = kzalloc_objs(*threads_per_core, nr);
	if (!threads_per_core)
		goto free_processed;

	core_nid = kmalloc_objs(*core_nid, nr);
	if (!core_nid)
		goto free_slots;

	core_cpus = kzalloc_objs(*core_cpus, nr);
	if (!core_cpus)
		goto free_slots;

	node_cpus = kzalloc_objs(*node_cpus, nr_node_ids);
	if (!node_cpus)
		goto free_slots;

	for (nid = 0; nid < nr_node_ids; nid++)
		if (!zalloc_cpumask_var(&node_cpus[nid], GFP_KERNEL))
			goto free_slots;

	for (i = 0; i < nr; i++)
		if (!zalloc_cpumask_var(&threads_per_core[i], GFP_KERNEL) ||
		    !zalloc_cpumask_var(&core_cpus[i], GFP_KERNEL))
			goto free_slots;

	cpumask_clear(processed);

	for_each_cpu(cpu, cpu_pool) {
		if (cpumask_test_cpu(cpu, processed))
			continue;

		for_each_cpu(cpu_sibling, topology_sibling_cpumask(cpu)) {
			if (!cpumask_test_cpu(cpu_sibling, cpu_pool))
				continue;

			cpumask_set_cpu(cpu_sibling, threads_per_core[next_core_idx]);
			cpumask_set_cpu(cpu_sibling, processed);
		}

		cpumask_copy(core_cpus[next_core_idx],
			     threads_per_core[next_core_idx]);

		core_node = cpu_to_node(cpu);

		core_nid[next_core_idx] = core_node;
		cpumask_or(node_cpus[core_node], node_cpus[core_node],
			   threads_per_core[next_core_idx]);

		next_core_idx++;
	}

	free_cpumask_var(processed);

	*slots = threads_per_core;
	*nids = core_nid;
	*nodes = node_cpus;
	*cores = core_cpus;
	*nr_cores = nr;

	return 0;

free_slots:
	ne_free_core_slots(threads_per_core, core_nid, node_cpus, core_cpus, nr);
free_processed:
	free_cpumask_var(processed);

	return rc;
}

/**
 * ne_setup_cpu_pool() - Set the NE CPU pool after handling sanity checks such
 *			 as not sharing CPU cores with the primary / parent VM
 *			 or not using CPU 0, which should remain available for
 *			 the primary / parent VM. Offline the CPUs from the
 *			 pool after the checks passed.
 * @cpu_pool:	The CPU mask used for setting NE CPU pool.
 *
 * The topology of the pool - online state, sibling masks, core slots - is read
 * under the CPU hotplug read lock. The lock is dropped before the pool CPUs are
 * offlined, because remove_cpu() takes the write side of the same percpu-rwsem.
 * Nothing reads topology after the drop.
 *
 * Context: Process context. No driver lock may be held: remove_cpu() and
 *	    add_cpu() take device_hotplug_lock. The pool mutex only guards the
 *	    publish of the finished pool.
 * Return:
 * * 0 on success.
 * * Negative return value on failure.
 */
static int ne_setup_cpu_pool(const struct cpumask *cpu_pool)
{
	unsigned int cpu = 0;
	unsigned int cpu_sibling = 0;
	unsigned int nr_parent_vm_cores = 0;
	bool have_node = false;
	bool multi_node = false;
	int numa_node = NUMA_NO_NODE;
	int rc = -EINVAL;
	cpumask_var_t *threads_per_core = NULL;
	int *core_nid = NULL;
	cpumask_var_t *node_cpus = NULL;
	cpumask_var_t *core_cpus = NULL;

	cpus_read_lock();

	cpu = cpumask_any(cpu_pool);
	if (cpu >= nr_cpu_ids) {
		pr_err("%s: No CPUs available in CPU pool\n", ne_misc_dev.name);

		rc = -EINVAL;

		goto unlock_hotplug;
	}

	/*
	 * Check if the CPUs are online, to further get info about them
	 * e.g. numa node, siblings.
	 */
	for_each_cpu(cpu, cpu_pool)
		if (cpu_is_offline(cpu)) {
			pr_err("%s: CPU %d is offline, has to be online to get its metadata\n",
			       ne_misc_dev.name, cpu);

			rc = -EINVAL;

			goto unlock_hotplug;
		}

	/*
	 * Determine the NUMA node of the CPUs in the pool. If the pool spans
	 * multiple NUMA nodes, set numa_node to NUMA_NO_NODE; the pool is then
	 * treated as node-agnostic for placement and memory-locality checks.
	 * A CPU that reports no node at all is refused, because otherwise such
	 * a CPU would join a single-node pool and turn it into a spanning one,
	 * and its core would be unreachable through a node-named pick.
	 */
	for_each_cpu(cpu, cpu_pool) {
		int nid = cpu_to_node(cpu);

		if (nid < 0) {
			pr_err("%s: CPU %d reports no NUMA node\n",
			       ne_misc_dev.name, cpu);

			rc = -EINVAL;

			goto unlock_hotplug;
		}

		if (!have_node) {
			numa_node = nid;
			have_node = true;
		} else if (numa_node != nid) {
			multi_node = true;
		}
	}

	if (multi_node)
		numa_node = NUMA_NO_NODE;

	/*
	 * Check if CPU 0 and its siblings are included in the provided CPU pool
	 * They should remain available for the primary / parent VM.
	 */
	if (cpumask_test_cpu(0, cpu_pool)) {
		pr_err("%s: CPU 0 has to remain available\n", ne_misc_dev.name);

		rc = -EINVAL;

		goto unlock_hotplug;
	}

	for_each_cpu(cpu_sibling, topology_sibling_cpumask(0)) {
		if (cpumask_test_cpu(cpu_sibling, cpu_pool)) {
			pr_err("%s: CPU sibling %d for CPU 0 is in CPU pool\n",
			       ne_misc_dev.name, cpu_sibling);

			rc = -EINVAL;

			goto unlock_hotplug;
		}
	}

	/*
	 * Check if CPU siblings are included in the provided CPU pool. The
	 * expectation is that full CPU cores are made available in the CPU pool
	 * for enclaves.
	 */
	for_each_cpu(cpu, cpu_pool) {
		for_each_cpu(cpu_sibling, topology_sibling_cpumask(cpu)) {
			if (!cpumask_test_cpu(cpu_sibling, cpu_pool)) {
				pr_err("%s: CPU %d is not in CPU pool\n",
				       ne_misc_dev.name, cpu_sibling);

				rc = -EINVAL;

				goto unlock_hotplug;
			}
		}
	}

	rc = ne_build_core_slots(cpu_pool, &threads_per_core, &core_nid,
				 &node_cpus, &core_cpus, &nr_parent_vm_cores);
	if (rc < 0)
		goto unlock_hotplug;

	cpus_read_unlock();

	/*
	 * CPUs that are given to enclave(s) should not be considered online
	 * by Linux anymore, as the hypervisor will degrade them to floating.
	 * The physical CPUs (full cores) are carved out of the primary / parent
	 * VM and given to the enclave VM. The same number of vCPUs would run
	 * on less pCPUs for the primary / parent VM.
	 *
	 * We offline them here, to not degrade performance and expose correct
	 * topology to Linux and user space.
	 */
	for_each_cpu(cpu, cpu_pool) {
		rc = remove_cpu(cpu);
		if (rc != 0) {
			pr_err("%s: CPU %d is not offlined [rc=%d]\n",
			       ne_misc_dev.name, cpu, rc);

			if (rc > 0)
				rc = -EINVAL;

			goto online_cpus;
		}
	}

	mutex_lock(&ne_cpu_pool.mutex);

	ne_cpu_pool.avail_threads_per_core = threads_per_core;
	ne_cpu_pool.core_nid = core_nid;
	ne_cpu_pool.node_cpus = node_cpus;
	ne_cpu_pool.core_cpus = core_cpus;
	ne_cpu_pool.nr_parent_vm_cores = nr_parent_vm_cores;
	cpumask_copy(&ne_cpu_pool.total_cpus, cpu_pool);
	cpumask_clear(&ne_cpu_pool.used_cpus);
	ne_cpu_pool.numa_node = numa_node;

	mutex_unlock(&ne_cpu_pool.mutex);

	return 0;

online_cpus:
	for_each_cpu(cpu, cpu_pool)
		add_cpu(cpu);
	ne_free_core_slots(threads_per_core, core_nid, node_cpus, core_cpus,
			   nr_parent_vm_cores);

	return rc;

unlock_hotplug:
	cpus_read_unlock();

	return rc;
}

/**
 * ne_teardown_cpu_pool() - Online the CPUs from the NE CPU pool and cleanup the
 *			    CPU pool.
 * @void:	No parameters provided.
 *
 * Context: Process context. No driver lock may be held: add_cpu() takes
 *	    device_hotplug_lock.
 */
static void ne_teardown_cpu_pool(void)
{
	cpumask_var_t *threads_per_core = NULL;
	int *core_nid = NULL;
	cpumask_var_t *node_cpus = NULL;
	cpumask_var_t *core_cpus = NULL;
	unsigned int nr_cores = 0;

	ne_detach_cpu_pool(&threads_per_core, &core_nid, &node_cpus, &core_cpus,
			   &nr_cores);

	if (!threads_per_core)
		return;

	ne_online_core_slots(threads_per_core, nr_cores);

	ne_free_core_slots(threads_per_core, core_nid, node_cpus, core_cpus,
			   nr_cores);
}

/**
 * ne_snapshot_cpu_pool() - Copy out the CPUs the NE CPU pool holds.
 * @cpu_pool:	CPU mask to fill in with the CPUs from the NE CPU pool.
 *
 * Context: Process context.
 */
static void ne_snapshot_cpu_pool(struct cpumask *cpu_pool)
{
	unsigned int i = 0;

	mutex_lock(&ne_cpu_pool.mutex);

	for (i = 0; i < ne_cpu_pool.nr_parent_vm_cores; i++)
		cpumask_or(cpu_pool, cpu_pool, ne_cpu_pool.avail_threads_per_core[i]);

	mutex_unlock(&ne_cpu_pool.mutex);
}

/**
 * ne_replace_cpu_pool() - Replace the NE CPU pool with the one a CPU list names.
 * @val:	NE CPU pool string value.
 * @kp :	NE kernel parameter associated with the NE CPU pool.
 *
 * Context: Process context.
 * Return:
 * * 0 on success.
 * * Negative return value on failure.
 */
static int ne_replace_cpu_pool(const char *val, const struct kernel_param *kp)
{
	char error_val[] = "";
	cpumask_var_t cpu_pool;
	cpumask_var_t old_pool;
	struct ne_pci_dev *ne_pci_dev = NULL;
	cpumask_var_t *threads_per_core = NULL;
	int *core_nid = NULL;
	cpumask_var_t *node_cpus = NULL;
	cpumask_var_t *core_cpus = NULL;
	unsigned int nr_cores = 0;
	unsigned int nr_enclaves = 0;
	int rc = -EINVAL;

	if (!zalloc_cpumask_var(&cpu_pool, GFP_KERNEL))
		return -ENOMEM;

	if (!zalloc_cpumask_var(&old_pool, GFP_KERNEL)) {
		free_cpumask_var(cpu_pool);

		return -ENOMEM;
	}

	rc = down_read_killable(&ne_devs.lock);
	if (rc)
		goto free_cpumasks;

	ne_pci_dev = ne_devs.ne_pci_dev;

	/*
	 * Keep the enclave list from gaining an entry while the pool is being
	 * replaced, so that no enclave ends up holding a core count that
	 * describes a pool that is already gone. The list lives in the PCI
	 * device, which is not bound yet when this runs for a value given on
	 * the kernel command line; nothing can create an enclave then either.
	 */
	if (ne_pci_dev) {
		rc = mutex_lock_killable(&ne_pci_dev->enclaves_list_mutex);
		if (rc)
			goto unlock_devs;
	}

	mutex_lock(&ne_cpu_pool.mutex);
	nr_enclaves = ne_cpu_pool.nr_enclaves;
	mutex_unlock(&ne_cpu_pool.mutex);

	if (nr_enclaves) {
		pr_err("%s: The CPU pool is used by enclave(s)\n", ne_misc_dev.name);

		rc = -EPERM;

		goto unlock;
	}

	/*
	 * Refuse a list the parameter buffer cannot hold before the detach
	 * below, so that the copy at the end of the replace cannot fail
	 * once the new pool is in place.
	 */
	if (strlen(val) >= NE_CPUS_SIZE) {
		pr_err("%s: The CPU list does not fit ne_cpus\n", ne_misc_dev.name);

		rc = -ENOSPC;

		goto unlock;
	}

	/*
	 * Parse the list before the detach below takes the pool out of the
	 * driver's view, so that a value that does not parse leaves it in
	 * place.
	 */
	rc = cpulist_parse(val, cpu_pool);
	if (rc < 0) {
		pr_err("%s: Error in cpulist parse [rc=%d]\n", ne_misc_dev.name, rc);

		goto unlock;
	}

	/*
	 * Take the pool out of the driver's view while the enclave list is
	 * still locked, so an enclave created once the locks drop sees no pool
	 * instead of the one that is going away. The CPUs change state only
	 * after the locks drop: remove_cpu() and add_cpu() take
	 * device_hotplug_lock, which ACPI hotplug holds around the probe and
	 * remove callbacks, and those take ne_devs.lock.
	 */
	ne_snapshot_cpu_pool(old_pool);

	ne_detach_cpu_pool(&threads_per_core, &core_nid, &node_cpus, &core_cpus,
			   &nr_cores);

	if (ne_pci_dev)
		mutex_unlock(&ne_pci_dev->enclaves_list_mutex);

	up_read(&ne_devs.lock);

	if (threads_per_core) {
		ne_online_core_slots(threads_per_core, nr_cores);

		ne_free_core_slots(threads_per_core, core_nid, node_cpus, core_cpus,
				   nr_cores);
	}

	rc = ne_setup_cpu_pool(cpu_pool);
	if (rc < 0) {
		pr_err("%s: Error in setup CPU pool [rc=%d]\n", ne_misc_dev.name, rc);

		if (cpumask_empty(old_pool) || ne_setup_cpu_pool(old_pool) < 0)
			param_set_copystring(error_val, kp);

		goto free_cpumasks;
	}

	rc = param_set_copystring(val, kp);
	if (rc < 0) {
		pr_err("%s: Error in param set copystring [rc=%d]\n", ne_misc_dev.name, rc);

		ne_teardown_cpu_pool();

		if (cpumask_empty(old_pool) || ne_setup_cpu_pool(old_pool) < 0)
			param_set_copystring(error_val, kp);
	}

	goto free_cpumasks;

unlock:
	if (ne_pci_dev)
		mutex_unlock(&ne_pci_dev->enclaves_list_mutex);

unlock_devs:
	up_read(&ne_devs.lock);

free_cpumasks:
	free_cpumask_var(old_pool);

	free_cpumask_var(cpu_pool);

	return rc;
}

/**
 * ne_set_kernel_param() - Set the NE CPU pool value via the NE kernel parameter.
 * @val:	NE CPU pool string value.
 * @kp :	NE kernel parameter associated with the NE CPU pool.
 *
 * Context: Process context.
 * Return:
 * * 0 on success.
 * * Negative return value on failure.
 */
static int ne_set_kernel_param(const char *val, const struct kernel_param *kp)
{
	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	/*
	 * A value on the kernel command line reaches this from the parse_args()
	 * call in start_kernel(), which runs before mm_core_init() has brought
	 * up the allocator a cpumask comes from and long before smp_init() has
	 * brought online the CPUs a pool is built out of. Keep the value and
	 * leave the pool to ne_init(), which runs from do_basic_setup() with
	 * both of those behind it. A value from modprobe or from sysfs arrives
	 * with the system already up and is applied here.
	 */
	if (system_state == SYSTEM_BOOTING) {
		ne_cpus_kp = kp;

		return param_set_copystring(val, kp);
	}

	return ne_replace_cpu_pool(val, kp);
}

/**
 * ne_free_kernel_param() - Tear down the NE CPU pool when the module goes away.
 * @arg:	The NE kernel parameter argument, unused.
 *
 * The module loader calls this when a load fails at or after argument
 * parsing, and on unload once the parameter files are gone, so no write to
 * the parameter can still be running. ne_exit() does not run for a failed
 * load and can run while a write is still building a pool, so tear the pool
 * down here too.
 *
 * Context: Process context. No driver lock may be held.
 */
static void ne_free_kernel_param(void *arg)
{
	ne_teardown_cpu_pool();
}

/**
 * ne_donated_cpu() - Check if the provided CPU is already used by the enclave.
 * @ne_enclave :	Private data associated with the current enclave.
 * @cpu:		CPU to check if already used.
 *
 * Context: Process context. This function is called with the ne_enclave mutex held.
 * Return:
 * * True if the provided CPU is already used by the enclave.
 * * False otherwise.
 */
static bool ne_donated_cpu(struct ne_enclave *ne_enclave, unsigned int cpu)
{
	if (cpumask_test_cpu(cpu, ne_enclave->vcpu_ids))
		return true;

	return false;
}

/**
 * ne_cpu_pool_core() - Find the core slot of a CPU in the NE CPU pool.
 * @cpu:	CPU to look up.
 *
 * Context: Process context. This function is called with the ne_cpu_pool mutex
 *	    held.
 * Return:
 * * Index of the core slot that holds @cpu.
 * * -1 if @cpu is not in the pool.
 */
static int ne_cpu_pool_core(unsigned int cpu)
{
	unsigned int i = 0;

	if (!cpumask_test_cpu(cpu, &ne_cpu_pool.total_cpus))
		return -1;

	for (i = 0; i < ne_cpu_pool.nr_parent_vm_cores; i++)
		if (cpumask_test_cpu(cpu, ne_cpu_pool.core_cpus[i]))
			return i;

	return -1;
}

/**
 * ne_get_floating_vcpu_id() - Choose a vCPU id for a slot whose vCPUs the host
 *				schedules.
 * @ne_enclave :	Private data associated with the current enclave.
 * @vcpu_id:		The chosen vCPU id, set on success.
 * @lowest_id:		The lowest id the caller allows to be chosen.
 * @nid:		The NUMA node the vCPU should land on, or NUMA_NO_NODE
 *			for no preference.
 *
 * The host schedules such a vCPU wherever it schedules the parent's own
 * threads, so no core is taken and there is no pool to take one out of. It
 * reads the id as the parent CPU to schedule the vCPU alongside, so
 * cpu_to_node() on the id says which node the vCPU lands on, and only a free
 * id on @nid is chosen. A node with no free id fails instead of yielding an
 * id on another node. Without NE_ENCLAVE_PCIE_NUMA_MODE the hypervisor
 * refuses a slot whose vCPUs straddle nodes, and the caller would only learn
 * that when it starts the enclave.
 *
 * A free id whose SMT sibling already holds one of the enclave's vCPUs comes
 * first, so the vCPUs fill whole cores the way they do for a slot that takes
 * its cores from the pool. Otherwise the lowest free id is chosen. The siblings
 * and the node of a CPU in the NE CPU pool come from what the pool recorded
 * while the CPU was online, because the pool may have taken it offline since.
 * An id that is not a possible CPU names no host CPU and is only chosen when
 * @nid is NUMA_NO_NODE.
 *
 * @lowest_id is 1 where the caller hands the id back in the same word it
 * read the request from, since zero is the request there.
 *
 * Context: Process context. This function is called with the ne_enclave mutex held.
 * Return:
 * * 0 on success.
 * * Negative return value on failure.
 */
static int ne_get_floating_vcpu_id(struct ne_enclave *ne_enclave, u32 *vcpu_id,
				   unsigned int lowest_id, int nid)
{
	const struct cpumask *siblings;
	unsigned int first = nr_cpu_ids;
	unsigned int cpu;
	int core;

	mutex_lock(&ne_cpu_pool.mutex);

	for (cpu = lowest_id; cpu < nr_cpu_ids; cpu++) {
		if (cpumask_test_cpu(cpu, ne_enclave->vcpu_ids))
			continue;

		if (!cpu_possible(cpu)) {
			if (nid != NUMA_NO_NODE)
				continue;

			if (first == nr_cpu_ids)
				first = cpu;

			continue;
		}

		core = ne_cpu_pool_core(cpu);
		if (core >= 0)
			siblings = ne_cpu_pool.core_cpus[core];
		else
			siblings = topology_sibling_cpumask(cpu);

		if (nid != NUMA_NO_NODE &&
		    (core >= 0 ? ne_cpu_pool.core_nid[core] : cpu_to_node(cpu)) != nid)
			continue;

		if (first == nr_cpu_ids)
			first = cpu;

		if (cpumask_intersects(ne_enclave->vcpu_ids, siblings))
			break;
	}

	mutex_unlock(&ne_cpu_pool.mutex);

	if (cpu >= nr_cpu_ids)
		cpu = first;

	if (cpu >= nr_cpu_ids)
		return -NE_ERR_INVALID_VCPU;

	*vcpu_id = cpu;

	return 0;
}

/**
 * ne_get_unused_core_from_cpu_pool() - Get the id of a full core from the
 *					NE CPU pool.
 * @nid:	Required NUMA node for the core, or NUMA_NO_NODE for no
 *		node constraint.
 *
 * When @nid names a specific node, only a free core whose CPUs are
 * on that node is returned; if none is available the function returns -1
 * rather than spilling onto another node. When @nid is NUMA_NO_NODE, any
 * free core is returned.
 *
 * Context: Process context. This function is called with the ne_enclave and
 *	    ne_cpu_pool mutexes held.
 * Return:
 * * Core id.
 * * -1 if no CPU core available in the pool.
 */
static int ne_get_unused_core_from_cpu_pool(int nid)
{
	unsigned int i = 0;

	for (i = 0; i < ne_cpu_pool.nr_parent_vm_cores; i++) {
		if (cpumask_empty(ne_cpu_pool.avail_threads_per_core[i]))
			continue;
		if (nid != NUMA_NO_NODE && ne_cpu_pool.core_nid[i] != nid)
			continue;
		return i;
	}

	return -1;
}

/**
 * ne_set_enclave_threads_per_core() - Set the threads of the provided core in
 *				       the enclave data structure.
 * @ne_enclave :	Private data associated with the current enclave.
 * @core_id:		Core id to get its threads from the NE CPU pool.
 * @vcpu_id:		vCPU id part of the provided core.
 *
 * Context: Process context. This function is called with the ne_enclave and
 *	    ne_cpu_pool mutexes held.
 * Return:
 * * 0 on success.
 * * Negative return value on failure.
 */
static int ne_set_enclave_threads_per_core(struct ne_enclave *ne_enclave,
					   int core_id, u32 vcpu_id)
{
	unsigned int cpu = 0;

	if (core_id < 0 && vcpu_id == 0) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "No CPUs available in NE CPU pool\n");

		return -NE_ERR_NO_CPUS_AVAIL_IN_POOL;
	}

	if (core_id < 0) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "CPU %d is not in NE CPU pool\n", vcpu_id);

		return -NE_ERR_VCPU_NOT_IN_CPU_POOL;
	}

	if (core_id >= min(ne_enclave->nr_parent_vm_cores,
			   ne_cpu_pool.nr_parent_vm_cores)) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "Invalid core id %d - ne_enclave\n", core_id);

		return -NE_ERR_VCPU_INVALID_CPU_CORE;
	}

	for_each_cpu(cpu, ne_cpu_pool.avail_threads_per_core[core_id])
		cpumask_set_cpu(cpu, ne_enclave->threads_per_core[core_id]);

	cpumask_or(&ne_cpu_pool.used_cpus, &ne_cpu_pool.used_cpus,
		   ne_cpu_pool.avail_threads_per_core[core_id]);

	cpumask_clear(ne_cpu_pool.avail_threads_per_core[core_id]);

	return 0;
}

/**
 * ne_get_cpu_from_cpu_pool() - Get a CPU from the NE CPU pool, either from the
 *				remaining sibling(s) of a CPU core or the first
 *				sibling of a new CPU core.
 * @ne_enclave :	Private data associated with the current enclave.
 * @vcpu_id:		vCPU to get from the NE CPU pool.
 * @nid:		Required NUMA node for a newly taken core, or
 *			NUMA_NO_NODE for no node constraint. A core already
 *			held by the enclave is subject to the same
 *			constraint, so that a run of requests for one node
 *			does not hand back a sibling on another.
 *
 * The sibling walk reads ne_enclave->threads_per_core[] and
 * ne_cpu_pool.core_nid[] at the same index, and stays below the smaller of
 * their two lengths.
 *
 * Context: Process context. This function is called with the ne_enclave mutex
 *	    held, and takes the ne_cpu_pool mutex over the sibling walk and the
 *	    new-core path.
 * Return:
 * * 0 on success.
 * * Negative return value on failure.
 */
static int ne_get_cpu_from_cpu_pool(struct ne_enclave *ne_enclave, u32 *vcpu_id,
				    int nid)
{
	unsigned int nr_cores = 0;
	int core_id = -1;
	unsigned int cpu = 0;
	unsigned int i = 0;
	int rc = -EINVAL;

	mutex_lock(&ne_cpu_pool.mutex);

	nr_cores = min(ne_enclave->nr_parent_vm_cores,
		       ne_cpu_pool.nr_parent_vm_cores);

	/*
	 * If previously allocated a thread of a core to this enclave, first
	 * check remaining sibling(s) for new CPU allocations, so that full
	 * CPU cores are used for the enclave. Cores on a node other than the
	 * requested one are skipped, so a run of requests for one node does
	 * not hand back a sibling on another.
	 */
	for (i = 0; i < nr_cores; i++) {
		if (nid != NUMA_NO_NODE && ne_cpu_pool.core_nid[i] != nid)
			continue;

		for_each_cpu(cpu, ne_enclave->threads_per_core[i])
			if (!ne_donated_cpu(ne_enclave, cpu)) {
				*vcpu_id = cpu;
				rc = 0;

				goto unlock_mutex;
			}
	}

	/*
	 * If no remaining siblings, get a core from the NE CPU pool and keep
	 * track of all the threads in the enclave threads per core data structure.
	 */
	core_id = ne_get_unused_core_from_cpu_pool(nid);

	rc = ne_set_enclave_threads_per_core(ne_enclave, core_id, *vcpu_id);
	if (rc < 0)
		goto unlock_mutex;

	*vcpu_id = cpumask_any(ne_enclave->threads_per_core[core_id]);

	rc = 0;

unlock_mutex:
	mutex_unlock(&ne_cpu_pool.mutex);

	return rc;
}

/**
 * ne_get_vcpu_core_from_cpu_pool() - Get from the NE CPU pool the id of the
 *				      core associated with the provided vCPU.
 * @vcpu_id:	Provided vCPU id to get its associated core id.
 *
 * Context: Process context. This function is called with the ne_enclave and
 *	    ne_cpu_pool mutexes held.
 * Return:
 * * Core id.
 * * -1 if the provided vCPU is not in the pool.
 */
static int ne_get_vcpu_core_from_cpu_pool(u32 vcpu_id)
{
	int core_id = -1;
	unsigned int i = 0;

	for (i = 0; i < ne_cpu_pool.nr_parent_vm_cores; i++)
		if (cpumask_test_cpu(vcpu_id, ne_cpu_pool.avail_threads_per_core[i])) {
			core_id = i;

			break;
	}

	return core_id;
}

/**
 * ne_check_cpu_in_cpu_pool() - Check if the given vCPU is in the available CPUs
 *				from the pool.
 * @ne_enclave :	Private data associated with the current enclave.
 * @vcpu_id:		ID of the vCPU to check if available in the NE CPU pool.
 *
 * Context: Process context. This function is called with the ne_enclave mutex held.
 * Return:
 * * 0 on success.
 * * Negative return value on failure.
 */
static int ne_check_cpu_in_cpu_pool(struct ne_enclave *ne_enclave, u32 vcpu_id)
{
	int core_id = -1;
	unsigned int i = 0;
	int rc = -EINVAL;

	if (ne_donated_cpu(ne_enclave, vcpu_id)) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "CPU %d already used\n", vcpu_id);

		return -NE_ERR_VCPU_ALREADY_USED;
	}

	/*
	 * If previously allocated a thread of a core to this enclave, but not
	 * the full core, first check remaining sibling(s).
	 */
	for (i = 0; i < ne_enclave->nr_parent_vm_cores; i++)
		if (cpumask_test_cpu(vcpu_id, ne_enclave->threads_per_core[i]))
			return 0;

	mutex_lock(&ne_cpu_pool.mutex);

	/*
	 * If no remaining siblings, get from the NE CPU pool the core
	 * associated with the vCPU and keep track of all the threads in the
	 * enclave threads per core data structure.
	 */
	core_id = ne_get_vcpu_core_from_cpu_pool(vcpu_id);

	rc = ne_set_enclave_threads_per_core(ne_enclave, core_id, vcpu_id);
	if (rc < 0)
		goto unlock_mutex;

	rc = 0;

unlock_mutex:
	mutex_unlock(&ne_cpu_pool.mutex);

	return rc;
}

/**
 * ne_add_vcpu_ioctl() - Add a vCPU to the slot associated with the current
 *			 enclave.
 * @ne_enclave :	Private data associated with the current enclave.
 * @vcpu_id:		ID of the CPU to be associated with the given slot,
 *			apic id on x86.
 *
 * Context: Process context. This function is called with the ne_enclave mutex held.
 * Return:
 * * 0 on success.
 * * Negative return value on failure.
 */
static int ne_add_vcpu_ioctl(struct ne_enclave *ne_enclave, u32 vcpu_id)
{
	struct ne_pci_dev_cmd_reply cmd_reply = {};
	struct pci_dev *pdev = ne_devs.ne_pci_dev->pdev;
	int rc = -EINVAL;
	struct slot_add_vcpu_req slot_add_vcpu_req = {};

	if (ne_enclave->mm != current->mm)
		return -EIO;

	slot_add_vcpu_req.slot_uid = ne_enclave->slot_uid;
	slot_add_vcpu_req.vcpu_id = vcpu_id;

	rc = ne_do_request(pdev, SLOT_ADD_VCPU,
			   &slot_add_vcpu_req, sizeof(slot_add_vcpu_req),
			   &cmd_reply, sizeof(cmd_reply));
	if (rc < 0) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "Error in slot add vCPU [rc=%d]\n", rc);

		return rc;
	}

	cpumask_set_cpu(vcpu_id, ne_enclave->vcpu_ids);

	ne_enclave->nr_vcpus++;

	return 0;
}

/**
 * ne_sanity_check_user_mem_region() - Sanity check the user space memory
 *				       region received during the set user
 *				       memory region ioctl call.
 * @ne_enclave :	Private data associated with the current enclave.
 * @mem_region :	User space memory region to be sanity checked.
 *
 * Context: Process context. This function is called with the ne_enclave mutex held.
 * Return:
 * * 0 on success.
 * * Negative return value on failure.
 */
static int ne_sanity_check_user_mem_region(struct ne_enclave *ne_enclave,
					   struct ne_user_memory_region mem_region)
{
	struct ne_mem_region *ne_mem_region = NULL;

	if (ne_enclave->mm != current->mm)
		return -EIO;

	if (mem_region.memory_size & (NE_MIN_MEM_REGION_SIZE - 1)) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "User space memory size is not multiple of 2 MiB\n");

		return -NE_ERR_INVALID_MEM_REGION_SIZE;
	}

	if (!IS_ALIGNED(mem_region.userspace_addr, NE_MIN_MEM_REGION_SIZE)) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "User space address is not 2 MiB aligned\n");

		return -NE_ERR_UNALIGNED_MEM_REGION_ADDR;
	}

	if ((mem_region.userspace_addr & (NE_MIN_MEM_REGION_SIZE - 1)) ||
	    !access_ok((void __user *)(unsigned long)mem_region.userspace_addr,
		       mem_region.memory_size)) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "Invalid user space address range\n");

		return -NE_ERR_INVALID_MEM_REGION_ADDR;
	}

	list_for_each_entry(ne_mem_region, &ne_enclave->mem_regions_list,
			    mem_region_list_entry) {
		u64 memory_size = ne_mem_region->memory_size;
		u64 userspace_addr = ne_mem_region->userspace_addr;

		if ((userspace_addr <= mem_region.userspace_addr &&
		     mem_region.userspace_addr < (userspace_addr + memory_size)) ||
		    (mem_region.userspace_addr <= userspace_addr &&
		    (mem_region.userspace_addr + mem_region.memory_size) > userspace_addr)) {
			dev_err_ratelimited(ne_misc_dev.this_device,
					    "User space memory region already used\n");

			return -NE_ERR_MEM_REGION_ALREADY_USED;
		}
	}

	return 0;
}

/**
 * ne_sanity_check_user_mem_region_page() - Sanity check a page from the user space
 *					    memory region received during the set
 *					    user memory region ioctl call.
 * @ne_enclave :	Private data associated with the current enclave.
 * @mem_region_page:	Page from the user space memory region to be sanity checked.
 *
 * Context: Process context. This function is called with the ne_enclave mutex held.
 * Return:
 * * 0 on success.
 * * Negative return value on failure.
 */
static int ne_sanity_check_user_mem_region_page(struct ne_enclave *ne_enclave,
						struct page *mem_region_page)
{
	if (!PageHuge(mem_region_page)) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "Not a hugetlbfs page\n");

		return -NE_ERR_MEM_NOT_HUGE_PAGE;
	}

	if (page_size(mem_region_page) & (NE_MIN_MEM_REGION_SIZE - 1)) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "Page size not multiple of 2 MiB\n");

		return -NE_ERR_INVALID_PAGE_SIZE;
	}

	if (ne_enclave->numa_node != NUMA_NO_NODE &&
	    ne_enclave->numa_node != page_to_nid(mem_region_page)) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "Page is not from NUMA node %d\n",
				    ne_enclave->numa_node);

		return -NE_ERR_MEM_DIFFERENT_NUMA_NODE;
	}

	return 0;
}

/**
 * ne_sanity_check_phys_mem_region() - Sanity check the start address and the size
 *                                     of a physical memory region.
 * @phys_mem_region_paddr : Physical start address of the region to be sanity checked.
 * @phys_mem_region_size  : Length of the region to be sanity checked.
 *
 * Context: Process context. This function is called with the ne_enclave mutex held.
 * Return:
 * * 0 on success.
 * * Negative return value on failure.
 */
static int ne_sanity_check_phys_mem_region(u64 phys_mem_region_paddr,
					   u64 phys_mem_region_size)
{
	if (phys_mem_region_size & (NE_MIN_MEM_REGION_SIZE - 1)) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "Physical mem region size is not multiple of 2 MiB\n");

		return -EINVAL;
	}

	if (!IS_ALIGNED(phys_mem_region_paddr, NE_MIN_MEM_REGION_SIZE)) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "Physical mem region address is not 2 MiB aligned\n");

		return -EINVAL;
	}

	return 0;
}

/**
 * ne_merge_phys_contig_memory_regions() - Add a memory region and merge the adjacent
 *                                         regions if they are physically contiguous.
 * @phys_contig_regions : Private data associated with the contiguous physical memory regions.
 * @page_paddr :          Physical start address of the region to be added.
 * @page_size :           Length of the region to be added.
 *
 * Context: Process context. This function is called with the ne_enclave mutex held.
 * Return:
 * * 0 on success.
 * * Negative return value on failure.
 */
static int
ne_merge_phys_contig_memory_regions(struct ne_phys_contig_mem_regions *phys_contig_regions,
				    u64 page_paddr, u64 page_size)
{
	unsigned long num = phys_contig_regions->num;
	int rc = 0;

	rc = ne_sanity_check_phys_mem_region(page_paddr, page_size);
	if (rc < 0)
		return rc;

	/* Physically contiguous, just merge */
	if (num && (phys_contig_regions->regions[num - 1].end + 1) == page_paddr) {
		phys_contig_regions->regions[num - 1].end += page_size;
	} else {
		phys_contig_regions->regions[num].start = page_paddr;
		phys_contig_regions->regions[num].end = page_paddr + page_size - 1;
		phys_contig_regions->num++;
	}

	return 0;
}

/**
 * ne_set_user_memory_region_ioctl() - Add user space memory region to the slot
 *				       associated with the current enclave.
 * @ne_enclave :	Private data associated with the current enclave.
 * @mem_region :	User space memory region to be associated with the given slot.
 *
 * Context: Process context. This function is called with the ne_enclave mutex held.
 * Return:
 * * 0 on success.
 * * Negative return value on failure.
 */
static int ne_set_user_memory_region_ioctl(struct ne_enclave *ne_enclave,
					   struct ne_user_memory_region mem_region)
{
	long gup_rc = 0;
	unsigned long i = 0;
	unsigned long max_nr_pages = 0;
	unsigned long max_nr_regions = 0;
	unsigned long memory_size = 0;
	struct ne_mem_region *ne_mem_region = NULL;
	struct pci_dev *pdev = ne_devs.ne_pci_dev->pdev;
	struct ne_phys_contig_mem_regions phys_contig_mem_regions = {};
	int rc = -EINVAL;

	rc = ne_sanity_check_user_mem_region(ne_enclave, mem_region);
	if (rc < 0)
		return rc;

	ne_mem_region = kzalloc_obj(*ne_mem_region);
	if (!ne_mem_region)
		return -ENOMEM;

	max_nr_pages = mem_region.memory_size / NE_MIN_MEM_REGION_SIZE;

	/*
	 * The slot takes at most max_mem_regions regions, so one entry more
	 * than it can still take is enough to see that the region does not fit.
	 */
	max_nr_regions = max_nr_pages;
	if (ne_enclave->max_mem_regions - ne_enclave->nr_mem_regions < max_nr_pages)
		max_nr_regions = ne_enclave->max_mem_regions - ne_enclave->nr_mem_regions + 1;

	ne_mem_region->pages = kvzalloc_objs(*ne_mem_region->pages, max_nr_pages,
					     GFP_KERNEL_ACCOUNT | __GFP_NOWARN);
	if (!ne_mem_region->pages) {
		rc = -ENOMEM;

		goto free_mem_region;
	}

	phys_contig_mem_regions.regions = kvzalloc_objs(*phys_contig_mem_regions.regions,
							max_nr_regions,
							GFP_KERNEL_ACCOUNT | __GFP_NOWARN);
	if (!phys_contig_mem_regions.regions) {
		rc = -ENOMEM;

		goto free_mem_region;
	}

	do {
		i = ne_mem_region->nr_pages;

		if (i == max_nr_pages) {
			dev_err_ratelimited(ne_misc_dev.this_device,
					    "Reached max nr of pages in the pages data struct\n");

			rc = -ENOMEM;

			goto put_pages;
		}

		gup_rc = get_user_pages_unlocked(mem_region.userspace_addr + memory_size, 1,
						 ne_mem_region->pages + i, FOLL_GET | FOLL_WRITE);

		if (gup_rc != 1) {
			rc = gup_rc < 0 ? gup_rc : -EFAULT;

			dev_err_ratelimited(ne_misc_dev.this_device,
					    "Error in get user pages [rc=%d]\n", rc);

			goto put_pages;
		}

		/*
		 * Count the reference before the checks below, so that the
		 * put_pages unwind releases this page as well.
		 */
		ne_mem_region->nr_pages++;

		rc = ne_sanity_check_user_mem_region_page(ne_enclave, ne_mem_region->pages[i]);
		if (rc < 0)
			goto put_pages;

		rc = ne_merge_phys_contig_memory_regions(&phys_contig_mem_regions,
							 page_to_phys(ne_mem_region->pages[i]),
							 page_size(ne_mem_region->pages[i]));
		if (rc < 0)
			goto put_pages;

		if ((ne_enclave->nr_mem_regions + phys_contig_mem_regions.num) >
		    ne_enclave->max_mem_regions) {
			dev_err_ratelimited(ne_misc_dev.this_device,
					    "Reached max memory regions %lld\n",
					    ne_enclave->max_mem_regions);

			rc = -NE_ERR_MEM_MAX_REGIONS;

			goto put_pages;
		}

		memory_size += page_size(ne_mem_region->pages[i]);
	} while (memory_size < mem_region.memory_size);

	for (i = 0; i < phys_contig_mem_regions.num; i++) {
		u64 phys_region_addr = phys_contig_mem_regions.regions[i].start;
		u64 phys_region_size = range_len(&phys_contig_mem_regions.regions[i]);

		rc = ne_sanity_check_phys_mem_region(phys_region_addr, phys_region_size);
		if (rc < 0)
			goto put_pages;
	}

	ne_mem_region->memory_size = mem_region.memory_size;
	ne_mem_region->userspace_addr = mem_region.userspace_addr;

	list_add(&ne_mem_region->mem_region_list_entry, &ne_enclave->mem_regions_list);

	for (i = 0; i < phys_contig_mem_regions.num; i++) {
		struct ne_pci_dev_cmd_reply cmd_reply = {};
		struct slot_add_mem_req slot_add_mem_req = {};

		slot_add_mem_req.slot_uid = ne_enclave->slot_uid;
		slot_add_mem_req.paddr = phys_contig_mem_regions.regions[i].start;
		slot_add_mem_req.size = range_len(&phys_contig_mem_regions.regions[i]);

		rc = ne_do_request(pdev, SLOT_ADD_MEM,
				   &slot_add_mem_req, sizeof(slot_add_mem_req),
				   &cmd_reply, sizeof(cmd_reply));
		if (rc < 0) {
			dev_err_ratelimited(ne_misc_dev.this_device,
					    "Error in slot add mem [rc=%d]\n", rc);

			kvfree(phys_contig_mem_regions.regions);

			/*
			 * Exit here without put pages as memory regions may
			 * already been added.
			 */
			return rc;
		}

		ne_enclave->mem_size += slot_add_mem_req.size;
		ne_enclave->nr_mem_regions++;
	}

	kvfree(phys_contig_mem_regions.regions);

	return 0;

put_pages:
	for (i = 0; i < ne_mem_region->nr_pages; i++)
		put_page(ne_mem_region->pages[i]);
free_mem_region:
	kvfree(phys_contig_mem_regions.regions);
	kvfree(ne_mem_region->pages);
	kfree(ne_mem_region);

	return rc;
}

/**
 * ne_start_enclave_ioctl() - Trigger enclave start after the enclave resources,
 *			      such as memory and CPU, have been set.
 * @ne_enclave :		Private data associated with the current enclave.
 * @enclave_start_info :	Enclave info that includes enclave cid and flags.
 *
 * Context: Process context. This function is called with the ne_enclave mutex held.
 * Return:
 * * 0 on success.
 * * Negative return value on failure.
 */
static int ne_start_enclave_ioctl(struct ne_enclave *ne_enclave,
				  struct ne_enclave_start_info *enclave_start_info)
{
	struct ne_pci_dev_cmd_reply cmd_reply = {};
	unsigned int cpu = 0;
	struct enclave_start_req enclave_start_req = {};
	unsigned int i = 0;
	struct pci_dev *pdev = ne_devs.ne_pci_dev->pdev;
	int rc = -EINVAL;

	if (!ne_enclave->nr_mem_regions) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "Enclave has no mem regions\n");

		return -NE_ERR_NO_MEM_REGIONS_ADDED;
	}

	if (ne_enclave->mem_size < NE_MIN_ENCLAVE_MEM_SIZE) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "Enclave memory is less than %ld\n",
				    NE_MIN_ENCLAVE_MEM_SIZE);

		return -NE_ERR_ENCLAVE_MEM_MIN_SIZE;
	}

	if (!ne_enclave->nr_vcpus) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "Enclave has no vCPUs\n");

		return -NE_ERR_NO_VCPUS_ADDED;
	}

	for (i = 0; i < ne_enclave->nr_parent_vm_cores; i++)
		for_each_cpu(cpu, ne_enclave->threads_per_core[i])
			if (!cpumask_test_cpu(cpu, ne_enclave->vcpu_ids)) {
				dev_err_ratelimited(ne_misc_dev.this_device,
						    "Full CPU cores not used\n");

				return -NE_ERR_FULL_CORES_NOT_USED;
			}

	enclave_start_req.enclave_cid = enclave_start_info->enclave_cid;
	enclave_start_req.flags = enclave_start_info->flags;
	enclave_start_req.slot_uid = ne_enclave->slot_uid;

	rc = ne_do_request(pdev, ENCLAVE_START,
			   &enclave_start_req, sizeof(enclave_start_req),
			   &cmd_reply, sizeof(cmd_reply));
	if (rc < 0) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "Error in enclave start [rc=%d]\n", rc);

		return rc;
	}

	WRITE_ONCE(ne_enclave->state, NE_STATE_RUNNING);

	/*
	 * The event worker passes over an enclave that is not running without
	 * waiting for its mutex, so look again at what it may have passed over
	 * while this start was in flight.
	 */
	queue_work(ne_devs.ne_pci_dev->event_wq, &ne_devs.ne_pci_dev->notify_work);

	enclave_start_info->enclave_cid = cmd_reply.start.enclave_cid;

	return 0;
}

/**
 * ne_mux_drop_bit() - Take the bit of an enclave notification out of the bitmap
 *		       of its pooled vector.
 * @ne_pci_dev:		Private data associated with the PCI device.
 * @notify_index:	Notify index of the notification whose bit to take out.
 *
 * The handler leaves a bit it finds no binding for set, so that a bind can take
 * it and deliver the notification it stands for. Once the binding is gone, the
 * bind that bit was waiting for has already happened, and the next bind of the
 * index belongs to whoever holds the notification by then, so leaving the bit
 * would hand one caller's notification to another. It also costs every later
 * interrupt on the vector a lookup for a bit nothing will claim. Take it out.
 *
 * The caller takes the binding out of the xarray first, so at this point no
 * binding for the index is left to look up, and the notification this destroys
 * is one no later scan could have delivered. In the other order a notification
 * the device recorded in between would be left with a live binding and no
 * interrupt of its own still to come.
 *
 * A notification the enclave raises between the two is dropped. It arrived as
 * its caller stopped listening, so the ioctl documentation says a release
 * leaves a later bind of the index no notification to collect.
 *
 * Context: Process context.
 */
static void ne_mux_drop_bit(struct ne_pci_dev *ne_pci_dev, u32 notify_index)
{
	u32 nr_vecs = 0;
	u32 vec_rel = 0;
	u32 bit = 0;

	/*
	 * ne_mux_teardown() sets the pool size back to zero, so take the size
	 * once and do the arithmetic on that copy, as a bind does. Reading the
	 * field again below would divide by whatever it holds by then.
	 */
	nr_vecs = READ_ONCE(ne_pci_dev->mux_nr_vecs);
	if (!nr_vecs)
		return;

	vec_rel = notify_index % nr_vecs;
	bit = notify_index / nr_vecs;
	if (bit >= NE_MUX_MAX_BITS)
		return;

	if (!ne_pci_dev->mux || !ne_pci_dev->mux[vec_rel].bitmap)
		return;

	clear_bit(bit, (unsigned long *)ne_pci_dev->mux[vec_rel].bitmap);
}

/**
 * ne_del_notify_eventfd() - Release the eventfd bound to an enclave
 *			     notification.
 * @ne_enclave :	Private data associated with the current enclave.
 * @ne_pci_dev:		Private data associated with the PCI device, taken by
 *			the caller so that the release runs on the device the
 *			caller looked the enclave up on.
 * @notify_index:	Notify index of the notification to release.
 *
 * Context: Process context.
 * Return:
 * * 0 on success.
 * * Negative return value on failure.
 */
static int ne_del_notify_eventfd(struct ne_enclave *ne_enclave,
				 struct ne_pci_dev *ne_pci_dev, u32 notify_index)
{
	struct ne_notify_binding *notify_binding = NULL;
	struct ne_mux_binding *binding = NULL;
	struct ne_notify_binding *entry = NULL;
	int rc;

	rc = mutex_lock_killable(&ne_enclave->enclave_info_mutex);
	if (rc)
		return rc;

	list_for_each_entry(entry, &ne_enclave->notify_bindings,
			    notify_binding_list_entry) {
		if (entry->notify_index == notify_index) {
			notify_binding = entry;

			break;
		}
	}

	if (!notify_binding) {
		mutex_unlock(&ne_enclave->enclave_info_mutex);

		return -ENOENT;
	}

	binding = xa_erase(&ne_pci_dev->notify_xa, notify_index);
	if (binding) {
		/*
		 * A handler that looked the binding up before the erase can
		 * take the bit after it and then look the index up again. A
		 * bind of the index can run as soon as the unbind returns, so
		 * wait for that handler first. Otherwise its second lookup
		 * finds the new binding and signals a kick the unbind drops.
		 */
		synchronize_rcu();

		ne_mux_binding_free_rcu(binding);
	}

	ne_mux_drop_bit(ne_pci_dev, notify_index);

	list_del(&notify_binding->notify_binding_list_entry);

	mutex_unlock(&ne_enclave->enclave_info_mutex);

	kfree(notify_binding);

	return 0;
}

/**
 * ne_enclave_owns_notify() - Check that NE_ADD_DEVICE reported a notify index
 *			      to an enclave.
 * @ne_enclave :	Private data associated with the current enclave.
 * @notify_index:	Notify index to look for.
 *
 * Context: Process context. This function is called with the ne_enclave mutex
 *	    held.
 * Return: true if one of the enclave's devices has the notify index.
 */
static bool ne_enclave_owns_notify(struct ne_enclave *ne_enclave,
				   u32 notify_index)
{
	struct ne_device_wiring *dev = NULL;
	unsigned int i = 0;

	list_for_each_entry(dev, &ne_enclave->devices, list_entry) {
		if (dev->info_notify_index == notify_index)
			return true;

		for (i = 0; i < dev->num_vqs; i++)
			if (dev->notify_index[i] == notify_index)
				return true;
	}

	return false;
}

/**
 * ne_set_notify_eventfd() - Bind an eventfd to an enclave notification.
 * @ne_enclave :	Private data associated with the current enclave.
 * @notify:		The eventfd and the notify index.
 *
 * Context: Process context.
 * Return:
 * * 0 on success.
 * * Negative return value on failure.
 */
static int ne_set_notify_eventfd(struct ne_enclave *ne_enclave,
				 struct ne_notify_eventfd *notify)
{
	struct ne_pci_dev *ne_pci_dev = ne_devs.ne_pci_dev;
	struct ne_notify_binding *notify_binding = NULL;
	struct ne_mux_binding *binding = NULL;
	struct ne_notify_binding *entry = NULL;
	struct ne_mux_binding *old = NULL;
	struct eventfd_ctx *ctx = NULL;
	bool rebind = false;
	u32 nr_vecs = 0;
	u32 max_bit = 0;
	int rc = -EINVAL;
	u32 vec_rel = 0;
	u32 bit = 0;

	/*
	 * ne_mux_teardown() sets the pool size back to zero, so take the size
	 * once and do the arithmetic on that copy. Reading the field again
	 * below would divide by whatever it holds by then.
	 */
	nr_vecs = READ_ONCE(ne_pci_dev->mux_nr_vecs);
	if (!nr_vecs)
		return -EINVAL;

	vec_rel = notify->notify_index % nr_vecs;
	bit = notify->notify_index / nr_vecs;
	if (bit >= NE_MUX_MAX_BITS)
		return -EINVAL;

	if (notify->fd == NE_EVENTFD_UNBIND)
		return ne_del_notify_eventfd(ne_enclave, ne_pci_dev,
					     notify->notify_index);

	ctx = eventfd_ctx_fdget(notify->fd);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	binding = kzalloc_obj(*binding);
	if (!binding) {
		rc = -ENOMEM;

		goto put_ctx;
	}

	binding->ctx = ctx;

	notify_binding = kzalloc_obj(*notify_binding);
	if (!notify_binding) {
		rc = -ENOMEM;

		goto free_binding;
	}

	notify_binding->notify_index = notify->notify_index;

	rc = mutex_lock_killable(&ne_enclave->enclave_info_mutex);
	if (rc)
		goto free_notify_binding;

	/*
	 * A notify index names a notification across the whole NE PCI device,
	 * so an enclave only binds the ones NE_ADD_DEVICE reported to it.
	 */
	if (!ne_enclave_owns_notify(ne_enclave, notify->notify_index)) {
		rc = -EINVAL;

		goto unlock_mutex;
	}

	list_for_each_entry(entry, &ne_enclave->notify_bindings,
			    notify_binding_list_entry) {
		if (entry->notify_index == notify->notify_index) {
			rebind = true;

			break;
		}
	}

	if (rebind) {
		/*
		 * This enclave owns the notify index and, by the invariant the
		 * fresh bind below upholds, is the only owner of its xarray
		 * entry, so the entry that comes back is the binding it set
		 * last time.
		 */
		old = xa_store(&ne_pci_dev->notify_xa, notify->notify_index, binding,
			       GFP_KERNEL);
		if (xa_is_err(old)) {
			rc = xa_err(old);

			goto unlock_mutex;
		}

		if (old)
			ne_mux_binding_free_rcu(old);

		kfree(notify_binding);
	} else {
		/*
		 * Bind against an empty entry so that an enclave which asks
		 * for a notify index another one still owns leaves that owner's
		 * eventfd in place.
		 */
		old = xa_cmpxchg(&ne_pci_dev->notify_xa, notify->notify_index, NULL,
				 binding, GFP_KERNEL);
		if (xa_is_err(old)) {
			rc = xa_err(old);

			goto unlock_mutex;
		}

		if (old) {
			rc = -EEXIST;

			goto unlock_mutex;
		}

		list_add(&notify_binding->notify_binding_list_entry,
			 &ne_enclave->notify_bindings);
	}

	/*
	 * Raise the scan bound of the vector the notification shares. Enclaves
	 * bind under their own mutex, so two of them can reach the same vector
	 * at once and a plain read-modify-write would lose a raise and with it
	 * a notification.
	 */
	max_bit = READ_ONCE(ne_pci_dev->mux[vec_rel].max_bit);
	while (bit > max_bit)
		if (try_cmpxchg(&ne_pci_dev->mux[vec_rel].max_bit, &max_bit,
				bit))
			break;

	/*
	 * The device may have set the bit of this queue before there was a
	 * binding to deliver it on, and the handler leaves a bit it has no
	 * binding for set, so that bit is still there to be taken. Take it
	 * here, after the binding is in the xarray so that a handler taking it
	 * instead of this path finds the binding, and after the raise above so
	 * that such a handler reaches the word the bit is in. The handler takes
	 * a bit with an atomic read-modify-write on the same word, so exactly
	 * one of the two consumes it. The bitmap words are the width the device
	 * writes them in, which is the width the bit numbering of the handler
	 * is in as well. Count the bit as delivered here, so that a bit this path
	 * takes is counted where it is taken the way one the handler takes is.
	 */
	if (test_and_clear_bit(bit, (unsigned long *)ne_pci_dev->mux[vec_rel].bitmap)) {
		atomic64_inc(&ne_pci_dev->mux[vec_rel].nr_delivered);
		atomic64_inc(&binding->nr_signals);

		eventfd_signal(binding->ctx);
	}

	mutex_unlock(&ne_enclave->enclave_info_mutex);

	return 0;

unlock_mutex:
	mutex_unlock(&ne_enclave->enclave_info_mutex);
free_notify_binding:
	kfree(notify_binding);
free_binding:
	kfree(binding);
put_ctx:
	eventfd_ctx_put(ctx);

	return rc;
}

/**
 * ne_enclave_remove_all_notify_binding_entries() - Remove all the enclave
 *						    notification bindings from
 *						    the device wide bindings
 *						    xarray.
 * @ne_enclave :	Private data associated with the current enclave.
 * @ne_pci_dev:		Private data associated with the PCI device, taken by
 *			the caller so that the removal runs on the device the
 *			caller looked the enclave up on.
 *
 * Context: Process context. This function is called with the enclave
 *	    information mutex held.
 */
static void ne_enclave_remove_all_notify_binding_entries(struct ne_enclave *ne_enclave,
							 struct ne_pci_dev *ne_pci_dev)
{
	struct ne_notify_binding *notify_binding = NULL;
	struct ne_notify_binding *notify_binding_tmp = NULL;
	struct ne_mux_binding *binding = NULL;

	list_for_each_entry_safe(notify_binding, notify_binding_tmp,
				 &ne_enclave->notify_bindings,
				 notify_binding_list_entry) {
		binding = xa_erase(&ne_pci_dev->notify_xa, notify_binding->notify_index);
		if (binding)
			ne_mux_binding_free_rcu(binding);

		ne_mux_drop_bit(ne_pci_dev, notify_binding->notify_index);

		list_del(&notify_binding->notify_binding_list_entry);

		kfree(notify_binding);
	}
}

/**
 * ne_doorbell_write() - Ring the doorbell of the virtqueue of a binding.
 * @binding:	Doorbell binding with its doorbell address set.
 *
 * Context: Process context or interrupt context.
 */
static void ne_doorbell_write(struct ne_doorbell_binding *binding)
{
	iowrite16(binding->offset / sizeof(u16), binding->doorbell);
}

/**
 * ne_doorbell_ring() - Ring the doorbell of the virtqueue an eventfd is bound
 *			to.
 * @wait:	Wait queue entry of the binding, sitting on the eventfd.
 * @mode:	Wake up mode, unused.
 * @sync:	Wake up sync flag, unused.
 * @key:	Poll events the eventfd has woken up for.
 *
 * Context: Process context or interrupt context.
 * Return: 0, so that the entry keeps sitting on the eventfd.
 */
static int ne_doorbell_ring(wait_queue_entry_t *wait, unsigned int mode,
			    int sync, void *key)
{
	struct ne_doorbell_binding *binding = NULL;
	u64 cnt = 0;

	if (!(key_to_poll(key) & EPOLLIN))
		return 0;

	binding = container_of(wait, struct ne_doorbell_binding, wait);

	eventfd_ctx_do_read(binding->ctx, &cnt);

	ne_doorbell_write(binding);

	return 0;
}

/**
 * ne_doorbell_queue_proc() - Put the wait queue entry of a doorbell binding on
 *			      the wait queue of its eventfd.
 * @file:	Eventfd the binding is being armed on.
 * @wqh:	Wait queue head of the eventfd.
 * @pt:		Poll table of the binding.
 *
 * Context: Process context.
 */
static void ne_doorbell_queue_proc(struct file *file, wait_queue_head_t *wqh,
				   poll_table *pt)
{
	struct ne_doorbell_binding *binding = NULL;

	binding = container_of(pt, struct ne_doorbell_binding, pt);

	binding->wqh = wqh;

	add_wait_queue(wqh, &binding->wait);
}

/**
 * ne_doorbell_arm() - Have a signal of an eventfd ring the doorbell of a
 *		       binding.
 * @binding:	Doorbell binding with its eventfd and doorbell address set.
 * @file:	Eventfd of the binding.
 *
 * Context: Process context. This function is called with the ne_enclave mutex
 *	    held.
 */
static void ne_doorbell_arm(struct ne_doorbell_binding *binding,
			    struct file *file)
{
	__poll_t mask = 0;

	init_waitqueue_func_entry(&binding->wait, ne_doorbell_ring);
	init_poll_funcptr(&binding->pt, ne_doorbell_queue_proc);

	mask = vfs_poll(file, &binding->pt);

	/*
	 * Ring for a signal the eventfd was already carrying. The count stays
	 * on the eventfd for the wake up path to take, which runs with the
	 * lock eventfd_ctx_do_read() needs held.
	 */
	if (mask & EPOLLIN)
		ne_doorbell_write(binding);
}

/**
 * ne_doorbell_disarm() - Stop a signal of an eventfd from ringing the doorbell
 *			  of a binding and give up the eventfd.
 * @binding:	Armed doorbell binding.
 *
 * Context: Process context. This function is called with the ne_enclave mutex
 *	    held.
 */
static void ne_doorbell_disarm(struct ne_doorbell_binding *binding)
{
	remove_wait_queue(binding->wqh, &binding->wait);

	eventfd_ctx_put(binding->ctx);
}

/**
 * ne_doorbell_binding_remove() - Remove one doorbell binding from the enclave
 *				  that owns it.
 * @binding:	Doorbell binding of the enclave.
 *
 * Context: Process context. This function is called with the ne_enclave mutex
 *	    held.
 */
static void ne_doorbell_binding_remove(struct ne_doorbell_binding *binding)
{
	ne_doorbell_disarm(binding);

	list_del(&binding->doorbell_binding_list_entry);

	kfree(binding);
}

/**
 * ne_enclave_remove_all_doorbell_binding_entries() - Remove all the doorbell
 *						     binding entries from the
 *						     enclave data structure.
 * @ne_enclave:	Private data associated with the current enclave.
 *
 * Context: Process context. This function is called with the ne_enclave mutex
 *	    held.
 */
static void ne_enclave_remove_all_doorbell_binding_entries(struct ne_enclave *ne_enclave)
{
	struct ne_doorbell_binding *binding = NULL;
	struct ne_doorbell_binding *binding_tmp = NULL;

	list_for_each_entry_safe(binding, binding_tmp,
				 &ne_enclave->doorbell_bindings,
				 doorbell_binding_list_entry)
		ne_doorbell_binding_remove(binding);
}

/**
 * ne_del_vring_call() - Release the eventfd bound to the doorbell of an enclave
 *			 virtqueue.
 * @ne_enclave:		Private data associated with the current enclave.
 * @doorbell_offset:	Offset the NE PCI device gave the doorbell of the
 *			virtqueue in the doorbell window.
 *
 * Context: Process context.
 * Return:
 * * 0 on success.
 * * Negative return value on failure.
 */
static int ne_del_vring_call(struct ne_enclave *ne_enclave, u16 doorbell_offset)
{
	struct ne_doorbell_binding *binding = NULL;
	struct ne_doorbell_binding *entry = NULL;
	int rc;

	rc = mutex_lock_killable(&ne_enclave->enclave_info_mutex);
	if (rc)
		return rc;

	list_for_each_entry(entry, &ne_enclave->doorbell_bindings,
			    doorbell_binding_list_entry) {
		if (entry->offset == doorbell_offset) {
			binding = entry;

			break;
		}
	}

	if (!binding) {
		mutex_unlock(&ne_enclave->enclave_info_mutex);

		return -ENOENT;
	}

	ne_doorbell_binding_remove(binding);

	mutex_unlock(&ne_enclave->enclave_info_mutex);

	return 0;
}

/**
 * ne_enclave_owns_doorbell() - Check that NE_ADD_DEVICE reported a doorbell
 *				offset to an enclave.
 * @ne_enclave :	Private data associated with the current enclave.
 * @offset:		Doorbell offset to look for.
 *
 * Context: Process context. This function is called with the ne_enclave mutex
 *	    held.
 * Return: true if one of the enclave's devices has the doorbell.
 */
static bool ne_enclave_owns_doorbell(struct ne_enclave *ne_enclave, u16 offset)
{
	struct ne_device_wiring *dev = NULL;
	unsigned int i = 0;

	list_for_each_entry(dev, &ne_enclave->devices, list_entry)
		for (i = 0; i < dev->num_vqs; i++)
			if (dev->doorbell_offset[i] == offset)
				return true;

	return false;
}

/**
 * ne_set_vring_call() - Bind an eventfd to the doorbell of an enclave
 *			 virtqueue, or release the binding on that doorbell.
 * @ne_enclave:		Private data associated with the current enclave.
 * @vring_call:	The doorbell and the eventfd, or the doorbell alone when the
 *		eventfd is NE_EVENTFD_UNBIND.
 *
 * Context: Process context.
 * Return:
 * * 0 on success.
 * * Negative return value on failure.
 */
static int ne_set_vring_call(struct ne_enclave *ne_enclave,
			     struct ne_vring_call *vring_call)
{
	struct ne_pci_dev *ne_pci_dev = ne_devs.ne_pci_dev;
	struct ne_doorbell_binding *binding = NULL;
	struct ne_doorbell_binding *entry = NULL;
	struct eventfd_ctx *ctx = NULL;
	bool rebind = false;
	int rc = -EINVAL;

	if (vring_call->reserved)
		return -EINVAL;

	if (!ne_pci_dev->doorbell_base)
		return -EOPNOTSUPP;

	if (ne_pci_dev->doorbell_len < sizeof(u16) ||
	    vring_call->doorbell_offset > ne_pci_dev->doorbell_len - sizeof(u16))
		return -EINVAL;

	/*
	 * An unaligned MMIO access is undefined on some of the architectures
	 * the driver builds for.
	 */
	if (!IS_ALIGNED(vring_call->doorbell_offset, sizeof(u16)))
		return -EINVAL;

	if (vring_call->fd == NE_EVENTFD_UNBIND)
		return ne_del_vring_call(ne_enclave, vring_call->doorbell_offset);

	/*
	 * Take the eventfd from the file the fd resolves to and arm the
	 * binding on that same file, so that the eventfd a signal arrives on
	 * is the eventfd the binding rings for.
	 */
	CLASS(fd, f)(vring_call->fd);
	if (fd_empty(f))
		return -EBADF;

	ctx = eventfd_ctx_fileget(fd_file(f));
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	rc = mutex_lock_killable(&ne_enclave->enclave_info_mutex);
	if (rc)
		goto put_ctx;

	/*
	 * The doorbell window spans the whole NE PCI device, so an enclave only
	 * binds the doorbells NE_ADD_DEVICE reported to it.
	 */
	if (!ne_enclave_owns_doorbell(ne_enclave, vring_call->doorbell_offset)) {
		rc = -EINVAL;

		goto unlock_mutex;
	}

	list_for_each_entry(entry, &ne_enclave->doorbell_bindings,
			    doorbell_binding_list_entry) {
		if (entry->offset == vring_call->doorbell_offset) {
			rebind = true;

			break;
		}
	}

	if (rebind) {
		binding = entry;

		ne_doorbell_disarm(binding);
	} else {
		binding = kzalloc_obj(*binding);
		if (!binding) {
			rc = -ENOMEM;

			goto unlock_mutex;
		}

		binding->doorbell = ne_pci_dev->doorbell_base +
				    vring_call->doorbell_offset;
		binding->offset = vring_call->doorbell_offset;

		list_add(&binding->doorbell_binding_list_entry,
			 &ne_enclave->doorbell_bindings);
	}

	binding->ctx = ctx;

	ne_doorbell_arm(binding, fd_file(f));

	mutex_unlock(&ne_enclave->enclave_info_mutex);

	return 0;

unlock_mutex:
	mutex_unlock(&ne_enclave->enclave_info_mutex);
put_ctx:
	eventfd_ctx_put(ctx);

	return rc;
}

/**
 * ne_enclave_do_ioctl() - Ioctl function provided by the enclave file.
 * @file:	File associated with this ioctl function.
 * @cmd:	The command that is set for the ioctl call.
 * @arg:	The argument that is provided for the ioctl call.
 *
 * Context: Process context. This function is called with ne_devs.lock held
 *	    for reading, on an enclave that is not detached.
 * Return:
 * * Ioctl result (e.g. memory allocation file descriptor) on success.
 * * Negative return value on failure.
 */
static long ne_enclave_do_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct ne_enclave *ne_enclave = file->private_data;

	switch (cmd) {
	case NE_ADD_VCPU: {
		int rc = -EINVAL;
		u32 vcpu_id = 0;

		if (copy_from_user(&vcpu_id, (void __user *)arg, sizeof(vcpu_id)))
			return -EFAULT;

		rc = mutex_lock_killable(&ne_enclave->enclave_info_mutex);
		if (rc)
			return rc;

		if (ne_enclave->state != NE_STATE_INIT) {
			dev_err_ratelimited(ne_misc_dev.this_device,
					    "Enclave is not in init state\n");

			mutex_unlock(&ne_enclave->enclave_info_mutex);

			return -NE_ERR_NOT_IN_INIT_STATE;
		}

		if (vcpu_id >= nr_cpu_ids) {
			dev_err_ratelimited(ne_misc_dev.this_device,
					    "vCPU id higher than max CPU id\n");

			mutex_unlock(&ne_enclave->enclave_info_mutex);

			return -NE_ERR_INVALID_VCPU;
		}

		if (ne_enclave->launch_flags & NE_ENCLAVE_CPU_OVERCOMMIT_MODE) {
			/*
			 * The pool hands out the parent VM cores a slot runs
			 * its vCPUs on, and a slot the host schedules the vCPUs
			 * of takes none, so the pool is not consulted for it.
			 * An id of zero asks this kernel to choose, as it does
			 * for any other slot; an enclave still cannot be given
			 * the same id twice.
			 */
			if (!vcpu_id) {
				rc = ne_get_floating_vcpu_id(ne_enclave, &vcpu_id,
							     1, NUMA_NO_NODE);
				if (rc < 0) {
					dev_err_ratelimited(ne_misc_dev.this_device,
							    "Error in choosing a vCPU id [rc=%d]\n",
							    rc);

					mutex_unlock(&ne_enclave->enclave_info_mutex);

					return rc;
				}
			} else if (ne_donated_cpu(ne_enclave, vcpu_id)) {
				dev_err_ratelimited(ne_misc_dev.this_device,
						    "CPU %d already used\n",
						    vcpu_id);

				mutex_unlock(&ne_enclave->enclave_info_mutex);

				return -NE_ERR_VCPU_ALREADY_USED;
			}
		} else if (!vcpu_id) {
			/* Use the CPU pool for choosing a CPU for the enclave. */
			rc = ne_get_cpu_from_cpu_pool(ne_enclave, &vcpu_id,
						      NUMA_NO_NODE);
			if (rc < 0) {
				dev_err_ratelimited(ne_misc_dev.this_device,
						    "Error in get CPU from pool [rc=%d]\n",
						    rc);

				mutex_unlock(&ne_enclave->enclave_info_mutex);

				return rc;
			}
		} else {
			/* Check if the provided vCPU is available in the NE CPU pool. */
			rc = ne_check_cpu_in_cpu_pool(ne_enclave, vcpu_id);
			if (rc < 0) {
				dev_err_ratelimited(ne_misc_dev.this_device,
						    "Error in check CPU %d in pool [rc=%d]\n",
						    vcpu_id, rc);

				mutex_unlock(&ne_enclave->enclave_info_mutex);

				return rc;
			}
		}

		rc = ne_add_vcpu_ioctl(ne_enclave, vcpu_id);
		if (rc < 0) {
			mutex_unlock(&ne_enclave->enclave_info_mutex);

			return rc;
		}

		mutex_unlock(&ne_enclave->enclave_info_mutex);

		if (copy_to_user((void __user *)arg, &vcpu_id, sizeof(vcpu_id)))
			return -EFAULT;

		return 0;
	}

	case NE_GET_IMAGE_LOAD_INFO: {
		struct ne_image_load_info image_load_info = {};
		int rc;

		if (copy_from_user(&image_load_info, (void __user *)arg, sizeof(image_load_info)))
			return -EFAULT;

		rc = mutex_lock_killable(&ne_enclave->enclave_info_mutex);
		if (rc)
			return rc;

		if (ne_enclave->state != NE_STATE_INIT) {
			dev_err_ratelimited(ne_misc_dev.this_device,
					    "Enclave is not in init state\n");

			mutex_unlock(&ne_enclave->enclave_info_mutex);

			return -NE_ERR_NOT_IN_INIT_STATE;
		}

		mutex_unlock(&ne_enclave->enclave_info_mutex);

		if (!image_load_info.flags ||
		    image_load_info.flags >= NE_IMAGE_LOAD_MAX_FLAG_VAL) {
			dev_err_ratelimited(ne_misc_dev.this_device,
					    "Incorrect flag in enclave image load info\n");

			return -NE_ERR_INVALID_FLAG_VALUE;
		}

		if (image_load_info.flags == NE_EIF_IMAGE)
			image_load_info.memory_offset = NE_EIF_LOAD_OFFSET;

		if (copy_to_user((void __user *)arg, &image_load_info, sizeof(image_load_info)))
			return -EFAULT;

		return 0;
	}

	case NE_SET_USER_MEMORY_REGION: {
		struct ne_user_memory_region mem_region = {};
		int rc = -EINVAL;

		if (copy_from_user(&mem_region, (void __user *)arg, sizeof(mem_region)))
			return -EFAULT;

		if (mem_region.flags >= NE_MEMORY_REGION_MAX_FLAG_VAL) {
			dev_err_ratelimited(ne_misc_dev.this_device,
					    "Incorrect flag for user memory region\n");

			return -NE_ERR_INVALID_FLAG_VALUE;
		}

		rc = mutex_lock_killable(&ne_enclave->enclave_info_mutex);
		if (rc)
			return rc;

		if (ne_enclave->state != NE_STATE_INIT) {
			dev_err_ratelimited(ne_misc_dev.this_device,
					    "Enclave is not in init state\n");

			mutex_unlock(&ne_enclave->enclave_info_mutex);

			return -NE_ERR_NOT_IN_INIT_STATE;
		}

		rc = ne_set_user_memory_region_ioctl(ne_enclave, mem_region);
		if (rc < 0) {
			mutex_unlock(&ne_enclave->enclave_info_mutex);

			return rc;
		}

		mutex_unlock(&ne_enclave->enclave_info_mutex);

		return 0;
	}

	case NE_START_ENCLAVE: {
		struct ne_enclave_start_info enclave_start_info = {};
		int rc = -EINVAL;

		if (copy_from_user(&enclave_start_info, (void __user *)arg,
				   sizeof(enclave_start_info)))
			return -EFAULT;

		if (enclave_start_info.flags >= NE_ENCLAVE_START_MAX_FLAG_VAL) {
			dev_err_ratelimited(ne_misc_dev.this_device,
					    "Incorrect flag in enclave start info\n");

			return -NE_ERR_INVALID_FLAG_VALUE;
		}

		/*
		 * Do not use well-known CIDs - 0, 1, 2 - for enclaves.
		 * VMADDR_CID_ANY = -1U
		 * VMADDR_CID_HYPERVISOR = 0
		 * VMADDR_CID_LOCAL = 1
		 * VMADDR_CID_HOST = 2
		 * Note: 0 is used as a placeholder to auto-generate an enclave CID.
		 * http://man7.org/linux/man-pages/man7/vsock.7.html
		 */
		if (enclave_start_info.enclave_cid > 0 &&
		    enclave_start_info.enclave_cid <= VMADDR_CID_HOST) {
			dev_err_ratelimited(ne_misc_dev.this_device,
					    "Well-known CID value, not to be used for enclaves\n");

			return -NE_ERR_INVALID_ENCLAVE_CID;
		}

		if (enclave_start_info.enclave_cid == U32_MAX) {
			dev_err_ratelimited(ne_misc_dev.this_device,
					    "Well-known CID value, not to be used for enclaves\n");

			return -NE_ERR_INVALID_ENCLAVE_CID;
		}

		/*
		 * Do not use the CID of the primary / parent VM for enclaves.
		 */
		if (enclave_start_info.enclave_cid == NE_PARENT_VM_CID) {
			dev_err_ratelimited(ne_misc_dev.this_device,
					    "CID of the parent VM, not to be used for enclaves\n");

			return -NE_ERR_INVALID_ENCLAVE_CID;
		}

		/* 64-bit CIDs are not yet supported for the vsock device. */
		if (enclave_start_info.enclave_cid > U32_MAX) {
			dev_err_ratelimited(ne_misc_dev.this_device,
					    "64-bit CIDs not yet supported for the vsock device\n");

			return -NE_ERR_INVALID_ENCLAVE_CID;
		}

		rc = mutex_lock_killable(&ne_enclave->enclave_info_mutex);
		if (rc)
			return rc;

		if (ne_enclave->state != NE_STATE_INIT) {
			dev_err_ratelimited(ne_misc_dev.this_device,
					    "Enclave is not in init state\n");

			mutex_unlock(&ne_enclave->enclave_info_mutex);

			return -NE_ERR_NOT_IN_INIT_STATE;
		}

		rc = ne_start_enclave_ioctl(ne_enclave, &enclave_start_info);
		if (rc < 0) {
			mutex_unlock(&ne_enclave->enclave_info_mutex);

			return rc;
		}

		mutex_unlock(&ne_enclave->enclave_info_mutex);

		if (copy_to_user((void __user *)arg, &enclave_start_info,
				 sizeof(enclave_start_info)))
			return -EFAULT;

		return 0;
	}
	}

	/* Extensible Argument ioctls */
	switch (NE_EA_IOCTL(cmd)) {
	case NE_EA_IOCTL(NE_ADD_ANY_VCPU): {
		struct ne_add_any_vcpu_args __user *uargs = (void __user *)arg;
		unsigned int usize = _IOC_SIZE(cmd);
		struct ne_add_any_vcpu_args args;
		u32 vcpu_id = 0;
		int rc;

		if (usize < offsetofend(struct ne_add_any_vcpu_args, vcpu_id))
			return -EINVAL;

		rc = copy_struct_from_user(&args, sizeof(args), uargs, usize);
		if (rc)
			return rc;

		if (args.numa_node != NE_NUMA_ANY &&
		    (args.numa_node < 0 || args.numa_node >= nr_node_ids ||
		     !node_state(args.numa_node, N_POSSIBLE))) {
			dev_err_ratelimited(ne_misc_dev.this_device,
					    "Invalid NUMA node %d\n", args.numa_node);

			return -EINVAL;
		}

		rc = mutex_lock_killable(&ne_enclave->enclave_info_mutex);
		if (rc)
			return rc;

		if (ne_enclave->state != NE_STATE_INIT) {
			dev_err_ratelimited(ne_misc_dev.this_device,
					    "Enclave is not in init state\n");

			mutex_unlock(&ne_enclave->enclave_info_mutex);

			return -NE_ERR_NOT_IN_INIT_STATE;
		}

		if (ne_enclave->launch_flags & NE_ENCLAVE_CPU_OVERCOMMIT_MODE) {
			/*
			 * The host schedules the vCPUs of such a slot wherever
			 * it schedules the parent's own threads, so the slot
			 * takes no core out of the pool and the pool is not
			 * consulted for it. It reads the id as the parent CPU
			 * to schedule the vCPU alongside, so @numa_node still
			 * says which node the vCPU lands on and the id is
			 * chosen to match it.
			 */
			rc = ne_get_floating_vcpu_id(ne_enclave, &vcpu_id, 0,
						     args.numa_node);
			if (rc < 0) {
				dev_err_ratelimited(ne_misc_dev.this_device,
						    "Error in choosing a vCPU id [rc=%d]\n",
						    rc);

				mutex_unlock(&ne_enclave->enclave_info_mutex);

				return rc;
			}
		} else {
			rc = ne_get_cpu_from_cpu_pool(ne_enclave, &vcpu_id, args.numa_node);
			if (rc < 0) {
				dev_err_ratelimited(ne_misc_dev.this_device,
						    "Error in get CPU from pool [rc=%d node=%d]\n",
						    rc, args.numa_node);

				mutex_unlock(&ne_enclave->enclave_info_mutex);

				return rc;
			}
		}

		rc = ne_add_vcpu_ioctl(ne_enclave, vcpu_id);
		if (rc < 0) {
			mutex_unlock(&ne_enclave->enclave_info_mutex);

			return rc;
		}

		mutex_unlock(&ne_enclave->enclave_info_mutex);

		args.vcpu_id = vcpu_id;

		if (copy_to_user(uargs, &args, min_t(size_t, usize, sizeof(args))))
			return -EFAULT;

		return 0;
	}

	case NE_EA_IOCTL(NE_ADD_MEMORY_REGION): {
		struct ne_add_memory_region_args __user *uargs = (void __user *)arg;
		unsigned int usize = _IOC_SIZE(cmd);
		struct ne_add_memory_region_args args;
		int rc;

		if (usize < offsetofend(struct ne_add_memory_region_args, flags))
			return -EINVAL;

		rc = copy_struct_from_user(&args, sizeof(args), uargs, usize);
		if (rc)
			return rc;

		rc = mutex_lock_killable(&ne_enclave->enclave_info_mutex);
		if (rc)
			return rc;

		if (ne_enclave->state != NE_STATE_INIT) {
			dev_err_ratelimited(ne_misc_dev.this_device,
					    "Enclave is not in init state\n");

			mutex_unlock(&ne_enclave->enclave_info_mutex);

			return -NE_ERR_NOT_IN_INIT_STATE;
		}

		rc = ne_add_memory_region_ioctl(ne_enclave, &args);

		mutex_unlock(&ne_enclave->enclave_info_mutex);

		return rc;
	}

	case NE_EA_IOCTL(NE_ALLOC_MEMORY): {
		struct ne_alloc_memory_args __user *uargs = (void __user *)arg;
		unsigned int usize = _IOC_SIZE(cmd);
		struct ne_alloc_memory_args args;
		int rc;

		if (usize < offsetofend(struct ne_alloc_memory_args, flags))
			return -EINVAL;

		rc = copy_struct_from_user(&args, sizeof(args), uargs, usize);
		if (rc)
			return rc;

		return ne_alloc_memory_ioctl(ne_enclave, &args);
	}

	case NE_EA_IOCTL(NE_SET_INFO_PAGE): {
		struct ne_set_info_page_args __user *uargs = (void __user *)arg;
		unsigned int usize = _IOC_SIZE(cmd);
		struct ne_set_info_page_args args;
		int rc;

		if (usize < offsetofend(struct ne_set_info_page_args, flags))
			return -EINVAL;

		rc = copy_struct_from_user(&args, sizeof(args), uargs, usize);
		if (rc)
			return rc;

		rc = mutex_lock_killable(&ne_enclave->enclave_info_mutex);
		if (rc)
			return rc;

		if (ne_enclave->state != NE_STATE_INIT) {
			dev_err_ratelimited(ne_misc_dev.this_device,
					    "Enclave is not in init state\n");

			mutex_unlock(&ne_enclave->enclave_info_mutex);

			return -NE_ERR_NOT_IN_INIT_STATE;
		}

		rc = ne_set_info_page_ioctl(ne_enclave, &args);

		mutex_unlock(&ne_enclave->enclave_info_mutex);

		return rc;
	}

	case NE_EA_IOCTL(NE_ADD_DEVICE): {
		struct ne_add_device_args __user *uargs = (void __user *)arg;
		unsigned int usize = _IOC_SIZE(cmd);
		struct ne_shm_region *shm_regions = NULL;
		struct ne_add_device_args args;
		int rc;

		if (usize < offsetofend(struct ne_add_device_args, vq_info))
			return -EINVAL;

		rc = copy_struct_from_user(&args, sizeof(args), uargs, usize);
		if (rc)
			return rc;

		/*
		 * Copy the region descriptors before taking the enclave mutex,
		 * so that a source that is slow to fault in does not hold up
		 * the event worker, which takes the mutex of every running
		 * enclave. ne_add_device_ioctl() checks the count against the
		 * flags; this only bounds the copy.
		 */
		if (args.num_shm_regions &&
		    args.num_shm_regions <= NE_MAX_BACKING_RANGES) {
			shm_regions = memdup_array_user(u64_to_user_ptr(args.shm_regions_ptr),
							args.num_shm_regions,
							sizeof(*shm_regions));
			if (IS_ERR(shm_regions))
				return PTR_ERR(shm_regions);
		}

		rc = mutex_lock_killable(&ne_enclave->enclave_info_mutex);
		if (rc) {
			kfree(shm_regions);

			return rc;
		}

		/*
		 * A slot allocated to take a device once its enclave runs
		 * takes one in the running state as well. An enclave that has
		 * stopped takes nothing either way.
		 */
		if (ne_enclave->state != NE_STATE_INIT &&
		    !(ne_enclave->state == NE_STATE_RUNNING &&
		      (ne_enclave->launch_flags & NE_ENCLAVE_PCIE_HOTPLUG_MODE))) {
			dev_err_ratelimited(ne_misc_dev.this_device,
					    "Enclave is not in init state\n");

			mutex_unlock(&ne_enclave->enclave_info_mutex);
			kfree(shm_regions);

			return -NE_ERR_NOT_IN_INIT_STATE;
		}

		rc = ne_add_device_ioctl(ne_enclave, &args, shm_regions);

		mutex_unlock(&ne_enclave->enclave_info_mutex);

		kfree(shm_regions);

		if (rc < 0)
			return rc;

		if (copy_to_user(uargs, &args, min_t(size_t, usize, sizeof(args))))
			return -EFAULT;

		return 0;
	}

	case NE_EA_IOCTL(NE_SET_NOTIFY_EVENTFD): {
		struct ne_notify_eventfd __user *uargs = (void __user *)arg;
		unsigned int usize = _IOC_SIZE(cmd);
		struct ne_notify_eventfd args;
		int rc;

		if (usize < offsetofend(struct ne_notify_eventfd, notify_index))
			return -EINVAL;

		rc = copy_struct_from_user(&args, sizeof(args), uargs, usize);
		if (rc)
			return rc;

		return ne_set_notify_eventfd(ne_enclave, &args);
	}

	case NE_EA_IOCTL(NE_SET_VRING_CALL): {
		struct ne_vring_call __user *uargs = (void __user *)arg;
		unsigned int usize = _IOC_SIZE(cmd);
		struct ne_vring_call args;
		int rc;

		if (usize < offsetofend(struct ne_vring_call, doorbell_offset))
			return -EINVAL;

		rc = copy_struct_from_user(&args, sizeof(args), uargs, usize);
		if (rc)
			return rc;

		return ne_set_vring_call(ne_enclave, &args);
	}

	case NE_EA_IOCTL(NE_UPDATE_DEVICE_CONFIG): {
		struct ne_update_device_config __user *uargs = (void __user *)arg;
		unsigned int usize = _IOC_SIZE(cmd);
		struct ne_update_device_config args;
		int rc;

		if (usize < offsetofend(struct ne_update_device_config, config_offset))
			return -EINVAL;

		rc = copy_struct_from_user(&args, sizeof(args), uargs, usize);
		if (rc)
			return rc;

		return ne_update_device_config_ioctl(ne_enclave, &args);
	}

	default:
		return -ENOTTY;
	}

	return 0;
}

/**
 * ne_enclave_ioctl() - Ioctl function provided by the enclave file.
 * @file:	File associated with this ioctl function.
 * @cmd:	The command that is set for the ioctl call.
 * @arg:	The argument that is provided for the ioctl call.
 *
 * Context: Process context.
 * Return:
 * * 0 on success.
 * * Negative return value on failure.
 */
static long ne_enclave_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct ne_enclave *ne_enclave = file->private_data;
	long rc;

	rc = down_read_killable(&ne_devs.lock);
	if (rc)
		return rc;

	if (ne_enclave->detached)
		rc = -ENODEV;
	else
		rc = ne_enclave_do_ioctl(file, cmd, arg);

	up_read(&ne_devs.lock);

	return rc;
}

/**
 * ne_enclave_remove_all_contig_regions() - Drop the enclave's references to the
 *					    allocations on one of its lists.
 * @regions :	One of the enclave's lists of held allocations.
 *
 * The last reference on an allocation's file frees its runs and gives back its
 * %RLIMIT_MEMLOCK charge, so an allocation whose descriptor and mappings are
 * already gone is freed here.
 *
 * Context: Process context. This function is called on an enclave that is on
 *	    no list and has no file left.
 */
static void ne_enclave_remove_all_contig_regions(struct list_head *regions)
{
	struct ne_contig_region *ne_contig_region = NULL;
	struct ne_contig_region *tmp = NULL;

	list_for_each_entry_safe(ne_contig_region, tmp, regions, list) {
		list_del(&ne_contig_region->list);

		fput(ne_contig_region->file);

		kfree(ne_contig_region);
	}
}

/**
 * ne_enclave_remove_all_mem_region_entries() - Remove all memory region entries
 *						from the enclave data structure.
 * @ne_enclave :	Private data associated with the current enclave.
 *
 * Context: Process context. This function is called on an enclave that is on
 *	    no list and has no file left.
 */
static void ne_enclave_remove_all_mem_region_entries(struct ne_enclave *ne_enclave)
{
	unsigned long i = 0;
	struct ne_mem_region *ne_mem_region = NULL;
	struct ne_mem_region *ne_mem_region_tmp = NULL;

	list_for_each_entry_safe(ne_mem_region, ne_mem_region_tmp,
				 &ne_enclave->mem_regions_list,
				 mem_region_list_entry) {
		list_del(&ne_mem_region->mem_region_list_entry);

		for (i = 0; i < ne_mem_region->nr_pages; i++)
			put_page(ne_mem_region->pages[i]);

		kvfree(ne_mem_region->pages);

		kfree(ne_mem_region);
	}
}

/**
 * ne_enclave_remove_all_vcpu_id_entries() - Remove all vCPU id entries from
 *					     the enclave data structure.
 * @ne_enclave :	Private data associated with the current enclave.
 *
 * Context: Process context. This function is called on an enclave that is on
 *	    no list and has no file left.
 */
static void ne_enclave_remove_all_vcpu_id_entries(struct ne_enclave *ne_enclave)
{
	unsigned int nr_cores = 0;
	unsigned int cpu = 0;
	unsigned int i = 0;

	mutex_lock(&ne_cpu_pool.mutex);

	nr_cores = min(ne_enclave->nr_parent_vm_cores,
		       ne_cpu_pool.nr_parent_vm_cores);

	for (i = 0; i < nr_cores; i++)
		for_each_cpu(cpu, ne_enclave->threads_per_core[i]) {
			/* Update the available NE CPU pool. */
			cpumask_set_cpu(cpu, ne_cpu_pool.avail_threads_per_core[i]);
			cpumask_clear_cpu(cpu, &ne_cpu_pool.used_cpus);
		}

	for (i = 0; i < ne_enclave->nr_parent_vm_cores; i++)
		free_cpumask_var(ne_enclave->threads_per_core[i]);

	ne_cpu_pool.nr_enclaves--;

	mutex_unlock(&ne_cpu_pool.mutex);

	kfree(ne_enclave->threads_per_core);

	free_cpumask_var(ne_enclave->vcpu_ids);
}

/**
 * ne_pci_dev_remove_enclave_entry() - Remove the enclave entry from the data
 *				       structure that is part of the NE PCI
 *				       device private data.
 * @ne_enclave :	Private data associated with the current enclave.
 * @ne_pci_dev :	Private data associated with the PCI device.
 *
 * Context: Process context. This function is called with the ne_pci_dev enclave
 *	    mutex held.
 */
static void ne_pci_dev_remove_enclave_entry(struct ne_enclave *ne_enclave,
					    struct ne_pci_dev *ne_pci_dev)
{
	struct ne_enclave *ne_enclave_entry = NULL;
	struct ne_enclave *ne_enclave_entry_tmp = NULL;

	list_for_each_entry_safe(ne_enclave_entry, ne_enclave_entry_tmp,
				 &ne_pci_dev->enclaves_list, enclave_list_entry) {
		if (ne_enclave_entry->slot_uid == ne_enclave->slot_uid) {
			list_del(&ne_enclave_entry->enclave_list_entry);

			break;
		}
	}
}

/**
 * ne_enclave_free_slot() - Stop an enclave and free its slot in the device.
 * @ne_pci_dev :	Private data associated with the PCI device.
 * @ne_enclave :	Private data associated with the current enclave.
 *
 * Context: Process context. This function is called with the ne_pci_dev enclave
 *	    mutex and the ne_enclave mutex held.
 * Return:
 * * 0 once the device has freed the slot.
 * * Negative return value on failure.
 */
int ne_enclave_free_slot(struct ne_pci_dev *ne_pci_dev,
			 struct ne_enclave *ne_enclave)
{
	struct ne_pci_dev_cmd_reply cmd_reply = {};
	struct enclave_stop_req enclave_stop_request = {};
	struct slot_free_req slot_free_req = {};
	struct pci_dev *pdev = ne_pci_dev->pdev;
	int rc;

	/*
	 * An enclave that exited may still be scrubbed, so the stop goes out
	 * whatever the state, and the device answers it once the slot is
	 * neither running nor being scrubbed.
	 */
	enclave_stop_request.slot_uid = ne_enclave->slot_uid;

	rc = ne_do_request(pdev, ENCLAVE_STOP,
			   &enclave_stop_request, sizeof(enclave_stop_request),
			   &cmd_reply, sizeof(cmd_reply));

	/*
	 * The notify index of a queue and the offset of its doorbell belong to
	 * the slot, so the device is free to give either to another enclave once
	 * the slot is freed. Take the bindings of this enclave out of the xarray
	 * the handler looks them up in, and off the eventfds that ring their
	 * doorbells, before that. Otherwise a bind for the reissued index finds
	 * the entry still taken, and a signal on an eventfd left armed rings a
	 * doorbell the device has given away. This happens whether or not the
	 * stop went through, because an unbind of the device tears the
	 * multiplexer and the doorbell window down next.
	 *
	 * A handler that looked up a binding of this enclave before it was
	 * erased here can still be running. Were the index reissued under it,
	 * it would take the bit of a notification the device raises for the
	 * next owner and signal this enclave's eventfd instead, so wait for it
	 * before the slot goes.
	 */
	if (!list_empty(&ne_enclave->notify_bindings)) {
		ne_enclave_remove_all_notify_binding_entries(ne_enclave, ne_pci_dev);

		synchronize_rcu();
	}

	ne_enclave_remove_all_doorbell_binding_entries(ne_enclave);

	if (rc < 0)
		return rc;

	memset(&cmd_reply, 0, sizeof(cmd_reply));

	slot_free_req.slot_uid = ne_enclave->slot_uid;

	return ne_do_request(pdev, SLOT_FREE,
			     &slot_free_req, sizeof(slot_free_req),
			     &cmd_reply, sizeof(cmd_reply));
}

/**
 * ne_enclave_free() - Give back what an enclave was given and free it.
 * @ne_enclave :	Private data associated with the current enclave.
 *
 * Context: Process context. This function is called once the device has freed
 *	    the slot of the enclave, on an enclave that is on no list and has no
 *	    file left.
 */
static void ne_enclave_free(struct ne_enclave *ne_enclave)
{
	struct ne_device_wiring *dev_tmp = NULL;
	struct ne_device_wiring *dev = NULL;

	ne_enclave_remove_all_contig_regions(&ne_enclave->contig_regions_list);
	ne_enclave_remove_all_contig_regions(&ne_enclave->device_regions_list);
	ne_enclave_remove_all_mem_region_entries(ne_enclave);
	ne_enclave_remove_all_vcpu_id_entries(ne_enclave);

	if (ne_enclave->info_file)
		fput(ne_enclave->info_file);

	list_for_each_entry_safe(dev, dev_tmp, &ne_enclave->devices, list_entry)
		kfree(dev);

	kfree(ne_enclave);
}

/**
 * ne_enclave_release() - Release function provided by the enclave file.
 * @inode:	Inode associated with this file release function.
 * @file:	File associated with this release function.
 *
 * Context: Process context.
 * Return:
 * * 0 on success.
 * * Negative return value on failure.
 */
static int ne_enclave_release(struct inode *inode, struct file *file)
{
	struct ne_enclave *ne_enclave = file->private_data;
	struct ne_pci_dev *ne_pci_dev = NULL;
	int rc;

	if (!ne_enclave)
		return 0;

	/*
	 * Early exit in case there is an error in the enclave creation logic
	 * and fput() is called on the cleanup path.
	 */
	if (!ne_enclave->slot_uid)
		return 0;

	/*
	 * A remove that waits for another release to free its slot keeps
	 * this release out for as long, so wait idle.
	 */
	ne_down_read_idle(&ne_devs.lock);

	/*
	 * The device the enclave was created on is gone, and with it the only
	 * party that can confirm that the slot no longer uses its memory and
	 * its CPUs, so the enclave keeps both, unless the device freed the
	 * slot before it went away.
	 */
	if (ne_enclave->detached) {
		rc = ne_enclave->slot_freed ? 0 : -ENODEV;
		if (!rc)
			ne_enclave_free(ne_enclave);

		goto unlock_devs;
	}

	ne_pci_dev = ne_devs.ne_pci_dev;

	/*
	 * Acquire the enclave list mutex before the enclave mutex
	 * in order to avoid deadlocks with @ref ne_event_work_handler.
	 * Another release holds the list mutex while the device frees its
	 * slot, which can take minutes.
	 */
	ne_mutex_lock_idle(&ne_pci_dev->enclaves_list_mutex);
	mutex_lock(&ne_enclave->enclave_info_mutex);

	/*
	 * A slot the device did not free may still run on the memory and the
	 * CPUs of the enclave, so the enclave keeps them.
	 */
	rc = ne_enclave_free_slot(ne_pci_dev, ne_enclave);
	if (!rc)
		ne_pci_dev_remove_enclave_entry(ne_enclave, ne_pci_dev);

	mutex_unlock(&ne_enclave->enclave_info_mutex);

	if (!rc)
		ne_enclave_free(ne_enclave);

	mutex_unlock(&ne_pci_dev->enclaves_list_mutex);

unlock_devs:
	up_read(&ne_devs.lock);

	return rc;
}

/**
 * ne_enclave_poll() - Poll functionality used for enclave out-of-band events.
 * @file:	File associated with this poll function.
 * @wait:	Poll table data structure.
 *
 * Context: Process context.
 * Return:
 * * Poll mask.
 */
static __poll_t ne_enclave_poll(struct file *file, poll_table *wait)
{
	__poll_t mask = 0;
	struct ne_enclave *ne_enclave = file->private_data;

	poll_wait(file, &ne_enclave->eventq, wait);

	if (ne_enclave->has_event)
		mask |= EPOLLHUP;

	return mask;
}

static const struct file_operations ne_enclave_fops = {
	.owner		= THIS_MODULE,
	.llseek		= noop_llseek,
	.poll		= ne_enclave_poll,
	.unlocked_ioctl	= ne_enclave_ioctl,
	.compat_ioctl	= compat_ptr_ioctl,
	.release	= ne_enclave_release,
};

/**
 * ne_create_vm_ioctl() - Alloc slot to be associated with an enclave. Create
 *			  enclave file descriptor to be further used for enclave
 *			  resources handling e.g. memory regions and CPUs.
 * @ne_pci_dev :	Private data associated with the PCI device.
 * @flags:		Launch-time flag word from NE_CREATE_VM2, or zero when
 *			the caller used the flag-less NE_CREATE_VM.
 * @slot_uid:		User pointer to store the generated unique slot id
 *			associated with an enclave to.
 *
 * Context: Process context. This function is called with the ne_pci_dev enclave
 *	    mutex held.
 * Return:
 * * Enclave fd on success.
 * * Negative return value on failure.
 */
static int ne_create_vm_ioctl(struct ne_pci_dev *ne_pci_dev, u64 flags,
			      u64 __user *slot_uid)
{
	struct ne_pci_dev_cmd_reply cmd_reply = {};
	int enclave_fd = -1;
	struct file *enclave_file = NULL;
	unsigned int i = 0;
	struct ne_enclave *ne_enclave = NULL;
	struct pci_dev *pdev = ne_pci_dev->pdev;
	int rc = -EINVAL;
	struct slot_alloc_req slot_alloc_req = {};

	if (flags & ~(u64)NE_ENCLAVE_FLAG_VALID_MASK) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "Unknown launch flag bit set 0x%llx\n", flags);

		return -NE_ERR_INVALID_FLAG_VALUE;
	}

	/*
	 * A device that takes launch flags publishes a vendor-specific
	 * capability. One without it takes no launch flags and would allocate a
	 * slot without the properties they ask for.
	 */
	if (flags && !ne_pci_dev->has_vendor_cap) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "Device takes no launch flags\n");

		return -EOPNOTSUPP;
	}

	if (flags) {
		slot_alloc_req.payload_version = 1;
		slot_alloc_req.flags = flags;
	}

	/*
	 * The pool hands out the cores a slot runs its vCPUs on, and it has
	 * none left once every core in it has had its threads taken, which is
	 * also where a parent that never set one up starts. A slot the host
	 * schedules the vCPUs of takes no core out of the pool, so what the
	 * pool has left says nothing about it.
	 */
	if (!(flags & NE_ENCLAVE_CPU_OVERCOMMIT_MODE)) {
		mutex_lock(&ne_cpu_pool.mutex);

		for (i = 0; i < ne_cpu_pool.nr_parent_vm_cores; i++)
			if (!cpumask_empty(ne_cpu_pool.avail_threads_per_core[i]))
				break;

		if (i == ne_cpu_pool.nr_parent_vm_cores) {
			dev_err_ratelimited(ne_misc_dev.this_device,
					    "No CPUs available in CPU pool\n");

			mutex_unlock(&ne_cpu_pool.mutex);

			return -NE_ERR_NO_CPUS_AVAIL_IN_POOL;
		}

		mutex_unlock(&ne_cpu_pool.mutex);
	}

	ne_enclave = kzalloc_obj(*ne_enclave);
	if (!ne_enclave)
		return -ENOMEM;

	ne_enclave->launch_flags = flags;

	mutex_lock(&ne_cpu_pool.mutex);

	ne_enclave->nr_parent_vm_cores = ne_cpu_pool.nr_parent_vm_cores;

	/*
	 * The node an enclave takes its memory from is the node its cores
	 * are on. A slot the host schedules the vCPUs of holds no core, so
	 * it has no node of its own and its memory can come from any of
	 * them.
	 */
	if (flags & NE_ENCLAVE_CPU_OVERCOMMIT_MODE)
		ne_enclave->numa_node = NUMA_NO_NODE;
	else
		ne_enclave->numa_node = ne_cpu_pool.numa_node;

	mutex_unlock(&ne_cpu_pool.mutex);

	ne_enclave->threads_per_core = kzalloc_objs(*ne_enclave->threads_per_core,
						    ne_enclave->nr_parent_vm_cores);
	if (!ne_enclave->threads_per_core) {
		rc = -ENOMEM;

		goto free_ne_enclave;
	}

	for (i = 0; i < ne_enclave->nr_parent_vm_cores; i++)
		if (!zalloc_cpumask_var(&ne_enclave->threads_per_core[i], GFP_KERNEL)) {
			rc = -ENOMEM;

			goto free_cpumask;
		}

	if (!zalloc_cpumask_var(&ne_enclave->vcpu_ids, GFP_KERNEL)) {
		rc = -ENOMEM;

		goto free_cpumask;
	}

	enclave_fd = get_unused_fd_flags(O_CLOEXEC);
	if (enclave_fd < 0) {
		rc = enclave_fd;

		dev_err_ratelimited(ne_misc_dev.this_device,
				    "Error in getting unused fd [rc=%d]\n", rc);

		goto free_cpumask;
	}

	enclave_file = anon_inode_getfile("ne-vm", &ne_enclave_fops, ne_enclave, O_RDWR);
	if (IS_ERR(enclave_file)) {
		rc = PTR_ERR(enclave_file);

		dev_err_ratelimited(ne_misc_dev.this_device,
				    "Error in anon inode get file [rc=%d]\n", rc);

		goto put_fd;
	}

	rc = ne_do_request(pdev, SLOT_ALLOC,
			   &slot_alloc_req, sizeof(slot_alloc_req),
			   &cmd_reply, sizeof(cmd_reply));
	if (rc < 0) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "Error in slot alloc [rc=%d]\n", rc);

		goto put_file;
	}

	ne_enclave->id = atomic64_inc_return(&ne_enclave_seq);

	init_waitqueue_head(&ne_enclave->eventq);
	ne_enclave->has_event = false;
	INIT_LIST_HEAD(&ne_enclave->notify_bindings);
	INIT_LIST_HEAD(&ne_enclave->devices);
	mutex_init(&ne_enclave->enclave_info_mutex);
	ne_enclave->max_mem_regions = cmd_reply.alloc.mem_regions;
	INIT_LIST_HEAD(&ne_enclave->contig_regions_list);
	INIT_LIST_HEAD(&ne_enclave->device_regions_list);
	INIT_LIST_HEAD(&ne_enclave->doorbell_bindings);
	INIT_LIST_HEAD(&ne_enclave->mem_regions_list);
	ne_enclave->mm = current->mm;
	ne_enclave->slot_uid = cmd_reply.alloc.slot_uid;
	ne_enclave->state = NE_STATE_INIT;

	list_add(&ne_enclave->enclave_list_entry, &ne_pci_dev->enclaves_list);

	mutex_lock(&ne_cpu_pool.mutex);
	ne_cpu_pool.nr_enclaves++;
	mutex_unlock(&ne_cpu_pool.mutex);

	if (copy_to_user(slot_uid, &ne_enclave->slot_uid, sizeof(ne_enclave->slot_uid))) {
		/*
		 * As we're holding the only reference to 'enclave_file', fput()
		 * will call ne_enclave_release() which will do a proper cleanup
		 * of all so far allocated resources, leaving only the unused fd
		 * for us to free.
		 */
		fput(enclave_file);
		put_unused_fd(enclave_fd);

		return -EFAULT;
	}

	fd_install(enclave_fd, enclave_file);

	return enclave_fd;

put_file:
	enclave_file->private_data = NULL;
	fput(enclave_file);
put_fd:
	put_unused_fd(enclave_fd);
free_cpumask:
	free_cpumask_var(ne_enclave->vcpu_ids);
	for (i = 0; i < ne_enclave->nr_parent_vm_cores; i++)
		free_cpumask_var(ne_enclave->threads_per_core[i]);
	kfree(ne_enclave->threads_per_core);
free_ne_enclave:
	kfree(ne_enclave);

	return rc;
}

/**
 * ne_ioctl() - Ioctl function provided by the NE misc device.
 * @file:	File associated with this ioctl function.
 * @cmd:	The command that is set for the ioctl call.
 * @arg:	The argument that is provided for the ioctl call.
 *
 * Context: Process context.
 * Return:
 * * Ioctl result (e.g. enclave file descriptor) on success.
 * * Negative return value on failure.
 */
static long ne_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	switch (cmd) {
	case NE_CREATE_VM: {
		struct ne_pci_dev *ne_pci_dev = NULL;
		u64 __user *slot_uid = (void __user *)arg;
		int rc;

		rc = down_read_killable(&ne_devs.lock);
		if (rc)
			return rc;

		rc = -ENODEV;
		ne_pci_dev = ne_devs.ne_pci_dev;
		if (ne_pci_dev) {
			rc = mutex_lock_killable(&ne_pci_dev->enclaves_list_mutex);
			if (!rc) {
				rc = ne_create_vm_ioctl(ne_pci_dev, 0, slot_uid);
				mutex_unlock(&ne_pci_dev->enclaves_list_mutex);
			}
		}

		up_read(&ne_devs.lock);

		return rc;
	}
	}

	/* Extensible Argument ioctls */
	switch (NE_EA_IOCTL(cmd)) {
	case NE_EA_IOCTL(NE_GET_CAPS): {
		struct ne_caps caps = {};
		struct ne_caps __user *uargs = (void __user *)arg;
		struct ne_pci_dev *ne_pci_dev;
		unsigned int usize = _IOC_SIZE(cmd);
		size_t wsize;
		u32 asize;
		int rc;

		if (usize < offsetofend(struct ne_caps, supported_matched_flags))
			return -EINVAL;

		if (get_user(asize, &uargs->struct_size))
			return -EFAULT;

		if (asize < offsetofend(struct ne_caps, supported_matched_flags))
			return -EINVAL;

		wsize = min3((size_t)asize, (size_t)usize, sizeof(caps));

		caps.struct_size = wsize;
		caps.abi_version = NE_ABI_VERSION;
		caps.caps = NE_CAP_CREATE_VM2 | NE_CAP_DEVICES;
		caps.supported_matched_flags = NE_ENCLAVE_FLAG_VALID_MASK &
					       NE_ENCLAVE_FLAG_MATCHED_MASK;
		caps.max_vqs_per_device = NE_MAX_VQS;
		caps.max_config_size = sizeof_field(struct ne_add_device_args,
						    device_config);
		caps.max_config_update_size =
			sizeof_field(struct slot_update_device_config_req,
				     config_data);
		caps.info_page_size = NE_INFO_PAGE_SIZE;
		caps.info_page_align = NE_INFO_PAGE_ALIGN;

		/*
		 * Hold ne_devs.lock over the register reads alone, so that a
		 * fault on the argument does not hold up an unbind of the
		 * device.
		 */
		rc = down_read_killable(&ne_devs.lock);
		if (rc)
			return rc;

		ne_pci_dev = ne_devs.ne_pci_dev;
		if (ne_pci_dev) {
			u32 matched_flags;
			u16 max_devices;

			ne_read_device_caps(ne_pci_dev, &matched_flags,
					    &max_devices);

			caps.max_devices = max_devices;
			caps.hypervisor_matched_flags = matched_flags;
		}

		up_read(&ne_devs.lock);

		if (copy_to_user(uargs, &caps, wsize))
			return -EFAULT;

		return 0;
	}

	case NE_EA_IOCTL(NE_CREATE_VM2): {
		struct ne_create_vm_args args;
		struct ne_create_vm_args __user *uargs = (void __user *)arg;
		unsigned int usize = _IOC_SIZE(cmd);
		struct ne_pci_dev *ne_pci_dev;
		int rc;

		if (usize < offsetofend(struct ne_create_vm_args, slot_uid))
			return -EINVAL;

		rc = copy_struct_from_user(&args, sizeof(args), uargs, usize);
		if (rc)
			return rc;

		rc = down_read_killable(&ne_devs.lock);
		if (rc)
			return rc;

		rc = -ENODEV;
		ne_pci_dev = ne_devs.ne_pci_dev;
		if (ne_pci_dev) {
			rc = mutex_lock_killable(&ne_pci_dev->enclaves_list_mutex);
			if (!rc) {
				rc = ne_create_vm_ioctl(ne_pci_dev, args.flags,
							&uargs->slot_uid);
				mutex_unlock(&ne_pci_dev->enclaves_list_mutex);
			}
		}

		up_read(&ne_devs.lock);

		return rc;
	}

	default:
		return -ENOTTY;
	}
}

/*
 * Physically-contiguous memory for enclaves.
 *
 * An enclave's memory is handed to the hypervisor in physically contiguous
 * 2 MiB (or larger) chunks. NE_ALLOC_MEMORY allocates contiguous memory from a
 * host NUMA node's generic CMA area and returns a file descriptor for it. A
 * per-node area comes from numa_cma= or cma_pernuma=, or from
 * CONFIG_CMA_SIZE_PERNUMA, which reserves the cma= default area's size on
 * every online node on top of that area itself, none of which a kernel has
 * without CONFIG_DMA_NUMA_CMA. On a host with one online node the accessor
 * returns the default area, so cma= on its own is enough there, and that much
 * needs CONFIG_DMA_CMA alone.
 *
 * A request the node's area cannot serve fails. Anyone who can open
 * /dev/nitro_enclaves can create an enclave and ask it for memory, so
 * serving such a request out of movable memory would take that memory from
 * the rest of the host and leave the reservation bounding nothing.
 *
 * A request larger than one contiguous run is satisfied by several runs, and
 * mmap() maps them back to back into one VM_PFNMAP VMA, so user space sees a
 * single region. The driver keeps the runs on a list of its own, so that an
 * enclave can be given them without anyone reading them back out of the page
 * tables.
 *
 * An allocation is either private or shared. A private one is never mapped, and
 * the enclave image reaches it through write() instead. A shared one can also be
 * mapped, at an offset and a length its own size bounds.
 *
 * The runs belong to the file the allocation is handed out on. Zeroing a fresh
 * run and a write into an allocation go through ne_walk_run(), so that neither
 * can run for as long as the allocation is large. A fault resolves the run its
 * offset falls in with a binary search instead of walking, and the release path
 * walks the runs with a preemption point of its own.
 */

/**
 * ne_contig_free_run() - Give a contiguous run of pages back.
 * @cma:	CMA area the run came from.
 * @page:	First page of the run.
 * @nr_pages:	Number of pages in the run.
 */
void ne_contig_free_run(struct cma *cma, struct page *page,
			unsigned long nr_pages)
{
	cma_release(cma, page, nr_pages);
}

static void ne_contig_free_alloc(struct ne_contig_alloc *alloc)
{
	ne_contig_free_run(alloc->cma, alloc->page, alloc->nr_pages);
}

/*
 * Free every run of an allocation. A 512 GiB allocation made of 2 MiB runs is a
 * quarter of a million entries and cma_release() does not reschedule, so this
 * walk needs a preemption point of its own. It runs from ->release, which can
 * land on a workqueue.
 */
static void ne_contig_free_allocs(struct ne_contig_mem *mem)
{
	unsigned int i;

	for (i = 0; i < mem->nr_allocs; i++) {
		cond_resched();

		ne_contig_free_alloc(&mem->allocs[i]);
	}

	mem->nr_allocs = 0;
	kvfree(mem->allocs);
	mem->allocs = NULL;
}

/**
 * typedef ne_span_fn - What to do with one span of a contiguous run.
 * @arg:	Context the caller of ne_walk_run() passed.
 * @page:	Page the span starts in.
 * @off:	Byte offset of the span inside @page, less than PAGE_SIZE.
 * @len:	Length of the span in bytes.
 *
 * Return: 0 on success, negative return value on failure.
 */
typedef int (*ne_span_fn)(void *arg, struct page *page, u64 off, u64 len);

/**
 * ne_walk_run() - Hand @fn one span of a run at a time.
 * @page:	First page of the run.
 * @off:	Byte offset into the run to start at.
 * @len:	Number of bytes to cover.
 * @span_pages:	The most one call to @fn covers.
 * @fn:		What to do with a span.
 * @arg:	Context for @fn.
 *
 * A run can be as large as the whole allocation and none of the things done to
 * one reschedules on its own, so this is where the driver gets its
 * preemption points and its bail-out on a fatal signal. @fn gets at most
 * @span_pages worth of bytes at a time and nothing else bounds it, which is
 * what keeps the work between two cond_resched() calls from growing with the
 * allocation. An unaligned @off spreads those bytes over one page more.
 *
 * Return: 0 on success, -EINTR when a fatal signal arrived, or whatever @fn
 *	   returned.
 */
static int ne_walk_run(struct page *page, u64 off, u64 len,
		       unsigned long span_pages, ne_span_fn fn, void *arg)
{
	u64 span = (u64)span_pages << PAGE_SHIFT;
	u64 done = 0;

	while (done < len) {
		u64 pos = off + done;
		u64 this = min(len - done, span);
		int rc;

		rc = fn(arg, page + (pos >> PAGE_SHIFT), pos & ~PAGE_MASK,
			this);
		if (rc)
			return rc;

		done += this;

		if (fatal_signal_pending(current))
			return -EINTR;

		cond_resched();
	}

	return 0;
}

/**
 * ne_contig_alloc_cmp() - Order a byte offset against one run.
 * @key:	Byte offset into the allocation, as a u64.
 * @elem:	The run.
 *
 * Return: 0 when @key falls inside @elem, negative when it lies before it and
 *	   positive when it lies after it.
 */
static int ne_contig_alloc_cmp(const void *key, const void *elem)
{
	const struct ne_contig_alloc *alloc = elem;
	u64 off = *(const u64 *)key;

	if (off < alloc->off)
		return -1;

	if (off >= alloc->off + ((u64)alloc->nr_pages << PAGE_SHIFT))
		return 1;

	return 0;
}

/**
 * ne_find_alloc() - The run a byte offset falls in.
 * @mem:	The allocation.
 * @off:	Byte offset into the allocation.
 *
 * The runs are ordered by offset and cover the allocation back to back, so a
 * binary search finds one. A 512 GiB allocation made of 2 MiB runs is a quarter
 * of a million of them and a fault resolves an offset every time it is taken,
 * which is why this is not a walk. The array is not mutated after the file is
 * published, so this needs no lock.
 *
 * Return: the run, or NULL when @off is past the end of the allocation.
 */
static struct ne_contig_alloc *ne_find_alloc(struct ne_contig_mem *mem, u64 off)
{
	return bsearch(&off, mem->allocs, mem->nr_allocs, sizeof(*mem->allocs),
		       ne_contig_alloc_cmp);
}

/**
 * ne_walk_allocs() - Hand @fn the part of an allocation at @off, run by run.
 * @mem:	The allocation.
 * @off:	Byte offset into the allocation to start at.
 * @len:	Number of bytes to cover, which has to fit inside the allocation.
 * @span_pages:	The most one call to @fn covers.
 * @fn:		What to do with a span.
 * @arg:	Context for @fn.
 *
 * The runs are handed over in order and back to back, so a caller that only
 * advances an output cursor sees one flat region.
 *
 * Return: 0 on success, negative return value on failure.
 */
static int ne_walk_allocs(struct ne_contig_mem *mem, u64 off, u64 len,
			  unsigned long span_pages, ne_span_fn fn, void *arg)
{
	struct ne_contig_alloc *end = mem->allocs + mem->nr_allocs;
	struct ne_contig_alloc *alloc = ne_find_alloc(mem, off);
	u64 done = 0;

	if (!alloc)
		return 0;

	for (; done < len && alloc < end; alloc++) {
		u64 run = (u64)alloc->nr_pages << PAGE_SHIFT;
		u64 skip = off > alloc->off ? off - alloc->off : 0;
		u64 this = min(run - skip, len - done);
		int rc;

		cond_resched();

		rc = ne_walk_run(alloc->page, skip, this, span_pages, fn, arg);
		if (rc)
			return rc;

		done += this;
	}

	return 0;
}

/**
 * ne_contig_fault_order() - Install one page table entry for a fault.
 * @vmf:	The fault.
 * @order:	Order of the entry to install, zero for a PTE.
 *
 * A mapping is populated as it is touched, so a caller that maps a whole
 * allocation and builds an enclave image at the front of it pays page tables
 * for the part it touched.
 *
 * An entry of @order needs that much of one run behind it, at a matching
 * physical alignment. A run is a power-of-two multiple of 2 MiB aligned to at
 * least 2 MiB, so a PMD sized entry fits inside one whenever the address it
 * lands at is aligned too, and anything that does not fit falls back to the
 * next order down.
 *
 * Return: a VM_FAULT_* value.
 */
static vm_fault_t ne_contig_fault_order(struct vm_fault *vmf, unsigned int order)
{
	struct vm_area_struct *vma = vmf->vma;
	struct ne_contig_mem *mem = vma->vm_file->private_data;
	unsigned long len = PAGE_SIZE << order;
	unsigned long addr = ALIGN_DOWN(vmf->address, len);
	struct ne_contig_alloc *alloc;
	unsigned long pfn;
	u64 off;

	if (addr < vma->vm_start || addr + len > vma->vm_end)
		return VM_FAULT_FALLBACK;

	off = ((u64)vma->vm_pgoff << PAGE_SHIFT) + (addr - vma->vm_start);

	alloc = ne_find_alloc(mem, off);
	if (!alloc)
		return VM_FAULT_SIGBUS;

	if (off + len > alloc->off + ((u64)alloc->nr_pages << PAGE_SHIFT))
		return VM_FAULT_FALLBACK;

	pfn = page_to_pfn(alloc->page) + ((off - alloc->off) >> PAGE_SHIFT);
	if (!IS_ALIGNED(pfn, len >> PAGE_SHIFT))
		return VM_FAULT_FALLBACK;

	if (!order)
		return vmf_insert_pfn(vma, addr, pfn);

	if (IS_ENABLED(CONFIG_ARCH_SUPPORTS_PMD_PFNMAP) && order == PMD_ORDER)
		return vmf_insert_pfn_pmd(vmf, pfn,
					  vmf->flags & FAULT_FLAG_WRITE);

	if (IS_ENABLED(CONFIG_ARCH_SUPPORTS_PUD_PFNMAP) && order == PUD_ORDER)
		return vmf_insert_pfn_pud(vmf, pfn,
					  vmf->flags & FAULT_FLAG_WRITE);

	return VM_FAULT_FALLBACK;
}

static vm_fault_t ne_contig_vma_fault(struct vm_fault *vmf)
{
	return ne_contig_fault_order(vmf, 0);
}

#ifdef CONFIG_ARCH_SUPPORTS_HUGE_PFNMAP
static vm_fault_t ne_contig_huge_fault(struct vm_fault *vmf, unsigned int order)
{
	return ne_contig_fault_order(vmf, order);
}
#endif

static const struct vm_operations_struct ne_contig_vm_ops = {
	.fault		= ne_contig_vma_fault,
#ifdef CONFIG_ARCH_SUPPORTS_HUGE_PFNMAP
	.huge_fault	= ne_contig_huge_fault,
#endif
};

static struct cma *ne_numa_cma_area(int nid)
{
	struct cma *cma = dma_get_numa_cma_area(nid);

	/*
	 * A node with no area of its own can serve nothing, however much free
	 * memory it has, and that is a reservation the host was booted without
	 * rather than one it has used up. Say so once, since the areas are
	 * reserved at boot and no node acquires one later.
	 */
	if (!cma)
		pr_warn_once("%s: node %d has no CMA area to serve enclave memory from, reserve one with numa_cma=, cma_pernuma= or cma=\n",
			     ne_misc_dev.name, nid);

	return cma;
}

/*
 * NE_ALLOC_MEMORY searches the CMA areas for all of its runs under this lock,
 * so one request claims everything it needs before the next one searches.
 * Without it, two requests that do not both fit split the free space between
 * them and both fail.
 */
static DEFINE_MUTEX(ne_contig_search_mutex);

static struct page *ne_alloc_contig_node(unsigned long nr_pages, int nid,
					 struct cma **out_cma)
{
	unsigned int align = ilog2(NE_MIN_MEM_REGION_SIZE >> PAGE_SHIFT);
	struct cma *cma = ne_numa_cma_area(nid);
	struct page *page;

	if (!cma)
		return NULL;

	/*
	 * The chunk loop in ne_alloc_memory_ioctl() walks sizes downwards and
	 * expects most of these to fail, so keep a failure cheap and quiet.
	 */
	page = cma_alloc(cma, nr_pages, align, true);
	if (page)
		*out_cma = cma;

	return page;
}

/*
 * Zero one span of a freshly allocated run. CMA pages can carry residual data
 * from earlier movable use, so nothing reaches an enclave until this has run
 * over all of it.
 *
 * The run is on its way to an enclave and may be mapped into the caller, so this
 * is clear_user_highpages()' job rather than clear_pages()'. It maps a highmem
 * page before clearing it and falls back to a batched clear_pages() where there
 * is no highmem, which is every configuration this driver builds for bar i386
 * with highmem.
 * The user address it is given is zero. Neither x86 nor arm64 supplies its own
 * clear_user_page() or clear_user_highpage(), so the generic clear_user_page()
 * runs and does not read the address.
 *
 * @off is zero and @len a multiple of PAGE_SIZE here, because a run is walked
 * whole and the span size is a page count.
 */
static int ne_zero_span(void *arg, struct page *page, u64 off, u64 len)
{
	clear_user_highpages(page, 0, len >> PAGE_SHIFT);

	return 0;
}

/*
 * How much of a run one span of the zeroing walk covers. clear_user_highpages()
 * does not reschedule, so under a cooperatively scheduled model clear a single
 * page per span and let the walk reschedule between spans. Either way
 * NE_ZERO_SPAN_PAGES stays the upper bound, so a fatal signal is still noticed
 * within a few megabytes of clearing.
 */
static unsigned long ne_zero_span_pages(void)
{
	return IS_ENABLED(CONFIG_PREEMPTION) ? NE_ZERO_SPAN_PAGES : 1;
}

/**
 * ne_alloc_contig() - Allocate a physically-contiguous, zeroed run of pages.
 * @nr_pages:	Number of pages to allocate.
 * @nid:	NUMA node to allocate from.
 * @out_cma:	Set to the CMA area the run came from.
 *
 * The run is drawn from @nid's generic CMA area and from nowhere else: an
 * enclave's memory has to sit on the node the caller asked for, so a run from
 * another node is no more use to it than no run at all, and a run from outside
 * the reservation is memory the host budgeted for something else.
 *
 * Zeroing a large run takes a while, so a fatal signal abandons it rather than
 * making the task wait to be killed. This takes no driver lock, so the device
 * donations can call it under enclaves_list_mutex.
 *
 * Return: the first page of the run, NULL on allocation failure, or
 *	   ERR_PTR(-EINTR) when a fatal signal arrived while zeroing.
 */
struct page *ne_alloc_contig(unsigned long nr_pages, int nid,
			     struct cma **out_cma)
{
	struct page *page;
	int rc;

	*out_cma = NULL;

	page = ne_alloc_contig_node(nr_pages, nid, out_cma);
	if (!page)
		return NULL;

	rc = ne_walk_run(page, 0, (u64)nr_pages << PAGE_SHIFT,
			 ne_zero_span_pages(), ne_zero_span, NULL);
	if (rc) {
		struct ne_contig_alloc discard = {
			.page = page,
			.nr_pages = nr_pages,
			.cma = *out_cma,
		};

		ne_contig_free_alloc(&discard);

		return ERR_PTR(rc);
	}

	return page;
}

/**
 * ne_contig_supports_mmap() - Whether an allocation may be mapped at all.
 * @file:	The allocation's file.
 *
 * A private allocation is the one an enclave gets to itself, and it is never
 * mapped. The attribute is fixed when the allocation is made and the file is
 * not published until it is set, so this reads it without a lock.
 *
 * Return: true when the caller may map the allocation.
 */
static bool ne_contig_supports_mmap(struct file *file)
{
	struct ne_contig_mem *mem = file->private_data;

	return mem->shared;
}

/**
 * ne_contig_mmap_prepare() - Set a mapping of part or all of an allocation up.
 * @desc:	The mapping to set up.
 *
 * The offset and the length both have to be multiples of 2 MiB, which is the
 * unit the allocation itself is made in, and the mapping has to stay inside
 * the allocation. A caller may map part of an allocation, and may map one
 * allocation more than once; the runs are not mutated after the file is
 * published and the file holds them for as long as any mapping exists.
 *
 * ne_contig_fault_order() populates the mapping as it is touched. The mapping
 * asks for VM_HUGEPAGE because a fault on a VM_PFNMAP mapping without it only
 * reaches ->huge_fault where the transparent_hugepage policy is "always".
 *
 * An allocation that is a slot's info page is mapped without write access, and
 * without the right to gain it with mprotect().
 *
 * Return: 0 on success, negative return value on failure.
 */
static int ne_contig_mmap_prepare(struct vm_area_desc *desc)
{
	struct ne_contig_mem *mem = desc->file->private_data;
	unsigned long size = vma_desc_size(desc);
	u64 offset = (u64)desc->pgoff << PAGE_SHIFT;

	if (!ne_contig_supports_mmap(desc->file))
		return -ENODEV;

	/*
	 * MAP_PRIVATE of an allocation has no meaning: the memory exists to be
	 * given to an enclave, and a copy that only this process can see never
	 * reaches one.
	 */
	if (!vma_desc_test(desc, VMA_SHARED_BIT))
		return -EINVAL;

	if ((size | offset) & (NE_MIN_MEM_REGION_SIZE - 1))
		return -EINVAL;

	if (offset > mem->size || size > mem->size - offset)
		return -EINVAL;

	if (READ_ONCE(mem->read_only)) {
		if (vma_desc_test(desc, VMA_WRITE_BIT))
			return -EACCES;

		vma_desc_clear_flags(desc, VMA_MAYWRITE_BIT);
	}

	desc->vm_ops = &ne_contig_vm_ops;
	vma_desc_set_flags(desc, VMA_IO_BIT, VMA_PFNMAP_BIT, VMA_DONTEXPAND_BIT,
			   VMA_DONTDUMP_BIT, VMA_DONTCOPY_BIT, VMA_HUGEPAGE_BIT);

	return 0;
}

/**
 * NE_WRITE_CHUNK_SIZE - The most a write copies from user space at a time.
 */
#define NE_WRITE_CHUNK_SIZE	(256 * 1024UL)

/**
 * struct ne_write_ctx - Where the write walk has got to.
 * @src:	The next byte to copy, in the kernel copy of the user data.
 */
struct ne_write_ctx {
	const u8	*src;
};

/*
 * Copy one span of a run out of the kernel copy of the user data, a page at a
 * time, since a run may sit in highmem.
 */
static int ne_write_span(void *arg, struct page *page, u64 off, u64 len)
{
	struct ne_write_ctx *ctx = arg;
	u64 n = 0;

	while (n < len) {
		u64 pos = off + n;
		size_t this = min_t(size_t, len - n, PAGE_SIZE - (pos & ~PAGE_MASK));

		memcpy_to_page(page + (pos >> PAGE_SHIFT), pos & ~PAGE_MASK,
			       ctx->src, this);

		ctx->src += this;
		n += this;
	}

	return 0;
}

/**
 * ne_contig_write_iter() - Place bytes in an allocation.
 * @iocb:	Holds the allocation's file and the offset to write at.
 * @from:	Where the bytes come from.
 *
 * An enclave image has to be in enclave memory before the enclave starts, and a
 * private allocation is never mapped, so this is how it gets there. The write
 * has to fit inside the allocation: a partly written image is of no use to
 * anyone, so a write running past the end is refused rather than shortened. The
 * allocation has a fixed maximum offset and no notion of free space, so that
 * refusal is -EFBIG, the same as generic_write_check_limits() gives for a write
 * beyond s_maxbytes. There is no RLIMIT_FSIZE in it, so no SIGXFSZ either.
 *
 * Donating an allocation closes this path, and so does making it an info page.
 * This function, ne_add_memory_region_ioctl(), ne_contig_make_read_only() and
 * ne_contig_allow_writes() take @lock, which orders those state changes against
 * a write. Setting a mapping up and faulting one in do not take it, so nothing
 * takes it under mmap_write_lock or in a fault.
 *
 * The bytes come from user space in chunks of %NE_WRITE_CHUNK_SIZE through a
 * kernel buffer, and @lock covers only the copy out of that buffer, with the
 * donation and the info page checked again for every chunk. A source that is
 * slow to fault in therefore does not hold @lock, and the ioctls that take it
 * under the enclave mutex wait for one short copy at most.
 *
 * Return: the number of bytes written, or a negative return value on failure.
 */
static ssize_t ne_contig_write_iter(struct kiocb *iocb, struct iov_iter *from)
{
	struct ne_contig_mem *mem = iocb->ki_filp->private_data;
	size_t count = iov_iter_count(from);
	u64 pos = iocb->ki_pos;
	size_t done = 0;
	void *bounce;
	int rc = 0;

	if (!count)
		return 0;

	if (pos >= mem->size || count > mem->size - pos)
		return -EFBIG;

	bounce = kvmalloc(min(count, NE_WRITE_CHUNK_SIZE), GFP_KERNEL);
	if (!bounce)
		return -ENOMEM;

	while (done < count) {
		size_t this = min(count - done, NE_WRITE_CHUNK_SIZE);
		struct ne_write_ctx ctx = { .src = bounce };
		size_t got, copied;

		got = copy_from_iter(bounce, this, from);
		if (!got) {
			rc = -EFAULT;

			break;
		}

		rc = mutex_lock_killable(&mem->lock);
		if (!rc) {
			if (mem->donated || mem->read_only)
				rc = -EPERM;
			else
				rc = ne_walk_allocs(mem, pos + done, got,
						    NE_WRITE_SPAN_PAGES,
						    ne_write_span, &ctx);

			mutex_unlock(&mem->lock);
		}

		/*
		 * The walk can stop part way, on a fatal signal, after copying
		 * some of the chunk, so count what it copied and hand the rest
		 * back to the iterator.
		 */
		copied = ctx.src - (const u8 *)bounce;
		done += copied;

		if (rc) {
			iov_iter_revert(from, got - copied);

			break;
		}

		if (got < this) {
			rc = -EFAULT;

			break;
		}
	}

	kvfree(bounce);

	if (done) {
		iocb->ki_pos = pos + done;

		return done;
	}

	return rc;
}

/**
 * ne_contig_charge() - Charge pages to a user against %RLIMIT_MEMLOCK.
 * @user:	The user to charge.
 * @nr_pages:	How many pages to charge.
 *
 * Return: 0 on success, -ENOMEM if the charge would pass the limit.
 */
static int ne_contig_charge(struct user_struct *user, unsigned long nr_pages)
{
	unsigned long limit = rlimit(RLIMIT_MEMLOCK) >> PAGE_SHIFT;
	unsigned long cur = atomic_long_read(&user->locked_vm);

	do {
		if (nr_pages > limit || cur > limit - nr_pages)
			return -ENOMEM;
	} while (!atomic_long_try_cmpxchg(&user->locked_vm, &cur, cur + nr_pages));

	return 0;
}

/**
 * ne_contig_uncharge() - Give back what an allocation charged to its user.
 * @mem:	The allocation.
 *
 * The charge is an atomic count, so this runs under whatever locks the last
 * fput() of the allocation happens to hold.
 */
static void ne_contig_uncharge(struct ne_contig_mem *mem)
{
	if (mem->nr_pinned)
		atomic_long_sub(mem->nr_pinned, &mem->user->locked_vm);

	free_uid(mem->user);
}

/**
 * ne_contig_make_read_only() - Take write access to an allocation away from
 *				user space.
 * @file:	The allocation's file.
 *
 * From here on a write to the descriptor fails and a new mapping has no write
 * access, so only the device and the kernel change the memory. The descriptor
 * is open for writing, so a mapping made before could be made writable with
 * mprotect(), and one that exists makes this fail.
 *
 * mmap_region() raises i_mmap_writable with full ordering before it calls
 * ne_contig_mmap_prepare() for a mapping that may write, and the mapping keeps
 * it raised for as long as it exists. @read_only is set before the count is
 * read, so a mapping that ne_contig_mmap_prepare() set up without seeing it is
 * counted here. A mapping that is being set up as this runs counts too, even
 * one that ends up without write access, so a caller sees -EBUSY for it and
 * can try again.
 *
 * Return: 0 on success, -EBUSY if the allocation is mapped.
 */
static int ne_contig_make_read_only(struct file *file)
{
	struct ne_contig_mem *mem = file->private_data;

	guard(mutex)(&mem->lock);

	WRITE_ONCE(mem->read_only, true);

	/* Pairs with the full ordering of mapping_map_writable(). */
	smp_mb();

	if (mapping_writably_mapped(file->f_mapping)) {
		WRITE_ONCE(mem->read_only, false);

		return -EBUSY;
	}

	return 0;
}

/**
 * ne_contig_allow_writes() - Give write access to an allocation back to user
 *			      space.
 * @file:	The allocation's file.
 */
static void ne_contig_allow_writes(struct file *file)
{
	struct ne_contig_mem *mem = file->private_data;

	guard(mutex)(&mem->lock);

	WRITE_ONCE(mem->read_only, false);
}

/**
 * ne_contig_release() - Free an allocation once nothing holds it any more.
 * @inode:	The allocation's inode, unused.
 * @file:	The allocation's file.
 *
 * The last reference on the file is what gets here, and a mapping holds one, so
 * by this point no page table entry points at the runs.
 *
 * Return: 0.
 */
static int ne_contig_release(struct inode *inode, struct file *file)
{
	struct ne_contig_mem *mem = file->private_data;

	ne_contig_free_allocs(mem);

	ne_contig_uncharge(mem);

	mutex_destroy(&mem->lock);

	kfree(mem);

	return 0;
}

static const struct file_operations ne_contig_fops = {
	.owner			= THIS_MODULE,
	.llseek			= generic_file_llseek,
	.mmap_prepare		= ne_contig_mmap_prepare,
	.get_unmapped_area	= thp_get_unmapped_area,
	.write_iter		= ne_contig_write_iter,
	.release		= ne_contig_release,
};

/**
 * ne_contig_create_file() - Build a file for an allocation.
 * @mem:	The allocation, whose runs the file takes over on success.
 *
 * On success the file owns @mem, and the last fput() runs ne_contig_release()
 * to free the runs. On failure @mem is left to the caller.
 *
 * Return: the new file, or an ERR_PTR.
 */
static struct file *ne_contig_create_file(struct ne_contig_mem *mem)
{
	struct file *file;

	/*
	 * An inode of its own is what carries the size, so that fstat() reports
	 * it and it bounds the offsets a mapping or a write may use. It also
	 * gets a security label rather than staying S_PRIVATE, which is what
	 * user space reaching an inode through a descriptor wants.
	 */
	file = anon_inode_create_getfile("ne-mem", &ne_contig_fops, mem, O_RDWR,
					 NULL);
	if (IS_ERR(file))
		return file;

	i_size_write(file_inode(file), mem->size);
	inode_set_bytes(file_inode(file), mem->size);

	/*
	 * A file that came through open() would have these from
	 * do_dentry_open(); one built here does not, and FMODE_PWRITE is what
	 * lets a positional write reach an allocation that is never mapped.
	 * FMODE_PREAD gates pread() rather than read(), and there is no read
	 * operation here for either to reach, so all it buys is pread()
	 * failing with EINVAL like read() does instead of with ESPIPE.
	 * Nothing else has this file yet, so there is nobody to see the
	 * intermediate state.
	 */
	file->f_mode |= FMODE_PREAD | FMODE_PWRITE;
	file->f_flags |= O_LARGEFILE;

	return file;
}

/**
 * ne_alloc_memory_ioctl() - Allocate contiguous memory for an enclave.
 * @ne_enclave:	Enclave the allocation is made for.
 * @args:	Requested size, node and flags.
 *
 * The enclave mutex covers only the checks that read the enclave. The search
 * and the zeroing can take minutes for a large allocation and touch nothing of
 * the enclave, so they run without it, and the enclave's other ioctls and its
 * out-of-band events do not wait for them.
 *
 * Context: Process context. This function takes the enclave information
 *	    mutex.
 * Return: a file descriptor on success, negative return value on failure.
 */
static int ne_alloc_memory_ioctl(struct ne_enclave *ne_enclave,
				 struct ne_alloc_memory_args *args)
{
	struct ne_contig_mem *mem;
	unsigned long remaining;
	unsigned long nr_pages;
	struct file *file;
	u64 enclave_id;
	unsigned int i;
	int fd, rc;

	if (args->flags >= NE_ALLOC_MEMORY_MAX_FLAG_VAL)
		return -NE_ERR_INVALID_FLAG_VALUE;

	if (!args->size || (args->size & (NE_MIN_MEM_REGION_SIZE - 1)))
		return -EINVAL;

	if (args->size > ULONG_MAX)
		return -EINVAL;

	if (args->nid >= MAX_NUMNODES || !node_state(args->nid, N_MEMORY))
		return -EINVAL;

	rc = mutex_lock_killable(&ne_enclave->enclave_info_mutex);
	if (rc)
		return rc;

	if (ne_enclave->state != NE_STATE_INIT &&
	    ne_enclave->state != NE_STATE_RUNNING) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "Enclave is not in init or running state\n");

		rc = -NE_ERR_NOT_IN_INIT_STATE;
	} else if (ne_enclave->mm != current->mm) {
		rc = -EIO;
	} else if (ne_enclave->numa_node != NUMA_NO_NODE &&
		   ne_enclave->numa_node != (int)args->nid) {
		/*
		 * An enclave whose cores all sit on one node takes its memory
		 * from that node, which is what ne_sanity_check_user_mem_region()
		 * asks of a hugetlbfs region. An enclave built from a CPU pool
		 * that spans nodes has no node of its own and may take memory
		 * from any of them. Refuse here, so that a request naming the
		 * wrong node does not spend minutes zeroing first.
		 */
		rc = -NE_ERR_MEM_DIFFERENT_NUMA_NODE;
	}

	enclave_id = ne_enclave->id;

	mutex_unlock(&ne_enclave->enclave_info_mutex);

	if (rc)
		return rc;

	/*
	 * A node without an area serves nothing, and no area serves more than
	 * the host has, so refuse those requests before they are charged and
	 * before the run array is sized from them.
	 */
	if (!ne_numa_cma_area(args->nid) ||
	    args->size > (u64)totalram_pages() << PAGE_SHIFT)
		return -ENOMEM;

	nr_pages = args->size >> PAGE_SHIFT;

	mem = kzalloc_obj(*mem);
	if (!mem)
		return -ENOMEM;

	/*
	 * Charge the pages to the user against RLIMIT_MEMLOCK, as io_uring
	 * does. The allocation outlives the process that made it and can be
	 * passed to another one, so a count kept per mm would not bound it.
	 */
	mem->user = get_uid(current_user());
	if (!capable(CAP_IPC_LOCK)) {
		rc = ne_contig_charge(mem->user, nr_pages);
		if (rc) {
			free_uid(mem->user);
			kfree(mem);

			return rc;
		}

		mem->nr_pinned = nr_pages;
	}

	/*
	 * A run is at least NE_MIN_MEM_REGION_SIZE, so that bounds how many of
	 * them an allocation can be made of and the array can be sized for the
	 * worst case here. At 512 GiB of 2 MiB runs it is 8 MiB, next to nothing
	 * beside the memory about to be allocated, and it keeps the allocation
	 * loop from having to grow anything.
	 */
	mem->allocs = kvmalloc_array(args->size / NE_MIN_MEM_REGION_SIZE,
				     sizeof(*mem->allocs),
				     GFP_KERNEL | __GFP_NOWARN);
	if (!mem->allocs) {
		ne_contig_uncharge(mem);
		kfree(mem);

		return -ENOMEM;
	}

	mutex_init(&mem->lock);
	mem->size = args->size;
	mem->shared = args->flags == NE_MEMORY_SHARED;
	mem->enclave_id = enclave_id;

	/*
	 * Take the runs largest power-of-two chunk first, down to the 2 MiB
	 * minimum. cma_alloc() is given the 2 MiB alignment the hypervisor asks
	 * for whatever the size, so every run meets it. Hold
	 * ne_contig_search_mutex across the search and failed-search cleanup.
	 * Zero the runs after dropping it.
	 */
	rc = mutex_lock_killable(&ne_contig_search_mutex);
	if (rc)
		goto err_free;

	remaining = args->size;
	while (remaining) {
		struct ne_contig_alloc *alloc;
		struct cma *cma = NULL;
		struct page *page = NULL;
		unsigned long chunk;

		for (chunk = remaining; chunk >= NE_MIN_MEM_REGION_SIZE;
		     chunk >>= 1) {
			if (fatal_signal_pending(current)) {
				rc = -EINTR;
				goto err_unlock;
			}

			chunk = rounddown_pow_of_two(chunk);
			page = ne_alloc_contig_node(chunk >> PAGE_SHIFT,
						    args->nid, &cma);
			if (page)
				break;
		}
		if (!page) {
			rc = -ENOMEM;
			goto err_unlock;
		}

		alloc = &mem->allocs[mem->nr_allocs++];
		alloc->page = page;
		alloc->nr_pages = chunk >> PAGE_SHIFT;
		alloc->cma = cma;
		alloc->off = args->size - remaining;

		remaining -= chunk;
		cond_resched();
	}

	mutex_unlock(&ne_contig_search_mutex);

	for (i = 0; i < mem->nr_allocs; i++) {
		rc = ne_walk_run(mem->allocs[i].page, 0,
				 (u64)mem->allocs[i].nr_pages << PAGE_SHIFT,
				 ne_zero_span_pages(), ne_zero_span, NULL);
		if (rc)
			goto err_free;
	}

	fd = get_unused_fd_flags(O_CLOEXEC);
	if (fd < 0) {
		rc = fd;
		goto err_free;
	}

	file = ne_contig_create_file(mem);
	if (IS_ERR(file)) {
		rc = PTR_ERR(file);
		goto err_put_fd;
	}

	fd_install(fd, file);

	return fd;

err_unlock:
	/*
	 * Give the partial claim back before the next request searches, or it
	 * can fail on space this one is about to release.
	 */
	ne_contig_free_allocs(mem);
	mutex_unlock(&ne_contig_search_mutex);
	goto err_uncharge;
err_put_fd:
	put_unused_fd(fd);
err_free:
	ne_contig_free_allocs(mem);
err_uncharge:
	ne_contig_uncharge(mem);
	mutex_destroy(&mem->lock);
	kfree(mem);

	return rc;
}

/**
 * ne_add_memory_region_ioctl() - Give the slot associated with the current
 *				  enclave a whole allocation.
 * @ne_enclave:	Private data associated with the current enclave.
 * @args:	Descriptor for the allocation, and flags.
 *
 * Every run the allocation is made of becomes a memory region, except that runs
 * which turn out to be physically adjacent are merged into one, so a request
 * that took several runs takes up several of the enclave's regions or fewer.
 * The runs are 2 MiB aligned and a multiple of 2 MiB long as they come out of
 * NE_ALLOC_MEMORY, which is what the hypervisor asks of a region, and no
 * virtual address is involved on this path at all.
 *
 * The reference on the file is what keeps the runs and their %RLIMIT_MEMLOCK
 * charge alive for as long as the enclave has them, whatever user space does
 * with the descriptor and its mappings afterwards.
 *
 * Context: Process context. This function is called with the ne_enclave mutex held.
 * Return:
 * * 0 on success.
 * * Negative return value on failure.
 */
static int ne_add_memory_region_ioctl(struct ne_enclave *ne_enclave,
				      struct ne_add_memory_region_args *args)
{
	struct ne_phys_contig_mem_regions phys_contig_mem_regions = {};
	struct pci_dev *pdev = ne_devs.ne_pci_dev->pdev;
	struct ne_contig_region *ne_contig_region = NULL;
	struct ne_contig_region *held = NULL;
	struct ne_contig_mem *mem = NULL;
	unsigned long i = 0;
	int rc = -EINVAL;

	if (ne_enclave->mm != current->mm)
		return -EIO;

	if (args->flags) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "Incorrect flag for memory region\n");

		return -NE_ERR_INVALID_FLAG_VALUE;
	}

	CLASS(fd, f)(args->fd);

	if (fd_empty(f))
		return -EBADF;

	if (fd_file(f)->f_op != &ne_contig_fops) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "Not an enclave memory allocation\n");

		return -EINVAL;
	}

	/*
	 * Every file with these operations came from ne_contig_create_file(),
	 * which hands the allocation to anon_inode_create_getfile() before there
	 * is a descriptor to pass in here, so it is there to be read.
	 */
	mem = fd_file(f)->private_data;

	if (mem->enclave_id != ne_enclave->id) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "Allocation was made for another enclave\n");

		return -EINVAL;
	}

	/*
	 * The parent may map a shared allocation and keeps any mapping it has
	 * for as long as the allocation lives. Memory a region is made of is
	 * the enclave's alone, unless the slot was allocated for an enclave
	 * whose memory the parent keeps access to, which is what
	 * NE_ENCLAVE_DIRECT_MODE asks for.
	 */
	if (mem->shared &&
	    !(ne_enclave->launch_flags & NE_ENCLAVE_DIRECT_MODE)) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "The memory region allocation is shared\n");

		return -EINVAL;
	}

	if (fd_file(f) == ne_enclave->info_file) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "The allocation is the enclave's info page\n");

		return -NE_ERR_MEM_REGION_ALREADY_USED;
	}

	list_for_each_entry(held, &ne_enclave->device_regions_list, list) {
		if (held->file == fd_file(f)) {
			dev_err_ratelimited(ne_misc_dev.this_device,
					    "The allocation is a device's\n");

			return -NE_ERR_MEM_REGION_ALREADY_USED;
		}
	}

	list_for_each_entry(held, &ne_enclave->contig_regions_list, list) {
		if (held->file == fd_file(f)) {
			dev_err_ratelimited(ne_misc_dev.this_device,
					    "The memory region is already used\n");

			return -NE_ERR_MEM_REGION_ALREADY_USED;
		}
	}

	ne_contig_region = kzalloc_obj(*ne_contig_region);
	if (!ne_contig_region)
		return -ENOMEM;

	/*
	 * One entry per run is the worst case, since merging only ever reduces
	 * the count. That is 4 MiB of entries for a 512 GiB allocation the
	 * allocator had to satisfy in 2 MiB runs, so this uses kvmalloc like
	 * the run array.
	 */
	phys_contig_mem_regions.regions = kvzalloc_objs(*phys_contig_mem_regions.regions,
							mem->nr_allocs);
	if (!phys_contig_mem_regions.regions) {
		rc = -ENOMEM;

		goto free_contig_region;
	}

	for (i = 0; i < mem->nr_allocs; i++) {
		struct ne_contig_alloc *alloc = &mem->allocs[i];

		rc = ne_merge_phys_contig_memory_regions(&phys_contig_mem_regions,
							 page_to_phys(alloc->page),
							 (u64)alloc->nr_pages << PAGE_SHIFT);
		if (rc < 0)
			goto free_regions;
	}

	if ((ne_enclave->nr_mem_regions + phys_contig_mem_regions.num) >
	    ne_enclave->max_mem_regions) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "Reached max memory regions %lld\n",
				    ne_enclave->max_mem_regions);

		rc = -NE_ERR_MEM_MAX_REGIONS;

		goto free_regions;
	}

	/*
	 * From here the allocation is the enclave's. A write takes the same lock
	 * for every chunk it copies and checks the donation each time, so a
	 * donation lands between two chunks and the rest of the write is
	 * refused. Whether the whole image got there is the caller's to check: a
	 * write cut short reports how far it got.
	 */
	scoped_guard(mutex, &mem->lock)
		mem->donated = true;

	ne_contig_region->file = get_file(fd_file(f));

	list_add(&ne_contig_region->list, &ne_enclave->contig_regions_list);

	for (i = 0; i < phys_contig_mem_regions.num; i++) {
		struct ne_pci_dev_cmd_reply cmd_reply = {};
		struct slot_add_mem_req slot_add_mem_req = {};

		slot_add_mem_req.slot_uid = ne_enclave->slot_uid;
		slot_add_mem_req.paddr = phys_contig_mem_regions.regions[i].start;
		slot_add_mem_req.size = range_len(&phys_contig_mem_regions.regions[i]);

		rc = ne_do_request(pdev, SLOT_ADD_MEM,
				   &slot_add_mem_req, sizeof(slot_add_mem_req),
				   &cmd_reply, sizeof(cmd_reply));
		if (rc < 0) {
			dev_err_ratelimited(ne_misc_dev.this_device,
					    "Error in slot add mem [rc=%d]\n", rc);

			kvfree(phys_contig_mem_regions.regions);

			/*
			 * Exit here without dropping the reference on the file
			 * as memory regions may already been added.
			 */
			return rc;
		}

		ne_enclave->mem_size += slot_add_mem_req.size;
		ne_enclave->nr_mem_regions++;
	}

	kvfree(phys_contig_mem_regions.regions);

	return 0;

free_regions:
	kvfree(phys_contig_mem_regions.regions);
free_contig_region:
	kfree(ne_contig_region);

	return rc;
}

/**
 * ne_set_info_page_ioctl() - Give the slot associated with the current enclave
 *			      the info page.
 * @ne_enclave:	Private data associated with the current enclave.
 * @args:	Descriptor for the allocation, and flags.
 *
 * The device writes the info page, so the run behind it has to stay where the
 * device was told it is for as long as the enclave lives. The runs belong to the
 * file, so a reference on it keeps them whatever user space does with the
 * descriptor and its mappings, and ne_enclave_free() drops that reference
 * after SLOT_FREE and after the enclave's memory regions. The reference is taken
 * before the request, since a request that timed out may still be completed by
 * the device. A rejected request drops it again.
 *
 * Only the device writes the page, and the parent reads back from it what the
 * device reports about the slot, so user space loses write access to the
 * allocation before the device is told about it and gets it back only if the
 * device rejects the request.
 *
 * Context: Process context. This function is called with the ne_enclave mutex held.
 * Return:
 * * 0 on success.
 * * Negative return value on failure.
 * * -ETIMEDOUT if the device did not answer, in which case the slot keeps the
 *   allocation until the enclave goes away.
 */
static int ne_set_info_page_ioctl(struct ne_enclave *ne_enclave,
				  struct ne_set_info_page_args *args)
{
	struct ne_pci_dev_cmd_reply cmd_reply = {};
	struct slot_add_info_page_req req = {};
	struct pci_dev *pdev = ne_devs.ne_pci_dev->pdev;
	struct ne_contig_region *held = NULL;
	struct ne_contig_mem *mem = NULL;
	int rc = -EINVAL;

	if (ne_enclave->mm != current->mm)
		return -EIO;

	/*
	 * Only a slot allocated with NE_ENCLAVE_PCIE_MODE has an info page, and
	 * NE_CREATE_VM2 takes that flag only from a device that knows the
	 * command.
	 */
	if (!(ne_enclave->launch_flags & NE_ENCLAVE_PCIE_MODE))
		return -EOPNOTSUPP;

	if (args->flags) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "Incorrect flag for info page\n");

		return -NE_ERR_INVALID_FLAG_VALUE;
	}

	if (ne_enclave->info_file) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "The slot already has an info page\n");

		return -EEXIST;
	}

	CLASS(fd, f)(args->fd);

	if (fd_empty(f))
		return -EBADF;

	if (fd_file(f)->f_op != &ne_contig_fops) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "Not an enclave memory allocation\n");

		return -EINVAL;
	}

	mem = fd_file(f)->private_data;

	if (mem->enclave_id != ne_enclave->id) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "Allocation was made for another enclave\n");

		return -EINVAL;
	}

	if (!mem->shared) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "The info page allocation is not shared\n");

		return -EINVAL;
	}

	/*
	 * The device takes one address and one length, so an allocation the
	 * allocator had to satisfy in several runs has no single address to
	 * name. A request of NE_MIN_MEM_REGION_SIZE cannot be split, since the
	 * allocator has nothing smaller to fall back to.
	 */
	if (mem->nr_allocs != 1) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "The info page allocation is not one run\n");

		return -EINVAL;
	}

	/*
	 * An allocation the enclave already has as memory is not available to
	 * be its info page as well, since the device would be handed the same
	 * run twice in two roles. @donated is only ever set from
	 * ne_add_memory_region_ioctl(), which runs under the same enclave mutex
	 * as this function for the one enclave the allocation was made for, so
	 * the read needs no lock of its own.
	 */
	if (mem->donated) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "The info page allocation was donated\n");

		return -NE_ERR_MEM_REGION_ALREADY_USED;
	}

	list_for_each_entry(held, &ne_enclave->device_regions_list, list) {
		if (held->file == fd_file(f)) {
			dev_err_ratelimited(ne_misc_dev.this_device,
					    "The info page allocation is a device's\n");

			return -NE_ERR_MEM_REGION_ALREADY_USED;
		}
	}

	rc = ne_contig_make_read_only(fd_file(f));
	if (rc < 0) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "The info page allocation is mapped\n");

		return rc;
	}

	req.slot_uid = ne_enclave->slot_uid;
	req.info_phys = page_to_phys(mem->allocs[0].page);
	req.info_size = mem->size;

	/*
	 * Take the reference before the request, so that the run stays where the
	 * device is told it is from the moment the device is told, as the memory
	 * region path does.
	 */
	ne_enclave->info_file = get_file(fd_file(f));

	rc = ne_do_request(pdev, SLOT_ADD_INFO_PAGE,
			   &req, sizeof(req), &cmd_reply, sizeof(cmd_reply));
	if (rc < 0) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "Error in slot add info page [rc=%d]\n", rc);

		/*
		 * A request the device never answered was submitted with the
		 * run's physical address in it, so the device may write the page
		 * yet. Keep the reference and let ne_enclave_free() drop it
		 * after SLOT_FREE. Every other error means the device either
		 * never saw the request or answered to reject it, and the run is
		 * the parent's again. ne_request_unanswered() tells the two
		 * apart.
		 */
		if (!ne_request_unanswered(rc)) {
			ne_contig_allow_writes(ne_enclave->info_file);
			fput(ne_enclave->info_file);
			ne_enclave->info_file = NULL;
		}

		return rc;
	}

	return 0;
}

/**
 * ne_add_device_region() - Take one of a device's shared memory regions.
 * @ne_enclave:	Private data associated with the current enclave.
 * @region:	Descriptor for the allocation the region is made of, and the id
 *		the enclave sees the region as.
 * @req:	Request being built. The runs of the allocation are appended to
 *		its backing ranges, each tagged with the region's id.
 * @regions:	List the reference taken on the allocation is recorded on, so
 *		that a later region failing gives every earlier one back.
 *
 * Context: Process context. This function is called with the ne_enclave mutex held.
 * Return:
 * * 0 on success.
 * * Negative return value on failure.
 */
static int ne_add_device_region(struct ne_enclave *ne_enclave,
				const struct ne_shm_region *region,
				struct slot_add_device_req *req,
				struct list_head *regions)
{
	struct ne_contig_region *ne_contig_region = NULL;
	struct ne_contig_region *held = NULL;
	struct ne_contig_mem *mem = NULL;
	struct file *file = NULL;
	unsigned int i = 0;
	int rc = -EINVAL;

	if (region->reserved[0] || region->reserved[1] || region->reserved[2])
		return -EINVAL;

	file = fget(region->fd);
	if (!file)
		return -EBADF;

	if (file->f_op != &ne_contig_fops) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "Not an enclave memory allocation\n");

		goto put_file;
	}

	mem = file->private_data;

	if (mem->enclave_id != ne_enclave->id) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "Allocation was made for another enclave\n");

		goto put_file;
	}

	/*
	 * The parent drives its end of the device's queues through a mapping of
	 * the allocation, and a private allocation cannot be mapped.
	 */
	if (!mem->shared) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "The device allocation is not shared\n");

		goto put_file;
	}

	if (mem->donated) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "The device allocation was donated\n");

		rc = -NE_ERR_MEM_REGION_ALREADY_USED;

		goto put_file;
	}

	if (file == ne_enclave->info_file) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "The allocation is the enclave's info page\n");

		rc = -NE_ERR_MEM_REGION_ALREADY_USED;

		goto put_file;
	}

	list_for_each_entry(held, &ne_enclave->device_regions_list, list) {
		if (held->file == file) {
			dev_err_ratelimited(ne_misc_dev.this_device,
					    "The allocation is already a device's\n");

			rc = -NE_ERR_MEM_REGION_ALREADY_USED;

			goto put_file;
		}
	}

	list_for_each_entry(held, regions, list) {
		if (held->file == file) {
			dev_err_ratelimited(ne_misc_dev.this_device,
					    "Two regions of the device name one allocation\n");

			rc = -NE_ERR_MEM_REGION_ALREADY_USED;

			goto put_file;
		}
	}

	/*
	 * The device takes one address and one length per run of every region,
	 * and the request has room for NE_MAX_BACKING_RANGES of them.
	 */
	if (mem->nr_allocs > NE_MAX_BACKING_RANGES - req->num_backing_ranges) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "The device regions are more than %d runs\n",
				    NE_MAX_BACKING_RANGES);

		goto put_file;
	}

	/*
	 * A run's length shares its word with the id of the region the run
	 * belongs to, so a length that reached into the id would arrive at the
	 * device as another region's memory rather than as a wrong length.
	 */
	for (i = 0; i < mem->nr_allocs; i++) {
		u64 run = (u64)mem->allocs[i].nr_pages << PAGE_SHIFT;

		if (run > NE_RANGE_SIZE_MASK) {
			dev_err_ratelimited(ne_misc_dev.this_device,
					    "A device region run is longer than %llu bytes\n",
					    NE_RANGE_SIZE_MASK);

			goto put_file;
		}
	}

	ne_contig_region = kzalloc_obj(*ne_contig_region);
	if (!ne_contig_region) {
		rc = -ENOMEM;

		goto put_file;
	}

	for (i = 0; i < mem->nr_allocs; i++) {
		struct ne_backing_range *range =
			&req->backing_ranges[req->num_backing_ranges++];

		range->phys_addr = page_to_phys(mem->allocs[i].page);
		range->size = ((u64)mem->allocs[i].nr_pages << PAGE_SHIFT) |
			      ((u64)region->shm_id << NE_RANGE_SHMID_SHIFT);
	}

	ne_contig_region->file = file;
	list_add(&ne_contig_region->list, regions);

	return 0;

put_file:
	fput(file);

	return rc;
}

/**
 * ne_add_device_ioctl() - Give the enclave a device it drives itself.
 * @ne_enclave:	Private data associated with the current enclave.
 * @args:	Descriptors for the allocations the device works from, what the
 *		device is, and where the wiring of its queues is returned.
 * @shm_regions:	The @args->num_shm_regions region descriptors, copied from
 *		@args->shm_regions_ptr before the enclave mutex was taken, or
 *		NULL when there are none. The caller frees them.
 *
 * The device works out of the runs of the allocations, so they have to stay where
 * the device was told they are for as long as the enclave lives, and the
 * references this takes on the files keep them whatever user space does with the
 * descriptors and their mappings. ne_enclave_free() drops those references
 * after SLOT_FREE. The allocations are not donated, so the parent keeps writing
 * to them and reading them back to drive its end of the device's queues.
 *
 * The device writes the wiring of the queues to the info page and the reply says
 * where, so this reads it from there rather than out of the reply, and returns
 * it to the caller.
 *
 * Context: Process context. This function is called with the ne_enclave mutex held.
 * Return:
 * * 0 on success.
 * * Negative return value on failure.
 */
static int ne_add_device_ioctl(struct ne_enclave *ne_enclave,
			       struct ne_add_device_args *args,
			       const struct ne_shm_region *shm_regions)
{
	struct ne_pci_dev_cmd_reply cmd_reply = {};
	struct pci_dev *pdev = ne_devs.ne_pci_dev->pdev;
	const struct ne_vq_wiring *wiring = NULL;
	struct slot_add_device_req *req = NULL;
	struct ne_device_wiring *dev = NULL;
	struct ne_contig_mem *info = NULL;
	LIST_HEAD(regions);
	u8 buf[NE_MAX_VQS * sizeof(struct ne_vq_wiring)];
	u64 wiring_off = 0;
	u64 wiring_len = 0;
	u64 copied = 0;
	u64 n = 0;
	unsigned int i = 0;
	int rc = -EINVAL;

	if (ne_enclave->mm != current->mm)
		return -EIO;

	/* Devices live on the PCIe bus that NE_ENCLAVE_PCIE_MODE asks for. */
	if (!(ne_enclave->launch_flags & NE_ENCLAVE_PCIE_MODE))
		return -EOPNOTSUPP;

	if (args->flags >= NE_ADD_DEVICE_MAX_FLAG_VAL) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "Incorrect flag for adding a device\n");

		return -NE_ERR_INVALID_FLAG_VALUE;
	}

	if (args->padding || args->padding2)
		return -EINVAL;

	if (args->num_vqs > NE_MAX_VQS) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "The device has more than %d queues\n",
				    NE_MAX_VQS);

		return -EINVAL;
	}

	if (args->config_size > sizeof(args->device_config)) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "The device configuration is longer than %zu bytes\n",
				    sizeof(args->device_config));

		return -EINVAL;
	}

	/*
	 * The device reports the wiring of the queues by writing the info page,
	 * so a slot without one has nowhere for it to land.
	 */
	if (!ne_enclave->info_file) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "The slot has no info page\n");

		return -EINVAL;
	}

	if (args->flags & NE_DEVICE_NO_SHM_REGIONS) {
		if (args->num_shm_regions || args->shm_regions_ptr) {
			dev_err_ratelimited(ne_misc_dev.this_device,
					    "The device names memory it works out of anyway\n");

			return -EINVAL;
		}
	} else if (!args->num_shm_regions) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "The device names no memory to work out of\n");

		return -EINVAL;
	}

	/*
	 * Every region is made of at least one run, so the number of runs the
	 * device takes bounds how many regions it can have.
	 */
	if (args->num_shm_regions > NE_MAX_BACKING_RANGES) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "The device has more than %d regions\n",
				    NE_MAX_BACKING_RANGES);

		return -EINVAL;
	}

	req = kzalloc_obj(*req);
	if (!req) {
		rc = -ENOMEM;

		goto free;
	}

	/*
	 * Allocate the record of what the device reports before it is told
	 * about the device, so that nothing can fail once it has been.
	 */
	dev = kzalloc_obj(*dev);
	if (!dev) {
		rc = -ENOMEM;

		goto free;
	}

	for (i = 0; i < args->num_shm_regions; i++) {
		rc = ne_add_device_region(ne_enclave, &shm_regions[i], req,
					  &regions);
		if (rc < 0)
			goto free;
	}

	req->slot_uid = ne_enclave->slot_uid;
	req->device_type = args->device_type;
	req->num_vqs = args->num_vqs;
	req->config_size = args->config_size;

	memcpy(req->device_features, args->device_features,
	       sizeof(req->device_features));
	memcpy(req->device_config, args->device_config, args->config_size);

	rc = ne_do_request(pdev, SLOT_ADD_DEVICE, req, sizeof(*req),
			   &cmd_reply, sizeof(cmd_reply));
	if (rc < 0) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "Error in slot add device [rc=%d]\n", rc);

		/*
		 * A negative return does not say whether the device took the
		 * runs. The command may have been turned down, or it may never
		 * have been answered and still be in flight, and one request
		 * carries the runs of every region, so a device that turned it
		 * down may have taken some of them first. The enclave holds
		 * them either way and ne_enclave_free() gives them back after
		 * SLOT_FREE, as the two SLOT_ADD_MEM sites do.
		 */
		list_splice_init(&regions, &ne_enclave->device_regions_list);

		goto free;
	}

	/*
	 * The device works out of the runs from here on, so the enclave holds
	 * the allocations even if this call goes on to fail, and
	 * ne_enclave_free() gives them back after SLOT_FREE.
	 */
	list_splice_init(&regions, &ne_enclave->device_regions_list);

	if (cmd_reply.add_device.num_vqs != args->num_vqs) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "Device wired %u of the %u queues asked for\n",
				    cmd_reply.add_device.num_vqs,
				    args->num_vqs);

		rc = -EPROTO;

		goto free;
	}

	info = ne_enclave->info_file->private_data;
	wiring_off = cmd_reply.add_device.vq_wiring_offset;
	wiring_len = (u64)args->num_vqs * sizeof(struct ne_vq_wiring);

	if (args->num_vqs && (wiring_off > info->size ||
			      wiring_len > info->size - wiring_off)) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "Device put the wiring of %u queues at %llu of the info page\n",
				    args->num_vqs, wiring_off);

		rc = -EPROTO;

		goto free;
	}

	/*
	 * Where the kernel may have highmem a run is not contiguous in the
	 * direct map, so the entries are copied a page at a time rather than
	 * read through one address, and the copy makes no assumption about how
	 * the device aligned them.
	 */
	for (copied = 0; copied < wiring_len; copied += n) {
		u64 pos = wiring_off + copied;

		n = min_t(u64, wiring_len - copied,
			  PAGE_SIZE - (pos & ~PAGE_MASK));
		memcpy_from_page(buf + copied,
				 info->allocs[0].page + (pos >> PAGE_SHIFT),
				 pos & ~PAGE_MASK, n);
	}

	wiring = (const struct ne_vq_wiring *)buf;

	for (i = 0; i < args->num_vqs; i++) {
		args->vq_info[i].msix_vector = wiring[i].msix_vector;
		args->vq_info[i].notify_index = wiring[i].notify_index;
		args->vq_info[i].msix_entry = wiring[i].msix_entry;
		args->vq_info[i].doorbell_offset = wiring[i].doorbell_offset;

		dev->notify_index[i] = wiring[i].notify_index;
		dev->doorbell_offset[i] = wiring[i].doorbell_offset;
	}

	args->device_uid = cmd_reply.add_device.device_uid;
	args->info_notify_index = cmd_reply.add_device.info_notify_index;

	dev->num_vqs = args->num_vqs;
	dev->info_notify_index = args->info_notify_index;
	list_add(&dev->list_entry, &ne_enclave->devices);
	dev = NULL;

	rc = 0;

free:
	/*
	 * Whatever is still on the local list belongs to a call that was refused
	 * before the device was told about any of it, so those references go
	 * back. A call the device was told about has already put its regions on
	 * the enclave, leaving nothing here.
	 */
	ne_enclave_remove_all_contig_regions(&regions);
	kfree(dev);
	kfree(req);

	return rc;
}

/**
 * ne_update_device_config_ioctl() - Write part of the configuration space of a
 *				     device the enclave is driving.
 * @ne_enclave:	Private data associated with the current enclave.
 * @args:	Where the bytes to write are, how many of them there are and
 *		where in the device's configuration space they go.
 *
 * The bytes are copied out of the caller before the request is built, so what
 * the caller does with its buffer afterwards does not reach the device, and a
 * call that is refused here sends the device nothing.
 *
 * Context: Process context. This function takes the ne_enclave mutex once the
 *	    bytes are copied from user space.
 * Return:
 * * 0 on success.
 * * Negative return value on failure.
 */
static int ne_update_device_config_ioctl(struct ne_enclave *ne_enclave,
					 struct ne_update_device_config *args)
{
	struct slot_update_device_config_req req = {};
	struct ne_pci_dev_cmd_reply cmd_reply = {};
	int rc;

	/* Devices live on the PCIe bus that NE_ENCLAVE_PCIE_MODE asks for. */
	if (!(ne_enclave->launch_flags & NE_ENCLAVE_PCIE_MODE))
		return -EOPNOTSUPP;

	if (!args->config_size) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "The configuration write is empty\n");

		return -EINVAL;
	}

	/*
	 * The request carries the bytes in a fixed array and tells the device
	 * separately where in its configuration space to put them, so what the
	 * request bounds is how many bytes one call moves. How far into the
	 * space a write may reach is the device's to bound, out of the
	 * configuration space it was given for that device.
	 */
	if (args->config_size > sizeof(req.config_data)) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "The configuration write is longer than %zu bytes\n",
				    sizeof(req.config_data));

		return -EINVAL;
	}

	/*
	 * Copy the bytes before taking the enclave mutex, so that a source that
	 * is slow to fault in does not hold up the event worker, which takes the
	 * mutex of every running enclave.
	 */
	if (copy_from_user(req.config_data, u64_to_user_ptr(args->config_addr),
			   args->config_size))
		return -EFAULT;

	req.device_uid = args->device_uid;
	req.config_size = args->config_size;
	req.config_offset = args->config_offset;

	rc = mutex_lock_killable(&ne_enclave->enclave_info_mutex);
	if (rc)
		return rc;

	if (ne_enclave->state != NE_STATE_RUNNING) {
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "Enclave is not in running state\n");

		rc = -NE_ERR_NOT_IN_RUNNING_STATE;

		goto unlock;
	}

	req.slot_uid = ne_enclave->slot_uid;

	rc = ne_do_request(ne_devs.ne_pci_dev->pdev, SLOT_UPDATE_DEVICE_CONFIG,
			   &req, sizeof(req), &cmd_reply, sizeof(cmd_reply));
	if (rc < 0)
		dev_err_ratelimited(ne_misc_dev.this_device,
				    "Error in slot update device config [rc=%d]\n",
				    rc);

unlock:
	mutex_unlock(&ne_enclave->enclave_info_mutex);

	return rc;
}

#if defined(CONFIG_NITRO_ENCLAVES_MISC_DEV_TEST)
#include "ne_misc_dev_test.c"
#endif

static int __init ne_init(void)
{
	static char cpu_list[NE_CPUS_SIZE] __initdata;
	int rc;

	/*
	 * Build the pool of a CPU list that came from the kernel command line,
	 * which the setter only kept. The value is taken out of the parameter
	 * string first, because building the pool writes that string. A list
	 * the build rejects is taken out of the parameter too, so ne_cpus does
	 * not name a pool that was never built.
	 */
	if (ne_cpus_kp && ne_cpus[0]) {
		memcpy(cpu_list, ne_cpus, sizeof(cpu_list));

		if (ne_replace_cpu_pool(cpu_list, ne_cpus_kp) < 0) {
			param_set_copystring("", ne_cpus_kp);

			pr_err("%s: No CPU pool from nitro_enclaves.ne_cpus=%s\n",
			       ne_misc_dev.name, cpu_list);
		}
	}

	rc = pci_register_driver(&ne_pci_driver);
	if (rc < 0)
		ne_teardown_cpu_pool();

	return rc;
}

static void __exit ne_exit(void)
{
	pci_unregister_driver(&ne_pci_driver);

	ne_teardown_cpu_pool();
}

module_init(ne_init);
module_exit(ne_exit);

MODULE_AUTHOR("Amazon.com, Inc. or its affiliates");
MODULE_DESCRIPTION("Nitro Enclaves Driver");
MODULE_LICENSE("GPL v2");
