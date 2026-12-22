// SPDX-License-Identifier: MIT
/*
 * Copyright © 2026 Intel Corporation
 */

#include <linux/bitfield.h>

#include <generated/xe_device_wa_oob.h>

#include "xe_assert.h"
#include "xe_bo.h"
#include "xe_configfs.h"
#include "xe_cper.h"
#include "xe_debugfs.h"
#include "xe_device.h"
#include "xe_drm_ras.h"
#include "xe_log.h"
#include "xe_pci.h"
#include "xe_pm.h"
#include "xe_printk.h"
#include "xe_ras.h"
#include "xe_survivability_mode.h"
#include "xe_sysctrl.h"
#include "xe_sysctrl_event_types.h"
#include "xe_sysctrl_mailbox.h"
#include "xe_sysctrl_mailbox_types.h"
#include "xe_ttm_vram_mgr.h"
#include "xe_wa.h"
#include "xe_wedge.h"

/* Any non-null entry marks the page as offlined by firmware */
#define XE_RAS_PAGE_OFFLINED		xa_mk_value(1)

#define CORE_COMPUTE_UNCORR_TYPE	GENMASK(26, 25)
/*
 * Uncorrectable error type for core compute errors.
 * 0 - Correctable Error
 * 1 - Local Uncorrectable Error
 * 2 - Global Uncorrectable Error
 * 3 - Informational Error
 */
#define  LOCAL_UNCORR_ERROR		1
#define  GLOBAL_UNCORR_ERROR		2

/* Severity of detected errors  */
enum xe_ras_severity {
	XE_RAS_SEV_NOT_SUPPORTED = 0,
	XE_RAS_SEV_CORRECTABLE,
	XE_RAS_SEV_UNCORRECTABLE,
	XE_RAS_SEV_INFORMATIONAL,
	XE_RAS_SEV_MAX
};

/* Major IP blocks/components where errors can originate */
enum xe_ras_component {
	XE_RAS_COMP_NOT_SUPPORTED = 0,
	XE_RAS_COMP_DEVICE_MEMORY,
	XE_RAS_COMP_CORE_COMPUTE,
	XE_RAS_COMP_RESERVED,
	XE_RAS_COMP_PCIE,
	XE_RAS_COMP_FABRIC,
	XE_RAS_COMP_SOC_INTERNAL,
	XE_RAS_COMP_MAX
};

#define CHECK_COMPONENT(RAS_COMP, LOG_COMP) \
	static_assert(MAKE_XE_LOG_COMPONENT(HARDWARE, (RAS_COMP)) == (LOG_COMP))
	/* make sure components definitions maintain stable relation */
	CHECK_COMPONENT(XE_RAS_COMP_DEVICE_MEMORY, XE_LOG_COMPONENT_DEVICE_MEMORY);
	CHECK_COMPONENT(XE_RAS_COMP_CORE_COMPUTE, XE_LOG_COMPONENT_CORE_COMPUTE);
	CHECK_COMPONENT(XE_RAS_COMP_PCIE, XE_LOG_COMPONENT_PCIE);
	CHECK_COMPONENT(XE_RAS_COMP_FABRIC, XE_LOG_COMPONENT_FABRIC);
	CHECK_COMPONENT(XE_RAS_COMP_SOC_INTERNAL, XE_LOG_COMPONENT_SOC_INTERNAL);
#undef CHECK_COMPONENT

/* RAS response status codes */
enum xe_ras_response_status {
	XE_RAS_STATUS_SUCCESS = 0,
	XE_RAS_STATUS_INVALID_PARAM,
	XE_RAS_STATUS_OP_NOT_SUPPORTED,
	XE_RAS_STATUS_TIMEOUT,
	XE_RAS_STATUS_HARDWARE_FAILURE,
	XE_RAS_STATUS_INSUFFICIENT_RESOURCES,
	XE_RAS_STATUS_MAX
};

/* GPU health values */
enum xe_ras_health {
	XE_RAS_HEALTH_OK = 0,
	XE_RAS_HEALTH_WARNING,
	XE_RAS_HEALTH_CRITICAL,
	XE_RAS_HEALTH_MAX
};

static const char *const xe_ras_severities[] = {
	[XE_RAS_SEV_NOT_SUPPORTED]		= "Not Supported",
	[XE_RAS_SEV_CORRECTABLE]		= "Correctable Error",
	[XE_RAS_SEV_UNCORRECTABLE]		= "Uncorrectable Error",
	[XE_RAS_SEV_INFORMATIONAL]		= "Informational Error",
};
static_assert(ARRAY_SIZE(xe_ras_severities) == XE_RAS_SEV_MAX);

static const char *const xe_ras_components[] = {
	[XE_RAS_COMP_NOT_SUPPORTED]		= "Not Supported",
	[XE_RAS_COMP_DEVICE_MEMORY]		= "Device Memory",
	[XE_RAS_COMP_CORE_COMPUTE]		= "Core Compute",
	[XE_RAS_COMP_RESERVED]			= "Reserved",
	[XE_RAS_COMP_PCIE]			= "PCIe",
	[XE_RAS_COMP_FABRIC]			= "Fabric",
	[XE_RAS_COMP_SOC_INTERNAL]		= "SoC Internal",
};
static_assert(ARRAY_SIZE(xe_ras_components) == XE_RAS_COMP_MAX);

static const char * const gpu_health_states[] = {
	[XE_RAS_HEALTH_OK]		= "ok",
	[XE_RAS_HEALTH_WARNING]		= "warning",
	[XE_RAS_HEALTH_CRITICAL]	= "critical",
};
static_assert(ARRAY_SIZE(gpu_health_states) == XE_RAS_HEALTH_MAX);

static int get_counter(struct xe_device *xe, struct xe_ras_error_class *counter,
		       u32 *value, bool emit_cper);

static u8 drm_to_xe_ras_severity(u8 severity)
{
	switch (severity) {
	case DRM_XE_RAS_ERR_SEV_CORRECTABLE:
		return XE_RAS_SEV_CORRECTABLE;
	case DRM_XE_RAS_ERR_SEV_UNCORRECTABLE:
		return XE_RAS_SEV_UNCORRECTABLE;
	default:
		return XE_RAS_SEV_NOT_SUPPORTED;
	}
}

static u8 xe_to_drm_ras_severity(u8 severity)
{
	switch (severity) {
	case XE_RAS_SEV_CORRECTABLE:
		return DRM_XE_RAS_ERR_SEV_CORRECTABLE;
	case XE_RAS_SEV_UNCORRECTABLE:
		return DRM_XE_RAS_ERR_SEV_UNCORRECTABLE;
	default:
		return DRM_XE_RAS_ERR_SEV_MAX;
	}
}

static u8 ras_sev_to_cper_sev(u8 severity)
{
	switch (severity) {
	case XE_RAS_SEV_CORRECTABLE:
		return CPER_SEV_CORRECTED;
	case XE_RAS_SEV_UNCORRECTABLE:
		return CPER_SEV_RECOVERABLE;
	case XE_RAS_SEV_INFORMATIONAL:
		return CPER_SEV_INFORMATIONAL;
	default:
		return CPER_SEV_RECOVERABLE;
	}
}

