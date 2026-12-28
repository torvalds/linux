/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright 2020 Amazon.com, Inc. or its affiliates. All Rights Reserved.
 */

#ifndef _NE_MISC_DEV_H_
#define _NE_MISC_DEV_H_

#include <linux/cpumask.h>
#include <linux/eventfd.h>
#include <linux/list.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/rwsem.h>
#include <linux/poll.h>
#include <linux/wait.h>

#include "ne_pci_dev.h"

/*
 * NE_ENCLAVE_FLAG_VALID_MASK - Every launch flag this kernel passes on.
 */
#define NE_ENCLAVE_FLAG_VALID_MASK	(NE_ENCLAVE_DIRECT_MODE | \
					 NE_ENCLAVE_PCIE_MODE | \
					 NE_ENCLAVE_PCIE_VSOCK_MODE | \
					 NE_ENCLAVE_PCIE_VIRTIO_MODE | \
					 NE_ENCLAVE_PCIE_HOTPLUG_MODE | \
					 NE_ENCLAVE_CPU_OVERCOMMIT_MODE | \
					 NE_ENCLAVE_PCIE_NUMA_MODE)

struct cma;

/**
 * struct ne_contig_alloc - One physically-contiguous run backing a mapping.
 * @page:	First page of the run.
 * @nr_pages:	Number of pages in the run.
 * @off:	Byte offset of the run inside the allocation.
 * @cma:	CMA area the run came from.
 */
struct ne_contig_alloc {
	struct page		*page;
	unsigned long		nr_pages;
	u64			off;
	struct cma		*cma;
};

/**
 * struct ne_contig_mem - Backing state for one contiguous allocation.
 * @allocs:	Contiguous runs backing the allocation, ordered by offset.
 * @nr_allocs:	Number of runs in @allocs.
 * @size:	Size of the allocation in bytes, mirrored in i_size.
 * @shared:	Whether the caller asked for a shared allocation. A shared one may
 *		be mapped by the caller and may be a slot's info page or the memory
 *		of one of its devices; a private one is none of those.
 * @enclave_id:	Id of the enclave the allocation was made for.
 * @user:	The user charged for the pages, held via get_uid().
 * @nr_pinned:	Pages charged to @user->locked_vm.
 * @lock:	Serialises a write against the donation or the info page that
 *		ends writing.
 * @donated:	Whether the allocation has been given to its enclave.
 * @read_only:	Whether user space has lost write access to the allocation,
 *		which it does when the allocation becomes a slot's info page.
 *
 * The runs hang off the file, so that closing the last descriptor does not free
 * memory an enclave is still using: a donated region holds the file with
 * get_file(), and so does the enclave the allocation is the info page or a
 * device's memory of. That
 * is also what keeps a mapping's page table entries from outliving the runs,
 * since a VMA holds vm_file for as long as it exists.
 *
 * The array is built before the file is published and not mutated afterwards, so
 * any holder of a reference can read it without a lock of its own, which is what
 * lets a page fault resolve an offset to a run. @shared and @size are set in the
 * same place and are read the same way. @donated and @read_only are the fields
 * that change after publication. @lock covers both on the write path;
 * ne_set_info_page_ioctl() reads @donated under the enclave mutex its writer also
 * holds, and ne_contig_mmap_prepare() reads @read_only without a lock, which
 * ne_contig_make_read_only() orders against.
 *
 * @enclave_id is compared, never dereferenced, and the counter it comes from is
 * 64 bits wide, so an allocation cannot be donated to, or become the info page
 * or a device's memory of, a later enclave that happens to have been placed at
 * the address of the one it was made for.
 */
struct ne_contig_mem {
	struct ne_contig_alloc	*allocs;
	unsigned int		nr_allocs;
	u64			size;
	bool			shared;
	u64			enclave_id;
	struct user_struct	*user;
	unsigned long		nr_pinned;
	/* Serialises a write against what ends writing. */
	struct mutex		lock;
	bool			donated;
	bool			read_only;
};

/**
 * struct ne_contig_region - One %NE_ALLOC_MEMORY allocation an enclave holds.
 * @list:	Entry in one of the enclave's lists of held allocations.
 * @file:	File holding the runs, held with get_file() so that they outlive the
 *		descriptor the allocation was handed out on and its mappings.
 */
struct ne_contig_region {
	struct list_head	list;
	struct file		*file;
};

