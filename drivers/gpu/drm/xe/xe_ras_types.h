/* SPDX-License-Identifier: MIT */
/*
 * Copyright © 2026 Intel Corporation
 */

#ifndef _XE_RAS_TYPES_H_
#define _XE_RAS_TYPES_H_

#include <linux/types.h>
#include <linux/xarray.h>

#define XE_RAS_NUM_COUNTERS			16
#define XE_RAS_NUM_ERROR_ARR			3
#define XE_RAS_NUM_PAGES			25
#define XE_RAS_ERROR_DWORDS_MAX			16

/* Error bits in IEH global error status register */
#define XE_RAS_SOC_IEH_PUNIT			BIT(1)
/* Device memory error categories */
#define XE_RAS_MEMORY_DB_ECC			BIT(1)
#define XE_RAS_MEMORY_POISON			BIT(2)
#define XE_RAS_MEMORY_DATA_PARITY		BIT(5)
/* Core compute fault codes */
#define XE_RAS_CORE_COMPUTE_FAULT_CODE		GENMASK(11, 9)
#define  XE_RAS_CORE_COMPUTE_ADDRESS_RANGE	2
#define  XE_RAS_CORE_COMPUTE_PAGE_FAULT		3

#define XE_RAS_INFO_QUEUE_MAX_CHUNK_SIZE	200
#define XE_RAS_INFO_QUEUE_MAX_TOTAL_SIZE	5120
#define XE_RAS_INFO_QUEUE_FLAG_MORE_DATA	0x02

/**
 * enum xe_ras_page_action - Page offline actions for page offline request
 *
 * @XE_RAS_PAGE_ACTION_OFFLINE: Instruct firmware to offline the page
 * @XE_RAS_PAGE_ACTION_REMOVE: Instruct firmware to remove the page from queue
 * @XE_RAS_PAGE_ACTION_MAX: Max value
 */
enum xe_ras_page_action {
	XE_RAS_PAGE_ACTION_OFFLINE,
	XE_RAS_PAGE_ACTION_REMOVE,
	XE_RAS_PAGE_ACTION_MAX
};

/**
 * enum xe_ras_recovery_action - RAS recovery actions
 *
 * @XE_RAS_RECOVERY_ACTION_RECOVERED: Error recovered
 * @XE_RAS_RECOVERY_ACTION_RESET: Requires reset
 * @XE_RAS_RECOVERY_ACTION_DISCONNECT: Requires disconnect
 * @XE_RAS_RECOVERY_ACTION_MAX: Max action value
 *
 * This enum defines the possible recovery actions that can be taken in response
 * to RAS errors.
 */
enum xe_ras_recovery_action {
	XE_RAS_RECOVERY_ACTION_RECOVERED = 0,
	XE_RAS_RECOVERY_ACTION_RESET,
	XE_RAS_RECOVERY_ACTION_DISCONNECT,
	XE_RAS_RECOVERY_ACTION_MAX
};

/**
 * struct xe_ras_error_common - Error fields that are common across all products
 */
struct xe_ras_error_common {
	/** @severity: Error severity */
	u8 severity;
	/** @component: IP block where error originated */
	u8 component;
} __packed;

/**
 * struct xe_ras_error_unit - Error unit information
 */
struct xe_ras_error_unit {
	/** @tile: Tile identifier */
	u8 tile;
	/** @instance: Instance identifier specific to IP */
	u32 instance;
} __packed;

/**
 * struct xe_ras_error_cause - Error cause information
 */
struct xe_ras_error_cause {
	/** @cause: Cause/checker */
	u32 cause;
	/** @reserved: For future use */
	u8 reserved;
} __packed;

/**
 * struct xe_ras_error_product - Error fields that are specific to the product
 */
struct xe_ras_error_product {
	/** @unit: Unit within IP block */
	struct xe_ras_error_unit unit;
	/** @cause: Cause/checker */
	struct xe_ras_error_cause cause;
} __packed;

/**
 * struct xe_ras_error_class - Combines common and product-specific parts
 */
struct xe_ras_error_class {
	/** @common: Common error type and component */
	struct xe_ras_error_common common;
	/** @product: Product-specific unit and cause */
	struct xe_ras_error_product product;
} __packed;

/**
 * struct xe_ras_threshold_crossed - Data for threshold crossed event
 */
struct xe_ras_threshold_crossed {
	/** @ncounters: Number of error counters that crossed thresholds */
	u32 ncounters;
	/** @counters: Array of error counters that crossed threshold */
	struct xe_ras_error_class counters[XE_RAS_NUM_COUNTERS];
} __packed;

