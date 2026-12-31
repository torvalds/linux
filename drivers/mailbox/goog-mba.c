// SPDX-License-Identifier: GPL-2.0-only
/*
 * Google MailBox Array (MBA) Driver
 *
 * Copyright 2025-2026 Google LLC
 */

#include <linux/align.h>
#include <linux/bitops.h>
#include <linux/bits.h>
#include <linux/cleanup.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/ioport.h>
#include <linux/limits.h>
#include <linux/mailbox_controller.h>
#include <linux/mailbox/goog-mba-message.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_irq.h>
#include <linux/overflow.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/time64.h>
#include <linux/types.h>

#define CREATE_TRACE_POINTS
#include "goog-mba-trace.h"

#define GOOG_MBA_CLIENT_IRQ_TRIG		0x0
#define GOOG_MBA_SET_HOST_IRQ			BIT(0)

#define GOOG_MBA_CLIENT_IRQ_CONFIG		0x4
#define GOOG_MBA_ENABLE_HOST_AUTO_ACK		BIT(8)
/* Hardware docs refer to these as "mask" bits, with 1 = interrupt enabled. */
#define GOOG_MBA_CLIENT_IRQ_EN_MSG_INT		BIT(16)
#define GOOG_MBA_CLIENT_IRQ_EN_ACK_INT		BIT(24)

#define GOOG_MBA_CLIENT_IRQ_STATUS		0x8
#define GOOG_MBA_CLIENT_IRQ_STATUS_MSG_INT	BIT(0)
#define GOOG_MBA_CLIENT_IRQ_STATUS_ACK_INT	BIT(8)

#define GOOG_MBA_CLIENT_OUTSTANDING_MSG		0x10

#define GOOG_MBA_GLOBAL_NUM_MSG_REG_BASE	0x10
#define GOOG_MBA_GLOBAL_NUM_MSG_REG(x)		\
	(GOOG_MBA_GLOBAL_NUM_MSG_REG_BASE + ((x) * sizeof(u32)))

#define GOOG_MBA_CLIENT_REG_STRIDE		0x1000

#define GOOG_MBA_MSG_REG(i)			(0x100 + (i) * sizeof(u32))

#define GOOG_MBA_MAX_MSG_WORDS			256
#define GOOG_MBA_CHAN_NONE			U16_MAX

#define GOOG_MBA_TX_SHUTDOWN_POLL_US		10
#define GOOG_MBA_TX_SHUTDOWN_TIMEOUT_US		(100 * USEC_PER_MSEC)

enum goog_mba_mode {
	GOOG_MBA_MODE_SIMPLE,
	GOOG_MBA_MODE_RX_QUEUE,
	GOOG_MBA_MODE_TX_QUEUE,
};

/**
 * struct goog_mba_conv - Parsed hardware and protocol convention for a mailbox
 * @mode: Operating mode selected from DT properties.
 * @msg_buffer_words: Number of 32-bit words present in hardware.
 * @rx_payload_words: Number of 32-bit words in each RX message (0 for
 *		      doorbell-only or TX-only).
 * @tx_payload_words: Number of 32-bit words in each TX queue message (0 for
 *		      non-TX-queue modes).
 */
struct goog_mba_conv {
	enum goog_mba_mode mode;
	unsigned int msg_buffer_words;
	unsigned int rx_payload_words;
	unsigned int tx_payload_words;
};

/**
 * struct goog_mba_txq - TX queue state (TX queue mode only)
 * @fifo: Circular FIFO of channel indices with outstanding TX messages
 *	  (sized to num_chans; GOOG_MBA_CHAN_NONE marks a shut-down channel).
 * @done: Staging array for completed channel indices popped from @fifo in the
 *	  TX ISR (sized to num_chans; owned exclusively by the TX ISR).
 * @wr_idx: Write index into @fifo for the next TX message.
 * @rd_idx: Read index into @fifo for the next TX completion.
 * @slot_idx: Word index into the hardware message buffer for the next TX
 *	      message (0 to msg_buffer_words - 1).
 * @outstanding: Number of TX messages written by software and not yet acked.
 * @init_in_flight: True while a TX queue init message is in flight.
 */
struct goog_mba_txq {
	u16 *fifo;
	u16 *done;
	unsigned int wr_idx;
	unsigned int rd_idx;
	unsigned int slot_idx;
	unsigned int outstanding;
	bool init_in_flight;
};

/**
 * struct goog_mba_info - Per-device state for a Google MailBox Array (MBA)
 * @dev: Pointer to the platform device.
 * @global_iomem: Mapped global register region.
 * @global_size: Size in bytes of the global register region.
 */
struct goog_mba_info {
	struct device *dev;
	void __iomem *global_iomem;
	resource_size_t global_size;
};

struct goog_mba_mode_desc;

/**
 * struct goog_mbox_info - Per-mailbox state for a single mailbox in an MBA
 * @mbox: Mailbox controller structure.
 * @mba: Pointer to the mailbox array containing this mailbox.
 * @name: Per-mailbox identifier ("<dev>:<of_node>") for IRQ and traces.
 * @iomem: Mapped client register region for this mailbox.
 * @irq: Linux IRQ number for this mailbox.
 * @conv: Immutable hardware and DT convention parameters.
 * @desc: Mode descriptor (ops, ISR, setup hook, IRQ configuration).
 * @startup_lock: Serializes startup/shutdown transitions (TX queue mode).
 * @active_chans: Number of active channels (protected by @startup_lock).
 * @lock: Serializes TX submission, @active_chan_mask, and @txq state.
 * @active_chan_mask: Bitmap of started channels, indexed by offset in @chans
 *		      (protected by @lock; TX queue mode).
 * @txq: TX circular queue state (protected by @lock; TX queue mode).
 * @rx_idx: Word index into the hardware message buffer for the next RX message
 *	    (RX queue mode; accessed in ISR or while IRQ is disabled).
 * @rx_buffer: Local buffer for copying RX payloads before acking hardware
 *	       (sized to @conv.rx_payload_words words).
 * @num_chans: Number of channels in @chans (1 for simple/RX queue mode, or
 *	       msg_buffer_words / tx_payload_words for TX queue mode).
 * @chans: Mailbox channels for this mailbox.
 */
