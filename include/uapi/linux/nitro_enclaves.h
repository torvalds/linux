/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * Copyright 2020-2021 Amazon.com, Inc. or its affiliates. All Rights Reserved.
 */

#ifndef _UAPI_LINUX_NITRO_ENCLAVES_H_
#define _UAPI_LINUX_NITRO_ENCLAVES_H_

#include <linux/types.h>

/**
 * DOC: Nitro Enclaves (NE) Kernel Driver Interface
 */

/**
 * NE_CREATE_VM - The command is used to create a slot that is associated with
 *		  an enclave VM.
 *		  The generated unique slot id is an output parameter.
 *		  The ioctl can be invoked on the /dev/nitro_enclaves fd, before
 *		  setting any resources, such as memory and vCPUs, for an
 *		  enclave. Memory and vCPUs are set for the slot mapped to an enclave.
 *		  A NE CPU pool has to be set before calling this function. The
 *		  pool can be set after the NE driver load, using
 *		  /sys/module/nitro_enclaves/parameters/ne_cpus.
 *		  Its format is the detailed in the cpu-lists section:
 *		  https://www.kernel.org/doc/html/latest/admin-guide/kernel-parameters.html
 *		  CPU 0 and its siblings have to remain available for the
 *		  primary / parent VM, so they cannot be set for enclaves. Full
 *		  CPU core(s) need(s) to be included in the CPU pool. The
 *		  pool may span NUMA nodes.
 *
 * Context: Process context.
 * Return:
 * * Enclave file descriptor		- Enclave file descriptor used with
 *					  ioctl calls to set vCPUs and memory
 *					  regions, then start the enclave.
 * *  -1				- There was a failure in the ioctl logic.
 * On failure, errno is set to:
 * * EFAULT				- copy_to_user() failure.
 * * ENOMEM				- Memory allocation failure for internal
 *					  bookkeeping variables.
 * * NE_ERR_NO_CPUS_AVAIL_IN_POOL	- No NE CPU pool set / no CPUs available
 *					  in the pool.
 * * Error codes from get_unused_fd_flags() and anon_inode_getfile().
 * * Error codes from the NE PCI device request.
 */
#define NE_CREATE_VM			_IOR(0xAE, 0x20, __u64)

/**
 * DOC: NE_CREATE_VM2 launch flags
 */

/**
 * NE_ENCLAVE_PCIE_MODE - Allocate a slot with a PCIe bus. The
 *			  hypervisor selects PCIe backing for the slot at
 *			  SLOT_ALLOC time, so a caller that wants it asks
 *			  for it here and not at enclave start.
 */
#define NE_ENCLAVE_PCIE_MODE		(1u << 6)

/**
 * NE_ENCLAVE_DIRECT_MODE - Allocate a slot whose memory the parent keeps
 *			    access to. The enclave produces no attestation,
 *			    since nothing separates its memory from the VM that
 *			    launched it. An %NE_MEMORY_SHARED allocation can be
 *			    given to such a slot as a memory region, which a
 *			    slot without this flag refuses. Requires
 *			    NE_ENCLAVE_PCIE_MODE.
 */
#define NE_ENCLAVE_DIRECT_MODE		(1u << 1)

/**
 * NE_ENCLAVE_PCIE_VSOCK_MODE - Allocate a slot whose PCIe bus holds one
 *				virtio-vsock device, attached before the enclave
 *				starts. Requires NE_ENCLAVE_PCIE_MODE and
 *				excludes NE_ENCLAVE_PCIE_VIRTIO_MODE.
 */
#define NE_ENCLAVE_PCIE_VSOCK_MODE	(1u << 7)

/**
 * NE_ENCLAVE_PCIE_VIRTIO_MODE - Allocate a slot whose PCIe bus takes any
 *				 virtio device type %NE_ADD_DEVICE offers it.
 *				 Requires NE_ENCLAVE_PCIE_MODE and excludes
 *				 NE_ENCLAVE_PCIE_VSOCK_MODE.
 */
#define NE_ENCLAVE_PCIE_VIRTIO_MODE	(1u << 9)

/**
 * NE_ENCLAVE_PCIE_HOTPLUG_MODE - Allocate a slot whose PCIe bus can take
 *				  a device once the enclave is running. The
 *				  hypervisor decides it at SLOT_ALLOC time, and
 *				  %NE_ADD_DEVICE takes a device in the running
 *				  state for a slot that carries it. Requires
 *				  NE_ENCLAVE_PCIE_MODE and excludes
 *				  NE_ENCLAVE_PCIE_VSOCK_MODE.
 */
#define NE_ENCLAVE_PCIE_HOTPLUG_MODE	(1u << 8)

/**
 * NE_ENCLAVE_CPU_OVERCOMMIT_MODE - Allocate a slot whose vCPUs the host
 *				    schedules alongside the parent's own,
 *				    instead of running them on cores taken out
 *				    of the NE CPU pool. The pool is not consulted
 *				    for such a slot: %NE_ADD_VCPU and
 *				    %NE_ADD_ANY_VCPU both choose an id the enclave
 *				    does not hold yet, and the host schedules the
 *				    vCPU alongside the parent CPU that id names.
 *				    Requires
 *				    NE_ENCLAVE_PCIE_MODE and
 *				    NE_ENCLAVE_PCIE_VIRTIO_MODE.
 */
#define NE_ENCLAVE_CPU_OVERCOMMIT_MODE	(1u << 11)

/**
 * NE_ENCLAVE_PCIE_NUMA_MODE - Allocate a slot whose memory and vCPUs may come
 *			       from more than one host NUMA node. Without it the
 *			       hypervisor refuses a slot that would straddle a
 *			       node boundary. Requires NE_ENCLAVE_PCIE_MODE.
 */
#define NE_ENCLAVE_PCIE_NUMA_MODE	(1u << 13)

/**
 * NE_ENCLAVE_FLAG_UNMATCHED_MASK - The launch flags the hypervisor does not
 *				    enumerate. It answers for them when a slot is
 *				    allocated with them and not before.
 */
#define NE_ENCLAVE_FLAG_UNMATCHED_MASK	(0x003fu)

/**
 * NE_ENCLAVE_FLAG_MATCHED_MASK - The launch flags the hypervisor enumerates.
 *				  It answers for them before a slot is
 *				  allocated with them, and
 *				  &ne_caps.supported_matched_flags reports the
 *				  ones this kernel passes on.
 */
#define NE_ENCLAVE_FLAG_MATCHED_MASK	(0xffc0u)

/**
 * struct ne_create_vm_args - NE_CREATE_VM2 argument (in / out).
 * @flags:	Launch flags (in). Flags select properties of the
 *		enclave slot that the hypervisor has to know at allocation
 *		time. NE_ENCLAVE_DEBUG_MODE stays a start-time property and
 *		is rejected here.
 * @slot_uid:	Generated unique slot id associated with an enclave (out).
 */
struct ne_create_vm_args {
	__u64	flags;
	__u64	slot_uid;
};

/**
 * NE_CREATE_VM2 - As NE_CREATE_VM, additionally taking launch flags.
 *		   The flags carry properties of the slot that have to
 *		   be decided when the slot is allocated rather than when the
 *		   enclave starts.
 *
 *		   NE_CREATE_VM continues to work; calling it is equivalent
 *		   to calling NE_CREATE_VM2 with zero flags.
 *
 *		   The argument is read with copy_struct_from_user(), so a
 *		   caller built against a header that predates a field this
 *		   kernel knows leaves that field zero, and a caller that
 *		   sets a field this kernel does not know is refused.
 *
 * Context: Process context.
 * Return:
 * * Enclave file descriptor		- As for NE_CREATE_VM.
 * *  -1				- There was a failure in the ioctl logic.
 * On failure, errno is set to:
 * * ENODEV				- The NE PCI device is not available.
 * * EFAULT				- Argument read or write failure.
 * * NE_ERR_INVALID_FLAG_VALUE		- Unknown flag bit set, or
 *					  NE_ENCLAVE_DEBUG_MODE set.
 * * EOPNOTSUPP			- A launch flag is set and the NE PCI
 *					  device takes no launch flags.
 * * EINVAL				- The argument stops before @slot_uid.
 * * E2BIG				- The argument carries a field this kernel
 *					  does not know, set to a non-zero value.
 * * ENOMEM				- Memory allocation failure for internal
 *					  bookkeeping variables.
 * * NE_ERR_NO_CPUS_AVAIL_IN_POOL	- No NE CPU pool set / no CPUs available
 *					  in the pool, for a slot allocated
 *					  without
 *					  %NE_ENCLAVE_CPU_OVERCOMMIT_MODE.
 * * Error codes from get_unused_fd_flags() and anon_inode_getfile().
 * * Error codes from the NE PCI device request.
 */
