/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Google MailBox Array (MBA) Mailbox Message
 *
 * Copyright 2025-2026 Google LLC
 *
 * A goog-mba controller exposes individual mailboxes from a Google MailBox
 * Array (MBA) IP block. Each mailbox sub-node in Device Tree uses
 * #mbox-cells = <0> and operates in one of three modes depending on its DT
 * properties:
 *
 * 1. Non-queued ("simple") mode (default, optionally with
 *    google,rx-payload-words):
 *    Exposes a single mailbox channel supporting variable-size TX payloads up
 *    to the hardware buffer size (or NULL / 0-word payloads for doorbell-only
 *    signals), fixed-size RX payloads (0 words for doorbell-only), or
 *    half-duplex TX/RX. Only one TX message can be in flight at a time.
 *
 * 2. Queued RX mode (google,rx-queue-payload-words):
 *    Exposes a single receive-only channel backed by a hardware circular queue
 *    of fixed-size slots. TX is not supported (send_data() returns
 *    -EOPNOTSUPP; see "Refused messages" below). Incoming messages are
 *    delivered via rx_callback().
 *
 * 3. Queued TX mode (google,tx-queue-payload-words):
 *    Exposes one virtual channel per hardware queue slot while still using
 *    #mbox-cells = <0>. Clients request channels repeatedly with
 *    mbox_request_channel() until -EBUSY to claim the full queue depth and
 *    keep multiple TX messages in flight concurrently. Every TX message must
 *    have payload_words equal to google,tx-queue-payload-words. Because the
 *    hardware only reports the count of unacknowledged messages, the remote
 *    processor must consume and acknowledge queued TX messages in FIFO order;
 *    the controller completes the oldest virtual channels in submission order.
 *    A special initialization handshake message (init = true) may be sent to
 *    reset the queue index to 0 when no other TX messages are in flight.
 *
 * Refused messages: a message the driver cannot accept (TX on an RX queue,
 * init misuse, wrong payload size, or missing payload) is a client bug. The
 * refusal is not reported through mbox_send_message() or tx_done(): the
 * mailbox core keeps the message queued on the channel (timing out with
 * -ETIME on blocking sends) and may still transmit it on a later retry.
 */

#ifndef _LINUX_MAILBOX_GOOG_MBA_MESSAGE_H_
#define _LINUX_MAILBOX_GOOG_MBA_MESSAGE_H_

#include <linux/types.h>

/**
 * struct goog_mba_tx_msg - Transmit message passed to mbox_send_message()
 * @payload: The contents of the message to send.
 * @payload_words: The number of 32-bit words in the payload.
 * @init: Send as a queue initialization message. For a TX queue mailbox, the
 *	  driver writes the message at the start of the queue (index 0) and
 *	  leaves the queue index at 0 afterward so the next regular message
 *	  also starts at index 0. Callers must ensure no other TX messages are
 *	  in flight when sending an init message and must wait for its TX
 *	  completion before sending regular messages; violating either ordering
 *	  requirement triggers a one-time kernel warning and returns -EBUSY
 *	  from send_data(). Setting @init on a non-queued mailbox is rejected
 *	  by send_data() with -EINVAL. See "Refused messages" in the file
 *	  overview.
 *
 * Passed as the @mssg pointer to mbox_send_message() for a goog-mba mailbox.
 * Clients sending a 0-word doorbell-only message on a non-queued mailbox may
 * pass NULL instead.
 *
 * Lifetime: Both this struct and its @payload buffer must remain valid until
 * the mailbox core completes the transmission (i.e. until tx_done() is called
 * or a blocking mbox_send_message() returns), because the mailbox core may
 * queue the pointer and defer invoking send_data().
 */
struct goog_mba_tx_msg {
	const u32 *payload;
	u16 payload_words;
	bool init;
};

/**
 * struct goog_mba_rx_msg - Receive message passed to client rx_callback()
 * @payload: The contents of the message received (NULL when @payload_words is
 *	     0).
 * @payload_words: The number of 32-bit words in the payload.
 * @reset_queue: Reset the RX queue index to 0 after this message. Initialized
 *		 to false by the mailbox driver before invoking rx_callback().
 *		 For an RX queue mailbox, the client may set this to true if
 *		 the received message indicates that the remote side reset its
 *		 queue without advancing its queue index, telling the driver to
 *		 reset its RX index to 0 instead of advancing it.
 *
 * Passed as the @mssg pointer to the client's rx_callback() when a message
 * is received on a goog-mba mailbox.
 *
 * Lifetime and context: Both this struct and its @payload buffer are only
 * valid for the duration of rx_callback(), which runs in atomic (hard-IRQ)
 * context. Clients that need the message data after returning must copy it.
 */
struct goog_mba_rx_msg {
	const u32 *payload;
	u16 payload_words;
	bool reset_queue;
};

#endif /* _LINUX_MAILBOX_GOOG_MBA_MESSAGE_H_ */
