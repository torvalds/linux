/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright 2020-2021 Amazon.com, Inc. or its affiliates. All Rights Reserved.
 */

#ifndef _NE_PCI_DEV_H_
#define _NE_PCI_DEV_H_

#include <linux/atomic.h>
#include <linux/bits.h>
#include <linux/build_bug.h>
#include <linux/eventfd.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/pci_ids.h>
#include <linux/rcupdate.h>
#include <linux/rwsem.h>
#include <linux/sched.h>
#include <linux/stddef.h>
#include <linux/wait.h>
#include <linux/xarray.h>

/**
 * DOC: Nitro Enclaves (NE) PCI device
 */

/**
 * PCI_DEVICE_ID_NE - Nitro Enclaves PCI device id.
 */
#define PCI_DEVICE_ID_NE	(0xe4c1)
/**
 * PCI_BAR_NE - Nitro Enclaves PCI device MMIO BAR.
 */
#define PCI_BAR_NE		(0x03)
/**
 * PCI_BAR_NE_DOORBELL - Nitro Enclaves PCI device virtqueue doorbell BAR.
 */
#define PCI_BAR_NE_DOORBELL	(0x04)

/**
 * DOC: Device registers in the NE PCI device MMIO BAR
 */

/**
 * NE_ENABLE - (1 byte) Register to notify the device that the driver is using
 *	       it (Read/Write).
 */
#define NE_ENABLE		(0x0000)
#define NE_ENABLE_OFF		(0x00)
#define NE_ENABLE_ON		(0x01)

/**
 * NE_VERSION - (2 bytes) Register to select the device run-time version
 *		(Read/Write).
 */
#define NE_VERSION		(0x0002)
#define NE_VERSION_MAX		(0x0001)

/**
 * NE_COMMAND - (4 bytes) Register to notify the device what command was
 *		requested (Write-Only).
 */
#define NE_COMMAND		(0x0004)

/**
 * NE_MUX_VECTOR_BASE - (2 bytes) Register holding the first MSI-X vector of
 *			the interrupt multiplexer pool (Read-Only).
 */
#define NE_MUX_VECTOR_BASE	(0x0008)

/**
 * NE_EVTCNT - (4 bytes) Register to notify the driver that a reply or a device
 *	       event is available (Read-Only):
 *	       - Lower half  - command reply counter
 *	       - Higher half - out-of-band device event counter
 */
#define NE_EVTCNT		(0x000c)
#define NE_EVTCNT_REPLY_SHIFT	(0)
#define NE_EVTCNT_REPLY_MASK	(0x0000ffff)
#define NE_EVTCNT_REPLY(cnt)	(((cnt) & NE_EVTCNT_REPLY_MASK) >> \
				NE_EVTCNT_REPLY_SHIFT)
#define NE_EVTCNT_EVENT_SHIFT	(16)
#define NE_EVTCNT_EVENT_MASK	(0xffff0000)
#define NE_EVTCNT_EVENT(cnt)	(((cnt) & NE_EVTCNT_EVENT_MASK) >> \
				NE_EVTCNT_EVENT_SHIFT)

/**
 * NE_SEND_DATA - (240 bytes) Buffer for sending the command request payload
 *		  (Read/Write).
 */
#define NE_SEND_DATA		(0x0010)

/**
 * NE_RECV_DATA - (240 bytes) Buffer for receiving the command reply payload
 *		  (Read-Only).
 */
#define NE_RECV_DATA		(0x0100)

/**
 * NE_MUX_NUM_VECTORS - (2 bytes) Register holding the number of MSI-X vectors
 *			in the interrupt multiplexer pool (Read-Only).
 */
#define NE_MUX_NUM_VECTORS	(0x01f0)

/**
 * NE_MUX_DONATE_ERR - (2 bytes) Register holding the outcome of the last
 *		       interrupt multiplexer bitmap donation (Read-Only).
 */
#define NE_MUX_DONATE_ERR	(0x01f4)

/**
 * NE_MUX_SHUTDOWN - (4 bytes) Register to tell the device to stop using every
 *		     donated interrupt multiplexer bitmap (Write-Only).
 */
#define NE_MUX_SHUTDOWN		(0x01f8)
#define NE_MUX_SHUTDOWN_ON	(0x01)

/**
 * NE_MUX_DONATE_BASE - (8 bytes per pooled vector) Array of registers to hand
 *			the device the bitmap of one pooled vector (Read/Write).
 *
 * The device sets the bit of an enclave queue in the bitmap of the vector that
 * queue shares, and then raises that vector's interrupt. It raises for every
 * bit it sets, whatever the bitmap holds at the time, so bits a driver leaves
 * in a bitmap never keep a later kick from arriving.
 */