static u8 drm_to_xe_ras_component(u8 component)
{
	switch (component) {
	case DRM_XE_RAS_ERR_COMP_CORE_COMPUTE:
		return XE_RAS_COMP_CORE_COMPUTE;
	case DRM_XE_RAS_ERR_COMP_SOC_INTERNAL:
		return XE_RAS_COMP_SOC_INTERNAL;
	case DRM_XE_RAS_ERR_COMP_DEVICE_MEMORY:
		return XE_RAS_COMP_DEVICE_MEMORY;
	case DRM_XE_RAS_ERR_COMP_PCIE:
		return XE_RAS_COMP_PCIE;
	case DRM_XE_RAS_ERR_COMP_FABRIC:
		return XE_RAS_COMP_FABRIC;
	default:
		return XE_RAS_COMP_NOT_SUPPORTED;
	}
}

static u8 xe_to_drm_ras_component(u8 component)
{
	switch (component) {
	case XE_RAS_COMP_DEVICE_MEMORY:
		return DRM_XE_RAS_ERR_COMP_DEVICE_MEMORY;
	case XE_RAS_COMP_CORE_COMPUTE:
		return DRM_XE_RAS_ERR_COMP_CORE_COMPUTE;
	case XE_RAS_COMP_PCIE:
		return DRM_XE_RAS_ERR_COMP_PCIE;
	case XE_RAS_COMP_FABRIC:
		return DRM_XE_RAS_ERR_COMP_FABRIC;
	case XE_RAS_COMP_SOC_INTERNAL:
		return DRM_XE_RAS_ERR_COMP_SOC_INTERNAL;
	default:
		return DRM_XE_RAS_ERR_COMP_MAX;
	}
}

static enum xe_sigid ras_comp_to_hw_sigid(u8 component)
{
	switch (component) {
	case XE_RAS_COMP_DEVICE_MEMORY:
		return XE_SIGID_DEVICE_MEMORY;
	case XE_RAS_COMP_CORE_COMPUTE:
		return XE_SIGID_CORE_COMPUTE;
	case XE_RAS_COMP_PCIE:
		return XE_SIGID_PCIE;
	case XE_RAS_COMP_FABRIC:
		return XE_SIGID_FABRIC;
	case XE_RAS_COMP_SOC_INTERNAL:
		return XE_SIGID_SOC_INTERNAL;
	default:
		return XE_SIGID_HW;
	}
}

static int ras_status_to_errno(u32 status)
{
	switch (status) {
	case XE_RAS_STATUS_SUCCESS:
		return 0;
	case XE_RAS_STATUS_INVALID_PARAM:
		return -EINVAL;
	case XE_RAS_STATUS_OP_NOT_SUPPORTED:
		return -EOPNOTSUPP;
	case XE_RAS_STATUS_TIMEOUT:
		return -ETIMEDOUT;
	case XE_RAS_STATUS_HARDWARE_FAILURE:
		return -EIO;
	case XE_RAS_STATUS_INSUFFICIENT_RESOURCES:
		return -ENOSPC;
	default:
		return -EPROTO;
	}
}

static u16 ras_comp_to_log_comp(u8 component)
{
	return FIELD_PREP(XE_LOG_COMPONENT_CLASS_MASK, XE_LOG_COMPONENT_CLASS_HARDWARE) |
	       FIELD_PREP(XE_LOG_COMPONENT_TYPE_MASK, component);
}

static inline const char *sev_to_str(u8 severity)
{
	if (severity >= XE_RAS_SEV_MAX)
		severity = XE_RAS_SEV_NOT_SUPPORTED;

	return xe_ras_severities[severity];
}

static inline const char *comp_to_str(u8 component)
{
	if (component >= XE_RAS_COMP_MAX)
		component = XE_RAS_COMP_NOT_SUPPORTED;

	return xe_ras_components[component];
}

static int send_page_offline_cmd(struct xe_device *xe, u64 page_address,
				 enum xe_ras_page_action action)
{
	struct xe_sysctrl_mailbox_command command = {0};
	struct xe_ras_page_offline_request request = {0};
	struct xe_ras_page_offline_response response = {0};
	struct xe_ras_state *state = &xe->ras.state;
	size_t rlen;
	int ret;

	if (!xe->info.has_sysctrl)
		return 0;

	xe_assert(xe, action < XE_RAS_PAGE_ACTION_MAX);

	request.page_address = page_address;
	request.action = action;

	xe_sysctrl_create_command(&command, XE_SYSCTRL_GROUP_GFSP, XE_SYSCTRL_CMD_PAGE_OFFLINE,
				  &request, sizeof(request), &response, sizeof(response));

	ret = xe_sysctrl_send_command(&xe->sc, &command, &rlen);
	if (ret) {
		xe_err(xe, "sysctrl: failed to send page offline command %d\n", ret);
		return ret;
	}

	if (rlen != sizeof(response)) {
		xe_err(xe, "sysctrl: unexpected page offline response length %zu (expected %zu)\n",
		       rlen, sizeof(response));
		return -EINVAL;
	}

	ret = ras_status_to_errno(response.status);
	if (ret) {
		xe_err(xe, "sysctrl: page offline command failed with status %#x\n",
		       response.status);
		return ret;
	}

	if (action == XE_RAS_PAGE_ACTION_OFFLINE) {
		xe_info(xe, "[RAS]: Page address 0x%llx offlined\n", page_address);
		ret = xa_err(xa_store(&state->offlined_pages,
				      page_address >> XE_PTE_SHIFT,
				      XE_RAS_PAGE_OFFLINED, GFP_KERNEL));
		if (ret)
			xe_err(xe, "[RAS]: Failed to store offlined page 0x%llx: %d\n",
			       page_address, ret);
	} else {
		xe_info(xe, "[RAS]: Page address 0x%llx removed from queue\n", page_address);
	}

	return 0;
}

static int handle_page_offline(struct xe_device *xe, u64 page_address, bool notify_fw)
{
	struct xe_ras_state *state = &xe->ras.state;
	enum xe_ras_page_action action;
	u64 addr;
	int ret;

	if (!IS_ALIGNED(page_address, XE_PAGE_SIZE)) {
		xe_err(xe, "[RAS]: Unaligned page address: 0x%llx\n", page_address);
		return -EINVAL;
	}

	/* User policy set to disable page offlining */
	if (!xe_ras_get_enable_vram_page_offline(xe)) {
		action = XE_RAS_PAGE_ACTION_REMOVE;
		xe_dbg(xe, "[RAS]: User policy set to disable page offlining\n");
		goto notify;
	}

	addr = ALIGN_DOWN(page_address, PAGE_SIZE);

	/*
	 * Pages sourced from firmware's permanent (non-volatile) list are
	 * already confirmed bad from a prior boot (notify_fw == false); mark
	 * them HARD so they're never eligible for decay-based reinstatement.
	 */
	ret = xe_ttm_vram_handle_addr_fault(xe, addr, !notify_fw);

	/*
	 * Handle return code from address fault handling function:
	 *  0: Page softofflined, remove from firmware queue
	 * -EIO: Address belongs to a critical BO/stolen area that cannot be offlined
	 * -ENOMEM: Failed to allocate BO for soft-offlining the page
	 * -EEXIST: Address is soft offlined but yet to be offlined by firmware for second
	 * occurrence
	 */

	switch (ret) {
	case 0:
		action = XE_RAS_PAGE_ACTION_REMOVE;
		break;
	case -EIO:
		xe_err(xe, "[RAS]: Page address 0x%llx belongs to critical BO\n", page_address);
		return ret;
	case -EEXIST:
		xe_dbg(xe, "[RAS]: Repeated error on already soft-offlined page address 0x%llx\n",
		       page_address);
		if (xa_load(&state->offlined_pages, page_address >> XE_PTE_SHIFT))
			action = XE_RAS_PAGE_ACTION_REMOVE;
		else
			action = XE_RAS_PAGE_ACTION_OFFLINE;
		break;
	case -ENOMEM:
	default:
		xe_err(xe, "[RAS]: Failed to offline page address 0x%llx: %d\n", page_address, ret);
		/* Only allocation failure is propagated, other errors are not actionable */
		return ret == -ENOMEM ? ret : 0;
	}

 notify:
	if (notify_fw) {
		ret = send_page_offline_cmd(xe, page_address, action);
		if (ret)
			return ret;
	}

	return 0;
}