/**
 * struct ne_mem_region - Entry in the enclave user space memory regions list.
 * @mem_region_list_entry:	Entry in the list of enclave memory regions.
 * @memory_size:		Size of the user space memory region.
 * @nr_pages:			Number of pages that make up the memory region.
 * @pages:			Pages that make up the user space memory region.
 * @userspace_addr:		User space address of the memory region.
 */
struct ne_mem_region {
	struct list_head	mem_region_list_entry;
	u64			memory_size;
	unsigned long		nr_pages;
	struct page		**pages;
	u64			userspace_addr;
};

/**
 * struct ne_device_wiring - What %NE_ADD_DEVICE reported for one device of an
 *			     enclave.
 * @list_entry:		Entry in the list of the enclave's devices.
 * @num_vqs:		Number of entries of @notify_index.
 * @info_notify_index:	Notification the enclave raises when it has changed
 *			the info page of the device.
 * @notify_index:	Notify index of each virtqueue of the device.
 * @doorbell_offset:	Doorbell offset of each virtqueue of the device.
 */
struct ne_device_wiring {
	struct list_head	list_entry;
	u32			num_vqs;
	u32			info_notify_index;
	u32			notify_index[NE_MAX_VQS_PER_DEVICE];
	u16			doorbell_offset[NE_MAX_VQS_PER_DEVICE];
};

/**
 * struct ne_notify_binding - Entry in the list of enclave notification
 *			      bindings.
 * @notify_binding_list_entry:	Entry in the list of enclave notification
 *				bindings.
 * @notify_index:		Notify index of the bound notification.
 */
struct ne_notify_binding {
	struct list_head	notify_binding_list_entry;
	unsigned long		notify_index;
};

/**
 * struct ne_doorbell_binding - Entry in the list of enclave doorbell bindings.
 * @ctx:			Eventfd whose signal rings the doorbell.
 * @doorbell:			Address of the doorbell in the doorbell window.
 * @doorbell_binding_list_entry: Entry in the list of enclave doorbell
 *				bindings.
 * @offset:			Offset of the doorbell in the doorbell window.
 * @pt:				Poll table that registers @wait on the eventfd.
 * @wait:			Wait queue entry woken up when the eventfd is
 *				signalled.
 * @wqh:			Wait queue head of the eventfd @wait sits on.
 */
struct ne_doorbell_binding {
	struct eventfd_ctx	*ctx;
	void __iomem		*doorbell;
	struct list_head	doorbell_binding_list_entry;
	u16			offset;
	poll_table		pt;
	wait_queue_entry_t	wait;
	wait_queue_head_t	*wqh;
};

/**
 * struct ne_enclave - Per-enclave data used for enclave lifetime management.
 * @doorbell_bindings:		List of the virtqueue doorbells this enclave has
 *				bound an eventfd to.
 * @enclave_info_mutex :	Mutex for accessing this internal state.
 * @detached:			The NE PCI device the enclave was created on is
 *				gone. Written with ne_devs.lock held for writing.
 * @slot_freed:			The device freed the slot of a detached enclave
 *				before it went away. Written with ne_devs.lock
 *				held for writing.
 * @contig_regions_list:	List of %NE_ALLOC_MEMORY allocations given to the
 *				enclave with %NE_ADD_MEMORY_REGION.
 * @device_regions_list:	List of %NE_ALLOC_MEMORY allocations a device of
 *				the enclave works from, given with
 *				%NE_ADD_DEVICE.
 * @enclave_list_entry :	Entry in the list of created enclaves.
 * @eventq:			Wait queue used for out-of-band event notifications
 *				triggered from the PCI device event handler to
 *				the enclave process via the poll function.
 * @has_event:			Variable used to determine if the out-of-band event
 *				was triggered.
 * @id:				Id of this enclave, unique for the lifetime of the
 *				driver, recorded in an %NE_ALLOC_MEMORY allocation
 *				as the enclave it was made for.
 * @info_file:			File of the %NE_ALLOC_MEMORY allocation the slot
 *				was given as its info page, held with get_file()
 *				so that the device keeps the page after user space
 *				has closed the descriptor. NULL until
 *				%NE_SET_INFO_PAGE is called.
 * @launch_flags:		The launch flag word the slot was allocated with,
 *				as %NE_CREATE_VM2 received it. Read to answer a
 *				later call the way the slot was asked for.
 * @notify_bindings:		List of the notifications this enclave has bound
 *				an eventfd to.
 * @devices:			List of struct ne_device_wiring, one for each device
 *				%NE_ADD_DEVICE gave the enclave. The notify indices
 *				and doorbell offsets in it are the only ones the
 *				enclave may bind an eventfd to.
 * @max_mem_regions:		The maximum number of memory regions that can be
 *				handled by the hypervisor.
 * @mem_regions_list:		Enclave user space memory regions list.
 * @mem_size:			Enclave memory size.
 * @mm :			Enclave process abstraction mm data struct.
 * @nr_mem_regions:		Number of memory regions associated with the enclave.
 * @nr_parent_vm_cores :	The size of the threads per core array, one slot
 *				per full CPU core in the NE CPU pool the enclave
 *				was created from.
 * @nr_vcpus:			Number of vcpus associated with the enclave.
 * @numa_node:			NUMA node of the enclave memory and CPUs, or
 *				NUMA_NO_NODE if the CPU pool it was created from
 *				spans nodes, in which case its memory is not held
 *				to a node.
 * @slot_uid:			Slot unique id mapped to the enclave.
 * @state:			Enclave state, updated during enclave lifetime.
 * @threads_per_core:		Enclave full CPU cores array. Each cpumask in the
 *				array holds the threads of one core taken from
 *				the NE CPU pool and available to the enclave,
 *				at the index of that core's slot in the pool.
 * @vcpu_ids:			Cpumask of the vCPUs that are set for the enclave.
 */