#define NE_CREATE_VM2			_IOWR(0xAE, 0x30, struct ne_create_vm_args)

/**
 * NE_ABI_VERSION - Revision of this interface the kernel implements, reported
 *		    in &ne_caps.abi_version. It counts additions to the
 *		    interface as a whole. Some additions carry a %NE_CAP_* bit,
 *		    and a caller after one of those reads its bit. An addition
 *		    with no bit is probed by issuing the call, which a kernel
 *		    that does not implement it turns down with ENOTTY.
 */
#define NE_ABI_VERSION			(1)

/**
 * NE_CAP_CREATE_VM2 - This kernel implements %NE_CREATE_VM2.
 */
#define NE_CAP_CREATE_VM2		(1ULL << 0)

/**
 * NE_CAP_DEVICES - This kernel implements %NE_SET_INFO_PAGE,
 *			 %NE_ADD_DEVICE, %NE_SET_NOTIFY_EVENTFD,
 *			 %NE_SET_VRING_CALL and %NE_UPDATE_DEVICE_CONFIG.
 */
#define NE_CAP_DEVICES			(1ULL << 1)

/**
 * struct ne_caps - What this kernel implements, and what the device it reaches
 *		    reports about itself (in / out).
 * @struct_size:	Bytes of this structure the caller has (in), and the bytes
 *			the kernel filled in (out). A caller that finds a shorter
 *			value than it asked for has the fields past that point
 *			unwritten, which is a different answer from a zero.
 * @abi_version:	%NE_ABI_VERSION this kernel implements (out).
 * @caps:		%NE_CAP_* bits (out). A set bit says this kernel
 *			implements the calls that bit's own documentation
 *			lists, and not that the device the caller reaches will
 *			serve them, which is what that device's answer to the
 *			call says. Support for a launch flag outside
 *			%NE_ENCLAVE_FLAG_MATCHED_MASK is reported here or, in
 *			the end, by what %NE_CREATE_VM2 does with it.
 * @supported_matched_flags: The launch flags inside
 *			%NE_ENCLAVE_FLAG_MATCHED_MASK this kernel passes to the
 *			hypervisor (out). A set bit says the bit is accepted on
 *			its own, not that every combination is. Bits outside that
 *			mask read zero here whatever the hypervisor does with
 *			them, so a caller masks its request before comparing.
 * @max_devices:	Devices one enclave may have, as the hypervisor reports
 *			the number (out). It answers a request past it itself,
 *			so this is what a caller plans against rather than what
 *			it is held to. Zero names no number, which is what a
 *			device reporting no number, a device publishing no
 *			vendor capability, a device predating the register and
 *			no device bound at all leave here, so a zero bounds no
 *			request and %NE_ADD_DEVICE is what answers.
 * @max_vqs_per_device:	Largest @num_vqs %NE_ADD_DEVICE takes (out).
 * @max_config_size:	Largest @config_size %NE_ADD_DEVICE takes (out).
 * @max_config_update_size:	Largest @config_size one %NE_UPDATE_DEVICE_CONFIG
 *			call takes (out). It bounds how many bytes a call moves,
 *			not how far into the configuration space they go: a write
 *			carries its own offset, and how far a device lets one
 *			reach is bounded by the configuration space that device
 *			was given in @device_config. It is reported apart from
 *			@max_config_size because the size of @device_config is
 *			part of the ABI while this one is not, so this value can
 *			grow without a new argument structure.
 * @info_page_size:	Size the %NE_SET_INFO_PAGE allocation has to have (out).
 * @info_page_align:	Alignment it has to have (out).
 * @hypervisor_matched_flags: The launch flags inside
 *			%NE_ENCLAVE_FLAG_MATCHED_MASK the hypervisor reports it
 *			implements (out). @supported_matched_flags is what this
 *			kernel passes on and is the same on every host; this is
 *			what the host behind the device answers for. A caller
 *			requires a flag in @supported_matched_flags always, and
 *			in this field as well when this field is non-zero.
 *			Zero names no flag, which is what a device reporting
 *			no flag, a device publishing no vendor capability, a
 *			device predating the register and no device bound at
 *			all leave here, so a zero refuses no flag and
 *			%NE_CREATE_VM2 is what says so.
 */
struct ne_caps {
	__u32	struct_size;
	__u32	abi_version;
	__u64	caps;
	__u64	supported_matched_flags;
	__u32	max_devices;
	__u32	max_vqs_per_device;
	__u32	max_config_size;
	__u32	max_config_update_size;
	__u64	info_page_size;
	__u64	info_page_align;
	__u64	hypervisor_matched_flags;
};

/**
 * NE_GET_CAPS - The command is used to read what this kernel implements and
 *		 what the device it reaches reports about itself, so that a
 *		 caller sizes its allocations and reads which launch flags will
 *		 be passed on and answered for. The ioctl can be invoked on the
 *		 /dev/nitro_enclaves fd at any time, including before an
 *		 enclave exists.
 *
 *		 The argument carries its own length in @struct_size, and the
 *		 kernel writes back how many bytes it filled, so a caller built
 *		 against a header this kernel predates can tell a field this
 *		 kernel never wrote from one it wrote a zero into.
 *
 * Context: Process context.
 * Return:
 * * 0					- Logic successfully completed.
 * * -1					- There was a failure in the ioctl logic.
 * On failure, errno is set to:
 * * EFAULT				- Argument read or write failure.
 * * EINVAL				- The argument stops before
 *					  @supported_matched_flags, or @struct_size
 *					  names a length that stops before it.
 */
#define NE_GET_CAPS			_IOWR(0xAE, 0x29, struct ne_caps)

/**
 * NE_ADD_VCPU - The command is used to set a vCPU for an enclave. The vCPU can
 *		 be auto-chosen from the NE CPU pool or it can be set by the
 *		 caller, with the note that it needs to be available in the NE
 *		 CPU pool. Full CPU core(s) need(s) to be associated with an
 *		 enclave. When the CPU pool spans NUMA nodes, the cores of
 *		 one enclave can be from different nodes.
 *		 The vCPU id is an input / output parameter. If its value is 0,
 *		 then a CPU is chosen from the enclave CPU pool and returned via
 *		 this parameter. A slot allocated with
 *		 %NE_ENCLAVE_CPU_OVERCOMMIT_MODE takes no CPU out of the pool,
 *		 so the pool is not consulted for it: an id of 0 asks this
 *		 kernel for one the enclave does not hold yet, preferring an
 *		 id whose SMT sibling the enclave already holds, and the id
 *		 it chooses is never 0.
 *		 The ioctl can be invoked on the enclave fd, before an enclave
 *		 is started.
 *
 * Context: Process context.
 * Return:
 * * 0					- Logic successfully completed.
 * *  -1				- There was a failure in the ioctl logic.
 * On failure, errno is set to:
 * * EFAULT				- copy_from_user() / copy_to_user() failure.
 * * ENOMEM				- Memory allocation failure for internal
 *					  bookkeeping variables.
 * * EIO				- Current task mm is not the same as the one
 *					  that created the enclave.
 * * NE_ERR_NO_CPUS_AVAIL_IN_POOL	- No CPUs available in the NE CPU pool.
 * * NE_ERR_VCPU_ALREADY_USED		- The provided vCPU is already used.
 * * NE_ERR_VCPU_NOT_IN_CPU_POOL	- The provided vCPU is not available in the
 *					  NE CPU pool.
 * * NE_ERR_VCPU_INVALID_CPU_CORE	- The core id of the provided vCPU is invalid
 *					  or out of range.
 * * NE_ERR_NOT_IN_INIT_STATE		- The enclave is not in init state
 *					  (init = before being started).
 * * NE_ERR_INVALID_VCPU		- The provided vCPU is not in the available
 *					  CPUs range, or the slot was allocated
 *					  with %NE_ENCLAVE_CPU_OVERCOMMIT_MODE and
 *					  every id is taken.
 * * Error codes from the NE PCI device request.
 */
#define NE_ADD_VCPU			_IOWR(0xAE, 0x21, __u32)

/**
 * struct ne_add_any_vcpu_args - Argument for %NE_ADD_ANY_VCPU.
 * @numa_node:	The NUMA node the vCPU has to come from, or %NE_NUMA_ANY for
 *		any node. For a slot allocated with
 *		%NE_ENCLAVE_CPU_OVERCOMMIT_MODE it is the node the host
 *		should schedule the vCPU on.
 * @vcpu_id:	The vCPU id the kernel chose, set on success. Ignored on
 *		input.
 */