static bool ras_counter_is_valid(struct xe_device *xe, struct xe_ras_error_class *counter)
{
	u8 severity = counter->common.severity;
	u8 component = counter->common.component;

	if (!in_range(severity, XE_RAS_SEV_NOT_SUPPORTED + 1, XE_RAS_SEV_MAX - 1)) {
		xe_err(xe, "sysctrl: unexpected severity %u\n", severity);
		return false;
	}

	if (!in_range(component, XE_RAS_COMP_NOT_SUPPORTED + 1, XE_RAS_COMP_MAX - 1)) {
		xe_err(xe, "sysctrl: unexpected component %u\n", component);
		return false;
	}

	return true;
}

/*
 * Fetch and process offline list and queue from firmware via mailbox. @notify_fw controls
 * whether firmware is notified of the offline/remove action.
 */
static void process_offline_pages(struct xe_device *xe, u32 cmd, void *req, size_t req_size,
				  void *resp, size_t resp_size,
				  struct xe_ras_offline_common *common, bool notify_fw)
{
	struct xe_sysctrl_mailbox_command command = {0};
	struct xe_ras_offline_list_request *list_req;
	struct xe_ras_state *state = &xe->ras.state;
	unsigned long index;
	u32 total_pages = 0, count = 0;
	size_t rlen;
	int ret, i;

	if (!xe_ras_get_enable_vram_page_offline(xe))
		return;

	list_req = req;

	xe_sysctrl_create_command(&command, XE_SYSCTRL_GROUP_GFSP, cmd, req, req_size, resp,
				  resp_size);

	do {
		memset(resp, 0, resp_size);

		if (list_req)
			list_req->index = count;

		ret = xe_sysctrl_send_command(&xe->sc, &command, &rlen);
		if (ret) {
			xe_err(xe, "sysctrl: failed to get page offline data %d, cmd=%#x\n", ret,
			       cmd);
			return;
		}

		if (rlen != resp_size) {
			xe_err(xe,
			       "sysctrl: unexpected page offline response length %zu (expected %zu), cmd=%#x\n",
			       rlen, resp_size, cmd);
			return;
		}

		/* Populate the maximum number of pages from offline list */
		if (list_req && !state->max_pages)
			state->max_pages =
				((struct xe_ras_offline_list_response *)resp)->max_entries;

		for (i = 0; i < common->pages_returned && i < XE_RAS_NUM_PAGES; i++) {
			handle_page_offline(xe, common->page_addresses[i], notify_fw);
			/* The pages are already offlined by firmware */
			if (!notify_fw) {
				index = common->page_addresses[i] >> XE_PTE_SHIFT;
				ret = xa_err(xa_store(&state->offlined_pages, index,
						      XE_RAS_PAGE_OFFLINED, GFP_KERNEL));
				if (ret)
					xe_err(xe, "Failed to store offlined page 0x%llx: %d\n",
					       common->page_addresses[i], ret);
			}
		}

		count += common->pages_returned;
		if (!common->pages_returned)
			break;

		if (!total_pages)
			total_pages = common->total_pages;

		if (count > total_pages) {
			xe_err(xe, "sysctrl: pages returned %u exceed total pages %u, cmd=%#x\n",
			       count, total_pages, cmd);
			return;
		}
	} while (common->additional_data);
}

/*
 * Retrieve firmware queued pages from warm-retained SRAM during probe. Handle and soft-offline
 * each page as required.
 */
static void get_offline_queue(struct xe_device *xe)
{
	struct xe_ras_offline_common response = {0};

	process_offline_pages(xe, XE_SYSCTRL_CMD_GET_OFFLINE_QUEUE, NULL, 0, &response,
			      sizeof(response), &response, true);
}

/*
 * Retrieve permanently offlined pages from firmware's non-volatile storage during probe,
 * allowing the driver to soft-offline them before kernel allocations begin.
 */
static void get_offline_list(struct xe_device *xe)
{
	struct xe_ras_offline_list_response response = {0};
	struct xe_ras_offline_list_request request = {0};

	process_offline_pages(xe, XE_SYSCTRL_CMD_GET_OFFLINE_LIST, &request, sizeof(request),
			      &response, sizeof(response), &response.common, false);
}

static void ras_usp_aer_init(struct xe_device *xe)
{
	struct pci_dev *pdev = to_pci_dev(xe->drm.dev);
	struct pci_dev *usp;
	u16 aer_cap;
	u32 status;

	usp = xe_pci_get_usp_dev(pdev);
	if (!usp)
		return;

	aer_cap = pci_find_ext_capability(usp, PCI_EXT_CAP_ID_ERR);
	if (!aer_cap) {
		dev_warn(&usp->dev, "AER capability unavailable\n");
		return;
	}

	/*
	 * Clear any stale Uncorrectable Internal Error Status event in Uncorrectable Error
	 * Status Register.
	 */
	pci_read_config_dword(usp, aer_cap + PCI_ERR_UNCOR_STATUS, &status);
	if (status & PCI_ERR_UNC_INTN)
		pci_write_config_dword(usp, aer_cap + PCI_ERR_UNCOR_STATUS, PCI_ERR_UNC_INTN);

	/*
	 * All errors are steered to USP which is a PCIe AER Compliant device.
	 * Downgrade all the errors to non-fatal to prevent PCIe bus driver
	 * from triggering a Secondary Bus Reset (SBR). This allows error
	 * detection, containment and recovery in the driver.
	 *
	 * The Uncorrectable Error Severity Register has the 'Uncorrectable
	 * Internal Error Severity' set to fatal by default. Set this to
	 * non-fatal and unmask the error.
	 */

	/* Downgrade Uncorrectable Internal Error to non-fatal */
	pci_clear_and_set_config_dword(usp, aer_cap + PCI_ERR_UNCOR_SEVER, PCI_ERR_UNC_INTN, 0);

	/* Unmask Uncorrectable Internal Error */
	pci_clear_and_set_config_dword(usp, aer_cap + PCI_ERR_UNCOR_MASK, PCI_ERR_UNC_INTN, 0);

	pci_save_state(usp);
	dev_dbg(&usp->dev, "Uncorrectable Internal Errors downgraded and unmasked\n");
}

static void ras_send_error_event(struct xe_device *xe, u8 severity, u8 component)
{
	struct xe_ras_error_class counter = {0};
	u8 drm_severity, drm_component;
	u32 value;
	int ret;

	counter.common.severity = severity;
	counter.common.component = component;

	ret = get_counter(xe, &counter, &value, false);
	if (ret)
		return;

	drm_severity = xe_to_drm_ras_severity(severity);
	drm_component = xe_to_drm_ras_component(component);

	xe_drm_ras_event(xe, drm_component, drm_severity, value);
}