struct goog_mbox_info {
	/* Owned by mailbox core after registration */
	struct mbox_controller mbox;

	/* Immutable after init */
	struct goog_mba_info *mba;
	const char *name;
	void __iomem *iomem;
	int irq;
	struct goog_mba_conv conv;
	const struct goog_mba_mode_desc *desc;

	/* Protected by startup_lock (TX queue mode) */
	struct mutex startup_lock;
	unsigned int active_chans;

	/* Protected by lock (TX queue mode) */
	spinlock_t lock;
	DECLARE_BITMAP(active_chan_mask, GOOG_MBA_MAX_MSG_WORDS);
	struct goog_mba_txq txq;

	/* Owned by RX ISR (or startup while IRQ is disabled) */
	unsigned int rx_idx;
	u32 *rx_buffer;

	/* Immutable count; chans[] owned by mailbox core; must be last */
	unsigned int num_chans;
	struct mbox_chan chans[] __counted_by(num_chans);
};

/**
 * struct goog_mba_mode_desc - Per-mode callbacks and IRQ settings
 * @ops: Mailbox channel operations for this mode.
 * @isr: Interrupt handler for this mode.
 * @setup: Mode-specific allocation and controller setup hook.
 * @irq_config: Value written to CLIENT_IRQ_CONFIG on startup.
 * @irq_status_mask: CLIENT_IRQ_STATUS bits handled in this mode.
 */
struct goog_mba_mode_desc {
	const struct mbox_chan_ops *ops;
	irq_handler_t isr;
	int (*setup)(struct goog_mbox_info *goog_mbox);
	u32 irq_config;
	u32 irq_status_mask;
};

/**
 * goog_mba_single_chan_shutdown() - Mailbox shutdown op for single-channel modes.
 * @chan: The Linux mbox_chan structure associated with the mailbox.
 */
static void goog_mba_single_chan_shutdown(struct mbox_chan *chan)
{
	struct goog_mbox_info *goog_mbox = chan->con_priv;

	disable_irq(goog_mbox->irq);
	writel(0x0, goog_mbox->iomem + GOOG_MBA_CLIENT_IRQ_CONFIG);
}

/**
 * goog_mba_rx_buf_setup() - Allocate local RX buffer if RX payloads are used.
 * @goog_mbox: The mailbox info.
 *
 * Return: 0 on success, or -ENOMEM on allocation failure.
 */
static int goog_mba_rx_buf_setup(struct goog_mbox_info *goog_mbox)
{
	unsigned int rx_words = goog_mbox->conv.rx_payload_words;

	if (!rx_words)
		return 0;

	goog_mbox->rx_buffer = devm_kcalloc(goog_mbox->mba->dev, rx_words,
					    sizeof(*goog_mbox->rx_buffer),
					    GFP_KERNEL);
	if (!goog_mbox->rx_buffer)
		return -ENOMEM;

	return 0;
}

/* Simple (non-queued) mode */

/**
 * goog_mba_simple_isr() - Interrupt routine for simple (non-queued) mode.
 * @irq: The IRQ number.
 * @data: Data passed when registering (the goog_mbox_info for this IRQ).
 *
 * Return: IRQ_HANDLED if an interrupt was handled; IRQ_NONE otherwise.
 */
static irqreturn_t goog_mba_simple_isr(int irq, void *data)
{
	struct goog_mbox_info *goog_mbox = data;
	unsigned int rx_words = goog_mbox->conv.rx_payload_words;
	struct goog_mba_rx_msg msg = {
		.payload = goog_mbox->rx_buffer,
		.payload_words = rx_words,
	};
	u32 irq_status;

	irq_status = readl(goog_mbox->iomem + GOOG_MBA_CLIENT_IRQ_STATUS) &
		     goog_mbox->desc->irq_status_mask;
	if (!irq_status)
		return IRQ_NONE;

	/*
	 * Copy any unread RX payload out of shared memory and ack MSG_INT
	 * before calling mbox_chan_txdone(), so a client that submits a new TX
	 * from tx_done() cannot overwrite unread RX data. Still deliver TX
	 * completion before rx_callback() so half-duplex request/response
	 * clients see tx_done() before the remote's response arrives on the
	 * same channel.
	 */
	if (irq_status & GOOG_MBA_CLIENT_IRQ_STATUS_MSG_INT) {
		if (rx_words)
			__ioread32_copy(goog_mbox->rx_buffer,
					goog_mbox->iomem + GOOG_MBA_MSG_REG(0),
					rx_words);
		writel(GOOG_MBA_CLIENT_IRQ_STATUS_MSG_INT,
		       goog_mbox->iomem + GOOG_MBA_CLIENT_IRQ_STATUS);
	}

	if (irq_status & GOOG_MBA_CLIENT_IRQ_STATUS_ACK_INT) {
		static const u16 chan0;

		writel(GOOG_MBA_CLIENT_IRQ_STATUS_ACK_INT,
		       goog_mbox->iomem + GOOG_MBA_CLIENT_IRQ_STATUS);
		trace_goog_mba_txdone(goog_mbox->name, 1, 0, &chan0);
		mbox_chan_txdone(&goog_mbox->chans[0], 0);
	}

	if (irq_status & GOOG_MBA_CLIENT_IRQ_STATUS_MSG_INT) {
		trace_goog_mba_rx(goog_mbox->name, 0, goog_mbox->rx_buffer,
				  rx_words);
		mbox_chan_received_data(&goog_mbox->chans[0], &msg);
	}

	return IRQ_HANDLED;
}