struct ne_add_any_vcpu_args {
	__s32	numa_node;
	__u32	vcpu_id;
};

/**
 * NE_NUMA_ANY - Value for &struct ne_add_any_vcpu_args.numa_node that asks for
 *		 a vCPU from any NUMA node.
 */
#define NE_NUMA_ANY			(-1)

/**
 * NE_ADD_ANY_VCPU - The command is used to set a vCPU for an enclave, chosen
 *		     from the NE CPU pool. @numa_node confines the choice to
 *		     one NUMA node; %NE_NUMA_ANY leaves it unconstrained. A
 *		     caller that spreads an enclave over several nodes asks
 *		     for each node in turn and stops when a node runs out.
 *		     @vcpu_id carries back the vCPU id the kernel chose, so
 *		     a caller collects the enclave's vCPU set as it builds
 *		     it. For a slot allocated with
 *		     %NE_ENCLAVE_CPU_OVERCOMMIT_MODE the host schedules the
 *		     vCPU rather than a core out of the pool running it, so
 *		     the pool is not consulted and the chosen id is the
 *		     parent CPU the host schedules it alongside. The kernel
 *		     prefers an id whose SMT sibling the enclave already
 *		     holds.
 *		     The ioctl can be invoked on the enclave fd, before an
 *		     enclave is started.
 *
 * Context: Process context.
 * Return:
 * * 0				- Logic successfully completed.
 * * -1				- There was a failure in the ioctl logic.
 * On failure, errno is set to:
 * * ENODEV			- The NE PCI device is not available.
 * * EFAULT			- Argument read or write-back failure.
 * * EINVAL			- The argument is shorter than @vcpu_id, or
 *				  @numa_node is neither %NE_NUMA_ANY nor a
 *				  possible NUMA node.
 * * EIO			- Current task mm is not the same as the one
 *				  that created the enclave.
 * * E2BIG			- The argument is longer than this kernel knows
 *				  about and the excess is not all zero.
 * * NE_ERR_NOT_IN_INIT_STATE	- The enclave is not in init state (init =
 *				  before being started).
 * * NE_ERR_INVALID_VCPU	- The slot was allocated with
 *				  %NE_ENCLAVE_CPU_OVERCOMMIT_MODE and every id
 *				  on @numa_node is taken.
 * * NE_ERR_NO_CPUS_AVAIL_IN_POOL - No CPUs available in the NE CPU pool on
 *				  @numa_node.
 * * NE_ERR_VCPU_INVALID_CPU_CORE - The core the pool handed back is outside
 *				  the enclave's core slots.
 * * Error codes from the NE PCI device request.
 */
#define NE_ADD_ANY_VCPU			_IOWR(0xAE, 0x2D, struct ne_add_any_vcpu_args)

/**
 * NE_GET_IMAGE_LOAD_INFO - The command is used to get information needed for
 *			    in-memory enclave image loading e.g. offset in
 *			    enclave memory to start placing the enclave image.
 *			    The image load info is an input / output parameter.
 *			    It includes info provided by the caller - flags -
 *			    and returns the offset in enclave memory where to
 *			    start placing the enclave image.
 *			    The ioctl can be invoked on the enclave fd, before
 *			    an enclave is started.
 *
 * Context: Process context.
 * Return:
 * * 0				- Logic successfully completed.
 * *  -1			- There was a failure in the ioctl logic.
 * On failure, errno is set to:
 * * EFAULT			- copy_from_user() / copy_to_user() failure.
 * * NE_ERR_NOT_IN_INIT_STATE	- The enclave is not in init state (init =
 *				  before being started).
 * * NE_ERR_INVALID_FLAG_VALUE	- The value of the provided flag is invalid.
 */
#define NE_GET_IMAGE_LOAD_INFO		_IOWR(0xAE, 0x22, struct ne_image_load_info)

/**
 * NE_SET_USER_MEMORY_REGION - The command is used to set a memory region for an
 *			       enclave, given the allocated memory from the
 *			       userspace. When the CPU pool sits on one
 *			       NUMA node, enclave memory needs to be from
 *			       that node. An enclave built out of a pool
 *			       that spans nodes has no node of its own, and
 *			       its memory can come from any node.
 *			       The user memory region is an input parameter. It
 *			       includes info provided by the caller - flags,
 *			       memory size and userspace address.
 *			       The ioctl can be invoked on the enclave fd,
 *			       before an enclave is started.
 *
 * Context: Process context.
 * Return:
 * * 0					- Logic successfully completed.
 * *  -1				- There was a failure in the ioctl logic.
 * On failure, errno is set to:
 * * EFAULT				- copy_from_user() failure.
 * * EINVAL				- Invalid physical memory region(s) e.g.
 *					  unaligned address.
 * * EIO				- Current task mm is not the same as
 *					  the one that created the enclave.
 * * ENOMEM				- Memory allocation failure for internal
 *					  bookkeeping variables.
 * * NE_ERR_NOT_IN_INIT_STATE		- The enclave is not in init state
 *					  (init = before being started).
 * * NE_ERR_INVALID_MEM_REGION_SIZE	- The memory size of the region is not
 *					  multiple of 2 MiB.
 * * NE_ERR_INVALID_MEM_REGION_ADDR	- Invalid user space address given.
 * * NE_ERR_UNALIGNED_MEM_REGION_ADDR	- Unaligned user space address given.
 * * NE_ERR_MEM_REGION_ALREADY_USED	- The memory region is already used.
 * * NE_ERR_MEM_NOT_HUGE_PAGE		- The memory region is not backed by
 *					  huge pages.
 * * NE_ERR_MEM_DIFFERENT_NUMA_NODE	- The memory region is not from the same
 *					  NUMA node as the CPUs. Not returned
 *					  for an enclave whose CPU pool spans
 *					  nodes.
 * * NE_ERR_MEM_MAX_REGIONS		- The number of memory regions set for
 *					  the enclave reached maximum.
 * * NE_ERR_INVALID_PAGE_SIZE		- The memory region is not backed by
 *					  pages multiple of 2 MiB.
 * * NE_ERR_INVALID_FLAG_VALUE		- The value of the provided flag is invalid.
 * * Error codes from get_user_pages().
 * * Error codes from the NE PCI device request.
 */
#define NE_SET_USER_MEMORY_REGION	_IOW(0xAE, 0x23, struct ne_user_memory_region)

/**
 * struct ne_alloc_memory_args - Request for physically contiguous enclave
 *				 memory (in).
 * @size:	Number of bytes to allocate, a multiple of 2 MiB.
 * @nid:	Host NUMA node to allocate from. One node, named; unlike
 *		%NE_ADD_ANY_VCPU it does not take %NE_NUMA_ANY.
 * @flags:	%NE_MEMORY_PRIVATE or %NE_MEMORY_SHARED.
 */
struct ne_alloc_memory_args {
	__u64	size;
	__u32	nid;
	__u32	flags;
};