static inline bool is_local_sw_error(u8 uncorr_type, u8 fault_code)
{
	return uncorr_type == LOCAL_UNCORR_ERROR &&
	       (fault_code == XE_RAS_CORE_COMPUTE_ADDRESS_RANGE ||
		fault_code == XE_RAS_CORE_COMPUTE_PAGE_FAULT);
}

static u8 handle_core_compute_errors(struct xe_device *xe, struct xe_ras_error_array *arr)
{
	struct xe_ras_compute_error *error_info = (void *)arr->details;
	u8 cper_sev = ras_sev_to_cper_sev(arr->counter.common.severity);
	u8 uncorr_type, fault_code;

	uncorr_type = FIELD_GET(CORE_COMPUTE_UNCORR_TYPE, error_info->log_header);
	fault_code = FIELD_GET(XE_RAS_CORE_COMPUTE_FAULT_CODE, arr->counter.product.cause.cause);

	if (is_local_sw_error(uncorr_type, fault_code))
		xe_log_comp_info(xe, CORE_COMPUTE, &arr->counter, sizeof(arr->counter),
				 "Uncorrectable software error detected, fault code %u\n",
				 fault_code);
	else
		xe_log_comp(xe, cper_sev, CORE_COMPUTE, &arr->counter, sizeof(arr->counter),
			    "Uncorrectable error detected, type %u\n", uncorr_type);

	/* Request a reset if error is global */
	if (uncorr_type == GLOBAL_UNCORR_ERROR)
		return XE_RAS_RECOVERY_ACTION_RESET;

	/*
	 * No action needed for other errors.
	 * Local errors are recovered using an engine reset by GuC.
	 */
	return XE_RAS_RECOVERY_ACTION_RECOVERED;
}

static void punit_error_handler(struct xe_device *xe)
{
	xe_wedge_declare(xe, DRM_WEDGE_RECOVERY_COLD_RESET);
}

static u8 handle_soc_internal_errors(struct xe_device *xe, struct xe_ras_error_array *arr)
{
	struct xe_ras_soc_error *info = (void *)arr->details;
	struct xe_ras_soc_error_source *source = &info->source;
	u32 raw_source;

	BUILD_BUG_ON(sizeof(raw_source) != sizeof(*source));

	if (source->csc) {
		struct xe_ras_csc_error *csc_error = (void *)info->details;

		/*
		 * CSC uncorrectable errors are classified as hardware errors and firmware errors.
		 * CSC firmware errors are critical errors that can be recovered only by firmware
		 * update via SPI driver. On a CSC firmware error, PCODE enables FDO mode and sets
		 * the bit in the capability register. On receiving this error, the driver enables
		 * runtime survivability mode which notifies userspace that a firmware update
		 * is required.
		 */
		if (csc_error->hec_fw_error) {
			xe_log_comp_fatal(xe, SOC_INTERNAL, &arr->counter, sizeof(arr->counter),
					  "CSC error detected: 0x%08x\n", csc_error->hec_fw_error);
			xe_survivability_mode_runtime_enable(xe);
			return XE_RAS_RECOVERY_ACTION_DISCONNECT;
		}
	} else if (source->ieh) {
		struct xe_ras_ieh_error *ieh_error = (void *)info->details;

		if (ieh_error->global_error_status & XE_RAS_SOC_IEH_PUNIT) {
			xe_log_comp_fatal(xe, SOC_INTERNAL, &arr->counter, sizeof(arr->counter),
					  "PUNIT error detected: 0x%08x\n",
					  ieh_error->global_error_status);
			punit_error_handler(xe);
			return XE_RAS_RECOVERY_ACTION_DISCONNECT;
		}
	}

	/* For other SoC internal errors, request a reset as recovery mechanism */
	memcpy(&raw_source, source, sizeof(raw_source));
	xe_log_comp(xe, ras_sev_to_cper_sev(arr->counter.common.severity), SOC_INTERNAL,
		    &arr->counter, sizeof(arr->counter),
		    "Unknown error detected: 0x%08x\n", raw_source);
	return XE_RAS_RECOVERY_ACTION_RESET;
}

static u8 handle_device_memory_errors(struct xe_device *xe, struct xe_ras_error_array *arr)
{
	struct xe_ras_memory_error *info = (void *)arr->details;
	u8 cper_sev = ras_sev_to_cper_sev(arr->counter.common.severity);
	int ret;

	/*
	 * For memory errors, the recovery action depends on the error category
	 *
	 * Double-bit ECC errors: Page offlining
	 * Poison and data parity errors: Log only
	 * For any other memory errors, request a reset as recovery mechanism
	 */
	switch (info->category) {
	case XE_RAS_MEMORY_POISON:
		xe_log_comp_info(xe, DEVICE_MEMORY, &arr->counter, sizeof(arr->counter),
				 "Poison error detected\n");
		break;
	case XE_RAS_MEMORY_DATA_PARITY:
		xe_log_comp_info(xe, DEVICE_MEMORY, &arr->counter, sizeof(arr->counter),
				 "Data parity error detected\n");
		break;
	case XE_RAS_MEMORY_DB_ECC:
		/*
		 * Double-bit ECC errors are non-fatal errors and are reported via IRQ.
		 * On a race between AER for device fatal errors and non-fatal double-bit ECC
		 * errors, if AER pci error handlers execute first it will get all errors as
		 * a single response from system controller, which can include the double-bit
		 * ECC errors. This leads to unnecessary offlining of pages, since an SBR clears
		 * them on reload and firmware drops them from its queue once read.
		 * Skip handling of double-bit ECC errors on the AER path to avoid this.
		 *
		 * TODO: Remove this check once AER handling is optimized to retain soft
		 * offlined pages.
		 */
		if (xe_ras_is_aer_internal_error(xe)) {
			xe_info(xe, "[RAS]: Skipping double-bit ECC error handling on AER path\n");
			break;
		}

		ret = handle_page_offline(xe, info->sw_address, true);
		xe_log_comp(xe, ret ? cper_sev : CPER_SEV_INFORMATIONAL,
			    DEVICE_MEMORY, &arr->counter, sizeof(arr->counter),
			    "Double-bit ECC error detected at sw address 0x%llx\n",
			    info->sw_address);
		/*
		 * Wedge the device with a bus reset for errors that require SBR to recover.
		 * TODO: Trigger SBR using pci_reset_bus
		 */
		if (ret) {
			xe_wedge_declare(xe, DRM_WEDGE_RECOVERY_BUS_RESET);
			return XE_RAS_RECOVERY_ACTION_RESET;
		}
		break;
	default:
		xe_log_comp(xe, cper_sev, DEVICE_MEMORY, &arr->counter, sizeof(arr->counter),
			    "Unknown error detected\n");
		return XE_RAS_RECOVERY_ACTION_RESET;
	}

	return XE_RAS_RECOVERY_ACTION_RECOVERED;
}

void xe_ras_counter_threshold_crossed(struct xe_device *xe,
				      struct xe_sysctrl_event_response *response)
{
	struct xe_ras_threshold_crossed *pending = (void *)&response->data;
	struct xe_ras_error_class *errors = pending->counters;
	u32 id, ncounters = pending->ncounters;
	u8 sent = 0;