struct ne_enclave {
	struct list_head	doorbell_bindings;
	struct mutex		enclave_info_mutex;
	bool			detached;
	bool			slot_freed;
	struct list_head	contig_regions_list;
	struct list_head	device_regions_list;
	struct list_head	enclave_list_entry;
	wait_queue_head_t	eventq;
	bool			has_event;
	u64			id;
	struct file		*info_file;
	u64			launch_flags;
	struct list_head	notify_bindings;
	struct list_head	devices;
	u64			max_mem_regions;
	struct list_head	mem_regions_list;
	u64			mem_size;
	struct mm_struct	*mm;
	unsigned int		nr_mem_regions;
	unsigned int		nr_parent_vm_cores;
	unsigned int		nr_vcpus;
	int			numa_node;
	u64			slot_uid;
	u16			state;
	cpumask_var_t		*threads_per_core;
	cpumask_var_t		vcpu_ids;
};

/**
 * enum ne_state - States available for an enclave.
 * @NE_STATE_INIT:	The enclave has not been started yet.
 * @NE_STATE_RUNNING:	The enclave was started and is running as expected.
 * @NE_STATE_STOPPED:	The enclave exited without userspace interaction.
 */
enum ne_state {
	NE_STATE_INIT		= 0,
	NE_STATE_RUNNING	= 2,
	NE_STATE_STOPPED	= U16_MAX,
};

/**
 * struct ne_devs - Data structure to keep refs to the NE misc and PCI devices.
 * @ne_misc_dev:	Nitro Enclaves misc device.
 * @ne_pci_dev :	Nitro Enclaves PCI device.
 * @lock:	Held for writing while the NE PCI device binds or unbinds, and for
 *		reading by the file operations that reach it or log through the
 *		misc device, which goes away with it.
 */
struct ne_devs {
	struct miscdevice	*ne_misc_dev;
	struct ne_pci_dev	*ne_pci_dev;
	struct rw_semaphore	lock;
};

/**
 * ne_alloc_contig() - Allocate a physically-contiguous, zeroed run of pages.
 * @nr_pages:	Number of pages to allocate.
 * @nid:	NUMA node to allocate from.
 * @out_cma:	Set to the CMA area the run came from.
 *
 * Return: the first page of the run, NULL on allocation failure, or
 *	   ERR_PTR(-EINTR) when a fatal signal arrived while zeroing.
 */
struct page *ne_alloc_contig(unsigned long nr_pages, int nid,
			     struct cma **out_cma);

void ne_contig_free_run(struct cma *cma, struct page *page,
			unsigned long nr_pages);

/* Nitro Enclaves (NE) data structure for keeping refs to the NE misc and PCI devices. */
extern struct ne_devs ne_devs;

int ne_enclave_free_slot(struct ne_pci_dev *ne_pci_dev,
			 struct ne_enclave *ne_enclave);

int ne_cpu_pool_sysfs_init(void);
void ne_cpu_pool_sysfs_exit(void);

#endif /* _NE_MISC_DEV_H_ */