#define NE_MUX_DONATE_BASE	(0x0800)

/**
 * DOC: Device MMIO buffer sizes
 */

/**
 * NE_SEND_DATA_SIZE - Size of the send buffer, in bytes.
 */
#define NE_SEND_DATA_SIZE	(240)

/**
 * NE_RECV_DATA_SIZE - Size of the receive buffer, in bytes.
 */
#define NE_RECV_DATA_SIZE	(240)

/**
 * DOC: Slot pool registers in the NE PCI device MMIO BAR
 */

/**
 * NE_SLOT_POOL_MAX - (2 bytes) Register reporting the highest number of
 *		      slots the device lets the pool grow to, or zero on a
 *		      device that needs no donation (Read-Only).
 */
#define NE_SLOT_POOL_MAX	(0x01f2)

/**
 * NE_SLOT_POOL_LIMIT - (2 bytes) Register reporting how many slots the
 *			pool has room for with the pages donated so far
 *			(Read-Only).
 */
#define NE_SLOT_POOL_LIMIT	(0x01f6)

/**
 * NE_SLOT_POOL_GRAN_SIZE - (4 bytes) Register reporting the size, in bytes,
 *			    of one donation to the pool (Read-Only).
 */
#define NE_SLOT_POOL_GRAN_SIZE	(0x0200)

/**
 * NE_SLOT_POOL_GRAN_ALIGN - (4 bytes) Register reporting the alignment a
 *			     donation to the pool has to meet (Read-Only).
 */
#define NE_SLOT_POOL_GRAN_ALIGN	(0x0204)

/**
 * NE_SLOT_POOL_BASE_SIZE - (4 bytes) Register reporting the size, in bytes,
 *			    of the base donation (Read-Only).
 */
#define NE_SLOT_POOL_BASE_SIZE	(0x0208)

/**
 * DOC: Device capability registers in the NE PCI device MMIO BAR
 */

/**
 * NE_MATCHED_FLAGS - (4 bytes) Register reporting which of the launch flags in
 *		      NE_ENCLAVE_FLAG_MATCHED_MASK the device implements, zero
 *		      on a device that reports none (Read-Only).
 */
#define NE_MATCHED_FLAGS	(0x01fc)

/**
 * NE_MAX_DEVICES - (2 bytes) Register reporting how many devices the device
 *		    lets one enclave have, zero on a device that reports no
 *		    number (Read-Only).
 */
#define NE_MAX_DEVICES		(0x020e)

/**
 * DOC: MSI-X interrupt vectors
 */

/**
 * NE_VEC_REPLY - MSI-X vector used for command reply notification.
 */
#define NE_VEC_REPLY		(0)

/**
 * NE_VEC_EVENT - MSI-X vector used for out-of-band events e.g. enclave crash.
 */
#define NE_VEC_EVENT		(1)

/**
 * NE_MUX_MAX_VECTORS - Largest interrupt multiplexer pool the driver accepts.
 */
#define NE_MUX_MAX_VECTORS	(256)

/**
 * NE_MUX_MAX_BITS - Largest number of enclave queues one pooled vector
 *		     multiplexes, which is how many bits the page donated as its
 *		     bitmap holds.
 */
#define NE_MUX_MAX_BITS		(PAGE_SIZE * BITS_PER_BYTE)

/*
 * A bitmap is read in u64 words, so the words that span NE_MUX_MAX_BITS bits
 * have to stay inside the one page donated for it.
 */
static_assert(NE_MUX_MAX_BITS / BITS_PER_TYPE(u64) * sizeof(u64) <= PAGE_SIZE,
	      "the bitmap of a pooled vector has to fit its donated page");

/**
 * NE_MUX_MAX_PASSES - Largest number of times the handler of a pooled vector
 *		       scans its bitmap in one interrupt.
 */
#define NE_MUX_MAX_PASSES	(4)