	BUILD_BUG_ON(sizeof(response->data) < sizeof(*pending));
	BUILD_BUG_ON(BITS_PER_TYPE(sent) < XE_RAS_COMP_MAX);
	xe_device_assert_mem_access(xe);

	if (!ncounters || ncounters > XE_RAS_NUM_COUNTERS)
		xe_err(xe, "sysctrl: unexpected counter threshold crossed %u\n", ncounters);
	else
		xe_warn(xe, "[RAS]: counter threshold crossed, %u new errors\n", ncounters);

	for (id = 0; id < ncounters && id < XE_RAS_NUM_COUNTERS; id++) {
		u8 severity, component;

		severity = errors[id].common.severity;
		component = errors[id].common.component;

		if (!ras_counter_is_valid(xe, &errors[id]))
			continue;

		xe_log_from(xe, ras_sev_to_cper_sev(severity),
			    ras_comp_to_hw_sigid(component),
			    ras_comp_to_log_comp(component),
			    &errors[id], sizeof(errors[id]),
			    "error detected\n");

		/* Send event once per component */
		if (sent & BIT(component))
			continue;
		sent |= BIT(component);

		ras_send_error_event(xe, severity, component);
	}
}

static int get_counter(struct xe_device *xe, struct xe_ras_error_class *counter,
		       u32 *value, bool emit_cper)
{
	struct xe_ras_get_counter_response response = {0};
	int ret;

	ret = xe_ras_get_counter_response(xe, counter, &response);
	if (ret)
		return ret;

	*value = response.value;
	if (emit_cper)
		xe_cper_emit_counter(xe, ras_sev_to_cper_sev(counter->common.severity),
				     ras_comp_to_hw_sigid(counter->common.component), &response);
	return 0;
}

/**
 * xe_ras_get_counter_response() - Get error counter record
 * @xe: Xe device instance
 * @counter: RAS error class
 * @response: Counter record retrieved
 *
 * Retrieve the counter record of a specific error class from firmware.
 *
 * Return: 0 on success, negative error code on failure.
 */
int xe_ras_get_counter_response(struct xe_device *xe, const struct xe_ras_error_class *counter,
				struct xe_ras_get_counter_response *response)
{
	struct xe_ras_get_counter_request request = {0};
	struct xe_sysctrl_mailbox_command command = {0};
	const struct xe_ras_error_product product = {0};
	struct xe_ras_error_common *common;
	bool detailed;
	size_t rlen;
	int ret;

	request.counter = *counter;

	xe_sysctrl_create_command(&command, XE_SYSCTRL_GROUP_GFSP, XE_SYSCTRL_CMD_GET_COUNTER,
				  &request, sizeof(request), response, sizeof(*response));

	ret = xe_sysctrl_send_command(&xe->sc, &command, &rlen);
	if (ret) {
		xe_err(xe, "sysctrl: failed to get counter %d\n", ret);
		return ret;
	}

	if (rlen != sizeof(*response)) {
		xe_err(xe, "sysctrl: unexpected get counter response length %zu (expected %zu)\n",
		       rlen, sizeof(*response));
		return -EIO;
	}

	if (!ras_counter_is_valid(xe, &response->counter))
		return -EBADMSG;

	common = &response->counter.common;
	detailed = memcmp(&response->counter.product, &product, sizeof(product));

	xe_dbg(xe, "[RAS]: get %s counter %u for %s %s %s info queue\n",
	       detailed ? "detailed" : "aggregate", response->value, comp_to_str(common->component),
	       sev_to_str(common->severity), response->has_info_queue ? "with" : "without");

	return 0;
}

/**
 * xe_ras_process_errors() - Process and contain hardware errors
 * @xe: xe device instance
 *
 * Get error details from system controller and return recovery
 * method.
 *
 * Returns: recovery action to be taken
 */
enum xe_ras_recovery_action xe_ras_process_errors(struct xe_device *xe)
{
	struct xe_sysctrl_mailbox_command command = {0};
	enum xe_ras_recovery_action final_action;
	u32 remaining = XE_SYSCTRL_FLOOD_LIMIT;
	struct xe_ras_get_soc_error response;
	u8 sent = 0;
	size_t rlen;
	int ret;

	if (xe_fault_wedge_cold_reset()) {
		xe_err(xe, "[RAS]: cold-reset wedge injected\n");
		punit_error_handler(xe);
		return XE_RAS_RECOVERY_ACTION_DISCONNECT;
	}

	if (!xe->info.has_sysctrl)
		return XE_RAS_RECOVERY_ACTION_RECOVERED;

	BUILD_BUG_ON(BITS_PER_TYPE(sent) < XE_RAS_COMP_MAX);
	/* Default action for PCIe bus errors */
	final_action = XE_RAS_RECOVERY_ACTION_RECOVERED;

	/*
	 * Device fatal errors are downgraded to non-fatal and reported as an uncorrectable
	 * internal error. Set the default action to reset.
	 */
	if (XE_DEVICE_WA(xe, 14028434957) && xe_ras_is_aer_internal_error(xe))
		final_action = XE_RAS_RECOVERY_ACTION_RESET;

	xe_sysctrl_create_command(&command, XE_SYSCTRL_GROUP_GFSP, XE_SYSCTRL_CMD_GET_SOC_ERROR,
				  NULL, 0, &response, sizeof(response));

	do {
		memset(&response, 0, sizeof(response));

		ret = xe_sysctrl_send_command(&xe->sc, &command, &rlen);
		if (ret) {
			xe_err(xe, "sysctrl: failed to get soc error %d\n", ret);
			goto err;
		}

		if (rlen != sizeof(response)) {
			xe_err(xe, "sysctrl: unexpected get soc error response length %zu (expected %zu)\n",
			       rlen, sizeof(response));
			goto err;
		}

		/* Report if number of errors exceeds the maximum errors supported */
		if (response.num_errors > XE_RAS_NUM_ERROR_ARR)
			xe_err(xe, "sysctrl: number of errors received %d out of bound (%d)\n",
			       response.num_errors, XE_RAS_NUM_ERROR_ARR);

		for (int i = 0; i < response.num_errors && i < XE_RAS_NUM_ERROR_ARR; i++) {
			struct xe_ras_error_array *arr = &response.arr[i];
			enum xe_ras_recovery_action action;
			u8 component, severity;

			component = arr->counter.common.component;
			severity = arr->counter.common.severity;

			if (!ras_counter_is_valid(xe, &arr->counter))
				continue;

			xe_info(xe, "[RAS]: %s %s detected\n", comp_to_str(component),
				sev_to_str(severity));

			/* Send event once per component */
			if (!(sent & BIT(component))) {
				sent |= BIT(component);
				ras_send_error_event(xe, severity, component);
			}

			switch (component) {
			case XE_RAS_COMP_CORE_COMPUTE:
				action = handle_core_compute_errors(xe, arr);
				break;
			case XE_RAS_COMP_SOC_INTERNAL:
				action = handle_soc_internal_errors(xe, arr);
				break;
			case XE_RAS_COMP_DEVICE_MEMORY:
				action = handle_device_memory_errors(xe, arr);
				break;
			case XE_RAS_COMP_FABRIC:
				xe_log_comp(xe, ras_sev_to_cper_sev(severity), FABRIC,
					    &arr->counter, sizeof(arr->counter),
					    "error detected\n");
				fallthrough;
			default:
				/* For any other component, reset */
				action = XE_RAS_RECOVERY_ACTION_RESET;
				break;
			}

			/* Process and log all errors and then trigger highest recovery action */
			if (action > final_action)
				final_action = action;
		}

		/* Treat flooding as a system controller error */
		if (!--remaining) {
			xe_err(xe, "[RAS]: sysctrl: get soc error response flooding\n");
			goto err;
		}

	} while (response.additional_errors);