/**
 * goog_mba_simple_send_data() - Mailbox send_data op for simple mode.
 * @chan: The Linux mbox_chan structure associated with the mailbox.
 * @msg: The mailbox message, expected to be of type struct goog_mba_tx_msg.
 *	 If NULL, a 0-word doorbell-only message is sent.
 *
 * Return: 0 if the data was sent, or a negative error code on failure.
 */
static int goog_mba_simple_send_data(struct mbox_chan *chan, void *msg)
{
	struct goog_mbox_info *goog_mbox = chan->con_priv;
	struct device *dev = goog_mbox->mba->dev;
	unsigned int payload_words = 0;
	const u32 *payload = NULL;

	if (msg) {
		const struct goog_mba_tx_msg *mba_msg = msg;

		if (mba_msg->init) {
			dev_err_ratelimited(dev, "%pfwP: Init flag is only valid in TX queue mode\n",
					    goog_mbox->mbox.fwnode);
			return -EINVAL;
		}
		payload_words = mba_msg->payload_words;
		payload = mba_msg->payload;
	}

	if (payload_words && !payload) {
		dev_err_ratelimited(dev, "%pfwP: Missing payload for %u words\n",
				    goog_mbox->mbox.fwnode, payload_words);
		return -EINVAL;
	}

	if (payload_words > goog_mbox->conv.msg_buffer_words) {
		dev_err_ratelimited(dev, "%pfwP: Payload too big: %u > %u\n",
				    goog_mbox->mbox.fwnode, payload_words,
				    goog_mbox->conv.msg_buffer_words);
		return -EINVAL;
	}

	trace_goog_mba_send_data(goog_mbox->name, 0, 0, false, payload, payload_words);

	if (payload_words)
		__iowrite32_copy(goog_mbox->iomem + GOOG_MBA_MSG_REG(0),
				 payload, payload_words);

	writel(GOOG_MBA_SET_HOST_IRQ, goog_mbox->iomem + GOOG_MBA_CLIENT_IRQ_TRIG);

	return 0;
}

/**
 * goog_mba_simple_startup() - Mailbox startup op for simple mode.
 * @chan: The Linux mbox_chan structure associated with the mailbox.
 *
 * Return: 0 on success.
 */
static int goog_mba_simple_startup(struct mbox_chan *chan)
{
	struct goog_mbox_info *goog_mbox = chan->con_priv;

	/*
	 * Clear any stale ACK interrupt from a previous session without
	 * touching MSG_INT (so pending RX messages are not lost), then
	 * enable HW IRQ generation.
	 */
	writel(GOOG_MBA_CLIENT_IRQ_STATUS_ACK_INT,
	       goog_mbox->iomem + GOOG_MBA_CLIENT_IRQ_STATUS);
	writel(goog_mbox->desc->irq_config,
	       goog_mbox->iomem + GOOG_MBA_CLIENT_IRQ_CONFIG);
	enable_irq(goog_mbox->irq);

	return 0;
}

static const struct mbox_chan_ops goog_mba_simple_ops = {
	.send_data = goog_mba_simple_send_data,
	.startup = goog_mba_simple_startup,
	.shutdown = goog_mba_single_chan_shutdown,
};

/* RX queue mode */

/**
 * goog_mba_rxq_isr() - Interrupt routine for RX queue mode.
 * @irq: The IRQ number.
 * @data: Data passed when registering (the goog_mbox_info for this IRQ).
 *
 * Return: IRQ_HANDLED if an interrupt was handled; IRQ_NONE otherwise.
 */
static irqreturn_t goog_mba_rxq_isr(int irq, void *data)
{
	struct goog_mbox_info *goog_mbox = data;
	unsigned int rx_words = goog_mbox->conv.rx_payload_words;
	unsigned int rx_budget = goog_mbox->conv.msg_buffer_words / rx_words;
	u32 irq_status;

	irq_status = readl(goog_mbox->iomem + GOOG_MBA_CLIENT_IRQ_STATUS) &
		     goog_mbox->desc->irq_status_mask;
	if (!irq_status)
		return IRQ_NONE;

	/*
	 * In queue mode the RX interrupt re-asserts right after being cleared
	 * if more messages are queued. Drain up to one full hardware queue
	 * worth of messages per IRQ invocation to avoid immediately
	 * re-triggering while still bounding time spent in the ISR.
	 */
	do {
		struct goog_mba_rx_msg msg = {
			.payload = goog_mbox->rx_buffer,
			.payload_words = rx_words,
		};

		__ioread32_copy(goog_mbox->rx_buffer,
				goog_mbox->iomem + GOOG_MBA_MSG_REG(goog_mbox->rx_idx),
				rx_words);

		trace_goog_mba_rx(goog_mbox->name, goog_mbox->rx_idx,
				  goog_mbox->rx_buffer, rx_words);

		/*
		 * Ack the interrupt after copying the message to local memory
		 * but before passing it to the client. This frees up a slot
		 * for the remote processor while the client processes this one.
		 */
		writel(GOOG_MBA_CLIENT_IRQ_STATUS_MSG_INT,
		       goog_mbox->iomem + GOOG_MBA_CLIENT_IRQ_STATUS);

		mbox_chan_received_data(&goog_mbox->chans[0], &msg);

		if (msg.reset_queue)
			goog_mbox->rx_idx = 0;
		else
			goog_mbox->rx_idx = (goog_mbox->rx_idx + rx_words) %
					    goog_mbox->conv.msg_buffer_words;

		if (!--rx_budget)
			break;

		irq_status = readl(goog_mbox->iomem + GOOG_MBA_CLIENT_IRQ_STATUS) &
			     goog_mbox->desc->irq_status_mask;
	} while (irq_status);

	return IRQ_HANDLED;
}

/**
 * goog_mba_rxq_send_data() - Mailbox send_data op for RX queue mode.
 * @chan: The Linux mbox_chan structure associated with the mailbox.
 * @msg: Unused; TX is not supported on RX-only queued mailboxes.
 *
 * Return: Always -EOPNOTSUPP.
 */