/**
 * NE_ALLOC_MEMORY - The command is used to allocate physically contiguous
 *		     memory to give to an enclave with %NE_ADD_MEMORY_REGION or
 *		     to provide to the device with %NE_SET_INFO_PAGE, drawn from
 *		     one host NUMA node. The argument is input only;
 *		     on success the return value is a file descriptor for the
 *		     allocation.
 *		     Writing to the descriptor places bytes in the allocation,
 *		     which is how an enclave image gets there, and stops
 *		     working once the allocation has been donated or provided
 *		     with %NE_SET_INFO_PAGE.
 *		     O_APPEND has no effect. There is no read operation, so
 *		     read() and pread() both fail with EINVAL and a caller that
 *		     wants to check what it wrote keeps its own copy.
 *		     A private allocation is never mapped, so an enclave image
 *		     goes into one through write() or pwrite() and not through
 *		     a copy into a mapping, and every write is a call the
 *		     kernel handles and can act on or refuse.
 *		     A %NE_MEMORY_SHARED allocation can also be mapped, at
 *		     offset 0 or at any other multiple of 2 MiB, for a multiple
 *		     of 2 MiB, with %MAP_SHARED. A caller maps one to keep an
 *		     address for memory it goes on using after it has handed the
 *		     allocation over, including once the allocation has been
 *		     donated and writing to the descriptor has stopped working.
 *		     Such a mapping is readable too, which is the only way to
 *		     read allocated memory back, and is how a parent reads an
 *		     info page provided with %NE_SET_INFO_PAGE, which it maps
 *		     without %PROT_WRITE. The mapping is not inherited across
 *		     fork(); a child that needs one maps the descriptor itself.
 *		     Donating does not take a mapping away, so a parent that
 *		     mapped a shared allocation can still write to it through
 *		     that mapping afterwards.
 *		     The allocation lives until the descriptor, its mappings,
 *		     the enclave regions donated from it and the enclave that
 *		     uses it as an info page or as device memory are all gone,
 *		     so a caller can close the descriptor as soon as it has
 *		     handed it over.
 *		     The ioctl can be invoked on the enclave fd, before an
 *		     enclave is started and while it is running.
 *
 * Context: Process context.
 * Return:
 * * >= 0			- File descriptor for the allocation.
 * * -1				- There was a failure in the ioctl logic.
 * On failure, errno is set to:
 * * EFAULT			- Argument read failure.
 * * EINVAL			- The argument is shorter than @flags, or @size
 *				  is zero, not a multiple of 2 MiB or larger than
 *				  this kernel can represent, or @nid is not a node
 *				  with memory.
 * * EIO			- Current task mm is not the same as the one
 *				  that created the enclave.
 * * E2BIG			- The argument is longer than this kernel knows
 *				  about and the excess is not all zero.
 * * EINTR			- A fatal signal arrived while zeroing.
 * * ENODEV			- The kernel has no contiguous allocator.
 * * ENOMEM			- No contiguous run of the requested size is
 *				  available on that node, or %RLIMIT_MEMLOCK
 *				  would be exceeded.
 * * NE_ERR_NOT_IN_INIT_STATE	- The enclave is not in init or running state.
 * * NE_ERR_INVALID_FLAG_VALUE	- The value of the provided flag is invalid.
 * * NE_ERR_MEM_DIFFERENT_NUMA_NODE
 *				- @nid is not the node the enclave's CPUs are on.
 *				  Not returned for an enclave whose CPU pool spans
 *				  nodes.
 * * Error codes from get_unused_fd_flags() and anon_inode_create_getfile().
 *
 * Writing to the descriptor sets errno to:
 * * EPERM			- The allocation has been donated with
 *				  %NE_ADD_MEMORY_REGION or provided with
 *				  %NE_SET_INFO_PAGE.
 * * EFBIG			- The write does not fit inside the allocation.
 * * EFAULT			- Part of the buffer is not readable. Any bytes
 *				  copied before that are reported as a short
 *				  write, so a caller that has to know how far it
 *				  got looks at the return value. A fatal signal
 *				  part way through is reported the same way.
 *
 * An mmap() of the descriptor sets errno to:
 * * ENODEV			- The allocation is %NE_MEMORY_PRIVATE.
 * * EACCES			- The mapping asks for %PROT_WRITE and the
 *				  allocation has been provided with
 *				  %NE_SET_INFO_PAGE.
 * * EINVAL			- The mapping is %MAP_PRIVATE, or its offset or
 *				  length is not a multiple of 2 MiB, or it does
 *				  not fit inside the allocation.
 * A mapping is populated as it is touched, so the page tables for a page are
 * allocated at first touch and not by mmap(). A touch by the process itself
 * that fails to get them is retried until it succeeds or the process is
 * killed. A touch the kernel makes for the process, as read() into the
 * mapping does, reports EFAULT or a short transfer instead.
 */
#define NE_ALLOC_MEMORY			_IOW(0xAE, 0x2E, struct ne_alloc_memory_args)

/**
 * struct ne_add_memory_region_args - Allocation to give to an enclave (in).
 * @fd:		Descriptor from %NE_ALLOC_MEMORY.
 * @flags:	Must be zero.
 */
struct ne_add_memory_region_args {
	__s32	fd;
	__u32	flags;
};

/**
 * NE_ADD_MEMORY_REGION - The command is used to give an enclave the whole of an
 *			  %NE_ALLOC_MEMORY allocation, as one memory region per
 *			  contiguous run it is made of, or fewer where runs turn
 *			  out to be physically adjacent. The argument is input
 *			  only. The allocation has to have been made for this
 *			  enclave, cannot be its info page or the memory of one
 *			  of its devices, and can be given away once.
 *			  Writing to the descriptor stops working here, so an
 *			  enclave image goes in before this call. The allocation
 *			  has to be %NE_MEMORY_PRIVATE, since memory the parent
 *			  can still reach is not memory the enclave has to
 *			  itself, unless the slot was allocated with
 *			  %NE_ENCLAVE_DIRECT_MODE, which asks for an enclave
 *			  whose memory the parent keeps access to.
 *			  An enclave's memory is laid out in the order its
 *			  allocations are given to it, and the offset from
 *			  %NE_GET_IMAGE_LOAD_INFO is an offset into that layout,
 *			  so a caller building an enclave out of several
 *			  allocations picks the order first, writes at the
 *			  offsets that order implies, and gives them away in it.
 *			  The ioctl can be invoked on the enclave fd, before an
 *			  enclave is started.
 *
 * Context: Process context.
 * Return:
 * * 0					- Logic successfully completed.
 * * -1					- There was a failure in the ioctl logic.
 * On failure, errno is set to:
 * * ENODEV				- The NE PCI device is not available.
 * * EFAULT				- Argument read failure.
 * * EBADF				- @fd is not an open file descriptor.
 * * EINVAL				- The argument is shorter than @flags, or @fd
 *					  is not a descriptor from %NE_ALLOC_MEMORY, or
 *					  the allocation was made for another enclave,
 *					  or the allocation is %NE_MEMORY_SHARED
 *					  and the slot was not allocated with
 *					  %NE_ENCLAVE_DIRECT_MODE.
 * * EIO				- Current task mm is not the same as the one
 *					  that created the enclave.
 * * E2BIG				- The argument is longer than this kernel knows
 *					  about and the excess is not all zero.
 * * ENOMEM				- Memory allocation failure for internal
 *					  bookkeeping variables.
 * * NE_ERR_NOT_IN_INIT_STATE		- The enclave is not in init state (init =
 *					  before being started).
 * * NE_ERR_INVALID_FLAG_VALUE		- The value of the provided flag is invalid.
 * * NE_ERR_MEM_REGION_ALREADY_USED	- The allocation was already given to the
 *					  enclave, or is its info page, or is the
 *					  memory of one of its devices.
 * * NE_ERR_MEM_MAX_REGIONS		- The number of memory regions set for the
 *					  enclave reached maximum.
 * * Error codes from the NE PCI device request.
 */
#define NE_ADD_MEMORY_REGION		_IOW(0xAE, 0x2F, struct ne_add_memory_region_args)

/**
 * struct ne_set_info_page_args - Allocation to provide to the device (in).
 * @fd:		Descriptor from %NE_ALLOC_MEMORY, made for this enclave, asked
 *		for as %NE_MEMORY_SHARED, and made of one contiguous run.
 * @flags:	Must be zero.
 */
struct ne_set_info_page_args {
	__s32	fd;
	__u32	flags;
};

/**
 * NE_SET_INFO_PAGE - The command is used to give an enclave's slot the info
 *		      page, a %NE_ALLOC_MEMORY allocation the device writes. The
 *		      argument is input only. The allocation has to be
 *		      %NE_MEMORY_SHARED, since a mapping is the only way for
 *		      the parent to read an allocation back. It also has to be
 *		      one contiguous run, since the device is given one address
 *		      and one length for it, and a request of 2 MiB is the one
 *		      size the allocator cannot come back from in several runs.
 *		      The info page is not enclave memory: it does not count
 *		      towards the memory regions %NE_ADD_MEMORY_REGION fills.
 *		      Only the device writes the page, so from this call on the
 *		      allocation is read-only to user space: writing to the
 *		      descriptor fails, and the descriptor is mapped without
 *		      %PROT_WRITE. A mapping made before the call could still be
 *		      made writable, so the call fails while one exists, and a
 *		      caller maps the page after the call. A call the device
 *		      rejects leaves the allocation writable again.
 *		      A slot takes one info page, and an allocation is an
 *		      enclave's memory, its info page or the memory of one of its
 *		      devices, never two of those. The driver holds the
 *		      allocation until the enclave is gone, so closing the
 *		      descriptor does not free the run the device was given.
 *		      The ioctl can be invoked on the enclave fd, before an
 *		      enclave is started.
 *
 * Context: Process context.
 * Return:
 * * 0					- Logic successfully completed.
 * * -1					- There was a failure in the ioctl logic.
 * On failure, errno is set to:
 * * ENODEV				- The NE PCI device is not available.
 * * EFAULT				- Argument read failure.
 * * EBADF				- @fd is not an open file descriptor.
 * * EINVAL				- The argument is shorter than @flags, or @fd
 *					  is not a descriptor from %NE_ALLOC_MEMORY,
 *					  or the allocation was made for another
 *					  enclave, or it is %NE_MEMORY_PRIVATE, or it
 *					  is made of more than one contiguous run.
 * * EIO				- Current task mm is not the same as the one
 *					  that created the enclave.
 * * EEXIST				- The slot already has an info page.
 * * EOPNOTSUPP			- The slot was not allocated with
 *					  %NE_ENCLAVE_PCIE_MODE.
 * * EBUSY				- The allocation has a mapping made before the
 *					  call, or one is being set up.
 * * E2BIG				- The argument is longer than this kernel knows
 *					  about and the excess is not all zero.
 * * NE_ERR_NOT_IN_INIT_STATE		- The enclave is not in init state (init =
 *					  before being started).
 * * NE_ERR_INVALID_FLAG_VALUE		- The value of the provided flag is invalid.
 * * NE_ERR_MEM_REGION_ALREADY_USED	- The allocation was already given to the
 *					  enclave with %NE_ADD_MEMORY_REGION, or is
 *					  the memory of one of its devices.
 * * ETIMEDOUT				- The device did not answer. The slot keeps
 *					  the allocation, read-only, until the
 *					  enclave is gone, since the device may
 *					  still write the page.
 * * Error codes from the NE PCI device request.
 */