/**
 * enum ne_pci_dev_cmd_type - Device command types.
 * @INVALID_CMD:		Invalid command.
 * @ENCLAVE_START:		Start an enclave, after setting its resources.
 * @ENCLAVE_GET_SLOT:		Get the slot uid of an enclave.
 * @ENCLAVE_STOP:		Terminate an enclave.
 * @SLOT_ALLOC :		Allocate a slot for an enclave.
 * @SLOT_FREE:			Free the slot allocated for an enclave
 * @SLOT_ADD_MEM:		Add a memory region to an enclave slot.
 * @SLOT_ADD_VCPU:		Add a vCPU to an enclave slot.
 * @SLOT_COUNT :		Get the number of allocated slots.
 * @NEXT_SLOT:			Get the next slot in the list of allocated slots.
 * @SLOT_INFO:			Get the info for a slot e.g. slot uid, vCPUs count.
 * @SLOT_ADD_BULK_VCPUS:	Add a number of vCPUs, not providing CPU ids.
 * @SLOT_ADD_INFO_PAGE:		Give a slot the info page, a memory region the
 *				device writes.
 * @SLOT_ADD_DEVICE:		Give a slot a device the enclave will drive.
 * @SLOT_POOL_DONATE:		Donate one page of parent memory to the slot
 *				pool.
 * @SLOT_POOL_SHUTDOWN:		Give the whole slot pool back.
 * @SLOT_POOL_MEM_DONATE:	Donate a run of parent memory to the memory the
 *				device runs a slot out of.
 * @SLOT_POOL_GET_LIMITS:	Report how many slots each half of the pool has
 *				room for.
 * @SLOT_UPDATE_DEVICE_CONFIG:	Write part of the configuration space of a
 *				device a slot is driving.
 * @SLOT_POOL_BASE_DONATE:	Donate the base run of the slot pool.
 * @MAX_CMD:			A gatekeeper for max possible command type.
 */
enum ne_pci_dev_cmd_type {
	INVALID_CMD		= 0,
	ENCLAVE_START		= 1,
	ENCLAVE_GET_SLOT	= 2,
	ENCLAVE_STOP		= 3,
	SLOT_ALLOC		= 4,
	SLOT_FREE		= 5,
	SLOT_ADD_MEM		= 6,
	SLOT_ADD_VCPU		= 7,
	SLOT_COUNT		= 8,
	NEXT_SLOT		= 9,
	SLOT_INFO		= 10,
	SLOT_ADD_BULK_VCPUS	= 11,
	/* 12 is a command this driver does not implement. */
	SLOT_ADD_INFO_PAGE	= 13,
	SLOT_ADD_DEVICE		= 14,
	SLOT_POOL_DONATE	= 16,
	SLOT_POOL_SHUTDOWN	= 17,
	SLOT_UPDATE_DEVICE_CONFIG = 24,
	SLOT_POOL_BASE_DONATE	= 25,
	SLOT_POOL_MEM_DONATE	= 26,
	SLOT_POOL_GET_LIMITS	= 27,
	MAX_CMD,
};

/**
 * DOC: Device commands - payload structure for requests and replies.
 */

/**
 * struct enclave_start_req - ENCLAVE_START request.
 * @slot_uid:		Slot unique id mapped to the enclave to start.
 * @enclave_cid:	Context ID (CID) for the enclave vsock device.
 *			If 0, CID is autogenerated.
 * @flags:		Flags for the enclave to start with (e.g. debug mode).
 */
struct enclave_start_req {
	u64	slot_uid;
	u64	enclave_cid;
	u64	flags;
};

/**
 * struct enclave_get_slot_req - ENCLAVE_GET_SLOT request.
 * @enclave_cid:	Context ID (CID) for the enclave vsock device.
 */
struct enclave_get_slot_req {
	u64	enclave_cid;
};

/**
 * struct enclave_stop_req - ENCLAVE_STOP request.
 * @slot_uid:	Slot unique id mapped to the enclave to stop.
 */
struct enclave_stop_req {
	u64	slot_uid;
};

/**
 * struct slot_alloc_req - SLOT_ALLOC request.
 * @payload_version:	Wire version at offset 0. Zero is the value a driver
 *			without launch flags leaves here, and tells the device
 *			to disregard @reserved and @flags. 1 means @flags is
 *			valid.
 * @reserved:		Alignment padding between @payload_version and
 *			@flags. Zero.
 * @flags:		Launch flag word from NE_CREATE_VM2, valid when
 *			@payload_version >= 1.
 */
struct slot_alloc_req {
	u8	payload_version;
	u8	reserved[3];
	u32	flags;
};

/*
 * The device picks these fields out of the payload by offset, so a change
 * to the layout here changes the SLOT_ALLOC wire format.
 */
static_assert(sizeof(struct slot_alloc_req) == 8);
static_assert(offsetof(struct slot_alloc_req, reserved) == 1);
static_assert(offsetof(struct slot_alloc_req, flags) == 4);

/**
 * struct slot_free_req - SLOT_FREE request.
 * @slot_uid:	Slot unique id mapped to the slot to free.
 */
struct slot_free_req {
	u64	slot_uid;
};

/* TODO: Add flags field to the request to add memory region. */
/**
 * struct slot_add_mem_req - SLOT_ADD_MEM request.
 * @slot_uid:	Slot unique id mapped to the slot to add the memory region to.
 * @paddr:	Physical address of the memory region to add to the slot.
 * @size:	Memory size, in bytes, of the memory region to add to the slot.
 */
struct slot_add_mem_req {
	u64	slot_uid;
	u64	paddr;
	u64	size;
};