/**
 * struct xe_ras_info_queue_header - Metadata for large info queue data transfers
 *
 * Provides chunk metadata for commands that support extended info queue
 * functionality. Used when the total data exceeds a single mailbox response.
 */
struct xe_ras_info_queue_header {
	/** @total_size: Total size of the complete info queue data in bytes */
	u32 total_size;
	/** @chunk_offset: Offset of this chunk within the total data in bytes */
	u32 chunk_offset;
	/** @chunk_size: Size of the data in this chunk in bytes */
	u32 chunk_size;
	/** @reserved0: Reserved for future use */
	u32 reserved0;
	/** @flags: Info queue control flags (XE_RAS_INFO_QUEUE_FLAG_*) */
	u32 flags:8;
	/** @reserved1: Reserved for future use */
	u32 reserved1:4;
	/** @num_headers: Number of detailed counter headers at start of the data */
	u32 num_headers:5;
	/** @reserved2: Reserved for future use */
	u32 reserved2:15;
	/** @reserved3: Reserved for future use */
	u32 reserved3;
} __packed;

/**
 * struct xe_ras_info_queue_data_request - Request for a specific chunk of info queue data
 *
 * Allows the driver to request continuation of large info queue transfers
 * by specifying an offset and size within the full data set.
 */
struct xe_ras_info_queue_data_request {
	/** @offset: Byte offset of the requested data chunk */
	u32 offset;
	/** @size: Maximum size of the requested chunk in bytes */
	u32 size;
	/** @session_id: Session ID to correlate multi-chunk transfers */
	struct xe_ras_error_class session_id;
	/** @reserved: Reserved for future use */
	u32 reserved;
} __packed;

/**
 * struct xe_ras_info_queue_data_response - Generic response for commands with info queues
 *
 * Standard response format for any command that returns an info queue
 * payload. May be embedded in a command-specific response structure.
 */
struct xe_ras_info_queue_data_response {
	/** @header: Info queue metadata for this chunk */
	struct xe_ras_info_queue_header header;
	/** @data: Info queue data for this chunk */
	u8 data[XE_RAS_INFO_QUEUE_MAX_CHUNK_SIZE];
} __packed;

/**
 * struct xe_ras_dynamic_counter_hdr - Aggregate counter header entry
 *
 * When a session requests aggregate counter data, one header per matching
 * dynamic counter class is prepended to the queue data. The @counter field
 * identifies the error class, and @error_count is its error count; at most
 * XE_RAS_NUM_COUNTERS error log entries follow for it.
 */
struct xe_ras_dynamic_counter_hdr {
	/** @counter: Error class associated with this counter group */
	struct xe_ras_error_class counter;
	/** @error_count: Error count of this class */
	u32 error_count;
} __packed;

/**
 * struct xe_ras_error_log - Single error log entry following dynamic counter headers
 */
struct xe_ras_error_log {
	/** @timestamp: Timestamp when the error was recorded */
	u64 timestamp;
	/** @details: Error-specific details */
	u32 details[XE_RAS_ERROR_DWORDS_MAX];
} __packed;

/**
 * struct xe_ras_get_info_queue_request - Request for XE_SYSCTRL_CMD_GET_INFO_QUEUE
 */
struct xe_ras_get_info_queue_request {
	/** @qdata_req: Info queue request parameters */
	struct xe_ras_info_queue_data_request qdata_req;
	/** @reserved: Reserved for future use */
	u32 reserved[16];
} __packed;

/**
 * struct xe_ras_get_info_queue_response - Response for XE_SYSCTRL_CMD_GET_INFO_QUEUE
 */
struct xe_ras_get_info_queue_response {
	/** @status: Status of the retrieval operation */
	u32 status;
	/** @qdata_resp: Info queue data chunk */
	struct xe_ras_info_queue_data_response qdata_resp;
} __packed;

/**
 * struct xe_ras_get_counter_request - Request structure for get counter
 */
struct xe_ras_get_counter_request {
	/** @counter: Error counter to be queried */
	struct xe_ras_error_class counter;
	/** @reserved: Reserved for future use */
	u32 reserved;
} __packed;

/**
 * struct xe_ras_get_counter_response - Response structure for get counter
 */