#define NE_SET_INFO_PAGE		_IOW(0xAE, 0x25, struct ne_set_info_page_args)

/**
 * NE_INFO_PAGE_SIZE - Size the info page allocation has to have, reported in
 *		       &ne_caps.info_page_size.
 */
#define NE_INFO_PAGE_SIZE		(0x200000)

/**
 * NE_INFO_PAGE_ALIGN - Alignment the info page allocation has to have,
 *			reported in &ne_caps.info_page_align.
 */
#define NE_INFO_PAGE_ALIGN		(0x200000)

/**
 * NE_MAX_VQS - Highest number of virtqueues one device may have.
 */
#define NE_MAX_VQS			(64)

/**
 * struct ne_vq_info - How the enclave reaches one virtqueue of a device.
 * @msix_vector:	Interrupt vector the device raises for the queue.
 * @notify_index:	Index the enclave writes to notify the device.
 * @msix_entry:		Entry in the enclave's interrupt table holding
 *			@msix_vector.
 * @doorbell_offset:	Offset of the queue's doorbell in the device's doorbell
 *			window.
 */
struct ne_vq_info {
	__u16	msix_vector;
	__u16	notify_index;
	__u16	msix_entry;
	__u16	doorbell_offset;
};

/**
 * NE_DEVICE_NO_SHM_REGIONS - The call names no shared memory region, so
 *			      @num_shm_regions and @shm_regions_ptr both have
 *			      to be zero. A device that works out of the
 *			      enclave's own %NE_ADD_MEMORY_REGION memory is
 *			      what it is for.
 */
#define NE_DEVICE_NO_SHM_REGIONS	(0x01)

#define NE_ADD_DEVICE_MAX_FLAG_VAL	(0x02)

/**
 * NE_DEVICE_TYPE_VIRTIO - A virtio device. The low 16 bits of @device_type
 *			   carry the virtio device id the enclave sees.
 */
#define NE_DEVICE_TYPE_VIRTIO		(0u << 16)

/**
 * struct ne_shm_region - One shared memory region of a device (in).
 * @fd:		Descriptor from %NE_ALLOC_MEMORY, made for this enclave, asked
 *		for as %NE_MEMORY_SHARED, and named by one region only.
 * @shm_id:	Shared memory region id the enclave sees the region as. The
 *		driver puts it in the top 8 bits of the size it gives the device
 *		for every run of the allocation, so that the enclave and the
 *		device can tell one of a device's regions from another. The
 *		parent and the enclave agree on the numbering; the driver does
 *		not read it.
 * @reserved:	Must be zero.
 */
struct ne_shm_region {
	__s32	fd;
	__u8	shm_id;
	__u8	reserved[3];
};

/**
 * struct ne_add_device_args - Device to give an enclave (in / out).
 * @flags:		%NE_DEVICE_NO_SHM_REGIONS or zero.
 * @device_type:	Type of device to give the enclave. The top 16 bits name
 *			the class of device, of which %NE_DEVICE_TYPE_VIRTIO is
 *			the only one, and the class says what the low 16 bits
 *			carry.
 * @num_vqs:		Number of virtqueues the device has, at most
 *			%NE_MAX_VQS.
 * @config_size:	Number of bytes of @device_config the device reads.
 * @num_shm_regions:	Number of entries of @shm_regions_ptr, at least one
 *			unless %NE_DEVICE_NO_SHM_REGIONS is set, and made
 *			of no more than four runs in total.
 * @padding:		Must be zero.
 * @device_features:	Feature bits the parent offers the enclave for the
 *			device.
 * @device_config:	The opening bytes of the device's configuration space, as
 *			the enclave first sees it. It is the device-specific
 *			configuration space a virtio driver reads, not PCI
 *			configuration space, and @max_config_size bounds how much
 *			of it may be handed over here.
 * @shm_regions_ptr:	Address of @num_shm_regions struct ne_shm_region.
 * @device_uid:		Id the device gave the new device (out).
 * @vq_info:		How the enclave reaches the device's first @num_vqs
 *			virtqueues (out).
 * @info_notify_index:	Notification raised when the device has updated its
 *			entry in the info page (out).
 * @padding2:		Must be zero.
 */
struct ne_add_device_args {
	__u32	flags;
	__u32	device_type;
	__u32	num_vqs;
	__u32	config_size;
	__u32	num_shm_regions;
	__u32	padding;
	__u8	device_features[64];
	__u8	device_config[64];
	__u64	shm_regions_ptr;
	__u64	device_uid;
	struct ne_vq_info vq_info[NE_MAX_VQS];
	__u32	info_notify_index;
	__u32	padding2;
};

/**
 * NE_ADD_DEVICE - The command is used to give an enclave a device it drives
 *		   itself, out of the %NE_ALLOC_MEMORY allocations the device
 *		   works from. One allocation is one shared memory region of the
 *		   device, and the region's id goes to the enclave with it, so
 *		   that a device made of several of them tells them apart. Every
 *		   allocation has to be %NE_MEMORY_SHARED, since the parent
 *		   drives the other end of the device's virtqueues through a
 *		   mapping of one, and none of them is donated, so writing to
 *		   the descriptors keeps working. They are not enclave memory
 *		   either: they do not count towards the memory regions
 *		   %NE_ADD_MEMORY_REGION fills, and an allocation is a device's
 *		   memory, an enclave's memory or its info page, never two of
 *		   those. The driver holds the allocations until the enclave is
 *		   gone, so closing the descriptors does not free the runs the
 *		   device was given.
 *		   The device is given one address and one length per
 *		   contiguous run of every region, and it takes four of
 *		   them in total, so regions that a fragmented node splits
 *		   into more runs than that are refused. On a system with
 *		   that much fragmentation, you wouldn't get enough
 *		   contiguous memory for the enclave itself either.
 *		   A device that works out of the enclave's own memory
 *		   regions says so with %NE_DEVICE_NO_SHM_REGIONS and names
 *		   no region.
 *		   The slot needs its info page first: the device reports how
 *		   the enclave reaches each virtqueue by writing the info page,
 *		   and the reply says where in it those entries are. The driver
 *		   reads them from there and returns them in @vq_info, so a
 *		   caller learns the interrupt vector and the doorbell offset
 *		   of every queue from this call.
 *		   One more notification is raised when the device has updated
 *		   its entry in the info page, and @info_notify_index names it,
 *		   so %NE_SET_NOTIFY_EVENTFD binds an eventfd to it the same way
 *		   it binds one to a queue.
 *		   An argument that ends at @vq_info is taken and gets no
 *		   @info_notify_index back.
 *		   The ioctl can be invoked on the enclave fd, before an
 *		   enclave is started, and while it is running if the slot
 *		   was allocated with %NE_ENCLAVE_PCIE_HOTPLUG_MODE.
 *
 * Context: Process context.
 * Return:
 * * 0					- Logic successfully completed.
 * * -1					- There was a failure in the ioctl logic.
 * On failure, errno is set to:
 * * ENODEV				- The NE PCI device is not available.
 * * EFAULT				- Argument read or write failure.
 * * EBADF				- A region's @fd is not an open file
 *					  descriptor.
 * * EINVAL				- The argument does not reach the end of
 *					  @vq_info, or
 *					  @padding is not zero, or @num_vqs is
 *					  more than %NE_MAX_VQS, or @config_size
 *					  is more than @device_config holds, or
 *					  the slot has no info page, or the
 *					  argument names no region and does not
 *					  set %NE_DEVICE_NO_SHM_REGIONS, or it
 *					  sets that flag and names one anyway,
 *					  or a region's @reserved is not zero,
 *					  or its @fd is not a descriptor from
 *					  %NE_ALLOC_MEMORY, or the allocation was
 *					  made for another enclave, or it is
 *					  %NE_MEMORY_PRIVATE, or the regions are
 *					  made of more runs in total than the
 *					  device takes, or @padding2 is not
 *					  zero.
 * * EIO				- Current task mm is not the same as the one
 *					  that created the enclave.
 * * EOPNOTSUPP			- The slot was not allocated with
 *					  %NE_ENCLAVE_PCIE_MODE.
 * * E2BIG				- The argument is longer than this kernel knows
 *					  about and the excess is not all zero.
 * * ENOMEM				- Memory allocation failure for internal
 *					  bookkeeping variables.
 * * EPROTO				- The device replied for a different number of
 *					  virtqueues than it was asked for, or placed
 *					  their entries outside the info page.
 * * NE_ERR_NOT_IN_INIT_STATE		- The enclave left its init state (init =
 *					  before being started) and the slot was
 *					  not allocated with
 *					  %NE_ENCLAVE_PCIE_HOTPLUG_MODE, or the
 *					  enclave has stopped.
 * * NE_ERR_INVALID_FLAG_VALUE		- The value of the provided flag is invalid.
 * * NE_ERR_MEM_REGION_ALREADY_USED	- An allocation was already given to the
 *					  enclave, or is its info page, or is the
 *					  memory of one of its devices, or was
 *					  named by two regions of this device.
 * * Error codes from the NE PCI device request.
 */