/**
 * struct slot_add_vcpu_req - SLOT_ADD_VCPU request.
 * @slot_uid:	Slot unique id mapped to the slot to add the vCPU to.
 * @vcpu_id:	vCPU ID of the CPU to add to the enclave.
 * @padding:	Padding for the overall data structure.
 */
struct slot_add_vcpu_req {
	u64	slot_uid;
	u32	vcpu_id;
	u8	padding[4];
};

/**
 * struct slot_count_req - SLOT_COUNT request.
 * @unused:	In order to avoid weird sizeof edge cases.
 */
struct slot_count_req {
	u8	unused;
};

/**
 * struct next_slot_req - NEXT_SLOT request.
 * @slot_uid:	Slot unique id of the next slot in the iteration.
 */
struct next_slot_req {
	u64	slot_uid;
};

/**
 * struct slot_info_req - SLOT_INFO request.
 * @slot_uid:	Slot unique id mapped to the slot to get information about.
 */
struct slot_info_req {
	u64	slot_uid;
};

/**
 * struct slot_add_bulk_vcpus_req - SLOT_ADD_BULK_VCPUS request.
 * @slot_uid:	Slot unique id mapped to the slot to add vCPUs to.
 * @nr_vcpus:	Number of vCPUs to add to the slot.
 */
struct slot_add_bulk_vcpus_req {
	u64	slot_uid;
	u64	nr_vcpus;
};

/**
 * struct slot_add_info_page_req - SLOT_ADD_INFO_PAGE request.
 * @slot_uid:	Slot unique id mapped to the slot to give the info page to.
 * @flags:	Flags for the info page. Zero is the only value the driver sends.
 * @info_phys:	Physical address of the info page.
 * @info_size:	Size, in bytes, of the info page.
 */
struct slot_add_info_page_req {
	u64	slot_uid;
	u64	flags;
	u64	info_phys;
	u64	info_size;
};

/**
 * NE_MAX_VQS_PER_DEVICE - Highest number of virtqueues one device may have.
 */
#define NE_MAX_VQS_PER_DEVICE		(64)

/**
 * NE_MAX_BACKING_RANGES - Highest number of memory ranges one device may be
 *			   backed by.
 */
#define NE_MAX_BACKING_RANGES		(4)

/**
 * NE_RANGE_SIZE_MASK - The part of a backing range's size that is a byte count.
 */
#define NE_RANGE_SIZE_MASK		GENMASK_ULL(55, 0)

/**
 * NE_RANGE_SHMID_SHIFT - Where a backing range's size carries the id of the
 *			  shared memory region the run belongs to.
 */
#define NE_RANGE_SHMID_SHIFT		(56)

/**
 * struct ne_backing_range - One run of enclave memory a device works out of.
 * @phys_addr:	Physical address of the run, in the parent's address space.
 * @size:	Size, in bytes, of the run in the low %NE_RANGE_SIZE_MASK bits,
 *		and the id of the shared memory region the run belongs to in the
 *		8 bits above them. A device tells its regions apart by that id.
 */
struct ne_backing_range {
	u64	phys_addr;
	u64	size;
};

/**
 * struct ne_vq_wiring - How the enclave reaches one virtqueue of a device.
 * @msix_vector:		Interrupt vector the device raises for the queue.
 * @notify_index:		Index the enclave writes to notify the device.
 * @msix_entry:			Entry in the enclave's interrupt table holding
 *				@msix_vector.
 * @doorbell_offset:		Offset of the queue's doorbell in the device's
 *				doorbell window.
 */
struct ne_vq_wiring {
	u16	msix_vector;
	u16	notify_index;
	u16	msix_entry;
	u16	doorbell_offset;
};

static_assert(sizeof(struct ne_vq_wiring) == 8);

/**
 * struct slot_add_device_req - SLOT_ADD_DEVICE request.
 * @slot_uid:			Slot unique id mapped to the slot to give the
 *				device to.
 * @device_type:		Type of device to give the slot.
 * @num_vqs:			Number of virtqueues the device has, at most
 *				NE_MAX_VQS_PER_DEVICE.
 * @device_features:		Feature bits the parent offers the enclave for
 *				the device.
 * @config_size:		Number of bytes of @device_config the device
 *				reads.
 * @num_backing_ranges:		Number of entries of @backing_ranges the
 *				device reads, at most NE_MAX_BACKING_RANGES.
 * @device_config:		Type-specific configuration of the device.
 * @backing_ranges:		Runs of enclave memory the device works out of.
 */