static int goog_mba_rxq_send_data(struct mbox_chan *chan, void *msg)
{
	struct goog_mbox_info *goog_mbox = chan->con_priv;

	dev_err_ratelimited(goog_mbox->mba->dev,
			    "%pfwP: Cannot TX on RX-only queued mailbox\n",
			    goog_mbox->mbox.fwnode);
	return -EOPNOTSUPP;
}

/**
 * goog_mba_rxq_startup() - Mailbox startup op for RX queue mode.
 * @chan: The Linux mbox_chan structure associated with the mailbox.
 *
 * Return: 0 on success.
 */
static int goog_mba_rxq_startup(struct mbox_chan *chan)
{
	struct goog_mbox_info *goog_mbox = chan->con_priv;

	/*
	 * Start a new RX session at slot 0 so a rebinding client sees the
	 * remote's reset/init message (written at slot 0) instead of reading a
	 * stale prior slot. Do not clear MSG_INT so pending RX messages are
	 * not lost.
	 */
	goog_mbox->rx_idx = 0;
	writel(goog_mbox->desc->irq_config,
	       goog_mbox->iomem + GOOG_MBA_CLIENT_IRQ_CONFIG);
	enable_irq(goog_mbox->irq);

	return 0;
}

static const struct mbox_chan_ops goog_mba_rxq_ops = {
	.send_data = goog_mba_rxq_send_data,
	.startup = goog_mba_rxq_startup,
	.shutdown = goog_mba_single_chan_shutdown,
};

/* TX queue mode */

/**
 * goog_mba_txq_isr() - Interrupt routine for TX queue mode.
 * @irq: The IRQ number.
 * @data: Data passed when registering (the goog_mbox_info for this IRQ).
 *
 * Return: IRQ_HANDLED if an interrupt was handled; IRQ_NONE otherwise.
 */
static irqreturn_t goog_mba_txq_isr(int irq, void *data)
{
	struct goog_mbox_info *goog_mbox = data;
	struct goog_mba_txq *txq = &goog_mbox->txq;
	unsigned int num_chans = goog_mbox->num_chans;
	unsigned int reqs_completed;
	u32 outstanding_msgs;
	u32 irq_status;
	unsigned int i;

	irq_status = readl(goog_mbox->iomem + GOOG_MBA_CLIENT_IRQ_STATUS) &
		     goog_mbox->desc->irq_status_mask;
	if (!irq_status)
		return IRQ_NONE;

	/*
	 * ACK interrupt needs to be cleared before reading
	 * CLIENT_OUTSTANDING_MSG. If another message is acked after clearing
	 * and before reading CLIENT_OUTSTANDING_MSG, at worst a follow-up
	 * interrupt will observe 0 reqs_completed.
	 */
	writel(GOOG_MBA_CLIENT_IRQ_STATUS_ACK_INT,
	       goog_mbox->iomem + GOOG_MBA_CLIENT_IRQ_STATUS);

	scoped_guard(spinlock_irqsave, &goog_mbox->lock) {
		outstanding_msgs = readl(goog_mbox->iomem +
					 GOOG_MBA_CLIENT_OUTSTANDING_MSG);

		if (txq->outstanding >= outstanding_msgs) {
			/*
			 * Hardware only reports the count of unacknowledged
			 * messages, not which slots completed, so this relies
			 * on the remote consuming and acking slots in FIFO
			 * order.
			 */
			reqs_completed = txq->outstanding - outstanding_msgs;
			txq->outstanding = outstanding_msgs;
			if (!outstanding_msgs)
				txq->init_in_flight = false;

			for (i = 0; i < reqs_completed; i++) {
				txq->done[i] = txq->fifo[txq->rd_idx];
				txq->fifo[txq->rd_idx] = GOOG_MBA_CHAN_NONE;
				txq->rd_idx = (txq->rd_idx + 1) % num_chans;
			}
		} else {
			/*
			 * The hardware's track of outstanding messages should
			 * always be <= the number of messages we queued. If it
			 * reports more, something is wrong; assume nothing
			 * completed and keep our software count in sync with
			 * txq->fifo.
			 */
			dev_warn_ratelimited(goog_mbox->mba->dev,
					     "%pfwP: unexpected outstanding msgs: %u -> %u\n",
					     goog_mbox->mbox.fwnode,
					     txq->outstanding,
					     outstanding_msgs);
			reqs_completed = 0;
		}
	}

	trace_goog_mba_txdone(goog_mbox->name, reqs_completed,
			      outstanding_msgs, txq->done);

	for (i = 0; i < reqs_completed; i++) {
		if (txq->done[i] != GOOG_MBA_CHAN_NONE)
			mbox_chan_txdone(&goog_mbox->chans[txq->done[i]], 0);
	}

	return IRQ_HANDLED;
}

/**
 * goog_mba_txq_send_data() - Mailbox send_data op for TX queue mode.
 * @chan: The Linux mbox_chan structure associated with the mailbox.
 * @msg: The mailbox message, expected to be of type struct goog_mba_tx_msg.
 *
 * Return: 0 if the data was sent; -EBUSY if the queue is full or an init
 *	   message conflicts with in-flight transfers; -ESHUTDOWN if the
 *	   channel is not active; -EINVAL for invalid message parameters.
 */
