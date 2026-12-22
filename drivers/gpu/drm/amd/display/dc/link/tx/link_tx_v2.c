/* SPDX-License-Identifier: MIT */
/*
 * Copyright 2026 Advanced Micro Devices, Inc.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE COPYRIGHT HOLDER(S) OR AUTHOR(S) BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 *
 * Authors: AMD
 *
 */

#include "dc/link/tx/link_tx_v2.h"

static void link_tx_v2_ctx_destroy(struct link_tx_v2_ctx *ctx)
{
	if (!ctx)
		return;

	kfree(ctx);
}

static struct link_tx_v2_ctx *link_tx_v2_ctx_create(void)
{
	struct link_tx_v2_ctx *ctx = kzalloc_obj(*ctx);

	if (!ctx)
		return NULL;

	*ctx = (struct link_tx_v2_ctx){
		.dummy = 0,
	};

	return ctx;
}

static void link_tx_destroy_v2(struct link_tx *tx)
{
	if (!tx)
		return;

	link_tx_v2_ctx_destroy(tx->ctx);
	kfree(tx);
}

static const struct link_tx_funcs link_tx_funcs_v2 = {
	.destroy = link_tx_destroy_v2,
};

struct link_tx *link_tx_create_v2(struct dc_link *link)
{
	struct link_tx *tx = kzalloc_obj(*tx);

	if (!tx)
		return NULL;

	*tx = (struct link_tx){
		.funcs = &link_tx_funcs_v2,
		.link = link,
		.ctx = link_tx_v2_ctx_create(),
	};

	if (!tx->ctx) {
		link_tx_destroy_v2(tx);
		return NULL;
	}

	return tx;
}
