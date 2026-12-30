/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Copyright 2023 NXP.
 */

#undef TRACE_SYSTEM
#define TRACE_SYSTEM dw_edma

#if !defined(__LINUX_DW_EDMA_TRACE) || defined(TRACE_HEADER_MULTI_READ)
#define __LINUX_DW_EDMA_TRACE

#include <linux/types.h>
#include <linux/tracepoint.h>

DECLARE_EVENT_CLASS(dw_edma_desc_info,
	TP_PROTO(struct dw_edma_desc *desc),
	TP_ARGS(desc),
	TP_STRUCT__entry(
		__field(size_t, nburst)
		__field(size_t, start_burst)
		__field(dma_cookie_t, cookie)
		__field(u32, id)
		__field(u8, dir)
	),
	TP_fast_assign(
		__entry->nburst = desc->nburst;
		__entry->start_burst = desc->start_burst;
		__entry->id = desc->chan->id;
		__entry->dir = desc->chan->dir;
		__entry->cookie = desc->vd.tx.cookie;
	),
	TP_printk("chan %u%c desc %d nburst %zu start_burst %zu",
		__entry->id,
		__entry->dir ? 'R' : 'W',
		__entry->cookie,
		__entry->nburst,
		__entry->start_burst)
);

DEFINE_EVENT(dw_edma_desc_info, dw_edma_append_desc,
	TP_PROTO(struct dw_edma_desc *desc),
	TP_ARGS(desc)
);

DEFINE_EVENT(dw_edma_desc_info, dw_edma_complete_desc,
	TP_PROTO(struct dw_edma_desc *desc),
	TP_ARGS(desc)
);

TRACE_EVENT(dw_edma_doorbell,
	TP_PROTO(struct dw_edma_chan *chan),
	TP_ARGS(chan),
	TP_STRUCT__entry(
		__field(u32, id)
		__field(u8, dir)
		__field(u32, done)
		__field(u32, head)
	),
	TP_fast_assign(
		__entry->id = chan->id;
		__entry->dir = chan->dir;
		__entry->done = chan->ll_done;
		__entry->head = chan->ll_head;
	),
	TP_printk("chan %u%c done %u head %u",
		__entry->id,
		__entry->dir ? 'R' : 'W',
		__entry->done,
		__entry->head)
);

TRACE_EVENT(dw_edma_fill_ll,
	TP_PROTO(struct dw_edma_chan *chan, u32 idx, dma_cookie_t cookie, u64 src,
		 u64 dest, u32 sz, bool flag),
	TP_ARGS(chan, idx, cookie, src, dest, sz, flag),
	TP_STRUCT__entry(
		__field(u32, idx)
		__field(u64, src)
		__field(u64, dest)
		__field(u32, sz)
		__field(u32, id)
		__field(dma_cookie_t, cookie)
		__field(bool, flag)
		__field(u8, dir)
	),
	TP_fast_assign(
		__entry->idx = idx;
		__entry->src = src;
		__entry->dest = dest;
		__entry->sz = sz;
		__entry->id = chan->id;
		__entry->dir = chan->dir;
		__entry->cookie = cookie;
		__entry->flag = flag;
	),
	TP_printk("chan %u%c %d [%u] %c src: %08llx dest: %08llx sz: %04x",
		__entry->id,
		__entry->dir ? 'R' : 'W',
		__entry->cookie,
		__entry->idx,
		__entry->flag ? 'C' : 'c',
		__entry->src,
		__entry->dest,
		__entry->sz)
);

#endif

/* This part must be outside the header guard. */

#undef TRACE_INCLUDE_PATH
#define TRACE_INCLUDE_PATH .

#undef TRACE_INCLUDE_FILE
#define TRACE_INCLUDE_FILE dw-edma-trace

#include <trace/define_trace.h>