struct slot_add_device_req {
	u64	slot_uid;
	u32	device_type;
	u32	num_vqs;
	u8	device_features[64];
	u32	config_size;
	u32	num_backing_ranges;
	u8	device_config[64];
	struct ne_backing_range backing_ranges[NE_MAX_BACKING_RANGES];
} __packed;
static_assert(sizeof(struct slot_add_device_req) <= NE_SEND_DATA_SIZE);

/**
 * struct slot_update_device_config_req - SLOT_UPDATE_DEVICE_CONFIG request.
 * @slot_uid:			Slot unique id mapped to the slot driving the
 *				device.
 * @device_uid:			Device to write the configuration of.
 * @config_size:		Number of bytes of @config_data the device
 *				reads.
 * @config_offset:		Byte offset within the device's configuration
 *				space the device is to place @config_data at.
 * @config_data:		Configuration to write into the device's
 *				configuration space.
 */
struct slot_update_device_config_req {
	u64	slot_uid;
	u64	device_uid;
	u32	config_size;
	u32	config_offset;
	u8	config_data[64];
} __packed;
static_assert(sizeof(struct slot_update_device_config_req) <= NE_SEND_DATA_SIZE);

/**
 * struct slot_pool_donate_req - SLOT_POOL_DONATE and SLOT_POOL_BASE_DONATE
 *				 request.
 * @paddr:	Physical address of the donated run of pages.
 */
struct slot_pool_donate_req {
	u64	paddr;
};

/**
 * struct slot_pool_shutdown_req - SLOT_POOL_SHUTDOWN request.
 * @unused:	In order to avoid weird sizeof edge cases.
 */
struct slot_pool_shutdown_req {
	u8	unused;
};

/**
 * struct slot_pool_mem_donate_req - SLOT_POOL_MEM_DONATE request.
 * @paddr:	Physical address of the donated run of memory.
 * @size:	Size, in bytes, of the donated run.
 */
struct slot_pool_mem_donate_req {
	u64	paddr;
	u64	size;
};

/**
 * struct ne_pci_dev_cmd_reply - NE PCI device command reply.
 *
 * The device writes the reply of every command into the same 72-byte
 * window. A command whose reply carries fields of its own has an arm of
 * the union below holding them, at the offsets the device writes them
 * to, and a caller reads through the arm for the command it issued.
 *
 * @rc :			Return code of the logic that processed the
 *				request.
 * @padding0:			Padding for the overall data structure.
 * @start:			Fields ENCLAVE_START fills.
 * @start.slot_uid:		ENCLAVE_START. Slot of the started enclave.
 * @start.enclave_cid:		ENCLAVE_START. Context ID of the enclave
 *				vsock device.
 * @alloc:			Fields SLOT_ALLOC fills.
 * @alloc.slot_uid:		SLOT_ALLOC. Slot unique id of the new slot.
 * @alloc.reserved8:		SLOT_ALLOC. Bytes owned by other commands.
 * @alloc.mem_regions:		SLOT_ALLOC. Maximum number of memory
 *				regions the slot accepts.
 * @info:			Fields SLOT_INFO fills.
 * @info.slot_uid:		SLOT_INFO. Slot the reply describes.
 * @info.enclave_cid:		SLOT_INFO. Context ID of the enclave vsock
 *				device.
 * @info.reserved24:		SLOT_INFO. Bytes owned by other commands.
 * @info.mem_regions:		SLOT_INFO. Maximum number of memory regions
 *				the slot accepts.
 * @info.mem_size:		SLOT_INFO. Memory size added to the slot.
 * @info.nr_vcpus:		SLOT_INFO. Number of vCPUs added to the slot.
 * @info.flags:			SLOT_INFO. Slot flags.
 * @info.state:			SLOT_INFO. Slot state.
 * @info.padding1:		SLOT_INFO. Padding for the overall data
 *				structure.
 * @mem_donate:			Fields SLOT_POOL_MEM_DONATE fills.
 * @mem_donate.consumed_paddr:	SLOT_POOL_MEM_DONATE. Physical address of the
 *				run the device took out of the donation.
 * @mem_donate.consumed_size:	SLOT_POOL_MEM_DONATE. Size, in bytes, of the
 *				run the device took, zero where it took none.
 * @limits:			Fields SLOT_POOL_GET_LIMITS fills.
 * @limits.meta_limit:		SLOT_POOL_GET_LIMITS. Slots the descriptors
 *				donated so far have room for.
 * @limits.mem_limit:		SLOT_POOL_GET_LIMITS. Slots the memory donated
 *				so far has room to run.
 * @limits.slots_per_donation:	SLOT_POOL_GET_LIMITS. Slots one donation of
 *				memory adds to the memory the device runs a
 *				slot out of.
 * @limits.reserved14:		SLOT_POOL_GET_LIMITS. Bytes the device writes as
 *				zero.
 * @add_device:			Fields SLOT_ADD_DEVICE fills.
 * @add_device.device_uid:	SLOT_ADD_DEVICE. Unique id of the new device.
 * @add_device.num_vqs:		SLOT_ADD_DEVICE. Number of entries of wiring
 *				the device wrote to the info page.
 * @add_device.info_notify_index:	SLOT_ADD_DEVICE. Notification the
 *				enclave raises when it has changed the info page
 *				of the device.
 * @add_device.reserved14:	SLOT_ADD_DEVICE. Bytes the device writes as
 *				zero.
 * @add_device.vq_wiring_offset:	SLOT_ADD_DEVICE. Offset into the info
 *				page at which @num_vqs entries of struct
 *				ne_vq_wiring start.
 */