#define NE_ADD_DEVICE			_IOWR(0xAE, 0x26, struct ne_add_device_args)

/**
 * NE_START_ENCLAVE - The command is used to trigger enclave start after the
 *		      enclave resources, such as memory and CPU, have been set.
 *		      The enclave start info is an input / output parameter. It
 *		      includes info provided by the caller - enclave cid and
 *		      flags - and returns the cid (if input cid is 0).
 *		      The ioctl can be invoked on the enclave fd, after an
 *		      enclave slot is created and resources, such as memory and
 *		      vCPUs are set for an enclave.
 *
 * Context: Process context.
 * Return:
 * * 0					- Logic successfully completed.
 * *  -1				- There was a failure in the ioctl logic.
 * On failure, errno is set to:
 * * EFAULT				- copy_from_user() / copy_to_user() failure.
 * * NE_ERR_NOT_IN_INIT_STATE		- The enclave is not in init state
 *					  (init = before being started).
 * * NE_ERR_NO_MEM_REGIONS_ADDED	- No memory regions are set.
 * * NE_ERR_NO_VCPUS_ADDED		- No vCPUs are set.
 * *  NE_ERR_FULL_CORES_NOT_USED	- Full core(s) not set for the enclave.
 * * NE_ERR_ENCLAVE_MEM_MIN_SIZE	- Enclave memory is less than minimum
 *					  memory size (64 MiB).
 * * NE_ERR_INVALID_FLAG_VALUE		- The value of the provided flag is invalid.
 * *  NE_ERR_INVALID_ENCLAVE_CID	- The provided enclave CID is invalid.
 * * Error codes from the NE PCI device request.
 */
#define NE_START_ENCLAVE		_IOWR(0xAE, 0x24, struct ne_enclave_start_info)

/**
 * DOC: NE specific error codes
 */

/**
 * NE_ERR_VCPU_ALREADY_USED - The provided vCPU is already used.
 */
#define NE_ERR_VCPU_ALREADY_USED		(256)
/**
 * NE_ERR_VCPU_NOT_IN_CPU_POOL - The provided vCPU is not available in the
 *				 NE CPU pool.
 */
#define NE_ERR_VCPU_NOT_IN_CPU_POOL		(257)
/**
 * NE_ERR_VCPU_INVALID_CPU_CORE - The core id of the provided vCPU is invalid
 *				  or out of range of the NE CPU pool.
 */
#define NE_ERR_VCPU_INVALID_CPU_CORE		(258)
/**
 * NE_ERR_INVALID_MEM_REGION_SIZE - The user space memory region size is not
 *				    multiple of 2 MiB.
 */
#define NE_ERR_INVALID_MEM_REGION_SIZE		(259)
/**
 * NE_ERR_INVALID_MEM_REGION_ADDR - The user space memory region address range
 *				    is invalid.
 */
#define NE_ERR_INVALID_MEM_REGION_ADDR		(260)
/**
 * NE_ERR_UNALIGNED_MEM_REGION_ADDR - The user space memory region address is
 *				      not aligned.
 */
#define NE_ERR_UNALIGNED_MEM_REGION_ADDR	(261)
/**
 * NE_ERR_MEM_REGION_ALREADY_USED - The user space memory region, or the
 *				      %NE_ALLOC_MEMORY allocation, is already used.
 */
#define NE_ERR_MEM_REGION_ALREADY_USED		(262)
/**
 * NE_ERR_MEM_NOT_HUGE_PAGE - The user space memory region is not backed by
 *			      contiguous physical huge page(s).
 */
#define NE_ERR_MEM_NOT_HUGE_PAGE		(263)
/**
 * NE_ERR_MEM_DIFFERENT_NUMA_NODE - The user space memory region is backed by
 *				    pages from different NUMA nodes than the CPUs,
 *				    or a requested node is not the one the CPUs
 *				    are on. Not returned for an enclave whose CPU
 *				    pool spans nodes.
 */
#define NE_ERR_MEM_DIFFERENT_NUMA_NODE		(264)
/**
 * NE_ERR_MEM_MAX_REGIONS - The supported max memory regions per enclaves has
 *			    been reached.
 */
#define NE_ERR_MEM_MAX_REGIONS			(265)
/**
 * NE_ERR_NO_MEM_REGIONS_ADDED - The command to start an enclave is triggered
 *				 and no memory regions are added.
 */
#define NE_ERR_NO_MEM_REGIONS_ADDED		(266)
/**
 * NE_ERR_NO_VCPUS_ADDED - The command to start an enclave is triggered and no
 *			   vCPUs are added.
 */
#define NE_ERR_NO_VCPUS_ADDED			(267)
/**
 * NE_ERR_ENCLAVE_MEM_MIN_SIZE - The enclave memory size is lower than the
 *				 minimum supported.
 */
#define NE_ERR_ENCLAVE_MEM_MIN_SIZE		(268)
/**
 * NE_ERR_FULL_CORES_NOT_USED - The command to start an enclave is triggered and
 *				full CPU cores are not set.
 */
#define NE_ERR_FULL_CORES_NOT_USED		(269)
/**
 * NE_ERR_NOT_IN_INIT_STATE - The enclave is not in init state when setting
 *			      resources or triggering start.
 */
#define NE_ERR_NOT_IN_INIT_STATE		(270)
/**
 * NE_ERR_INVALID_VCPU - The provided vCPU is out of range of the available CPUs.
 */
#define NE_ERR_INVALID_VCPU			(271)
/**
 * NE_ERR_NO_CPUS_AVAIL_IN_POOL - The command to create an enclave is triggered
 *				  and no CPUs are available in the pool.
 */
#define NE_ERR_NO_CPUS_AVAIL_IN_POOL		(272)
/**
 * NE_ERR_INVALID_PAGE_SIZE - The user space memory region is not backed by pages
 *			      multiple of 2 MiB.
 */
#define NE_ERR_INVALID_PAGE_SIZE		(273)
/**
 * NE_ERR_INVALID_FLAG_VALUE - The provided flag value is invalid.
 */
#define NE_ERR_INVALID_FLAG_VALUE		(274)
/**
 * NE_ERR_INVALID_ENCLAVE_CID - The provided enclave CID is invalid, either
 *				being a well-known value or the CID of the
 *				parent / primary VM.
 */
#define NE_ERR_INVALID_ENCLAVE_CID		(275)

/**
 * DOC: NE error code ranges
 *
 * The NE_ERR_ codes come from three ranges:
 *
 * * 256 to 275 - The driver's original codes. The NE PCI device also
 *   returns NE_ERR_MEM_MAX_REGIONS, with the same meaning.
 * * 276 to 511 - Codes the NE PCI device returns. The driver passes them on
 *   to the caller unchanged, and the device adds new codes upward from the
 *   last one defined here. The range ends below the kernel-internal error
 *   codes, which start at 512.
 * * 1024 and above - Codes only the driver returns, added upward from 1024.
 */

/**
 * NE_ERR_INVALID_FLAGS - The command's reserved flags field was not zero.
 */
#define NE_ERR_INVALID_FLAGS			(276)
/**
 * NE_ERR_INVALID_ALIGNMENT - An address or a size the command carries is
 *			      misaligned or too small.
 */