struct xe_ras_get_counter_response {
	/** @counter: Error counter that was queried */
	struct xe_ras_error_class counter;
	/** @value: Current counter value */
	u32 value;
	/** @timestamp: Timestamp when counter was last updated */
	u64 timestamp;
	/** @threshold: Threshold value for the counter */
	u32 threshold;
	/** @reserved: Reserved for future use */
	u32 reserved:9;
	/** @has_info_queue: Set if info queue is available */
	u32 has_info_queue:1;
	/** @reserved1: Reserved for future use */
	u32 reserved1:22;
	/** @first: First info queue chunk, if @has_info_queue is set */
	struct xe_ras_info_queue_data_response first;
} __packed;

/**
 * struct xe_ras_clear_counter_request - Request structure for clear counter
 */
struct xe_ras_clear_counter_request {
	/** @counter: Counter class to be cleared */
	struct xe_ras_error_class counter;
	/** @reserved: Reserved for future use */
	u32 reserved;
} __packed;

/**
 * struct xe_ras_clear_counter_response - Response structure for clear counter
 */
struct xe_ras_clear_counter_response {
	/** @counter: Counter class that was cleared */
	struct xe_ras_error_class counter;
	/** @reserved: Reserved */
	u32 reserved;
	/** @timestamp: Timestamp when the counter was cleared */
	u64 timestamp;
	/** @status: Status of the clear operation */
	u32 status;
	/** @reserved1: Reserved for future use */
	u32 reserved1[3];
} __packed;

/**
 * struct xe_ras_get_threshold_request - Request structure for get threshold
 */
struct xe_ras_get_threshold_request {
	/** @counter: Counter to get threshold for */
	struct xe_ras_error_class counter;
	/** @reserved: Reserved for future use */
	u32 reserved;
} __packed;

/**
 * struct xe_ras_get_threshold_response - Response structure for get threshold
 */
struct xe_ras_get_threshold_response {
	/** @counter: Counter ID */
	struct xe_ras_error_class counter;
	/** @threshold: Current threshold of the counter */
	u32 threshold;
	/** @reserved: Reserved for future use */
	u32 reserved[4];
} __packed;

/**
 * struct xe_ras_set_threshold_request - Request structure for set threshold
 */
struct xe_ras_set_threshold_request {
	/** @counter: Counter to set threshold for */
	struct xe_ras_error_class counter;
	/** @threshold: Threshold to be set */
	u32 threshold;
	/** @reserved: Reserved for future use */
	u32 reserved;
} __packed;

/**
 * struct xe_ras_set_threshold_response - Response structure for set threshold
 */
struct xe_ras_set_threshold_response {
	/** @counter: Counter ID */
	struct xe_ras_error_class counter;
	/** @reserved: Reserved */
	u32 reserved;
	/** @threshold: Updated threshold */
	u32 threshold;
	/** @status: Operation status */
	u32 status;
	/** @reserved1: Reserved for future use */
	u32 reserved1[2];
} __packed;

/**
 * struct xe_ras_error_array - Details of the error types
 */
struct xe_ras_error_array {
	/** @value: Counter value of the detailed error */
	u32 value;
	/** @counter: Error counter */
	struct xe_ras_error_class counter;
	/** @timestamp: Timestamp */
	u64 timestamp;
	/** @details: Error details specific to the counter */
	u32 details[XE_RAS_NUM_COUNTERS];
} __packed;

/**
 * struct xe_ras_get_soc_error - Response from get soc error command
 */
struct xe_ras_get_soc_error {
	/** @num_errors: Number of errors reported in this response */
	u8 num_errors;
	/** @additional_errors: Indicates if the errors are pending */
	u8 additional_errors;
	/** @arr: Array of up to 3 errors */
	struct xe_ras_error_array arr[XE_RAS_NUM_ERROR_ARR];
} __packed;

/**
 * struct xe_ras_compute_error - Error details of Core Compute error
 */
struct xe_ras_compute_error {
	/** @log_header: Error Source and type */
	u32 log_header;
	/** @reserved: Reserved */
	u32 reserved[15];
} __packed;

/**
 * struct xe_ras_soc_error_source - Source of SoC error
 */
struct xe_ras_soc_error_source {
	/** @csc: CSC */
	u32 csc:1;
	/** @ieh: IEH (Integrated Error Handler) */
	u32 ieh:1;
	/** @reserved: Reserved for future use */
	u32 reserved:30;
} __packed;

/**
 * struct xe_ras_soc_error - Error details of SoC internal error
 */
struct xe_ras_soc_error {
	/** @source: Error source */
	struct xe_ras_soc_error_source source;
	/** @details: Error details specific to the error source */
	u32 details[15];
} __packed;