	return final_action;

err:
	return XE_RAS_RECOVERY_ACTION_RESET;
}

/**
 * xe_ras_get_counter() - Get error counter value
 * @xe: Xe device instance
 * @severity: Error severity to be queried (&enum drm_xe_ras_error_severity)
 * @component: Error component to be queried (&enum drm_xe_ras_error_component)
 * @value: Counter value
 *
 * This function retrieves the value of a specific error counter based on
 * the error severity and component.
 *
 * Return: 0 on success, negative error code on failure.
 */
int xe_ras_get_counter(struct xe_device *xe, u8 severity, u8 component, u32 *value)
{
	struct xe_ras_error_class counter = {0};

	counter.common.severity = drm_to_xe_ras_severity(severity);
	counter.common.component = drm_to_xe_ras_component(component);

	guard(xe_pm_runtime)(xe);
	return get_counter(xe, &counter, value, READ_ONCE(xe->cper.on_query));
}

/**
 * xe_ras_clear_counter() - Clear error counter value
 * @xe: Xe device instance
 * @severity: Error severity to be cleared (&enum drm_xe_ras_error_severity)
 * @component: Error component to be cleared (&enum drm_xe_ras_error_component)
 *
 * This function clears the value of a specific error counter based on
 * the error severity and component.
 *
 * Return: 0 on success, negative error code on failure.
 */
int xe_ras_clear_counter(struct xe_device *xe, u8 severity, u8 component)
{
	struct xe_ras_clear_counter_response response = {0};
	struct xe_ras_clear_counter_request request = {0};
	struct xe_sysctrl_mailbox_command command = {0};
	struct xe_ras_error_class *counter;
	size_t rlen;
	int ret;

	counter = &request.counter;
	counter->common.severity = drm_to_xe_ras_severity(severity);
	counter->common.component = drm_to_xe_ras_component(component);

	xe_sysctrl_create_command(&command, XE_SYSCTRL_GROUP_GFSP, XE_SYSCTRL_CMD_CLEAR_COUNTER,
				  &request, sizeof(request), &response, sizeof(response));

	guard(xe_pm_runtime)(xe);
	ret = xe_sysctrl_send_command(&xe->sc, &command, &rlen);
	if (ret) {
		xe_err(xe, "sysctrl: failed to clear counter %d\n", ret);
		return ret;
	}

	if (rlen != sizeof(response)) {
		xe_err(xe, "sysctrl: unexpected clear counter response length %zu (expected %zu)\n",
		       rlen, sizeof(response));
		return -EIO;
	}

	ret = ras_status_to_errno(response.status);
	if (ret) {
		xe_err(xe, "sysctrl: clear counter command failed with status %#x\n",
		       response.status);
		return ret;
	}

	counter = &response.counter;

	if (!ras_counter_is_valid(xe, counter))
		return -EBADMSG;

	xe_dbg(xe, "[RAS]: clear counter for %s %s\n", comp_to_str(counter->common.component),
	       sev_to_str(counter->common.severity));

	return 0;
}

/**
 * xe_ras_get_threshold() - Get error counter threshold
 * @xe: Xe device instance
 * @severity: Error severity to be queried (&enum drm_xe_ras_error_severity)
 * @component: Error component to be queried (&enum drm_xe_ras_error_component)
 * @threshold: Counter threshold
 *
 * This function retrieves the error threshold of a specific counter based on
 * severity and component.
 *
 * Return: 0 on success, negative error code on failure.
 */
int xe_ras_get_threshold(struct xe_device *xe, u8 severity, u8 component, u32 *threshold)
{
	struct xe_ras_get_threshold_response response = {};
	struct xe_ras_get_threshold_request request = {};
	struct xe_sysctrl_mailbox_command command = {};
	struct xe_ras_error_class *counter;
	size_t len;
	int ret;

	counter = &request.counter;
	counter->common.severity = drm_to_xe_ras_severity(severity);
	counter->common.component = drm_to_xe_ras_component(component);

	xe_sysctrl_create_command(&command, XE_SYSCTRL_GROUP_GFSP, XE_SYSCTRL_CMD_GET_THRESHOLD,
				  &request, sizeof(request), &response, sizeof(response));

	guard(xe_pm_runtime)(xe);
	ret = xe_sysctrl_send_command(&xe->sc, &command, &len);
	if (ret) {
		xe_err(xe, "sysctrl: failed to get threshold %d\n", ret);
		return ret;
	}

	if (len != sizeof(response)) {
		xe_err(xe, "sysctrl: unexpected get threshold response length %zu (expected %zu)\n",
		       len, sizeof(response));
		return -EIO;
	}

	if (!ras_counter_is_valid(xe, &response.counter))
		return -EBADMSG;

	counter = &response.counter;
	*threshold = response.threshold;

	xe_dbg(xe, "[RAS]: get threshold %u for %s %s\n", *threshold,
	       comp_to_str(counter->common.component), sev_to_str(counter->common.severity));
	return 0;
}

/**
 * xe_ras_set_threshold() - Set error counter threshold
 * @xe: Xe device instance
 * @severity: Error severity to be set (&enum drm_xe_ras_error_severity)
 * @component: Error component to be set (&enum drm_xe_ras_error_component)
 * @threshold: Counter threshold
 *
 * This function sets the error threshold of a specific counter based on
 * severity and component.
 *
 * Return: 0 on success, negative error code on failure.
 */
int xe_ras_set_threshold(struct xe_device *xe, u8 severity, u8 component, u32 threshold)
{
	struct xe_ras_set_threshold_response response = {};
	struct xe_ras_set_threshold_request request = {};
	struct xe_sysctrl_mailbox_command command = {};
	struct xe_ras_error_class *counter;
	size_t len;
	int ret;

	counter = &request.counter;
	counter->common.severity = drm_to_xe_ras_severity(severity);
	counter->common.component = drm_to_xe_ras_component(component);
	request.threshold = threshold;

	xe_sysctrl_create_command(&command, XE_SYSCTRL_GROUP_GFSP, XE_SYSCTRL_CMD_SET_THRESHOLD,
				  &request, sizeof(request), &response, sizeof(response));

	guard(xe_pm_runtime)(xe);
	ret = xe_sysctrl_send_command(&xe->sc, &command, &len);
	if (ret) {
		xe_err(xe, "sysctrl: failed to set threshold %d\n", ret);
		return ret;
	}

	if (len != sizeof(response)) {
		xe_err(xe, "sysctrl: unexpected set threshold response length %zu (expected %zu)\n",
		       len, sizeof(response));
		return -EIO;
	}

	ret = ras_status_to_errno(response.status);
	if (ret) {
		xe_err(xe, "sysctrl: set threshold command failed with status %#x\n",
		       response.status);
		return ret;
	}

	counter = &response.counter;

	if (!ras_counter_is_valid(xe, counter))
		return -EBADMSG;

	xe_dbg(xe, "[RAS]: set threshold %u for %s %s\n", response.threshold,
	       comp_to_str(counter->common.component), sev_to_str(counter->common.severity));
	return 0;
}