static int goog_mba_txq_send_data(struct mbox_chan *chan, void *msg)
{
	struct goog_mbox_info *goog_mbox = chan->con_priv;
	struct goog_mba_txq *txq = &goog_mbox->txq;
	unsigned int chan_idx = chan - goog_mbox->chans;
	struct device *dev = goog_mbox->mba->dev;
	unsigned int payload_words = 0;
	const u32 *payload = NULL;
	bool is_init = false;
	unsigned int tx_idx;

	if (msg) {
		const struct goog_mba_tx_msg *mba_msg = msg;

		payload_words = mba_msg->payload_words;
		payload = mba_msg->payload;
		is_init = mba_msg->init;
	}

	if (payload_words != goog_mbox->conv.tx_payload_words) {
		dev_err_ratelimited(dev, "%pfwP: Payload size mismatch: %u vs %u\n",
				    goog_mbox->mbox.fwnode, payload_words,
				    goog_mbox->conv.tx_payload_words);
		return -EINVAL;
	}

	if (!payload) {
		dev_err_ratelimited(dev, "%pfwP: Missing payload for %u words\n",
				    goog_mbox->mbox.fwnode, payload_words);
		return -EINVAL;
	}

	/*
	 * Serialize across all channels of this mailbox so two concurrent
	 * sends on different channels cannot interleave their payload writes
	 * and ring SET_HOST_IRQ before an earlier slot has finished being
	 * written.
	 */
	guard(spinlock_irqsave)(&goog_mbox->lock);

	if (!test_bit(chan_idx, goog_mbox->active_chan_mask))
		return -ESHUTDOWN;

	if (dev_WARN_ONCE(dev, txq->init_in_flight,
			  "%pfwP: Cannot send while init msg is in flight\n",
			  goog_mbox->mbox.fwnode))
		return -EBUSY;

	if (dev_WARN_ONCE(dev, is_init && txq->outstanding,
			  "%pfwP: Cannot send init with %u msgs in flight\n",
			  goog_mbox->mbox.fwnode, txq->outstanding))
		return -EBUSY;

	if (txq->outstanding >= goog_mbox->num_chans) {
		dev_err_ratelimited(dev, "%pfwP: TX queue full (%u outstanding)\n",
				    goog_mbox->mbox.fwnode, txq->outstanding);
		return -EBUSY;
	}

	if (is_init)
		txq->slot_idx = 0;

	tx_idx = txq->slot_idx;
	trace_goog_mba_send_data(goog_mbox->name, chan_idx, tx_idx, is_init,
				 payload, payload_words);

	__iowrite32_copy(goog_mbox->iomem + GOOG_MBA_MSG_REG(tx_idx),
			 payload, payload_words);

	/*
	 * The hardware triggers an ACK interrupt whenever the host consumes a
	 * message, but if multiple messages are consumed before the ISR runs
	 * we only see one interrupt. Track our own outstanding count and a
	 * FIFO of submitted channel indices so the ISR can compare against
	 * CLIENT_OUTSTANDING_MSG and complete the corresponding channels in
	 * order.
	 */
	if (is_init)
		txq->init_in_flight = true;
	else
		txq->slot_idx = (txq->slot_idx + payload_words) %
				goog_mbox->conv.msg_buffer_words;

	txq->fifo[txq->wr_idx] = chan_idx;
	txq->wr_idx = (txq->wr_idx + 1) % goog_mbox->num_chans;
	txq->outstanding++;

	writel(GOOG_MBA_SET_HOST_IRQ, goog_mbox->iomem + GOOG_MBA_CLIENT_IRQ_TRIG);

	/*
	 * Read back from the peripheral before dropping @lock so the posted
	 * doorbell write has reached the MBA and incremented
	 * CLIENT_OUTSTANDING_MSG before a concurrent TX ISR on another CPU
	 * can acquire @lock and read CLIENT_OUTSTANDING_MSG.
	 */
	readl(goog_mbox->iomem + GOOG_MBA_CLIENT_OUTSTANDING_MSG);

	return 0;
}

/**
 * goog_mba_txq_startup() - Mailbox startup op for TX queue mode.
 * @chan: The Linux mbox_chan structure associated with the mailbox.
 *
 * Return: 0 on success; -EBUSY if hardware still has outstanding TX messages.
 */
static int goog_mba_txq_startup(struct mbox_chan *chan)
{
	struct goog_mbox_info *goog_mbox = chan->con_priv;
	struct goog_mba_txq *txq = &goog_mbox->txq;
	unsigned int chan_idx = chan - goog_mbox->chans;

	guard(mutex)(&goog_mbox->startup_lock);

	if (goog_mbox->active_chans == 0) {
		u32 outstanding = readl(goog_mbox->iomem +
					GOOG_MBA_CLIENT_OUTSTANDING_MSG);

		/*
		 * Because the Linux IRQ is still disabled and no channels are
		 * active, queue state can be verified and reset locklessly.
		 */
		if (outstanding) {
			dev_err(goog_mbox->mba->dev,
				"%pfwP: %u TX msgs still outstanding on startup\n",
				goog_mbox->mbox.fwnode, outstanding);
			return -EBUSY;
		}

		memset16(txq->fifo, GOOG_MBA_CHAN_NONE, goog_mbox->num_chans);
		txq->slot_idx = 0;
		txq->rd_idx = 0;
		txq->wr_idx = 0;
		txq->outstanding = 0;
		txq->init_in_flight = false;

		/*
		 * Clear any stale ACK interrupt from a previous session, then
		 * enable HW IRQ generation.
		 */
		writel(GOOG_MBA_CLIENT_IRQ_STATUS_ACK_INT,
		       goog_mbox->iomem + GOOG_MBA_CLIENT_IRQ_STATUS);
		writel(goog_mbox->desc->irq_config,
		       goog_mbox->iomem + GOOG_MBA_CLIENT_IRQ_CONFIG);
	}

	scoped_guard(spinlock_irqsave, &goog_mbox->lock)
		__set_bit(chan_idx, goog_mbox->active_chan_mask);

	if (goog_mbox->active_chans++ == 0)
		enable_irq(goog_mbox->irq);

	return 0;
}

/**
 * goog_mba_txq_shutdown() - Mailbox shutdown op for TX queue mode.
 * @chan: The Linux mbox_chan structure associated with the mailbox.
 */
