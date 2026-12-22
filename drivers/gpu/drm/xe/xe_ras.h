/* SPDX-License-Identifier: MIT */
/*
 * Copyright © 2026 Intel Corporation
 */

#ifndef _XE_RAS_H_
#define _XE_RAS_H_

#include <linux/types.h>

#include "xe_ras_types.h"

struct xe_device;
struct xe_sysctrl_event_response;

void xe_ras_counter_threshold_crossed(struct xe_device *xe,
				      struct xe_sysctrl_event_response *response);
int xe_ras_get_counter(struct xe_device *xe, u8 severity, u8 component, u32 *value);
int xe_ras_clear_counter(struct xe_device *xe, u8 severity, u8 component);
int xe_ras_get_threshold(struct xe_device *xe, u8 severity, u8 component, u32 *threshold);
int xe_ras_set_threshold(struct xe_device *xe, u8 severity, u8 component, u32 threshold);
int xe_ras_init(struct xe_device *xe);
enum xe_ras_recovery_action xe_ras_process_errors(struct xe_device *xe);
bool xe_ras_get_enable_vram_page_offline(struct xe_device *xe);
u32 xe_ras_get_max_pages(struct xe_device *xe);
int xe_ras_get_counter_response(struct xe_device *xe, const struct xe_ras_error_class *counter,
				struct xe_ras_get_counter_response *response);
u32 xe_ras_get_info_queue_size(struct xe_device *xe,
			       const struct xe_ras_get_counter_response *response);
u32 xe_ras_drain_info_queue(struct xe_device *xe,
			    const struct xe_ras_get_counter_response *response,
			    u8 *dest_buf, u32 dest_size);
bool xe_ras_is_aer_internal_error(struct xe_device *xe);
void xe_ras_set_aer_internal_error(struct xe_device *xe);
#endif