static int get_info_queue(struct xe_device *xe,
			  struct xe_ras_get_info_queue_request *request,
			  struct xe_ras_get_info_queue_response *response)
{
	struct xe_sysctrl_mailbox_command command = {0};
	const struct xe_ras_info_queue_header *hdr;
	size_t rlen;
	int ret;

	xe_sysctrl_create_command(&command, XE_SYSCTRL_GROUP_GFSP, XE_SYSCTRL_CMD_GET_INFO_QUEUE,
				  request, sizeof(*request), response, sizeof(*response));

	ret = xe_sysctrl_send_command(&xe->sc, &command, &rlen);
	if (ret) {
		xe_err(xe, "sysctrl: failed to get info queue %d\n", ret);
		return ret;
	}

	if (rlen != sizeof(*response)) {
		xe_err(xe, "sysctrl: unexpected get info queue response length %zu (expected %zu)\n",
		       rlen, sizeof(*response));
		return -EIO;
	}

	ret = ras_status_to_errno(response->status);
	if (ret) {
		xe_err(xe, "sysctrl: get info queue command failed with status %#x\n",
		       response->status);
		return ret;
	}

	hdr = &response->qdata_resp.header;
	xe_dbg(xe, "[RAS]: get info queue: total=%u offset=%u size=%u flags=%#x num_headers=%u\n",
	       hdr->total_size, hdr->chunk_offset, hdr->chunk_size, hdr->flags, hdr->num_headers);

	return 0;
}

static bool chunk_is_valid(const struct xe_ras_info_queue_header *hdr,
			   u32 expected_offset, u32 total_size, u32 dest_size)
{
	u32 end;

	return hdr->total_size && hdr->total_size == total_size &&
	       hdr->chunk_offset == expected_offset &&
	       hdr->chunk_size && hdr->chunk_size <= XE_RAS_INFO_QUEUE_MAX_CHUNK_SIZE &&
	       !check_add_overflow(hdr->chunk_offset, hdr->chunk_size, &end) &&
	       end <= min_t(u32, total_size, XE_RAS_INFO_QUEUE_MAX_TOTAL_SIZE) &&
	       end <= dest_size;
}

static u32 get_first_chunk(struct xe_device *xe,
			   const struct xe_ras_get_counter_response *counter_resp,
			   u8 *dest_buf, u32 dest_size, u32 *flags)
{
	const struct xe_ras_info_queue_header *hdr = &counter_resp->first.header;

	if (!chunk_is_valid(hdr, 0, hdr->total_size, dest_size)) {
		xe_warn(xe, "[RAS]: invalid first info queue chunk (total=%u offset=%u size=%u, expected offset=0)\n",
			hdr->total_size, hdr->chunk_offset, hdr->chunk_size);
		return 0;
	}

	memcpy(dest_buf, counter_resp->first.data, hdr->chunk_size);
	*flags = hdr->flags;

	return hdr->chunk_size;
}

static u32 get_remaining_chunks(struct xe_device *xe,
				const struct xe_ras_get_counter_response *counter_resp,
				u8 *dest_buf, u32 dest_size, u32 offset, u32 flags)
{
	u32 total_size = counter_resp->first.header.total_size;
	u32 requests_left = XE_SYSCTRL_FLOOD_LIMIT * 2;
	int ret;

	while (flags & XE_RAS_INFO_QUEUE_FLAG_MORE_DATA && offset < dest_size) {
		struct xe_ras_info_queue_data_request *qdata_req;
		struct xe_ras_get_info_queue_response response = {};
		struct xe_ras_get_info_queue_request request = {};
		struct xe_ras_info_queue_header *hdr;

		qdata_req = &request.qdata_req;
		qdata_req->offset = offset;
		qdata_req->size = min_t(u32, XE_RAS_INFO_QUEUE_MAX_CHUNK_SIZE, dest_size - offset);
		qdata_req->session_id = counter_resp->counter;

		ret = get_info_queue(xe, &request, &response);
		if (ret) {
			xe_err(xe, "[RAS]: info queue drain aborted: fetch at offset=%u, ret = %d\n",
			       offset, ret);
			return offset;
		}

		hdr = &response.qdata_resp.header;

		if (!chunk_is_valid(hdr, offset, total_size, dest_size)) {
			xe_warn(xe, "[RAS]: invalid info queue chunk (total=%u offset=%u size=%u, expected offset=%u)\n",
				hdr->total_size, hdr->chunk_offset, hdr->chunk_size, offset);
			return offset;
		}

		memcpy(dest_buf + offset, response.qdata_resp.data, hdr->chunk_size);
		offset += hdr->chunk_size;
		flags = hdr->flags;

		if (!--requests_left) {
			xe_warn(xe, "[RAS]: info queue flooding, aborted at offset=%u\n", offset);
			break;
		}
	}

	if (offset != dest_size) {
		xe_warn(xe, "[RAS]: info queue drain incomplete, missed %u size\n",
			dest_size - offset);
	}

	return min_t(u32, offset, dest_size);
}

/**
 * xe_ras_get_info_queue_size() - Get the total size of the RAS info queue
 * @xe: xe device
 * @response: Counter response carrying the first info queue chunk
 *
 * Return: Info queue size in bytes, capped at the supported maximum, or zero
 * if no usable info queue is present.
 */
u32 xe_ras_get_info_queue_size(struct xe_device *xe,
			       const struct xe_ras_get_counter_response *response)
{
	u32 total_size;

	if (!response->has_info_queue)
		return 0;

	total_size = response->first.header.total_size;
	if (!total_size) {
		xe_warn(xe, "[RAS]: info queue reports zero size\n");
		return 0;
	}

	if (total_size > XE_RAS_INFO_QUEUE_MAX_TOTAL_SIZE) {
		xe_warn(xe, "[RAS]: info queue size %u exceeds max size %u, truncating\n",
			total_size, XE_RAS_INFO_QUEUE_MAX_TOTAL_SIZE);
		total_size = XE_RAS_INFO_QUEUE_MAX_TOTAL_SIZE;
	}
	return total_size;
}

/**
 * xe_ras_drain_info_queue() - Drain the full RAS info queue into a flat buffer
 * @xe: xe device
 * @response: counter response carrying the first embedded chunk
 * @dest_buf: destination buffer supplied by the caller
 * @dest_size: size of @dest_buf in bytes
 *
 * Copies the first chunk already embedded in @response, then loops
 * issuing GET_INFO_QUEUE to fetch any remaining chunks until the queue
 * signals no more data or a transport/bounds error is encountered.  On
 * transport or bounds errors the function stops and returns whatever has
 * been assembled so far.
 *
 * Returns: Number of valid bytes written into @dest_buf.
 */
u32 xe_ras_drain_info_queue(struct xe_device *xe,
			    const struct xe_ras_get_counter_response *response,
			    u8 *dest_buf, u32 dest_size)
{
	u32 flags, offset;

	xe_assert(xe, response->has_info_queue);
	xe_assert(xe, dest_buf);
	xe_assert(xe, dest_size);

	offset = get_first_chunk(xe, response, dest_buf, dest_size, &flags);
	if (!offset)
		return 0;

	return get_remaining_chunks(xe, response, dest_buf, dest_size, offset, flags);
}