static void goog_mba_txq_shutdown(struct mbox_chan *chan)
{
	struct goog_mbox_info *goog_mbox = chan->con_priv;
	struct goog_mba_txq *txq = &goog_mbox->txq;
	unsigned int chan_idx = chan - goog_mbox->chans;

	guard(mutex)(&goog_mbox->startup_lock);

	scoped_guard(spinlock_irqsave, &goog_mbox->lock) {
		unsigned int i;

		__clear_bit(chan_idx, goog_mbox->active_chan_mask);

		for (i = 0; i < txq->outstanding; i++) {
			unsigned int idx = (txq->rd_idx + i) % goog_mbox->num_chans;

			if (txq->fifo[idx] == chan_idx)
				txq->fifo[idx] = GOOG_MBA_CHAN_NONE;
		}
	}

	if (--goog_mbox->active_chans == 0) {
		u32 outstanding;
		int ret;

		disable_irq(goog_mbox->irq);
		writel(0x0, goog_mbox->iomem + GOOG_MBA_CLIENT_IRQ_CONFIG);

		/*
		 * Wait for in-flight TX messages to be consumed by the host so
		 * a subsequent startup sees an empty hardware queue.
		 * CLIENT_OUTSTANDING_MSG still decrements with
		 * CLIENT_IRQ_CONFIG cleared, while clearing
		 * ENABLE_HOST_AUTO_ACK avoids latching stale ACK interrupts.
		 */
		ret = readl_poll_timeout(goog_mbox->iomem +
					 GOOG_MBA_CLIENT_OUTSTANDING_MSG,
					 outstanding, !outstanding,
					 GOOG_MBA_TX_SHUTDOWN_POLL_US,
					 GOOG_MBA_TX_SHUTDOWN_TIMEOUT_US);
		if (ret)
			dev_warn(goog_mbox->mba->dev,
				 "%pfwP: %u TX msgs still outstanding on shutdown\n",
				 goog_mbox->mbox.fwnode, outstanding);
	} else {
		synchronize_irq(goog_mbox->irq);
	}
}

static const struct mbox_chan_ops goog_mba_txq_ops = {
	.send_data = goog_mba_txq_send_data,
	.startup = goog_mba_txq_startup,
	.shutdown = goog_mba_txq_shutdown,
};

/**
 * goog_mba_fw_xlate() - Translate fwnode reference args to an unbound channel.
 * @mbox: The mailbox controller.
 * @sp: The fwnode reference arguments.
 *
 * Return: The next free mbox_chan, or an ERR_PTR() on failure.
 */
static struct mbox_chan *goog_mba_fw_xlate(struct mbox_controller *mbox,
					   const struct fwnode_reference_args *sp)
{
	int i;

	if (sp->nargs)
		return ERR_PTR(-EINVAL);

	/*
	 * In TX queue mode, each hardware queue slot is exposed as a virtual
	 * channel while the DT binding uses #mbox-cells = <0>. Return the next
	 * unclaimed channel so clients can request all queue slots.
	 */
	for (i = 0; i < mbox->num_chans; i++) {
		if (!mbox->chans[i].cl)
			return &mbox->chans[i];
	}

	return ERR_PTR(-EBUSY);
}

/**
 * goog_mba_txq_setup() - Allocate and initialize TX queue mode state.
 * @goog_mbox: The mailbox info.
 *
 * Return: 0 on success, or a negative error code on failure.
 */
static int goog_mba_txq_setup(struct goog_mbox_info *goog_mbox)
{
	struct goog_mba_txq *txq = &goog_mbox->txq;
	struct device *dev = goog_mbox->mba->dev;
	int ret;

	txq->fifo = devm_kcalloc(dev, goog_mbox->num_chans, sizeof(*txq->fifo),
				 GFP_KERNEL);
	if (!txq->fifo)
		return -ENOMEM;

	txq->done = devm_kcalloc(dev, goog_mbox->num_chans, sizeof(*txq->done),
				 GFP_KERNEL);
	if (!txq->done)
		return -ENOMEM;

	spin_lock_init(&goog_mbox->lock);
	ret = devm_mutex_init(dev, &goog_mbox->startup_lock);
	if (ret)
		return ret;

	goog_mbox->mbox.fw_xlate = goog_mba_fw_xlate;

	return 0;
}

static const struct goog_mba_mode_desc goog_mba_modes[] = {
	[GOOG_MBA_MODE_SIMPLE] = {
		.ops = &goog_mba_simple_ops,
		.isr = goog_mba_simple_isr,
		.setup = goog_mba_rx_buf_setup,
		.irq_config = GOOG_MBA_ENABLE_HOST_AUTO_ACK |
			      GOOG_MBA_CLIENT_IRQ_EN_MSG_INT |
			      GOOG_MBA_CLIENT_IRQ_EN_ACK_INT,
		.irq_status_mask = GOOG_MBA_CLIENT_IRQ_STATUS_MSG_INT |
				   GOOG_MBA_CLIENT_IRQ_STATUS_ACK_INT,
	},
	[GOOG_MBA_MODE_RX_QUEUE] = {
		.ops = &goog_mba_rxq_ops,
		.isr = goog_mba_rxq_isr,
		.setup = goog_mba_rx_buf_setup,
		.irq_config = GOOG_MBA_CLIENT_IRQ_EN_MSG_INT,
		.irq_status_mask = GOOG_MBA_CLIENT_IRQ_STATUS_MSG_INT,
	},
	[GOOG_MBA_MODE_TX_QUEUE] = {
		.ops = &goog_mba_txq_ops,
		.isr = goog_mba_txq_isr,
		.setup = goog_mba_txq_setup,
		.irq_config = GOOG_MBA_ENABLE_HOST_AUTO_ACK |
			      GOOG_MBA_CLIENT_IRQ_EN_ACK_INT,
		.irq_status_mask = GOOG_MBA_CLIENT_IRQ_STATUS_ACK_INT,
	},
};

/* Probe and initialization */