struct ne_pci_dev_cmd_reply {
	s32	rc;
	u8	padding0[4];
	union {
		struct {
			u64	slot_uid;
			u64	enclave_cid;
		} start;
		struct {
			u64	slot_uid;
			u64	reserved8[2];
			u64	mem_regions;
		} alloc;
		struct {
			u64	slot_uid;
			u64	enclave_cid;
			u64	reserved24;
			u64	mem_regions;
			u64	mem_size;
			u64	nr_vcpus;
			u64	flags;
			u16	state;
			u8	padding1[6];
		} info;
		struct {
			u64	consumed_paddr;
			u64	consumed_size;
		} mem_donate;
		struct {
			u16	meta_limit;
			u16	mem_limit;
			u16	slots_per_donation;
			u16	reserved14;
		} limits;
		struct {
			u64	device_uid;
			u32	num_vqs;
			u16	info_notify_index;
			u16	reserved14;
			u64	vq_wiring_offset;
		} add_device;
	};
};

static_assert(sizeof(struct ne_pci_dev_cmd_reply) == 72);
static_assert(offsetof(struct ne_pci_dev_cmd_reply, start.slot_uid) == 8);
static_assert(offsetof(struct ne_pci_dev_cmd_reply, start.enclave_cid) == 16);
static_assert(offsetof(struct ne_pci_dev_cmd_reply, alloc.slot_uid) == 8);
static_assert(offsetof(struct ne_pci_dev_cmd_reply, alloc.mem_regions) == 32);
static_assert(offsetof(struct ne_pci_dev_cmd_reply, info.slot_uid) == 8);
static_assert(offsetof(struct ne_pci_dev_cmd_reply, add_device.device_uid) == 8);
static_assert(offsetof(struct ne_pci_dev_cmd_reply, add_device.num_vqs) == 16);
static_assert(offsetof(struct ne_pci_dev_cmd_reply,
		       add_device.info_notify_index) == 20);
static_assert(offsetof(struct ne_pci_dev_cmd_reply,
		       add_device.reserved14) == 22);
static_assert(offsetof(struct ne_pci_dev_cmd_reply,
		       add_device.vq_wiring_offset) == 24);
static_assert(offsetof(struct ne_pci_dev_cmd_reply, info.enclave_cid) == 16);
static_assert(offsetof(struct ne_pci_dev_cmd_reply, info.mem_regions) == 32);
static_assert(offsetof(struct ne_pci_dev_cmd_reply, info.mem_size) == 40);
static_assert(offsetof(struct ne_pci_dev_cmd_reply, info.nr_vcpus) == 48);
static_assert(offsetof(struct ne_pci_dev_cmd_reply, info.flags) == 56);
static_assert(offsetof(struct ne_pci_dev_cmd_reply, info.state) == 64);
static_assert(offsetof(struct ne_pci_dev_cmd_reply,
		       mem_donate.consumed_paddr) == 8);
static_assert(offsetof(struct ne_pci_dev_cmd_reply,
		       mem_donate.consumed_size) == 16);
static_assert(offsetof(struct ne_pci_dev_cmd_reply, limits.meta_limit) == 8);
static_assert(offsetof(struct ne_pci_dev_cmd_reply, limits.mem_limit) == 10);
static_assert(offsetof(struct ne_pci_dev_cmd_reply,
		       limits.slots_per_donation) == 12);
static_assert(offsetof(struct ne_pci_dev_cmd_reply, limits.reserved14) == 14);

/**
 * struct ne_slot_pool_run - One run of pages the driver gave the slot pool.
 * @node:	Entry on the list of runs donated to one of the pools.
 * @page:	First page of the run.
 * @cma:	CMA area the run came from.
 * @nr_pages:	Number of pages in the run.
 *
 * A record is allocated before the run it describes, and the run is recorded
 * before the request carrying its address goes out, so a run the device
 * accepted is a run ne_slot_pool_release() finds.
 */
struct ne_slot_pool_run {
	struct list_head	node;
	struct page		*page;
	struct cma		*cma;
	unsigned long		nr_pages;
};

