/* SPDX-License-Identifier: MIT
 *
 * Copyright (c) 2025, NVIDIA CORPORATION. All rights reserved.
 */
#ifndef __gh100_pri_nv_xal_ep_h__
#define __gh100_pri_nv_xal_ep_h__

#define NV_XAL_EP_UFLUSH_FB_FLUSH                                              0x0010f800
#define NV_XAL_EP_UFLUSH_FB_FLUSH_TOKEN                                              30:0
#define NV_XAL_EP_UFLUSH_FB_FLUSH_COMPLETED                                    0x0010f804
#define NV_XAL_EP_UFLUSH_FB_FLUSH_COMPLETED_TOKEN                                    30:0
#define NV_XAL_EP_UFLUSH_FB_FLUSH_COMPLETED_STATUS                                  31:31
#define NV_XAL_EP_UFLUSH_FB_FLUSH_COMPLETED_STATUS_IDLE                               0x0
#define NV_XAL_EP_UFLUSH_FB_FLUSH_COMPLETED_STATUS_BUSY                               0x1
#define NV_XAL_EP_MEMOP_MAX_OUTSTANDING                                               140

#define NV_XAL_EP_BAR0_WINDOW_BASE_SHIFT                                         0x000010
#define NV_XAL_EP_BAR0_WINDOW_BASE                                                   21:0
#define NV_XAL_EP_BAR0_WINDOW                                                  0x0010fd40

#endif // __gh100_pri_nv_xal_ep_h__