/**
 * goog_mba_get_msg_buf_words() - Return # msg buffer words in HW for this mailbox.
 * @mba: The mailbox array info.
 * @np: The device tree node associated with this mailbox.
 * @words: Output parameter for the number of 32-bit words in the hardware
 *	   message buffer.
 *
 * Return: 0 on success, or a negative error code (already logged).
 */
static int goog_mba_get_msg_buf_words(struct goog_mba_info *mba,
				      struct device_node *np,
				      unsigned int *words)
{
	struct device *dev = mba->dev;
	u64 reg_offset;
	u64 index;
	int ret;

	/*
	 * Each mailbox's untranslated reg offset within the client region
	 * mapped by `ranges` is spaced by GOOG_MBA_CLIENT_REG_STRIDE (4 KiB),
	 * giving its index in the global registers.
	 */
	ret = of_property_read_reg(np, 0, &reg_offset, NULL);
	if (ret)
		return dev_err_probe(dev, ret,
				     "%pOFP: Failed to read reg offset\n", np);

	if (!IS_ALIGNED(reg_offset, GOOG_MBA_CLIENT_REG_STRIDE))
		return dev_err_probe(dev, -EINVAL,
				     "%pOFP: Unaligned reg offset: %#llx\n",
				     np, reg_offset);

	index = reg_offset / GOOG_MBA_CLIENT_REG_STRIDE;
	if (mba->global_size < GOOG_MBA_GLOBAL_NUM_MSG_REG_BASE ||
	    index >= (mba->global_size - GOOG_MBA_GLOBAL_NUM_MSG_REG_BASE) / sizeof(u32))
		return dev_err_probe(dev, -EINVAL,
				     "%pOFP: Mailbox index %llu out of global register range\n",
				     np, index);

	*words = readl(mba->global_iomem + GOOG_MBA_GLOBAL_NUM_MSG_REG(index));
	if (*words > GOOG_MBA_MAX_MSG_WORDS)
		return dev_err_probe(dev, -EINVAL,
				     "%pOFP: Hardware reported invalid buffer size: %u\n",
				     np, *words);

	return 0;
}

/**
 * goog_mba_read_opt_u32() - Read an optional u32 DT property.
 * @dev: Device for error reporting.
 * @np: Device tree node to read from.
 * @propname: Name of the property to read.
 * @present: Output set to true if the property is present, false if absent.
 * @val: Output set to the property value if present, or 0 if absent.
 *
 * Return: 0 on success (including when the property is absent), or a negative
 *	   error code (already logged) if the property is malformed.
 */
static int goog_mba_read_opt_u32(struct device *dev, struct device_node *np,
				 const char *propname, bool *present, u32 *val)
{
	int ret;

	ret = of_property_read_u32(np, propname, val);
	if (ret == -EINVAL) {
		*present = false;
		*val = 0;
		return 0;
	}
	if (ret)
		return dev_err_probe(dev, ret, "%pOFP: Failed to read %s\n",
				     np, propname);

	*present = true;
	return 0;
}

/**
 * goog_mba_parse_conv() - Parse hardware and DT convention for a mailbox.
 * @mba: The mailbox array info.
 * @np: The device tree node associated with this mailbox.
 * @iomem_size: Size in bytes of the mapped client register window.
 * @conv: Output structure populated with the validated mode and sizes.
 *
 * Return: 0 on success, or a negative error code (already logged).
 */
static int goog_mba_parse_conv(struct goog_mba_info *mba,
			       struct device_node *np,
			       resource_size_t iomem_size,
			       struct goog_mba_conv *conv)
{
	struct device *dev = mba->dev;
	unsigned int msg_buffer_words;
	u32 txq_words, rxq_words, rx_words;
	bool has_txq, has_rxq, has_rx;
	int ret;

	ret = goog_mba_get_msg_buf_words(mba, np, &msg_buffer_words);
	if (ret)
		return ret;

	if (iomem_size < GOOG_MBA_MSG_REG(msg_buffer_words))
		return dev_err_probe(dev, -EINVAL,
				     "%pOFP: Register window too small: %#llx < %#zx\n",
				     np, (unsigned long long)iomem_size,
				     GOOG_MBA_MSG_REG(msg_buffer_words));

	ret = goog_mba_read_opt_u32(dev, np, "google,tx-queue-payload-words",
				    &has_txq, &txq_words);
	if (ret)
		return ret;

	ret = goog_mba_read_opt_u32(dev, np, "google,rx-queue-payload-words",
				    &has_rxq, &rxq_words);
	if (ret)
		return ret;

	ret = goog_mba_read_opt_u32(dev, np, "google,rx-payload-words",
				    &has_rx, &rx_words);
	if (ret)
		return ret;

	/*
	 * HW can handle full duplex, but there is no current scheme for
	 * dividing up the message buffer between TX and RX queues. The three
	 * payload-word properties select mutually exclusive operating modes.
	 */
	if (has_txq + has_rxq + has_rx > 1)
		return dev_err_probe(dev, -EINVAL,
				     "%pOFP: Multiple conflicting payload properties specified\n",
				     np);

	*conv = (struct goog_mba_conv) {
		.msg_buffer_words = msg_buffer_words,
	};

	if (has_txq) {
		if (!txq_words || !msg_buffer_words || msg_buffer_words % txq_words)
			return dev_err_probe(dev, -EINVAL,
					     "%pOFP: Invalid TX queue payload (%u) for buffer (%u)\n",
					     np, txq_words, msg_buffer_words);
		conv->mode = GOOG_MBA_MODE_TX_QUEUE;
		conv->tx_payload_words = txq_words;
	} else if (has_rxq) {
		if (!rxq_words || !msg_buffer_words || msg_buffer_words % rxq_words)
			return dev_err_probe(dev, -EINVAL,
					     "%pOFP: Invalid RX queue payload (%u) for buffer (%u)\n",
					     np, rxq_words, msg_buffer_words);
		conv->mode = GOOG_MBA_MODE_RX_QUEUE;
		conv->rx_payload_words = rxq_words;
	} else {
		if (rx_words > msg_buffer_words)
			return dev_err_probe(dev, -EINVAL,
					     "%pOFP: Buffer (%u) < RX payload (%u)\n",
					     np, msg_buffer_words, rx_words);
		conv->mode = GOOG_MBA_MODE_SIMPLE;
		conv->rx_payload_words = rx_words;
	}

