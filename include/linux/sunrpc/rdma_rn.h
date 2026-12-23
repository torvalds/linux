/* SPDX-License-Identifier: GPL-2.0 */
/*
 * * Copyright (c) 2024, Oracle and/or its affiliates.
 */

#ifndef _LINUX_SUNRPC_RDMA_RN_H
#define _LINUX_SUNRPC_RDMA_RN_H

#include <rdma/ib_verbs.h>

/**
 * struct rpcrdma_notification_release - cleanup after a removal callback
 * @release: optional cleanup to invoke outside the device mutex
 * @data: independently owned argument passed to @release
 *
 * Initialized to zero before rn_done(). The callback may pass an independent
 * reference to @release, which runs after the device mutex is dropped. The
 * hook owns that reference and may drop it on its last use of @data, even if
 * that frees the object before the hook returns. Neither @release nor @data
 * may depend on the notification remaining registered or its owner staying
 * alive beyond the lifetime guaranteed by the reference.
 */
struct rpcrdma_notification_release {
	void			(*release)(void *data);
	void			*data;
};

/**
 * struct rpcrdma_notification - request removal notification
 * @rn_done: device removal callback
 * @rn_index: index of this notification in the device's XArray
 */
struct rpcrdma_notification {
	void			(*rn_done)(struct rpcrdma_notification *rn,
					   struct rpcrdma_notification_release *release);
	u32			rn_index;
};

int rpcrdma_rn_register(struct ib_device *device,
			struct rpcrdma_notification *rn,
			void (*done)(struct rpcrdma_notification *rn,
				     struct rpcrdma_notification_release *release));
void rpcrdma_rn_unregister(struct ib_device *device,
			   struct rpcrdma_notification *rn);
int rpcrdma_ib_client_register(void);
void rpcrdma_ib_client_unregister(void);

#endif /* _LINUX_SUNRPC_RDMA_RN_H */