#define NE_ERR_INVALID_ALIGNMENT		(277)
/**
 * NE_ERR_INVALID_SIZE - A size or count the command carries is zero, too large
 *			 or too short.
 */
#define NE_ERR_INVALID_SIZE			(278)
/**
 * NE_ERR_INVALID_SLOT - The slot the command names does not exist.
 */
#define NE_ERR_INVALID_SLOT			(279)
/**
 * NE_ERR_INVALID_DEVICE - The command names a device, an address or a memory
 *			   range the device does not accept.
 */
#define NE_ERR_INVALID_DEVICE			(280)
/**
 * NE_ERR_TOO_MANY_DEVICES - The enclave already has as many devices as it may.
 */
#define NE_ERR_TOO_MANY_DEVICES			(281)
/**
 * NE_ERR_TOO_MANY_VQS - The device already has as many queues as it may.
 */
#define NE_ERR_TOO_MANY_VQS			(282)
/**
 * NE_ERR_NO_RESOURCES - The device could not put together something of its own
 *			 that the command needs.
 */
#define NE_ERR_NO_RESOURCES			(283)
/**
 * NE_ERR_ALREADY_EXISTS - The slot already has what the command gives it.
 */
#define NE_ERR_ALREADY_EXISTS			(284)
/**
 * NE_ERR_MISSING_INFO_PAGE - The slot has no info page, or the one it has is too
 *			      small for what the command writes there.
 */
#define NE_ERR_MISSING_INFO_PAGE		(285)
/**
 * NE_ERR_INVALID_FLAG - A flag bit the device does not know, or does not allow
 *			 here, was set.
 */
#define NE_ERR_INVALID_FLAG			(286)
/**
 * NE_ERR_RESERVED_FLAG - A reserved flag bit was set.
 */
#define NE_ERR_RESERVED_FLAG			(287)
/**
 * NE_ERR_MISSING_PCIE - A flag that depends on the PCIe flag was set without it.
 */
#define NE_ERR_MISSING_PCIE			(288)
/**
 * NE_ERR_INCOMPATIBLE_FLAGS - The flags asked for cannot be had together.
 */
#define NE_ERR_INCOMPATIBLE_FLAGS		(289)
/**
 * NE_ERR_EIF_FLAG_MISMATCH - The image's matched flags are not the ones the
 *			      enclave was started with.
 */
#define NE_ERR_EIF_FLAG_MISMATCH		(290)
/**
 * NE_ERR_DEVICE_DISALLOWED - The device type asked for is not allowed.
 */
#define NE_ERR_DEVICE_DISALLOWED		(291)
/**
 * NE_ERR_HOTPLUG_DISABLED - The enclave does not take devices once it is
 *			     running.
 */
#define NE_ERR_HOTPLUG_DISABLED			(292)
/**
 * NE_ERR_BAD_EIF - The enclave image is missing, or did not pass validation when
 *		    the enclave was started.
 */
#define NE_ERR_BAD_EIF				(293)
/**
 * NE_ERR_MISSING_PCIE_VIRTIO - A flag that depends on the virtio-PCIe flag was
 *				set without it.
 */
#define NE_ERR_MISSING_PCIE_VIRTIO		(294)
/**
 * NE_ERR_BAD_PAYLOAD_VERSION - The request's payload version is one the device
 *				does not take.
 */
#define NE_ERR_BAD_PAYLOAD_VERSION		(295)
/**
 * NE_ERR_INFO_VECTORS_EXHAUSTED - No notification vector is left.
 */
#define NE_ERR_INFO_VECTORS_EXHAUSTED		(296)
/**
 * NE_ERR_TOO_MANY_ENCLAVES - The instance already has as many enclaves as its
 *			      quota allows. A terminal answer: neither
 *			      resending the command nor donating more memory
 *			      changes it.
 */
#define NE_ERR_TOO_MANY_ENCLAVES		(297)
/**
 * NE_ERR_NO_MEM_SLOTS_ON_NODE - The memory budget of one NUMA node is used up,
 *				 which -ENOSPC does not distinguish from the
 *				 budget as a whole.
 */
#define NE_ERR_NO_MEM_SLOTS_ON_NODE		(298)
/**
 * NE_ERR_NUMA_SPAN - The enclave's CPUs and memory span more than one host NUMA
 *		      node, and the enclave was not set up to span nodes.
 */
#define NE_ERR_NUMA_SPAN			(299)
/**
 * NE_ERR_NUMA_ALIGNMENT - The memory of a guest NUMA node other than the last
 *			   is not a multiple of the guest's memory section size.
 */
#define NE_ERR_NUMA_ALIGNMENT			(300)
/**
 * NE_ERR_LOW_RAM_TOO_SMALL - The lowest contiguous run of enclave memory is too
 *			      small for the boot layout the enclave needs.
 */
#define NE_ERR_LOW_RAM_TOO_SMALL		(301)
/**
 * NE_ERR_ZERO_REGION - The enclave's memory layout has a region of size zero.
 */
#define NE_ERR_ZERO_REGION			(302)
/**
 * NE_ERR_NOT_IN_RUNNING_STATE - The enclave has not been started yet, or has
 *				 already exited, when writing the configuration
 *				 of one of its devices. The first code of the
 *				 driver-only range.
 */
#define NE_ERR_NOT_IN_RUNNING_STATE		(1024)

/**
 * DOC: Image load info flags
 */

/**
 * NE_EIF_IMAGE - Enclave Image Format (EIF)
 */
#define NE_EIF_IMAGE			(0x01)

#define NE_IMAGE_LOAD_MAX_FLAG_VAL	(0x02)

/**
 * struct ne_image_load_info - Info necessary for in-memory enclave image
 *			       loading (in / out).
 * @flags:		Flags to determine the enclave image type
 *			(e.g. Enclave Image Format - EIF) (in).
 * @memory_offset:	Offset in enclave memory where to start placing the
 *			enclave image (out).
 */
struct ne_image_load_info {
	__u64	flags;
	__u64	memory_offset;
};

/**
 * DOC: User memory region flags
 */

/**
 * NE_DEFAULT_MEMORY_REGION - Memory region for enclave general usage.
 */
#define NE_DEFAULT_MEMORY_REGION	(0x00)

#define NE_MEMORY_REGION_MAX_FLAG_VAL	(0x01)

/**
 * struct ne_user_memory_region - Memory region to be set for an enclave (in).
 * @flags:		Flags to determine the usage for the memory region (in).
 * @memory_size:	The size, in bytes, of the memory region to be set for
 *			an enclave (in).
 * @userspace_addr:	The start address of the userspace allocated memory of
 *			the memory region to set for an enclave (in).
 */
struct ne_user_memory_region {
	__u64	flags;
	__u64	memory_size;
	__u64	userspace_addr;
};

/**
 * DOC: Enclave memory allocation flags
 */

/**
 * NE_MEMORY_PRIVATE - An allocation the parent has no address for, because it
 *		       cannot be mapped. Writing to the descriptor is the only
 *		       way to put an enclave image in one.
 */
#define NE_MEMORY_PRIVATE		(0x00)
/**
 * NE_MEMORY_SHARED - An allocation the parent may also map. A mapping is what a
 *		      caller wants for memory it goes on reading or writing
 *		      after it has handed the allocation over, including after
 *		      it has been donated. It costs page tables for the part of
 *		      it a caller touches, and it leaves the memory reachable
 *		      from the parent for as long as it lives, so an allocation
 *		      that is only being handed over does not ask for one. It is
 *		      also what an allocation given to %NE_SET_INFO_PAGE has to
 *		      be.
 */
#define NE_MEMORY_SHARED		(0x01)

#define NE_ALLOC_MEMORY_MAX_FLAG_VAL	(0x02)

/**
 * DOC: Enclave start info flags
 */

/**
 * NE_ENCLAVE_PRODUCTION_MODE - Start enclave in production mode.
 */
#define NE_ENCLAVE_PRODUCTION_MODE	(0x00)
/**
 * NE_ENCLAVE_DEBUG_MODE - Start enclave in debug mode.
 */
#define NE_ENCLAVE_DEBUG_MODE		(0x01)

#define NE_ENCLAVE_START_MAX_FLAG_VAL	(0x02)

/**
 * struct ne_enclave_start_info - Setup info necessary for enclave start (in / out).
 * @flags:		Flags for the enclave to start with (e.g. debug mode) (in).
 * @enclave_cid:	Context ID (CID) for the enclave vsock device. If 0 as
 *			input, the CID is autogenerated by the hypervisor and
 *			returned back as output by the driver (in / out).
 */