/**
 * struct ne_mux_vec - Interrupt multiplexer state of one pooled MSI-X vector.
 * @bitmap:			Page-sized bitmap in which the device sets a bit
 *				for every enclave queue that signalled through
 *				this vector.
 * @max_bit:			Highest bitmap bit an enclave queue has been
 *				bound to, bounding the scan of @bitmap. It only
 *				rises, so a scan reads the words of bindings that
 *				are gone as well.
 * @nr_interrupts:		Interrupts this vector's handler has taken.
 * @nr_delivered:		Bits it has taken out of @bitmap and delivered
 *				to an eventfd. An interrupt can deliver several
 *				bits, and one that finds no bit it can deliver
 *				delivers none.
 * @ne_pci_dev:			NE PCI device this vector belongs to.
 * @vec_rel:			Index of this vector within the pool.
 * @irq_requested:		Whether the interrupt handler of this vector is
 *				installed, which is not implied by @bitmap: a
 *				vector whose bitmap the device already owns may
 *				have no handler yet.
 */
struct ne_mux_vec {
	u64			*bitmap;
	u32			max_bit;
	atomic64_t		nr_interrupts;
	atomic64_t		nr_delivered;
	struct ne_pci_dev	*ne_pci_dev;
	u32			vec_rel;
	bool			irq_requested;
};

/**
 * struct ne_mux_binding - Eventfd bound to one enclave notification.
 * @ctx:			Eventfd signalled when the notification is
 *				raised.
 * @rcu:			Head used to free the binding after a grace
 *				period, so that an interrupt handler which
 *				already loaded it can still dereference it.
 * @nr_signals:			Times @ctx has been signalled for this
 *				notification.
 */
struct ne_mux_binding {
	struct eventfd_ctx	*ctx;
	struct rcu_head		rcu;
	atomic64_t		nr_signals;
};

/**
 * struct ne_pci_dev - Nitro Enclaves (NE) PCI device.
 * @cmd_reply_avail:		Variable set if a reply has been sent by the
 *				PCI device.
 * @failed:			A command got no reply in time, or the device did
 *				not stop or free a slot. No command is sent to
 *				the device after that.
 * @cmd_reply_wait_q:		Wait queue for handling command reply from the
 *				PCI device.
 * @debugfs_dir:		Directory holding the multiplexer's debugfs
 *				files. NULL until the multiplexer pool is set up
 *				and once it is torn down. debugfs_create_dir()
 *				answers with an error pointer rather than NULL
 *				where debugfs is not built in or the directory
 *				could not be made, and the calls that take it
 *				turn such a pointer down themselves, so it is
 *				kept as it came.
 * @doorbell_base:		Virtqueue doorbell window of the PCI device, NULL
 *				on a device that does not offer one.
 * @doorbell_len:		Length of the virtqueue doorbell window.
 * @enclaves_list:		List of the enclaves managed by the PCI device.
 * @enclaves_list_mutex:	Mutex for accessing the list of enclaves.
 * @event_wq:			Work queue for handling out-of-band events
 *				triggered by the Nitro Hypervisor which require
 *				enclave state scanning and propagation to the
 *				enclave process.
 * @has_vendor_cap:		Whether the PCI device publishes a vendor-specific
 *				capability, and with it the multiplexer and slot
 *				pool registers.
 * @iomem_base :		MMIO region of the PCI device.
 * @notify_xa:			Enclave notification bindings, keyed by notify
 *				index.
 * @mux:			Per-pooled-vector interrupt multiplexer state.
 * @mux_nr_vecs:		Number of MSI-X vectors in the interrupt
 *				multiplexer pool.
 * @mux_vec_base:		First MSI-X vector of the interrupt multiplexer
 *				pool.
 * @notify_work:		Work item for every received out-of-band event.
 * @pci_dev_mutex:		Mutex for accessing the PCI device MMIO space.
 * @pdev:			PCI device data structure.
 * @slot_pool_max:		Highest number of slots the device lets the slot
 *				pool grow to, zero on a device that takes no
 *				donation.
 * @slot_pool_gran:		Size, in bytes, of one donation to the slot pool.
 *				Written once at probe, before any donation is
 *				made, so a later reader of it sees the size the
 *				donation was allocated with.
 * @slot_pool_base_page:	First page of the base donation, NULL until it
 *				has been made.
 * @slot_pool_base_cma:		CMA area the base donation came from.
 * @slot_pool_base_nr_pages:	Number of pages in the base donation.
 * @slot_pool_meta_runs:	Runs donated to hold the pool's slot descriptors.
 * @slot_pool_meta_nr:		Number of runs on @slot_pool_meta_runs.
 * @slot_pool_mem_runs:		Runs donated for the enclaves in the pool's
 *				slots to run in.
 * @slot_pool_mem_nr:		Number of runs on @slot_pool_mem_runs.
 */
