/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright 2025-2026 Google LLC
 */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM goog_mba

#if !defined(_GOOG_MBA_TRACE_H) || defined(TRACE_HEADER_MULTI_READ)
#define _GOOG_MBA_TRACE_H

#include <linux/string.h>
#include <linux/tracepoint.h>
#include <linux/types.h>

TRACE_EVENT(goog_mba_txdone,

	TP_PROTO(const char *name, unsigned int reqs_completed,
		 unsigned int outstanding_msgs, const u16 *chans),

	TP_ARGS(name, reqs_completed, outstanding_msgs, chans),

	TP_STRUCT__entry(
		__field(unsigned int, reqs_completed)
		__field(unsigned int, outstanding_msgs)
		__dynamic_array(u16, chans, reqs_completed)
		__string(name, name)
	),

	TP_fast_assign(
		__entry->reqs_completed = reqs_completed;
		__entry->outstanding_msgs = outstanding_msgs;
		if (reqs_completed)
			memcpy(__get_dynamic_array(chans), chans,
			       reqs_completed * sizeof(u16));
		__assign_str(name);
	),

	TP_printk("%s: reqs_completed=%u outstanding_msgs=%u chans=%s",
		  __get_str(name), __entry->reqs_completed,
		  __entry->outstanding_msgs,
		  __print_array(__get_dynamic_array(chans),
				__entry->reqs_completed, sizeof(u16)))
);

TRACE_EVENT(goog_mba_send_data,

	TP_PROTO(const char *name, unsigned int chan_idx, unsigned int tx_idx,
		 bool is_init, const u32 *payload, unsigned int payload_words),

	TP_ARGS(name, chan_idx, tx_idx, is_init, payload, payload_words),

	TP_STRUCT__entry(
		__field(unsigned int, chan_idx)
		__field(unsigned int, tx_idx)
		__field(unsigned int, payload_words)
		__field(bool, is_init)
		__dynamic_array(u32, payload, payload_words)
		__string(name, name)
	),

	TP_fast_assign(
		__entry->chan_idx = chan_idx;
		__entry->tx_idx = tx_idx;
		__entry->payload_words = payload_words;
		__entry->is_init = is_init;
		if (payload_words)
			memcpy(__get_dynamic_array(payload), payload,
			       payload_words * sizeof(u32));
		__assign_str(name);
	),

	TP_printk("%s: chan=%u tx_idx=%u init=%u data=%s",
		  __get_str(name), __entry->chan_idx, __entry->tx_idx,
		  __entry->is_init,
		  __print_array(__get_dynamic_array(payload),
				__entry->payload_words, sizeof(u32)))
);

TRACE_EVENT(goog_mba_rx,

	TP_PROTO(const char *name, unsigned int rx_idx, const u32 *payload,
		 unsigned int payload_words),

	TP_ARGS(name, rx_idx, payload, payload_words),

	TP_STRUCT__entry(
		__field(unsigned int, rx_idx)
		__field(unsigned int, payload_words)
		__dynamic_array(u32, payload, payload_words)
		__string(name, name)
	),

	TP_fast_assign(
		__entry->rx_idx = rx_idx;
		__entry->payload_words = payload_words;
		if (payload_words)
			memcpy(__get_dynamic_array(payload), payload,
			       payload_words * sizeof(u32));
		__assign_str(name);
	),

	TP_printk("%s: rx_idx=%u data=%s",
		  __get_str(name), __entry->rx_idx,
		  __print_array(__get_dynamic_array(payload),
				__entry->payload_words, sizeof(u32)))
);

#endif /* _GOOG_MBA_TRACE_H */

/* This part must be outside protection */
#undef TRACE_INCLUDE_PATH
#define TRACE_INCLUDE_PATH .
#undef TRACE_INCLUDE_FILE
#define TRACE_INCLUDE_FILE goog-mba-trace
#include <trace/define_trace.h>