/**
 * struct xe_ras_csc_error - CSC error details
 */
struct xe_ras_csc_error {
	/** @reserved: Reserved for future use */
	u32 reserved;
	/** @hec_fw_error: CSC firmware error */
	u32 hec_fw_error;
} __packed;

/**
 * struct xe_ras_ieh_error - IEH (Integrated Error Handler) error details
 */
struct xe_ras_ieh_error {
	/** @reserved: Reserved for future use */
	u32 reserved;
	/** @global_error_status: Global error status */
	u32 global_error_status;
	/** @reserved1: Reserved for future use */
	u32 reserved1[2];
	/** @info: Additional information */
	u32 info[10];
} __packed;

/**
 * struct xe_ras_memory_error - Device memory error details
 */
struct xe_ras_memory_error {
	/** @category: Device memory error category */
	u8 category;
	/** @reserved: Reserved for future use */
	u8 reserved[7];
	/** @reserved1: Reserved for future use */
	u64 reserved1;
	/** @sw_address: Software address where error occurred */
	u64 sw_address;
	/** @reserved2: Reserved for future use */
	u32 reserved2[10];
} __packed;

/**
 * struct xe_ras_page_offline_request - Request for page offline command
 */
struct xe_ras_page_offline_request {
	/** @page_address: Page address (4KB aligned) */
	u64 page_address;
	/** @action: Action to be performed, see &enum xe_ras_page_action */
	u32 action;
	/** @reserved: Reserved for future use */
	u32 reserved;
} __packed;

/**
 * struct xe_ras_page_offline_response - Response from page offline command
 */
struct xe_ras_page_offline_response {
	/** @status: Status of the page offline request */
	u32 status;
	/** @reserved: Reserved for future use */
	u32 reserved;
} __packed;

/**
 * struct xe_ras_offline_common - Common structure for offline list and queue
 */
struct xe_ras_offline_common {
	/** @total_pages: Total number of queued pages */
	u32 total_pages;
	/** @pages_returned: Number of pages returned in this response */
	u32 pages_returned;
	/** @page_addresses: Array of page addresses (4KB aligned) */
	u64 page_addresses[XE_RAS_NUM_PAGES];
	/** @additional_data: Indicates if more data is available */
	u8 additional_data;
	/** @reserved: Reserved for future use */
	u8 reserved[3];
} __packed;

/**
 * struct xe_ras_offline_list_request - Request for get offline list command
 */
struct xe_ras_offline_list_request {
	/** @index: Zero-based index into the offline page list */
	u32 index;
} __packed;

/**
 * struct xe_ras_offline_list_response - Response from get offline list command
 */
struct xe_ras_offline_list_response {
	/** @max_entries: Total no of pages that can be stored in flash */
	u32 max_entries;
	/** @common: Common offline page information */
	struct xe_ras_offline_common common;
} __packed;

/**
 * struct xe_ras_get_health_request - Request structure for obtaining gpu health
 */
struct xe_ras_get_health_request {
	/** @reserved: Reserved for future use. */
	u32 reserved[2];
} __packed;

/**
 * struct xe_ras_get_health_response - Response structure for obtaining gpu health
 */
struct xe_ras_get_health_response {
	/** @health: gpu health value */
	u8 health;
	/** @reserved: Reserved for future use */
	u8 reserved[3];
} __packed;

/**
 * struct xe_ras_set_health_request - Request structure for setting gpu health
 */
struct xe_ras_set_health_request {
	/** @health: gpu health value */
	u8 health;
	/** @reserved: Reserved for future use */
	u8 reserved[3];
} __packed;

/**
 * struct xe_ras_set_health_response - Response structure for setting gpu health
 */
struct xe_ras_set_health_response {
	/** @status: Status of set health operation */
	u32 status;
	/** @health: Resulting gpu health value */
	u8 health;
	/** @reserved: Reserved for future use */
	u8 reserved[3];
	/** @reserved1: Reserved for future use */
	u32 reserved1[2];
} __packed;

/* Device structures */

/**
 * struct xe_ras_state - RAS device and firmware state
 */
struct xe_ras_state {
	/** @aer_internal_error: true if an uncorrectable internal error was reported via AER */
	bool aer_internal_error;
	/** @enable_vram_page_offline: cached configfs policy, immutable after init */
	bool enable_vram_page_offline;
	/** @max_pages: Total number of pages that can be stored by firmware */
	u32 max_pages;
	/** @offlined_pages: XArray of pages offlined by firmware */
	struct xarray offlined_pages;
};
#endif
