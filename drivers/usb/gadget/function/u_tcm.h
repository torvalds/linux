/* SPDX-License-Identifier: GPL-2.0 */
/*
 * u_tcm.h
 *
 * Utility definitions for the tcm function
 *
 * Copyright (c) 2015 Samsung Electronics Co., Ltd.
 *		http://www.samsung.com
 *
 * Author: Andrzej Pietrasiewicz <andrzej.p@xxxxxxxxxxx>
 */

#ifndef U_TCM_H
#define U_TCM_H

#include <linux/usb/composite.h>

struct usbg_tpg;

/**
 * @dep_lock: protects @can_attach.
 * @ready: true once the function instance has been given a name.
 * @can_attach: true a function can be bound to gadget
 * @tpg: target portal group associated with this function instance. Set
 * when the TPG is created, before it can be enabled, and cleared after it
 * has been detached, so it never changes while the function is bound.
 *
 */
struct f_tcm_opts {
	struct usb_function_instance	func_inst;
	struct usbg_tpg			*tpg;
	struct mutex			dep_lock;
	bool				ready;
	bool				can_attach;
};

#endif /* U_TCM_H */