static ssize_t gpu_health_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct xe_ras_get_health_response response = {0};
	struct xe_sysctrl_mailbox_command command = {0};
	struct xe_ras_get_health_request request = {0};
	struct xe_device *xe = kdev_to_xe_device(dev);
	const char *health;
	size_t rlen;
	int ret;

	if (xe_wedged(xe) && !xe_wedge_mode_is_no_reset(xe))
		return -ECANCELED;

	xe_sysctrl_create_command(&command, XE_SYSCTRL_GROUP_GFSP, XE_SYSCTRL_CMD_GET_HEALTH,
				  &request, sizeof(request), &response, sizeof(response));
	guard(xe_pm_runtime)(xe);
	ret = xe_sysctrl_send_command(&xe->sc, &command, &rlen);
	if (ret) {
		xe_err(xe, "sysctrl: failed to get health %d\n", ret);
		return ret;
	}

	if (rlen != sizeof(response)) {
		xe_err(xe, "sysctrl: unexpected get health response length %zu (expected %zu)\n",
		       rlen, sizeof(response));
		return -EIO;
	}
	if (response.health >= XE_RAS_HEALTH_MAX) {
		xe_err(xe, "sysctrl: invalid health state %u\n",
		       response.health);
		return -EIO;
	}

	health = gpu_health_states[response.health];

	xe_dbg(xe, "[RAS]: get health: %s\n", health);

	return sysfs_emit(buf, "%s\n", health);
}

static ssize_t gpu_health_store(struct device *dev, struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct xe_ras_set_health_response response = {0};
	struct xe_sysctrl_mailbox_command command = {0};
	struct xe_ras_set_health_request request = {0};
	struct xe_device *xe = kdev_to_xe_device(dev);
	const char *health;
	size_t rlen;
	int state;
	int ret;

	state = sysfs_match_string(gpu_health_states, buf);
	if (state < 0)
		return -EINVAL;

	if (xe_wedged(xe) && !xe_wedge_mode_is_no_reset(xe))
		return -ECANCELED;

	request.health = state;

	xe_sysctrl_create_command(&command, XE_SYSCTRL_GROUP_GFSP, XE_SYSCTRL_CMD_SET_HEALTH,
				  &request, sizeof(request), &response, sizeof(response));
	guard(xe_pm_runtime)(xe);
	ret = xe_sysctrl_send_command(&xe->sc, &command, &rlen);
	if (ret) {
		xe_err(xe, "sysctrl: failed to set health %d\n", ret);
		return ret;
	}

	if (rlen != sizeof(response)) {
		xe_err(xe, "sysctrl: unexpected set health response length %zu (expected %zu)\n",
		       rlen, sizeof(response));
		return -EIO;
	}

	ret = ras_status_to_errno(response.status);
	if (ret) {
		xe_err(xe, "sysctrl: set health command failed with status %#x\n",
		       response.status);
		return ret;
	}

	if (response.health >= XE_RAS_HEALTH_MAX) {
		xe_err(xe, "sysctrl: invalid health state %u\n",
		       response.health);
		return -EIO;
	}

	health = gpu_health_states[response.health];

	xe_dbg(xe, "[RAS]: set health: %s\n", health);

	return count;
}
static DEVICE_ATTR_RW(gpu_health);

static struct attribute *gpu_health_attrs[] = {
	&dev_attr_gpu_health.attr,
	NULL
};

/**
 * DOC: GPU Health Indicator
 *
 * On Intel Xe platforms that support the gpu health indicator interface,
 * the driver exposes this sysfs attribute for in-band access to the gpu
 * health state::
 *
 *     /sys/bus/pci/devices/<device>/gpu_health
 *
 * Reading the attribute is available to all users and returns a single
 * line containing the current gpu health state, whereas writing is
 * restricted to administrative users and updates the state to one of the
 * valid values.
 *
 * Management tools and administrators use this interface to query the
 * current gpu health state (e.g. for telemetry/monitoring) and to
 * update it - for example, to mark the gpu as ``warning`` or ``critical``
 * after diagnostics, or reset it back to ``ok`` once remediated.
 *
 * The valid values for the gpu health state are:
 *
 * - ``ok``
 *     The gpu is healthy and operating within normal parameters.
 *
 * - ``warning``
 *     The gpu is experiencing minor issues but remains operational.
 *
 * - ``critical``
 *     The gpu is in a critical state and may not be operational.
 *
 * See Documentation/ABI/testing/sysfs-driver-intel-xe-ras for the ABI
 * specification.
 */
static const struct attribute_group gpu_health_group = {
	.attrs = gpu_health_attrs,
};

static void ras_fini(void *arg)
{
	struct xe_device *xe = arg;

	xa_destroy(&xe->ras.state.offlined_pages);
}

/**
 * xe_ras_get_enable_vram_page_offline - Get the vram page offline user policy
 * @xe: xe device instance
 *
 * Return: true if the vram page offline policy is enabled, false otherwise.
 */
bool xe_ras_get_enable_vram_page_offline(struct xe_device *xe)
{
	return xe->ras.state.enable_vram_page_offline;
}

/**
 * xe_ras_get_max_pages - Get the maximum number of pages
 * @xe: xe device instance
 *
 * Return: Maximum number of pages stored by the firmware in flash
 */
u32 xe_ras_get_max_pages(struct xe_device *xe)
{
	return xe->ras.state.max_pages;
}

/**
 * xe_ras_is_aer_internal_error() - Check if an uncorrectable internal error was reported via AER
 * @xe: xe device instance
 *
 * Return: true if an uncorrectable internal error was reported via AER, false otherwise.
 */
bool xe_ras_is_aer_internal_error(struct xe_device *xe)
{
	return xe->ras.state.aer_internal_error;
}

/**
 * xe_ras_set_aer_internal_error() - Set if an uncorrectable internal error is reported via AER
 * @xe: xe device instance
 */
void xe_ras_set_aer_internal_error(struct xe_device *xe)
{
	xe->ras.state.aer_internal_error = true;
}

/**
 * xe_ras_init - Initialize Xe RAS
 * @xe: xe device instance
 *
 * Initialize Xe RAS
 *
 * Return: 0 on success, negative error code otherwise
 */
int xe_ras_init(struct xe_device *xe)
{
	struct xe_ras_state *state = &xe->ras.state;
	int ret;

	state->enable_vram_page_offline = true;

	xe_drm_ras_init(xe);

	if (!xe->info.has_sysctrl)
		return 0;

	/*
	 * TODO: Replace with xe->info.has_vram_page_offline once the feature flag is
	 * plumbed through device info.
	 */
	xe->ras.state.enable_vram_page_offline =
		xe_configfs_get_enable_vram_page_offline(to_pci_dev(xe->drm.dev));

	if (IS_ENABLED(CONFIG_PCIEAER))
		ras_usp_aer_init(xe);

	xa_init(&state->offlined_pages);

	ret = devm_add_action_or_reset(xe->drm.dev, ras_fini, xe);
	if (ret)
		return ret;

	/* Fetch the offline list before queue to avoid duplication */
	get_offline_list(xe);
	get_offline_queue(xe);

	xe_drm_ras_register_retired_pages(xe);

	/*
	 * During probe, process and log any errors detected by firmware while the driver was not
	 * loaded. Critical errors such as Punit and CSC are reported through Pcode init failure,
	 * causing the driver to enter survivability mode.
	 */
	xe_ras_process_errors(xe);

	ret = devm_device_add_group(xe->drm.dev, &gpu_health_group);
	if (ret)
		return ret;

	return xe_cper_sysfs_init(xe);
}