	return 0;
}

/**
 * goog_mba_num_chans() - Compute the number of mailbox channels to expose.
 * @conv: Parsed hardware and protocol convention for the mailbox.
 *
 * Return: Number of channels (one per hardware slot in TX queue mode, else 1).
 */
static unsigned int goog_mba_num_chans(const struct goog_mba_conv *conv)
{
	/* One channel per hardware slot in TX queue mode, else one channel. */
	if (conv->mode == GOOG_MBA_MODE_TX_QUEUE)
		return conv->msg_buffer_words / conv->tx_payload_words;
	return 1;
}

/**
 * goog_mba_mbox_init() - Initialize one single mailbox.
 * @mba: The array containing this mailbox.
 * @np: The device tree node associated with this mailbox.
 *
 * Return: 0 or a negative error code. Errors other than -ENOMEM have already
 *	   been logged.
 */
static int goog_mba_mbox_init(struct goog_mba_info *mba, struct device_node *np)
{
	struct device *dev = mba->dev;
	struct goog_mbox_info *goog_mbox;
	struct mbox_controller *mbox;
	struct goog_mba_conv conv;
	resource_size_t iomem_size;
	unsigned int num_chans;
	void __iomem *iomem;
	unsigned int i;
	int ret;

	iomem = devm_of_iomap(dev, np, 0, &iomem_size);
	if (IS_ERR(iomem))
		return dev_err_probe(dev, PTR_ERR(iomem),
				     "%pOFP: Failed to map memory\n", np);

	ret = goog_mba_parse_conv(mba, np, iomem_size, &conv);
	if (ret)
		return ret;

	num_chans = goog_mba_num_chans(&conv);
	goog_mbox = devm_kzalloc(dev, struct_size(goog_mbox, chans, num_chans), GFP_KERNEL);
	if (!goog_mbox)
		return -ENOMEM;

	goog_mbox->num_chans = num_chans;
	goog_mbox->mba = mba;
	goog_mbox->iomem = iomem;
	goog_mbox->conv = conv;
	goog_mbox->desc = &goog_mba_modes[conv.mode];

	goog_mbox->name = devm_kasprintf(dev, GFP_KERNEL, "%s:%pOFP", dev_name(dev), np);
	if (!goog_mbox->name)
		return -ENOMEM;

	ret = goog_mbox->desc->setup(goog_mbox);
	if (ret)
		return ret;

	mbox = &goog_mbox->mbox;
	mbox->fwnode = of_fwnode_handle(np);
	mbox->dev = dev;
	mbox->ops = goog_mbox->desc->ops;
	mbox->chans = goog_mbox->chans;
	mbox->num_chans = num_chans;
	mbox->txdone_irq = true;

	for (i = 0; i < num_chans; i++)
		goog_mbox->chans[i].con_priv = goog_mbox;

	/*
	 * Start with all interrupts disabled and any stale ACK interrupt
	 * cleared. Do not clear MSG_INT so RX messages posted by the remote
	 * before probe are not lost.
	 */
	writel(0x0, goog_mbox->iomem + GOOG_MBA_CLIENT_IRQ_CONFIG);
	writel(GOOG_MBA_CLIENT_IRQ_STATUS_ACK_INT,
	       goog_mbox->iomem + GOOG_MBA_CLIENT_IRQ_STATUS);

	goog_mbox->irq = of_irq_get(np, 0);
	if (goog_mbox->irq <= 0) {
		if (goog_mbox->irq == 0)
			goog_mbox->irq = -EINVAL;
		return dev_err_probe(dev, goog_mbox->irq, "%pOFP: Failed to get IRQ\n", np);
	}
	ret = devm_request_irq(dev, goog_mbox->irq, goog_mbox->desc->isr,
			       IRQF_NO_SUSPEND | IRQF_NO_AUTOEN,
			       goog_mbox->name, goog_mbox);
	if (ret)
		return ret;

	ret = devm_mbox_controller_register(dev, mbox);
	if (ret)
		return dev_err_probe(dev, ret,
				     "%pOFP: Failed to register mailbox controller\n", np);

	return 0;
}

/**
 * goog_mba_probe() - MBA probe routine.
 * @pdev: Our platform device.
 *
 * Return: 0 or a negative error code.
 */
static int goog_mba_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct goog_mba_info *mba;
	struct resource *global_res;
	int ret;

	mba = devm_kzalloc(dev, sizeof(*mba), GFP_KERNEL);
	if (!mba)
		return -ENOMEM;
	mba->dev = dev;

	mba->global_iomem = devm_platform_get_and_ioremap_resource(pdev, 0, &global_res);
	if (IS_ERR(mba->global_iomem))
		return PTR_ERR(mba->global_iomem);
	mba->global_size = resource_size(global_res);

	for_each_available_child_of_node_scoped(dev->of_node, child_np) {
		ret = goog_mba_mbox_init(mba, child_np);
		if (ret)
			return ret;
	}

	return 0;
}

static const struct of_device_id goog_mba_match[] = {
	{ .compatible = "google,lga-mailbox-array" },
	{ /* Sentinel */ }
};
MODULE_DEVICE_TABLE(of, goog_mba_match);

static struct platform_driver goog_mba_driver = {
	.driver = {
		.name = "goog-mba",
		.of_match_table = goog_mba_match,
	},
	.probe = goog_mba_probe,
};

module_platform_driver(goog_mba_driver);

MODULE_DESCRIPTION("Google MailBox Array (MBA) Driver");
MODULE_AUTHOR("Douglas Anderson <dianders@chromium.org>");
MODULE_LICENSE("GPL");