struct ne_enclave_start_info {
	__u64	flags;
	__u64	enclave_cid;
};

/**
 * NE_EVENTFD_UNBIND - Value of an eventfd field that releases the binding the
 *		       caller holds, instead of naming an eventfd to bind. A
 *		       notification the enclave raises as the release lands is
 *		       dropped, so a caller that binds it again gets no signal
 *		       for it. Any other negative value names no open file and
 *		       is an error.
 */
#define NE_EVENTFD_UNBIND		(-1)

/**
 * NE_SET_NOTIFY_EVENTFD - The command is used to bind an eventfd to one of the
 *			   notifications an enclave raises, which is the kick of
 *			   one of its virtqueues or an update to a device's
 *			   entry in the info page. When the enclave raises the
 *			   notification, the NE PCI device raises the interrupt
 *			   the notification shares and the driver signals the
 *			   eventfd. A notification the caller has already bound
 *			   is rebound to the new eventfd, and the driver drops
 *			   its reference on the one it replaces. A notification
 *			   already being delivered when the rebind lands is
 *			   signalled on the outgoing eventfd, so a caller that
 *			   rebinds a notification an enclave is still raising can
 *			   see one last signal arrive on the eventfd it replaced.
 *			   %NE_EVENTFD_UNBIND releases the binding the caller
 *			   holds on the notification. The ioctl can be invoked
 *			   on the enclave fd.
 *			   @notify_index names a notification across the
 *			   whole NE PCI device, and an enclave fd binds only
 *			   the indices %NE_ADD_DEVICE reported to its enclave,
 *			   in @vq_info or in @info_notify_index.
 *
 * Context: Process context.
 * Return:
 * * 0					- Logic successfully completed.
 * * -1					- There was a failure in the ioctl logic.
 * On failure, errno is set to:
 * * ENODEV				- The NE PCI device is not available.
 * * EFAULT				- Argument read failure.
 * * EINVAL				- The argument is shorter than @notify_index,
 *					  the NE PCI device shares no interrupts,
 *					  the notify index addresses a bit outside
 *					  the bitmap page of the vector it shares,
 *					  %NE_ADD_DEVICE did not report the notify
 *					  index to this enclave, or the given fd is
 *					  not an eventfd.
 * * EBADF				- There is no open file for the given fd, which
 *					  is the case for every negative fd other
 *					  than %NE_EVENTFD_UNBIND.
 * * E2BIG				- The argument is longer than this kernel knows
 *					  about and the excess is not all zero.
 * * ENOMEM				- Memory allocation failure.
 * * EEXIST				- Another enclave holds a binding on the
 *					  notification.
 * * ENOENT				- The caller holds no binding on the notification
 *					  to release.
 */
#define NE_SET_NOTIFY_EVENTFD		_IOW(0xAE, 0x28, struct ne_notify_eventfd)

/**
 * struct ne_notify_eventfd - Eventfd to signal on an enclave notification (in).
 * @fd:			Eventfd to signal when the notification is raised, or
 *			%NE_EVENTFD_UNBIND to release the binding on it
 *			(in).
 * @notify_index:	Index the enclave writes to raise the notification with
 *			the NE PCI device (in).
 */
struct ne_notify_eventfd {
	__s32	fd;
	__u32	notify_index;
};

/**
 * NE_SET_VRING_CALL - The command is used to bind an eventfd to the doorbell
 *		       of one enclave virtqueue. When the eventfd is signalled,
 *		       the driver rings the doorbell and the enclave learns that
 *		       the queue has data waiting for it. The caller names the
 *		       doorbell by the offset %NE_ADD_DEVICE reported for it in
 *		       @vq_info, and the driver takes no other offset. A
 *		       doorbell the caller has already bound is rebound to the
 *		       new eventfd, and %NE_EVENTFD_UNBIND releases the binding
 *		       the caller holds on the doorbell. The ioctl can be
 *		       invoked on the enclave fd.
 *
 * Context: Process context.
 * Return:
 * * 0					- Logic successfully completed.
 * * -1					- There was a failure in the ioctl logic.
 * On failure, errno is set to:
 * * ENODEV				- The NE PCI device is not available.
 * * EFAULT				- Argument read failure.
 * * EOPNOTSUPP				- The NE PCI device offers no doorbells.
 * * EINVAL				- The argument is shorter than
 *					  @doorbell_offset, the offset is not that
 *					  of a doorbell in the window the device
 *					  offers, %NE_ADD_DEVICE did not report
 *					  it to this enclave, @reserved is not
 *					  zero, or the given fd is not an eventfd.
 * * EBADF				- There is no open file for the given fd, which
 *					  is the case for every negative fd other
 *					  than %NE_EVENTFD_UNBIND.
 * * E2BIG				- The argument is longer than this kernel knows
 *					  about and the excess is not all zero.
 * * ENOMEM				- Memory allocation failure.
 * * ENOENT				- The caller holds no binding on the doorbell to
 *					  release.
 */
#define NE_SET_VRING_CALL		_IOW(0xAE, 0x27, struct ne_vring_call)

/**
 * struct ne_vring_call - Eventfd that rings an enclave virtqueue doorbell (in).
 * @fd:			Eventfd whose signal rings the doorbell, or
 *			%NE_EVENTFD_UNBIND to release the binding on the
 *			doorbell (in).
 * @doorbell_offset:	Offset the NE PCI device gave the doorbell of the
 *			virtqueue in the doorbell window (in).
 * @reserved:		Must be zero (in).
 */
struct ne_vring_call {
	__s32	fd;
	__u16	doorbell_offset;
	__u16	reserved;
};

/**
 * NE_UPDATE_DEVICE_CONFIG - The command is used to write part of the
 *			     configuration space of a device an enclave is
 *			     already driving, so that the device backend in the
 *			     parent tells the driver in the enclave about state
 *			     that moved after the device was attached. The
 *			     hypervisor raises a configuration-change
 *			     notification inside the enclave for the write.
 *			     The parent holds the only copy of the space: no
 *			     command reads a device's configuration back, so a
 *			     caller that changes fields which do not sit next to
 *			     each other either writes each of them on its own or
 *			     writes the whole range out of the copy it already
 *			     has.
 *			     The ioctl waits for the reply of the device. When
 *			     none comes, the outcome of the write is unknown and
 *			     the driver sends that device no further command.
 *			     The driver reads the
 *			     bytes at @config_addr before it builds the request,
 *			     so writing to the buffer afterwards changes nothing,
 *			     and it serialises the calls of one enclave against
 *			     each other and
 *			     every call against the other commands it sends the
 *			     NE PCI device. A call the driver refuses sends nothing, so
 *			     the device keeps the configuration the last accepted
 *			     write left it.
 *			     What the enclave sees while a write is applied is
 *			     not specified: whether the driver inside it can read
 *			     part of a range, whether every accepted write raises
 *			     a notification of its own, and what a write leaves
 *			     the bytes outside it holding, are the hypervisor's
 *			     to answer.
 *			     The ioctl can be invoked on the enclave fd, after an
 *			     enclave is started.
 *
 * Context: Process context.
 * Return:
 * * 0					- Logic successfully completed.
 * * -1					- There was a failure in the ioctl logic.
 * On failure, errno is set to:
 * * ENODEV				- The NE PCI device is not available.
 * * EFAULT				- Argument or @config_addr read failure.
 * * EINVAL				- The argument does not reach through
 *					  @config_offset, @config_size is zero, or
 *					  @config_size is larger than
 *					  @max_config_update_size.
 * * EOPNOTSUPP			- The slot was not allocated with
 *					  %NE_ENCLAVE_PCIE_MODE.
 * * E2BIG				- The argument is longer than this kernel knows
 *					  about and the excess is not all zero.
 * * NE_ERR_NOT_IN_RUNNING_STATE	- The enclave is not running.
 * * Error codes from the NE PCI device request.
 */
#define NE_UPDATE_DEVICE_CONFIG		_IOW(0xAE, 0x2C, struct ne_update_device_config)

/**
 * struct ne_update_device_config - Configuration to write to a device an
 *				    enclave is already driving (in).
 * @device_uid:		The device to write the configuration of, as
 *			%NE_ADD_DEVICE reported it.
 * @config_addr:	User space address of the @config_size bytes to write.
 * @config_size:	Number of bytes to write, at least one and at most the
 *			@max_config_update_size %NE_GET_CAPS reports.
 * @config_offset:	Byte offset within the device's configuration space to
 *			write them at.
 */
struct ne_update_device_config {
	__u64	device_uid;
	__u64	config_addr;
	__u32	config_size;
	__u32	config_offset;
};

#endif /* _UAPI_LINUX_NITRO_ENCLAVES_H_ */