struct ne_pci_dev {
	atomic_t		cmd_reply_avail;
	bool			failed;
	wait_queue_head_t	cmd_reply_wait_q;
	struct dentry		*debugfs_dir;
	void __iomem		*doorbell_base;
	resource_size_t		doorbell_len;
	struct list_head	enclaves_list;
	struct mutex		enclaves_list_mutex;
	struct workqueue_struct	*event_wq;
	bool			has_vendor_cap;
	void __iomem		*iomem_base;
	struct xarray		notify_xa;
	struct ne_mux_vec	*mux;
	u32			mux_nr_vecs;
	u32			mux_vec_base;
	struct work_struct	notify_work;
	struct mutex		pci_dev_mutex;
	struct pci_dev		*pdev;
	u16			slot_pool_max;
	u32			slot_pool_gran;
	struct page		*slot_pool_base_page;
	struct cma		*slot_pool_base_cma;
	unsigned long		slot_pool_base_nr_pages;
	struct list_head	slot_pool_meta_runs;
	unsigned int		slot_pool_meta_nr;
	struct list_head	slot_pool_mem_runs;
	unsigned int		slot_pool_mem_nr;
};

/* Whether a failure left a submitted request in flight. */
bool ne_request_unanswered(int rc);

/* Grow the slot pool until it holds a given number of slots. */
int ne_slot_pool_grow(struct pci_dev *pdev, u16 target);

/**
 * NE_LOCK_IDLE_POLL_MSECS - How often ne_mutex_lock_idle() tries to take
 *			     the mutex again.
 */
#define NE_LOCK_IDLE_POLL_MSECS	(10)

/**
 * ne_mutex_lock_idle() - Take a mutex that a slot free may hold for minutes.
 * @lock:	The mutex to take.
 *
 * Wait for the mutex in the idle state, so that a wait behind a slot free
 * is no hung task, and do not give up on a fatal signal: release has to
 * free the slot of a process that is being killed too. The poll does not
 * queue behind other waiters, so it is not fair to them, which is fine for
 * the few callers that free a slot.
 *
 * Context: Process context.
 */
static inline void ne_mutex_lock_idle(struct mutex *lock)
{
	might_lock(lock);

	while (!mutex_trylock(lock))
		schedule_timeout_idle(msecs_to_jiffies(NE_LOCK_IDLE_POLL_MSECS));
}

/**
 * ne_down_read_idle() - Take a rw_semaphore for reading the way
 *			 ne_mutex_lock_idle() takes a mutex.
 * @sem:	The rw_semaphore to take.
 *
 * Context: Process context.
 */
static inline void ne_down_read_idle(struct rw_semaphore *sem)
{
	might_lock_read(sem);

	while (!down_read_trylock(sem))
		schedule_timeout_idle(msecs_to_jiffies(NE_LOCK_IDLE_POLL_MSECS));
}

/**
 * ne_do_request() - Submit command request to the PCI device based on the command
 *		     type and retrieve the associated reply.
 * @pdev:		PCI device to send the command to and receive the reply from.
 * @cmd_type:		Command type of the request sent to the PCI device.
 * @cmd_request:	Command request payload.
 * @cmd_request_size:	Size of the command request payload.
 * @cmd_reply:		Command reply payload.
 * @cmd_reply_size:	Size of the command reply payload.
 *
 * Context: Process context. This function uses the ne_pci_dev mutex to handle
 *	    one command at a time.
 * Return:
 * * 0 on success.
 * * Negative return value on failure.
 */
int ne_do_request(struct pci_dev *pdev, enum ne_pci_dev_cmd_type cmd_type,
		  void *cmd_request, size_t cmd_request_size,
		  struct ne_pci_dev_cmd_reply *cmd_reply,
		  size_t cmd_reply_size);

/**
 * ne_mux_binding_free_rcu() - Free an enclave notification binding after a
 *			       grace period.
 * @binding:	Binding that has been removed from the notification bindings
 *		xarray.
 *
 * Context: Process context.
 */
void ne_mux_binding_free_rcu(struct ne_mux_binding *binding);

/* Read what the device reports about itself, zero where it reports nothing. */
void ne_read_device_caps(struct ne_pci_dev *ne_pci_dev, u32 *matched_flags,
			 u16 *max_devices);

/* Nitro Enclaves (NE) PCI device driver */
extern struct pci_driver ne_pci_driver;

/* slot_pool/ sysfs group on the NE misc device */
extern const struct attribute_group ne_slot_pool_group;

#endif /* _NE_PCI_DEV_H_ */
