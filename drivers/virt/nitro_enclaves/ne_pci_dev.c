// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright 2020-2021 Amazon.com, Inc. or its affiliates. All Rights Reserved.
 */

/**
 * DOC: Nitro Enclaves (NE) PCI device driver.
 */

#include <linux/bitops.h>
#include <linux/cma.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/io-64-nonatomic-lo-hi.h>
#include <linux/iopoll.h>
#include <linux/jiffies.h>
#include <linux/kstrtox.h>
#include <linux/list.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/nitro_enclaves.h>
#include <linux/nodemask.h>
#include <linux/pci.h>
#include <linux/seq_file.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/sysfs.h>
#include <linux/types.h>
#include <linux/wait.h>
#include <linux/xarray.h>

#include "ne_misc_dev.h"
#include "ne_pci_dev.h"

/**
 * NE_DEFAULT_TIMEOUT_MSECS - Default timeout to wait for a reply from
 *			      the NE PCI device.
 */
#define NE_DEFAULT_TIMEOUT_MSECS	(120000) /* 120 sec */

/**
 * NE_CMD_RETRY_INITIAL_MSECS - Delay before the first retry of a command the
 *				NE PCI device asked to be sent again.
 */
#define NE_CMD_RETRY_INITIAL_MSECS	(10)

/**
 * NE_CMD_RETRY_MAX_MSECS - Upper bound on the delay between two retries of a
 *			    command the NE PCI device asked to be sent again.
 */
#define NE_CMD_RETRY_MAX_MSECS		(160)

/**
 * NE_CMD_RETRY_TOTAL_MSECS - How long after its first refusal a command the
 *			      NE PCI device asks to be sent again may still go
 *			      out, before -EAGAIN is reported to the caller.
 */
#define NE_CMD_RETRY_TOTAL_MSECS	(40000) /* 40 sec */

/**
 * NE_FREE_TIMEOUT_MSECS - How long the driver waits for the reply to
 *			   ENCLAVE_STOP or SLOT_FREE, and how long after a first
 *			   -EAGAIN it sends either again. Scrubbing a large
 *			   enclave can take minutes.
 */
#define NE_FREE_TIMEOUT_MSECS		(600000) /* 10 min */

static const struct pci_device_id ne_pci_ids[] = {
	{ PCI_DEVICE(PCI_VENDOR_ID_AMAZON, PCI_DEVICE_ID_NE) },
	{ 0, }
};

MODULE_DEVICE_TABLE(pci, ne_pci_ids);

/**
 * ne_submit_request() - Submit command request to the PCI device based on the
 *			 command type.
 * @pdev:		PCI device to send the command to.
 * @cmd_type:		Command type of the request sent to the PCI device.
 * @cmd_request:	Command request payload.
 * @cmd_request_size:	Size of the command request payload.
 *
 * Context: Process context. This function is called with the ne_pci_dev mutex held.
 */
static void ne_submit_request(struct pci_dev *pdev, enum ne_pci_dev_cmd_type cmd_type,
			      void *cmd_request, size_t cmd_request_size)
{
	struct ne_pci_dev *ne_pci_dev = pci_get_drvdata(pdev);

	memcpy_toio(ne_pci_dev->iomem_base + NE_SEND_DATA, cmd_request, cmd_request_size);

	iowrite32(cmd_type, ne_pci_dev->iomem_base + NE_COMMAND);
}

/**
 * ne_retrieve_reply() - Retrieve reply from the PCI device.
 * @pdev:		PCI device to receive the reply from.
 * @cmd_reply:		Command reply payload.
 * @cmd_reply_size:	Size of the command reply payload.
 *
 * Context: Process context. This function is called with the ne_pci_dev mutex held.
 */
static void ne_retrieve_reply(struct pci_dev *pdev, struct ne_pci_dev_cmd_reply *cmd_reply,
			      size_t cmd_reply_size)
{
	struct ne_pci_dev *ne_pci_dev = pci_get_drvdata(pdev);

	memcpy_fromio(cmd_reply, ne_pci_dev->iomem_base + NE_RECV_DATA, cmd_reply_size);
}

/**
 * ne_wait_for_reply() - Wait for a reply of a PCI device command.
 * @pdev:	PCI device for which a reply is waited.
 * @timeout_msecs:	How long to wait for the reply.
 *
 * Context: Process context. This function is called with the ne_pci_dev mutex held.
 * Return:
 * * 0 on success.
 * * Negative return value on failure.
 */
static int ne_wait_for_reply(struct pci_dev *pdev, unsigned int timeout_msecs)
{
	struct ne_pci_dev *ne_pci_dev = pci_get_drvdata(pdev);
	int rc = -EINVAL;

	/*
	 * TODO: Update to _interruptible and handle interrupted wait event
	 * e.g. -ERESTARTSYS, incoming signals + update timeout, if needed.
	 *
	 * A slot that is being scrubbed holds the reply for minutes, which is
	 * no hung task, so wait idle.
	 */
	rc = wait_event_idle_timeout(ne_pci_dev->cmd_reply_wait_q,
				     atomic_read(&ne_pci_dev->cmd_reply_avail) != 0,
				     msecs_to_jiffies(timeout_msecs));
	if (!rc)
		return -ETIMEDOUT;

	return 0;
}

/**
 * ne_request_unanswered() - Whether a failure left a submitted request in
 *			     flight.
 * @rc:		Failure a command request came back with.
 *
 * A request the device never answered was submitted with whatever the caller
 * put in it, and there is nothing to cancel it with, so a resource whose
 * address is in it may still be written by the device. A caller that has to
 * decide who owns such a resource asks here instead of naming an errno of its
 * own.
 *
 * Every code the wait for a reply can fail a submitted request with belongs
 * here. ne_wait_for_reply() times out, so -ETIMEDOUT is named. A code raised
 * before ne_submit_request(), and a code the device answered with, do not:
 * nothing is in flight in either case. A
 * device that answers one of the codes named here of its own accord lands here
 * too and costs one held resource, which is the side to be wrong on.
 *
 * Return: true if the request may still be in flight.
 */
bool ne_request_unanswered(int rc)
{
	return rc == -ETIMEDOUT;
}

/**
 * ne_cmd_frees_slot() - Whether a command is one of the two that free a slot.
 * @cmd_type:	Command type of the request.
 *
 * Return: true for ENCLAVE_STOP and SLOT_FREE.
 */
static bool ne_cmd_frees_slot(enum ne_pci_dev_cmd_type cmd_type)
{
	return cmd_type == ENCLAVE_STOP || cmd_type == SLOT_FREE;
}

int ne_do_request(struct pci_dev *pdev, enum ne_pci_dev_cmd_type cmd_type,
		  void *cmd_request, size_t cmd_request_size,
		  struct ne_pci_dev_cmd_reply *cmd_reply, size_t cmd_reply_size)
{
	unsigned int delay_msecs = NE_CMD_RETRY_INITIAL_MSECS;
	struct ne_pci_dev *ne_pci_dev = pci_get_drvdata(pdev);
	unsigned long deadline = 0;
	int rc = -EINVAL;

	if (cmd_type <= INVALID_CMD || cmd_type >= MAX_CMD) {
		dev_err_ratelimited(&pdev->dev, "Invalid cmd type=%u\n", cmd_type);

		return -EINVAL;
	}

	if (!cmd_request) {
		dev_err_ratelimited(&pdev->dev, "Null cmd request for cmd type=%u\n",
				    cmd_type);

		return -EINVAL;
	}

	if (cmd_request_size > NE_SEND_DATA_SIZE) {
		dev_err_ratelimited(&pdev->dev, "Invalid req size=%zu for cmd type=%u\n",
				    cmd_request_size, cmd_type);

		return -EINVAL;
	}

	if (!cmd_reply) {
		dev_err_ratelimited(&pdev->dev, "Null cmd reply for cmd type=%u\n",
				    cmd_type);

		return -EINVAL;
	}

	if (cmd_reply_size > NE_RECV_DATA_SIZE) {
		dev_err_ratelimited(&pdev->dev, "Invalid reply size=%zu for cmd type=%u\n",
				    cmd_reply_size, cmd_type);

		return -EINVAL;
	}

retry:
	/*
	 * Use this mutex so that the PCI device handles one command request at
	 * a time. A slot being freed can hold it for minutes, so let a task
	 * that waits for it be killed, unless the task frees a slot or takes
	 * the slot pool back: release and unbind have to finish those for a
	 * process that is being killed too.
	 */
	if (ne_cmd_frees_slot(cmd_type) || cmd_type == SLOT_POOL_SHUTDOWN) {
		ne_mutex_lock_idle(&ne_pci_dev->pci_dev_mutex);
	} else {
		rc = mutex_lock_killable(&ne_pci_dev->pci_dev_mutex);
		if (rc)
			return rc;
	}

	if (ne_pci_dev->failed) {
		rc = -ENODEV;

		goto unlock_mutex;
	}

	if (deadline && time_after_eq(jiffies, deadline)) {
		dev_err_ratelimited(&pdev->dev,
				    "Device asked to retry cmd type=%u, giving up\n",
				    cmd_type);

		rc = -EAGAIN;

		goto unlock_mutex;
	}

	atomic_set(&ne_pci_dev->cmd_reply_avail, 0);

	ne_submit_request(pdev, cmd_type, cmd_request, cmd_request_size);

	rc = ne_wait_for_reply(pdev, ne_cmd_frees_slot(cmd_type) ?
				     NE_FREE_TIMEOUT_MSECS :
				     NE_DEFAULT_TIMEOUT_MSECS);
	if (rc < 0) {
		/*
		 * A reply does not name the command it answers, so a reply that
		 * comes after this would be read as the answer to the next one.
		 */
		ne_pci_dev->failed = true;

		dev_err(&pdev->dev, "No reply for cmd type=%u, not sending more cmds\n",
			cmd_type);

		goto unlock_mutex;
	}

	ne_retrieve_reply(pdev, cmd_reply, cmd_reply_size);

	atomic_set(&ne_pci_dev->cmd_reply_avail, 0);

	if (cmd_reply->rc == -EAGAIN) {
		/*
		 * The device answered, so nothing is in flight and another
		 * command may go out while this one waits to be sent again.
		 */
		mutex_unlock(&ne_pci_dev->pci_dev_mutex);

		if (!deadline) {
			unsigned int budget_msecs = ne_cmd_frees_slot(cmd_type) ?
						    NE_FREE_TIMEOUT_MSECS :
						    NE_CMD_RETRY_TOTAL_MSECS;

			deadline = jiffies + msecs_to_jiffies(budget_msecs);
		}

		msleep(delay_msecs);
		delay_msecs = min(delay_msecs * 2, NE_CMD_RETRY_MAX_MSECS);

		goto retry;
	}

	if (cmd_reply->rc < 0) {
		rc = cmd_reply->rc;

		if (rc == -ENOSPC) {
			dev_info_ratelimited(&pdev->dev,
					     "No room for cmd type=%u [rc=%d]\n",
					     cmd_type, rc);
		} else if (rc == -NE_ERR_TOO_MANY_ENCLAVES) {
			dev_info_ratelimited(&pdev->dev,
					     "Enclave quota reached for cmd type=%u [rc=%d]\n",
					     cmd_type, rc);
		} else {
			dev_err_ratelimited(&pdev->dev, "Error in cmd process logic, cmd type=%u [rc=%d]\n",
					    cmd_type, rc);
		}

		goto unlock_mutex;
	}

	rc = 0;

unlock_mutex:
	/*
	 * A device that does not stop or free a slot leaves the driver unable
	 * to tell what the slot still uses, so treat it like one that did not
	 * answer.
	 */
	if (rc < 0 && !ne_pci_dev->failed && ne_cmd_frees_slot(cmd_type)) {
		ne_pci_dev->failed = true;

		dev_err(&pdev->dev, "Slot not freed, cmd type=%u [rc=%d], not sending more cmds\n",
			cmd_type, rc);
	}

	mutex_unlock(&ne_pci_dev->pci_dev_mutex);

	return rc;
}

/**
 * ne_reply_handler() - Interrupt handler for retrieving a reply matching a
 *			request sent to the PCI device for enclave lifetime
 *			management.
 * @irq:	Received interrupt for a reply sent by the PCI device.
 * @args:	PCI device private data structure.
 *
 * Context: Interrupt context.
 * Return:
 * * IRQ_HANDLED on handled interrupt.
 */
static irqreturn_t ne_reply_handler(int irq, void *args)
{
	struct ne_pci_dev *ne_pci_dev = (struct ne_pci_dev *)args;

	atomic_set(&ne_pci_dev->cmd_reply_avail, 1);

	/* TODO: Update to _interruptible. */
	wake_up(&ne_pci_dev->cmd_reply_wait_q);

	return IRQ_HANDLED;
}

/**
 * ne_event_work_handler() - Work queue handler for notifying enclaves on a
 *			     state change received by the event interrupt
 *			     handler.
 * @work:	Item containing the NE PCI device for which an out-of-band event
 *		was issued.
 *
 * An out-of-band event is being issued by the Nitro Hypervisor when at least
 * one enclave is changing state without client interaction.
 *
 * Context: Work queue context.
 */
static void ne_event_work_handler(struct work_struct *work)
{
	struct ne_pci_dev_cmd_reply cmd_reply = {};
	struct ne_enclave *ne_enclave = NULL;
	struct ne_pci_dev *ne_pci_dev =
		container_of(work, struct ne_pci_dev, notify_work);
	struct pci_dev *pdev = ne_pci_dev->pdev;
	int rc = -EINVAL;
	struct slot_info_req slot_info_req = {};

	/*
	 * A release holds these locks for as long as the device takes to free
	 * the slot, which can be minutes, so wait killable: that is not
	 * reported as a hung task. The worker gets no signal, so the locks do
	 * not fail.
	 */
	if (mutex_lock_killable(&ne_pci_dev->enclaves_list_mutex))
		return;

	/*
	 * Iterate over all enclaves registered for the Nitro Enclaves
	 * PCI device and determine for which enclave(s) the out-of-band event
	 * is corresponding to.
	 */
	list_for_each_entry(ne_enclave, &ne_pci_dev->enclaves_list, enclave_list_entry) {
		/*
		 * An enclave that is not running gets no event, and one that is
		 * being set up can hold its mutex for long, so pass over it
		 * without waiting for the mutex. Its start queues this work
		 * again.
		 */
		if (READ_ONCE(ne_enclave->state) != NE_STATE_RUNNING)
			continue;

		if (mutex_lock_killable(&ne_enclave->enclave_info_mutex))
			break;

		/*
		 * Enclaves that were never started cannot receive out-of-band
		 * events.
		 */
		if (ne_enclave->state != NE_STATE_RUNNING)
			goto unlock;

		slot_info_req.slot_uid = ne_enclave->slot_uid;

		rc = ne_do_request(pdev, SLOT_INFO,
				   &slot_info_req, sizeof(slot_info_req),
				   &cmd_reply, sizeof(cmd_reply));
		if (rc < 0) {
			dev_err(&pdev->dev, "Error in slot info [rc=%d]\n", rc);

			goto unlock;
		}

		/* Notify enclave process that the enclave state changed. */
		if (ne_enclave->state != cmd_reply.info.state) {
			WRITE_ONCE(ne_enclave->state, cmd_reply.info.state);

			ne_enclave->has_event = true;

			wake_up_interruptible(&ne_enclave->eventq);
		}

unlock:
		 mutex_unlock(&ne_enclave->enclave_info_mutex);
	}

	mutex_unlock(&ne_pci_dev->enclaves_list_mutex);
}

/**
 * ne_event_handler() - Interrupt handler for PCI device out-of-band events.
 *			This interrupt does not supply any data in the MMIO
 *			region. It notifies a change in the state of any of
 *			the launched enclaves.
 * @irq:	Received interrupt for an out-of-band event.
 * @args:	PCI device private data structure.
 *
 * Context: Interrupt context.
 * Return:
 * * IRQ_HANDLED on handled interrupt.
 */
static irqreturn_t ne_event_handler(int irq, void *args)
{
	struct ne_pci_dev *ne_pci_dev = (struct ne_pci_dev *)args;

	queue_work(ne_pci_dev->event_wq, &ne_pci_dev->notify_work);

	return IRQ_HANDLED;
}

/**
 * ne_setup_msix() - Setup MSI-X vectors for the PCI device.
 * @pdev:	PCI device to setup the MSI-X for.
 *
 * Context: Process context.
 * Return:
 * * 0 on success.
 * * Negative return value on failure.
 */
static int ne_setup_msix(struct pci_dev *pdev)
{
	struct ne_pci_dev *ne_pci_dev = pci_get_drvdata(pdev);
	int nr_vecs = 0;
	int rc = -EINVAL;

	nr_vecs = pci_msix_vec_count(pdev);
	if (nr_vecs < 0) {
		rc = nr_vecs;

		dev_err(&pdev->dev, "Error in getting vec count [rc=%d]\n", rc);

		return rc;
	}

	rc = pci_alloc_irq_vectors(pdev, nr_vecs, nr_vecs, PCI_IRQ_MSIX);
	if (rc < 0) {
		dev_err(&pdev->dev, "Error in alloc MSI-X vecs [rc=%d]\n", rc);

		return rc;
	}

	/*
	 * This IRQ gets triggered every time the PCI device responds to a
	 * command request. The reply is then retrieved, reading from the MMIO
	 * space of the PCI device.
	 */
	rc = request_irq(pci_irq_vector(pdev, NE_VEC_REPLY), ne_reply_handler,
			 0, "enclave_cmd", ne_pci_dev);
	if (rc < 0) {
		dev_err(&pdev->dev, "Error in request irq reply [rc=%d]\n", rc);

		goto free_irq_vectors;
	}

	ne_pci_dev->event_wq = create_singlethread_workqueue("ne_pci_dev_wq");
	if (!ne_pci_dev->event_wq) {
		rc = -ENOMEM;

		dev_err(&pdev->dev, "Cannot get wq for dev events [rc=%d]\n", rc);

		goto free_reply_irq_vec;
	}

	INIT_WORK(&ne_pci_dev->notify_work, ne_event_work_handler);

	/*
	 * This IRQ gets triggered every time any enclave's state changes. Its
	 * handler then scans for the changes and propagates them to the user
	 * space.
	 */
	rc = request_irq(pci_irq_vector(pdev, NE_VEC_EVENT), ne_event_handler,
			 0, "enclave_evt", ne_pci_dev);
	if (rc < 0) {
		dev_err(&pdev->dev, "Error in request irq event [rc=%d]\n", rc);

		goto destroy_wq;
	}

	return 0;

destroy_wq:
	destroy_workqueue(ne_pci_dev->event_wq);
free_reply_irq_vec:
	free_irq(pci_irq_vector(pdev, NE_VEC_REPLY), ne_pci_dev);
free_irq_vectors:
	pci_free_irq_vectors(pdev);

	return rc;
}

/**
 * ne_teardown_msix() - Teardown MSI-X vectors for the PCI device.
 * @pdev:	PCI device to teardown the MSI-X for.
 *
 * Context: Process context.
 */
static void ne_teardown_msix(struct pci_dev *pdev)
{
	struct ne_pci_dev *ne_pci_dev = pci_get_drvdata(pdev);

	free_irq(pci_irq_vector(pdev, NE_VEC_EVENT), ne_pci_dev);

	flush_work(&ne_pci_dev->notify_work);
	destroy_workqueue(ne_pci_dev->event_wq);

	free_irq(pci_irq_vector(pdev, NE_VEC_REPLY), ne_pci_dev);

	pci_free_irq_vectors(pdev);
}

/**
 * ne_mux_binding_rcu_free() - RCU callback freeing one enclave notification
 *			       binding.
 * @head:	RCU head of the binding to free.
 *
 * Context: Softirq or process context.
 */
static void ne_mux_binding_rcu_free(struct rcu_head *head)
{
	struct ne_mux_binding *binding = container_of(head,
						      struct ne_mux_binding,
						      rcu);

	eventfd_ctx_put(binding->ctx);

	kfree(binding);
}

void ne_mux_binding_free_rcu(struct ne_mux_binding *binding)
{
	call_rcu(&binding->rcu, ne_mux_binding_rcu_free);
}

/**
 * ne_mux_scan() - Deliver the bits set in the bitmap of a pooled vector that it
 *		   has a binding for.
 * @mux_vec:	Multiplexer state of the pooled vector.
 *
 * A bit is delivered by an atomic read-modify-write that clears it as it reads
 * it, so a bit this vector has no binding for stays set. It is left set on
 * purpose: a queue can be kicked before user space has bound an eventfd to it,
 * and a bit taken out of the bitmap on the strength of a binding that is not
 * there yet is a kick nobody can ever be told about. The bit waits instead, and
 * the bind of that queue takes it and delivers it. A bit is cleared without
 * being delivered only for an index whose binding has just been erased: by
 * ne_mux_drop_bit(), or by a scan that took the bit and then found the binding
 * gone.
 *
 * So a set bit is consumed at most once, and exactly once if a scan finds a
 * binding for it or a bind for its index runs. A bit whose index is never bound
 * is consumed never, and stays set until the page is reclaimed when the device
 * unbinds. A bit whose bind is still coming looks the same to the driver, so it
 * holds both.
 *
 * The bound only ever rises, so a scan reads every word a binding has reached
 * into and not only the words the bindings of the moment need.
 *
 * Context: Interrupt context. Called with the RCU read-side held.
 * Return:
 * * true if the scan found no set bit with a binding, false if it found at
 *   least one.
 */
static bool ne_mux_scan(struct ne_mux_vec *mux_vec)
{
	struct ne_pci_dev *ne_pci_dev = mux_vec->ne_pci_dev;
	u32 bits_per_word = BITS_PER_TYPE(*mux_vec->bitmap);
	u32 nr_words = READ_ONCE(mux_vec->max_bit) / bits_per_word + 1;
	bool empty = true;
	u32 i = 0;

	for (i = 0; i < nr_words; i++) {
		u64 word = READ_ONCE(mux_vec->bitmap[i]);

		while (word) {
			u32 bit = i * bits_per_word + __ffs64(word);
			unsigned long notify_index = bit * ne_pci_dev->mux_nr_vecs +
						     mux_vec->vec_rel;
			struct ne_mux_binding *binding = NULL;

			word &= word - 1;

			binding = xa_load(&ne_pci_dev->notify_xa, notify_index);
			if (!binding)
				continue;

			empty = false;

			if (!test_and_clear_bit(bit, (unsigned long *)mux_vec->bitmap))
				continue;

			/*
			 * A rebind can replace the binding between the load above
			 * and the bit taken here. The rebind stores its binding
			 * before it tries to take the bit, and test_and_clear_bit()
			 * is fully ordered on both sides, also when it finds the bit
			 * clear, so a bit taken here after that attempt sees the new
			 * binding. Load it again and signal the binding that load
			 * returns, or drop the kick if the entry is gone. An unbind
			 * waits for this handler before the index can be bound
			 * again, so this load never returns a binding made after
			 * the unbind.
			 */
			binding = xa_load(&ne_pci_dev->notify_xa, notify_index);
			if (!binding)
				continue;

			atomic64_inc(&mux_vec->nr_delivered);
			atomic64_inc(&binding->nr_signals);

			eventfd_signal(binding->ctx);
		}
	}

	return empty;
}

/**
 * ne_mux_handler() - Interrupt handler for one pooled MSI-X vector.
 * @irq:	Interrupt line the pooled vector is on.
 * @data:	Multiplexer state of the pooled vector.
 *
 * Context: Interrupt context.
 * Return:
 * * IRQ_HANDLED on interrupt handled.
 */
static irqreturn_t ne_mux_handler(int irq, void *data)
{
	struct ne_mux_vec *mux_vec = data;
	u32 pass = 0;

	atomic64_inc(&mux_vec->nr_interrupts);

	/*
	 * xa_load() drops its own RCU read-side before it returns, so take one
	 * here to keep a binding alive for as long as it is dereferenced.
	 */
	rcu_read_lock();

	/*
	 * The device sets a bit and then raises the interrupt, and one interrupt
	 * can stand for several bits, so a scan can miss a bit set while it runs
	 * or one past the bound it read. The device raises for every bit it sets
	 * whatever the bitmap holds, so such a bit has an interrupt of its own
	 * still to come and reaches its eventfd on that one. Scanning again,
	 * reading the bound again, delivers it on this interrupt instead, so stop
	 * on the first scan that finds no bound bit. Stopping on an empty bitmap
	 * instead would wait for a read a bit no bind is coming for never gives.
	 * NE_MUX_MAX_PASSES caps the scans either way, so a device that goes on
	 * setting bits cannot hold the handler.
	 */
	do {
		if (ne_mux_scan(mux_vec))
			break;
	} while (++pass < NE_MUX_MAX_PASSES);

	rcu_read_unlock();

	return IRQ_HANDLED;
}

/*
 * The multiplexer's debugfs files, under /sys/kernel/debug/nitro_enclaves/.
 *
 *   mux_vectors		one row per pooled MSI-X vector
 *   notifications		one row per bound enclave notification
 *
 * A row is rendered without serialising against the handler or against a bind,
 * so it holds a snapshot of each counter and not one of the pool.
 */

static int ne_mux_vectors_show(struct seq_file *s, void *unused)
{
	struct ne_pci_dev *ne_pci_dev = s->private;
	u32 i = 0;

	seq_puts(s, "vector msix interrupts delivered max_bit\n");

	for (i = 0; i < ne_pci_dev->mux_nr_vecs; i++) {
		struct ne_mux_vec *mux_vec = &ne_pci_dev->mux[i];

		seq_printf(s, "%6u %4u %10lld %9lld %7u\n",
			   i, ne_pci_dev->mux_vec_base + i,
			   atomic64_read(&mux_vec->nr_interrupts),
			   atomic64_read(&mux_vec->nr_delivered),
			   READ_ONCE(mux_vec->max_bit));
	}

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(ne_mux_vectors);

static int ne_notifications_show(struct seq_file *s, void *unused)
{
	struct ne_pci_dev *ne_pci_dev = s->private;
	struct ne_mux_binding *binding = NULL;
	unsigned long notify_index = 0;

	seq_puts(s, "index vector bit signals\n");

	/*
	 * A replaced or erased binding is freed after a grace period by
	 * ne_mux_binding_free_rcu(), so hold the RCU read side across the walk
	 * the way ne_mux_handler() does. seq_printf() renders into the
	 * seq_file buffer and does not sleep.
	 */
	rcu_read_lock();

	xa_for_each(&ne_pci_dev->notify_xa, notify_index, binding)
		seq_printf(s, "%5lu %6lu %3lu %7lld\n",
			   notify_index,
			   notify_index % ne_pci_dev->mux_nr_vecs,
			   notify_index / ne_pci_dev->mux_nr_vecs,
			   atomic64_read(&binding->nr_signals));

	rcu_read_unlock();

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(ne_notifications);

/**
 * ne_mux_teardown() - Take the interrupt multiplexer bitmaps back from the
 *		       device.
 * @pdev:	PCI device to take the multiplexer bitmaps back from.
 *
 * Context: Process context.
 */
static void ne_mux_teardown(struct pci_dev *pdev)
{
	struct ne_pci_dev *ne_pci_dev = pci_get_drvdata(pdev);
	struct ne_mux_binding *binding = NULL;
	unsigned long notify_index = 0;
	u32 i = 0;

	/*
	 * The walk in ne_notifications_show() is kept safe by the RCU read
	 * side against the deferred free, and not against the loop below,
	 * which frees the surviving bindings outright. Take the files away
	 * first: debugfs_remove_recursive() waits for a reader that is already
	 * in one.
	 */
	debugfs_remove_recursive(ne_pci_dev->debugfs_dir);
	ne_pci_dev->debugfs_dir = NULL;

	if (!ne_pci_dev->mux)
		return;

	iowrite32(NE_MUX_SHUTDOWN_ON, ne_pci_dev->iomem_base + NE_MUX_SHUTDOWN);

	for (i = 0; i < ne_pci_dev->mux_nr_vecs; i++) {
		if (!ne_pci_dev->mux[i].bitmap)
			continue;

		if (ne_pci_dev->mux[i].irq_requested)
			free_irq(pci_irq_vector(pdev,
						ne_pci_dev->mux_vec_base + i),
				 &ne_pci_dev->mux[i]);

		free_page((unsigned long)ne_pci_dev->mux[i].bitmap);
	}

	kfree(ne_pci_dev->mux);

	ne_pci_dev->mux = NULL;
	ne_pci_dev->mux_nr_vecs = 0;

	xa_for_each(&ne_pci_dev->notify_xa, notify_index, binding) {
		xa_erase(&ne_pci_dev->notify_xa, notify_index);

		eventfd_ctx_put(binding->ctx);

		kfree(binding);
	}

	/*
	 * Freeing the handlers above quiesced the readers that hold no lock,
	 * and the loop above freed every binding that outlived them. Wait for
	 * the callbacks a replaced binding already queued, so that none of
	 * them runs once the module text is gone.
	 */
	rcu_barrier();

	xa_destroy(&ne_pci_dev->notify_xa);
}

/**
 * ne_mux_setup() - Read the interrupt multiplexer geometry from the device.
 * @pdev:	PCI device to read the multiplexer geometry of.
 *
 * The multiplexer registers only exist on a device that publishes a
 * vendor-specific capability, so a device without one leaves the pool unused
 * and reads no multiplexer register at all.
 *
 * Context: Process context.
 * Return:
 * * 0 on success.
 * * Negative return value on failure.
 */
static int ne_mux_setup(struct pci_dev *pdev)
{
	struct ne_pci_dev *ne_pci_dev = pci_get_drvdata(pdev);
	int msix_nr_vecs = 0;
	u32 nr_vecs = 0;
	u32 vec_base = 0;
	int rc = -EINVAL;
	u32 i = 0;

	if (!ne_pci_dev->has_vendor_cap)
		return 0;

	nr_vecs = ioread16(ne_pci_dev->iomem_base + NE_MUX_NUM_VECTORS);
	if (!nr_vecs)
		return 0;

	vec_base = ioread16(ne_pci_dev->iomem_base + NE_MUX_VECTOR_BASE);
	msix_nr_vecs = pci_msix_vec_count(pdev);

	/*
	 * An enclave whose queues cannot reach the pool binds them to the
	 * reply and event vectors instead, which costs interrupt throughput
	 * and no functionality. Refusing to probe would take Nitro Enclaves
	 * away from the parent altogether.
	 */
	if (nr_vecs > NE_MUX_MAX_VECTORS || vec_base <= NE_VEC_EVENT ||
	    msix_nr_vecs < 0 || vec_base + nr_vecs > (u32)msix_nr_vecs) {
		dev_dbg(&pdev->dev, "Unusable multiplexer pool of %u vectors at vector %u\n",
			nr_vecs, vec_base);

		return 0;
	}

	ne_pci_dev->mux = kcalloc(nr_vecs, sizeof(*ne_pci_dev->mux),
				  GFP_KERNEL);
	if (!ne_pci_dev->mux)
		return -ENOMEM;

	ne_pci_dev->mux_nr_vecs = nr_vecs;
	ne_pci_dev->mux_vec_base = vec_base;

	xa_init(&ne_pci_dev->notify_xa);

	for (i = 0; i < nr_vecs; i++) {
		u16 donate_err = 0;
		int irq = 0;

		ne_pci_dev->mux[i].bitmap = (u64 *)get_zeroed_page(GFP_KERNEL);
		if (!ne_pci_dev->mux[i].bitmap) {
			rc = -ENOMEM;

			goto teardown_mux;
		}

		/*
		 * On a kernel without a 64-bit MMIO accessor this write is two
		 * 32-bit writes, low half first, so the device sees a complete
		 * address only once the high half has arrived. The device is
		 * expected to take the donation from the high half and not from
		 * the low one, which is also what lets the outcome be read back
		 * right after.
		 */
		writeq(virt_to_phys(ne_pci_dev->mux[i].bitmap),
		       ne_pci_dev->iomem_base + NE_MUX_DONATE_BASE +
		       i * sizeof(u64));

		donate_err = ioread16(ne_pci_dev->iomem_base +
				      NE_MUX_DONATE_ERR);
		if (donate_err) {
			dev_err(&pdev->dev, "Error in bitmap donate for vector %u [err=%u]\n",
				i, donate_err);

			rc = -EIO;

			goto teardown_mux;
		}

		ne_pci_dev->mux[i].ne_pci_dev = ne_pci_dev;
		ne_pci_dev->mux[i].vec_rel = i;

		irq = pci_irq_vector(pdev, vec_base + i);
		if (irq < 0) {
			rc = irq;

			goto teardown_mux;
		}

		rc = request_irq(irq, ne_mux_handler, 0, "enclave_mux",
				 &ne_pci_dev->mux[i]);
		if (rc < 0) {
			dev_err(&pdev->dev, "Error in request irq mux [rc=%d]\n", rc);

			goto teardown_mux;
		}

		ne_pci_dev->mux[i].irq_requested = true;
	}

	ne_pci_dev->debugfs_dir = debugfs_create_dir("nitro_enclaves", NULL);

	debugfs_create_file("mux_vectors", 0400, ne_pci_dev->debugfs_dir,
			    ne_pci_dev, &ne_mux_vectors_fops);
	debugfs_create_file("notifications", 0400, ne_pci_dev->debugfs_dir,
			    ne_pci_dev, &ne_notifications_fops);

	return 0;

teardown_mux:
	ne_mux_teardown(pdev);

	return rc;
}

/**
 * ne_pci_dev_enable() - Select the PCI device version and enable it.
 * @pdev:	PCI device to select version for and then enable.
 *
 * Context: Process context.
 * Return:
 * * 0 on success.
 * * Negative return value on failure.
 */
static int ne_pci_dev_enable(struct pci_dev *pdev)
{
	u8 dev_enable_reply = 0;
	u16 dev_version_reply = 0;
	struct ne_pci_dev *ne_pci_dev = pci_get_drvdata(pdev);

	iowrite16(NE_VERSION_MAX, ne_pci_dev->iomem_base + NE_VERSION);

	dev_version_reply = ioread16(ne_pci_dev->iomem_base + NE_VERSION);
	if (dev_version_reply != NE_VERSION_MAX) {
		dev_err(&pdev->dev, "Error in pci dev version cmd\n");

		return -EIO;
	}

	iowrite8(NE_ENABLE_ON, ne_pci_dev->iomem_base + NE_ENABLE);

	dev_enable_reply = ioread8(ne_pci_dev->iomem_base + NE_ENABLE);
	if (dev_enable_reply != NE_ENABLE_ON) {
		dev_err(&pdev->dev, "Error in pci dev enable cmd\n");

		return -EIO;
	}

	return 0;
}

/**
 * ne_pci_dev_disable() - Disable the PCI device.
 * @pdev:	PCI device to disable.
 *
 * Context: Process context.
 */
static void ne_pci_dev_disable(struct pci_dev *pdev)
{
	u8 dev_disable_reply = 0;
	struct ne_pci_dev *ne_pci_dev = pci_get_drvdata(pdev);
	int rc;

	iowrite8(NE_ENABLE_OFF, ne_pci_dev->iomem_base + NE_ENABLE);

	/*
	 * Check for NE_ENABLE_OFF in a loop, to handle cases when the device
	 * state is not immediately set to disabled and going through a
	 * transitory state of disabling.
	 */
	rc = readx_poll_timeout(ioread8, ne_pci_dev->iomem_base + NE_ENABLE,
				dev_disable_reply,
				dev_disable_reply == NE_ENABLE_OFF,
				10 * USEC_PER_MSEC,
				NE_FREE_TIMEOUT_MSECS * USEC_PER_MSEC);
	if (rc < 0)
		dev_err(&pdev->dev, "Error in pci dev disable cmd\n");
}

/**
 * ne_pci_dev_detach_enclaves() - Cut the enclaves off the NE PCI device that
 *				  goes away.
 * @ne_pci_dev:	Private data associated with the PCI device.
 *
 * A device with a slot pool refuses SLOT_POOL_SHUTDOWN while one of its slots
 * is in use, and the pages it was donated would stay with it. Each enclave is
 * therefore stopped and its slot freed here, before ne_slot_pool_release()
 * runs, the same way as on release. An enclave gives its memory and CPUs back
 * when its file is released, if the device freed its slot here. An enclave
 * whose file is already gone is one the device did not free on release, and
 * it keeps both.
 *
 * Context: Process context. This function is called with ne_devs.lock held
 *	    for writing.
 */
static void ne_pci_dev_detach_enclaves(struct ne_pci_dev *ne_pci_dev)
{
	struct ne_enclave *ne_enclave = NULL;
	struct ne_enclave *ne_enclave_tmp = NULL;

	/*
	 * The event worker can hold the list mutex across a command to every
	 * running enclave, so wait for it idle.
	 */
	ne_mutex_lock_idle(&ne_pci_dev->enclaves_list_mutex);

	list_for_each_entry_safe(ne_enclave, ne_enclave_tmp,
				 &ne_pci_dev->enclaves_list, enclave_list_entry) {
		list_del(&ne_enclave->enclave_list_entry);

		mutex_lock(&ne_enclave->enclave_info_mutex);

		ne_enclave->slot_freed = !ne_enclave_free_slot(ne_pci_dev, ne_enclave);
		ne_enclave->detached = true;
		ne_enclave->has_event = true;

		wake_up_interruptible(&ne_enclave->eventq);

		mutex_unlock(&ne_enclave->enclave_info_mutex);
	}

	mutex_unlock(&ne_pci_dev->enclaves_list_mutex);
}

/**
 * ne_slot_pool_read_geometry() - Read how much memory the slot pool wants.
 * @pdev:	PCI device to read the slot pool registers of.
 *
 * The slot pool registers only exist on a device that publishes a
 * vendor-specific capability, so a device without one keeps a zero ceiling and
 * reads no slot pool register at all. A device that stores its slot
 * descriptors itself reports a zero ceiling and the driver donates nothing to
 * it. A device that asks for parent memory is only usable if it asks in units
 * the driver can allocate, so a granularity other than 2 MiB leaves the
 * ceiling at zero as well.
 *
 * Context: Process context.
 */
static void ne_slot_pool_read_geometry(struct pci_dev *pdev)
{
	struct ne_pci_dev *ne_pci_dev = pci_get_drvdata(pdev);
	u32 size, align;

	if (!ne_pci_dev->has_vendor_cap)
		return;

	ne_pci_dev->slot_pool_max = ioread16(ne_pci_dev->iomem_base + NE_SLOT_POOL_MAX);
	if (!ne_pci_dev->slot_pool_max)
		return;

	size = ioread32(ne_pci_dev->iomem_base + NE_SLOT_POOL_GRAN_SIZE);
	align = ioread32(ne_pci_dev->iomem_base + NE_SLOT_POOL_GRAN_ALIGN);
	if (size != SZ_2M || align != SZ_2M) {
		dev_dbg(&pdev->dev, "Slot pool granularity size=%u align=%u unusable\n",
			size, align);

		ne_pci_dev->slot_pool_max = 0;

		return;
	}

	ne_pci_dev->slot_pool_gran = size;
}

/**
 * ne_read_device_caps() - Read what the device reports about itself.
 * @ne_pci_dev:	PCI device state to read the registers of.
 * @matched_flags:	Where the launch flags the device reports go.
 * @max_devices:	Where the number of devices it reports goes.
 *
 * The registers are part of the block a vendor-specific capability publishes,
 * so a device without one is not read at all and both values come back zero.
 * A device that has the block and reports zero in one of them names no value
 * for it, which is also what a device predating that register reads as. A
 * caller cannot tell those apart, so a zero is not an answer it can refuse a
 * launch on.
 *
 * The registers are read on every call. A hypervisor update changes
 * which flags the host implements and how many devices it lets one enclave
 * have, so a caller asking after one gets what the host implements now.
 *
 * Context: Process context.
 */
void ne_read_device_caps(struct ne_pci_dev *ne_pci_dev, u32 *matched_flags,
			 u16 *max_devices)
{
	*matched_flags = 0;
	*max_devices = 0;

	if (!ne_pci_dev->has_vendor_cap)
		return;

	*matched_flags = ioread32(ne_pci_dev->iomem_base + NE_MATCHED_FLAGS) &
			 NE_ENCLAVE_FLAG_MATCHED_MASK;
	*max_devices = ioread16(ne_pci_dev->iomem_base + NE_MAX_DEVICES);
}

/**
 * ne_slot_pool_alloc_run() - Allocate one run for the slot pool.
 * @nr_pages:	Number of pages in the run.
 * @pref_nid:	NUMA node to try first.
 * @out_cma:	Set to the CMA area the run came from.
 *
 * ne_alloc_contig() confines a run to the node it is given, which is what an
 * enclave needs. A run in the slot pool is read and written by the device
 * alone, so it can sit on any node that has memory, and a pool that stops
 * growing because one node ran out is worth less than a pool spread over
 * several. So walk the nodes that have memory, starting at @pref_nid, and take
 * the first run any of them serves.
 *
 * A caller runs on a node that need not have memory of its own, and there is no
 * run to be had from such a node, so a @pref_nid outside the set of nodes that
 * have memory starts the walk at the first node that does. The walk then covers
 * every node that can serve it.
 *
 * Context: Process context.
 * Return: the first page of the run, NULL when no node served one, or the
 *	   ERR_PTR() ne_alloc_contig() returned.
 */
static struct page *ne_slot_pool_alloc_run(unsigned long nr_pages,
					   int pref_nid, struct cma **out_cma)
{
	int nid = pref_nid;
	struct page *page;
	int nr_nodes;
	int i;

	nr_nodes = num_node_state(N_MEMORY);
	if (nr_nodes < 1)
		return NULL;

	if (pref_nid < 0 || pref_nid >= MAX_NUMNODES ||
	    !node_state(pref_nid, N_MEMORY))
		nid = first_node(node_states[N_MEMORY]);

	for (i = 0; i < nr_nodes; i++) {
		page = ne_alloc_contig(nr_pages, nid, out_cma);

		/*
		 * An error ends the walk along with a run: only a node that had
		 * no run to give leaves NULL behind, and only then does the next
		 * node get asked.
		 */
		if (page)
			return page;

		nid = next_node_in(nid, node_states[N_MEMORY]);
	}

	return NULL;
}

/**
 * ne_slot_pool_donate_base() - Donate the base run of the slot pool.
 * @pdev:	PCI device to donate to.
 *
 * The device turns down a donation to the slot pool until it has the base
 * run, so the base run is donated before any other donation. Donating a
 * second time is a no-op.
 *
 * A donation the device never answered was submitted with the run's physical
 * address in it, so the run is recorded as donated and left to
 * ne_slot_pool_release() rather than given back.
 *
 * Context: Process context. This function is called with the enclaves list
 *	    mutex held.
 * Return:
 * * 0 on success or if the base run has already been donated.
 * * -EINTR if a fatal signal arrived while a run was being zeroed.
 * * Negative return value on failure.
 * * -ETIMEDOUT, or any other code ne_request_unanswered() names, if the
 *   request went unanswered, in which case the run stays recorded as donated
 *   because the driver cannot establish that the device refused it. A device
 *   that answers such a code itself lands here too and costs one held run.
 */
static int ne_slot_pool_donate_base(struct pci_dev *pdev)
{
	struct ne_pci_dev *ne_pci_dev = pci_get_drvdata(pdev);
	struct ne_pci_dev_cmd_reply cmd_reply = {};
	struct slot_pool_donate_req donate_req = {};
	struct cma *cma = NULL;
	unsigned long nr_pages;
	struct page *page;
	u32 size;
	int rc;

	if (ne_pci_dev->slot_pool_base_page)
		return 0;

	size = ioread32(ne_pci_dev->iomem_base + NE_SLOT_POOL_BASE_SIZE);
	if (!size || !IS_ALIGNED(size, PAGE_SIZE)) {
		dev_warn(&pdev->dev, "Slot pool base size=%u unusable\n", size);

		return -EOPNOTSUPP;
	}

	nr_pages = size >> PAGE_SHIFT;

	page = ne_slot_pool_alloc_run(nr_pages, numa_node_id(), &cma);
	if (IS_ERR_OR_NULL(page)) {
		rc = page ? PTR_ERR(page) : -ENOMEM;

		dev_warn(&pdev->dev,
			 "Slot pool base size=%u not allocated [rc=%d]\n",
			 size, rc);

		return rc;
	}

	donate_req.paddr = page_to_phys(page);

	rc = ne_do_request(pdev, SLOT_POOL_BASE_DONATE,
			   &donate_req, sizeof(donate_req),
			   &cmd_reply, sizeof(cmd_reply));
	if (rc < 0) {
		dev_err_ratelimited(&pdev->dev, "Error in slot pool base donate [rc=%d]\n",
				    rc);

		/*
		 * A request the device never answered was submitted with the
		 * run's physical address in it, and there is nothing to cancel
		 * it with, so the device may take the run yet.
		 * ne_request_unanswered() picks out that case. Record the run as
		 * donated, so that ne_slot_pool_release() owns it from here the
		 * way it owns a donation the device accepted. The errors left
		 * over say the device answered to refuse the donation, or never
		 * saw it, and the run is the parent's again.
		 */
		if (ne_request_unanswered(rc)) {
			ne_pci_dev->slot_pool_base_page = page;
			ne_pci_dev->slot_pool_base_cma = cma;
			ne_pci_dev->slot_pool_base_nr_pages = nr_pages;
		} else {
			ne_contig_free_run(cma, page, nr_pages);
		}

		return rc;
	}

	ne_pci_dev->slot_pool_base_page = page;
	ne_pci_dev->slot_pool_base_cma = cma;
	ne_pci_dev->slot_pool_base_nr_pages = nr_pages;

	return 0;
}

/**
 * ne_slot_pool_donate() - Donate one granularity of pages to the slot pool.
 * @pdev:	PCI device to donate to.
 *
 * A donation raises the number of slots the pool has room for, up to the
 * ceiling the device reports, and a pool that has reached that ceiling takes no
 * further donation. The pool takes as many of these as the device will
 * hold. Probe makes one and a write to slot_pool/limit makes the rest.
 *
 * Context: Process context. This function is called with the enclaves list
 *	    mutex held.
 * Return:
 * * 0 on success.
 * * -ENOSPC if the pool has reached the ceiling the device reports.
 * * -EINTR if a fatal signal arrived while a run was being zeroed.
 * * Negative return value on failure.
 * * -ETIMEDOUT, or any other code ne_request_unanswered() names, if the
 *   request went unanswered, in which case the run stays recorded as donated
 *   because the driver cannot establish that the device refused it. A device
 *   that answers such a code itself lands here too and costs one held run.
 */
static int ne_slot_pool_donate(struct pci_dev *pdev)
{
	struct ne_pci_dev *ne_pci_dev = pci_get_drvdata(pdev);
	struct ne_pci_dev_cmd_reply cmd_reply = {};
	struct slot_pool_donate_req donate_req = {};
	struct ne_slot_pool_run *run;
	struct cma *cma = NULL;
	unsigned long nr_pages;
	struct page *page;
	int rc;

	if (!ne_pci_dev->slot_pool_gran)
		return -EOPNOTSUPP;

	if (ioread16(ne_pci_dev->iomem_base + NE_SLOT_POOL_LIMIT) >=
	    ne_pci_dev->slot_pool_max)
		return -ENOSPC;

	nr_pages = ne_pci_dev->slot_pool_gran >> PAGE_SHIFT;

	run = kzalloc_obj(*run);
	if (!run)
		return -ENOMEM;

	page = ne_slot_pool_alloc_run(nr_pages, numa_node_id(), &cma);
	if (IS_ERR_OR_NULL(page)) {
		rc = page ? PTR_ERR(page) : -ENOMEM;

		dev_warn(&pdev->dev,
			 "Slot pool granularity size=%u not allocated [rc=%d]\n",
			 ne_pci_dev->slot_pool_gran, rc);

		kfree(run);

		return rc;
	}

	run->page = page;
	run->cma = cma;
	run->nr_pages = nr_pages;

	donate_req.paddr = page_to_phys(page);

	rc = ne_do_request(pdev, SLOT_POOL_DONATE,
			   &donate_req, sizeof(donate_req),
			   &cmd_reply, sizeof(cmd_reply));
	if (rc < 0) {
		dev_err_ratelimited(&pdev->dev, "Error in slot pool donate [rc=%d]\n", rc);

		/*
		 * Record a run whose donation went unanswered as donated
		 * instead of giving it back, as ne_slot_pool_donate_base()
		 * does and for the same reason.
		 */
		if (ne_request_unanswered(rc)) {
			list_add(&run->node, &ne_pci_dev->slot_pool_meta_runs);
			ne_pci_dev->slot_pool_meta_nr++;
		} else {
			ne_contig_free_run(cma, page, nr_pages);
			kfree(run);
		}

		return rc;
	}

	list_add(&run->node, &ne_pci_dev->slot_pool_meta_runs);
	ne_pci_dev->slot_pool_meta_nr++;

	return 0;
}

/*
 * Size of one run of memory the slot pool takes, and of the span the driver
 * offers so that the device can place such a run inside it. A run begins on a
 * boundary of its own size in the device's address space, and an address the
 * parent aligns does not stay aligned once the device has mapped it, so the
 * parent cannot place the run itself. A span of twice the size holds a run the
 * device can place wherever the span begins.
 */
#define NE_SLOT_POOL_MEM_SIZE	SZ_128M
#define NE_SLOT_POOL_MEM_SPAN	(2 * NE_SLOT_POOL_MEM_SIZE)

/**
 * ne_slot_pool_donate_nid() - Pick the node the next memory donation comes from.
 * @nr_donated:	Number of runs of memory the slot pool already holds.
 *
 * The device turns a run of donated memory into memory it gives to enclaves, and
 * the host grows the zone it takes that memory from on the node the run sits on.
 * Every donation coming from one node grows that node's zone alone, so the
 * enclaves the host places on any other node run on memory out of a zone that
 * never grew, and the host runs that zone out and takes every enclave on the
 * machine down with it. So spread the donations instead: step through the nodes
 * that have memory in time with the runs already held, and successive donations
 * come from successive nodes.
 *
 * A node that has no run to give costs a donation nothing, because
 * ne_slot_pool_alloc_run() carries on from the node named here to the rest.
 *
 * Context: Process context.
 * Return: the node the donation is to come from first.
 */
static int ne_slot_pool_donate_nid(unsigned int nr_donated)
{
	int nr_nodes = num_node_state(N_MEMORY);
	unsigned int steps;
	unsigned int i;
	int nid;

	if (nr_nodes < 1)
		return numa_node_id();

	steps = nr_donated % (unsigned int)nr_nodes;
	nid = first_node(node_states[N_MEMORY]);

	for (i = 0; i < steps; i++)
		nid = next_node_in(nid, node_states[N_MEMORY]);

	return nid;
}

/**
 * ne_slot_pool_mem_donate() - Donate a run of memory to the slot pool.
 * @pdev:	PCI device to donate to.
 *
 * The device counts the slots the pool's records support and the slots its
 * memory supports separately, and hands out the smaller of the two counts.
 * This donation raises the second count.
 *
 * The driver offers a span and the device answers with the run it took out of
 * it, so the pages before and after that run go back to the allocator and the
 * run alone stays recorded. A device that answers without naming a run inside
 * the span leaves the whole span recorded, because which of the span's pages
 * the device is using is then not established.
 *
 * Context: Process context. This function is called with the enclaves list
 *	    mutex held.
 * Return:
 * * 0 on success.
 * * -EINTR if a fatal signal arrived while the span was being zeroed.
 * * Negative return value on failure.
 * * -ETIMEDOUT, or any other code ne_request_unanswered() names, if the
 *   request went unanswered, in which case the span stays recorded as donated
 *   because the driver cannot establish that the device refused it. A device
 *   that answers such a code itself lands here too and costs one held span.
 */
static int ne_slot_pool_mem_donate(struct pci_dev *pdev)
{
	const unsigned long span_pages = NE_SLOT_POOL_MEM_SPAN >> PAGE_SHIFT;
	const unsigned long run_pages = NE_SLOT_POOL_MEM_SIZE >> PAGE_SHIFT;
	struct ne_pci_dev *ne_pci_dev = pci_get_drvdata(pdev);
	struct slot_pool_mem_donate_req donate_req = {};
	struct ne_pci_dev_cmd_reply cmd_reply = {};
	u64 span_paddr, taken_paddr, taken_size;
	unsigned long head_pages, tail_pages;
	struct ne_slot_pool_run *run;
	struct cma *cma = NULL;
	struct page *page;
	int rc;

	run = kzalloc_obj(*run);
	if (!run)
		return -ENOMEM;

	page = ne_slot_pool_alloc_run(span_pages,
				      ne_slot_pool_donate_nid(ne_pci_dev->slot_pool_mem_nr),
				      &cma);
	if (IS_ERR_OR_NULL(page)) {
		rc = page ? PTR_ERR(page) : -ENOMEM;

		dev_warn(&pdev->dev,
			 "Slot pool memory span size=%u not allocated [rc=%d]\n",
			 NE_SLOT_POOL_MEM_SPAN, rc);

		kfree(run);

		return rc;
	}

	span_paddr = page_to_phys(page);

	run->page = page;
	run->cma = cma;
	run->nr_pages = span_pages;

	donate_req.paddr = span_paddr;
	donate_req.size = NE_SLOT_POOL_MEM_SPAN;

	rc = ne_do_request(pdev, SLOT_POOL_MEM_DONATE,
			   &donate_req, sizeof(donate_req),
			   &cmd_reply, sizeof(cmd_reply));
	if (rc < 0) {
		dev_err_ratelimited(&pdev->dev,
				    "Error in slot pool memory donate [rc=%d]\n",
				    rc);

		/*
		 * Record a span whose donation went unanswered as donated
		 * instead of giving it back, as ne_slot_pool_donate_base() does
		 * and for the same reason. The whole span is recorded, because
		 * the run the device took out of it is what the answer that
		 * never came would have named.
		 */
		if (ne_request_unanswered(rc)) {
			list_add(&run->node, &ne_pci_dev->slot_pool_mem_runs);
			ne_pci_dev->slot_pool_mem_nr++;
		} else {
			ne_contig_free_run(cma, page, span_pages);
			kfree(run);
		}

		return rc;
	}

	taken_paddr = cmd_reply.mem_donate.consumed_paddr;
	taken_size = cmd_reply.mem_donate.consumed_size;

	/*
	 * The run the device names has to be one run's worth, inside the span
	 * it was offered, and to begin on a page boundary of the span, since
	 * the pages given back are counted from where it begins. The device
	 * places the run on a boundary of its own address space, which the
	 * span's physical address says nothing about, so where in the span it
	 * begins is only bounded, not fixed.
	 */
	if (taken_size == NE_SLOT_POOL_MEM_SIZE &&
	    taken_paddr >= span_paddr &&
	    taken_paddr - span_paddr <=
		    NE_SLOT_POOL_MEM_SPAN - NE_SLOT_POOL_MEM_SIZE &&
	    IS_ALIGNED(taken_paddr - span_paddr, PAGE_SIZE)) {
		head_pages = (taken_paddr - span_paddr) >> PAGE_SHIFT;
		tail_pages = span_pages - head_pages - run_pages;

		run->page = page + head_pages;
		run->nr_pages = run_pages;

		if (head_pages)
			ne_contig_free_run(cma, page, head_pages);

		if (tail_pages)
			ne_contig_free_run(cma, run->page + run_pages,
					   tail_pages);
	} else {
		dev_warn(&pdev->dev,
			 "Slot pool memory span kept, the device took paddr=0x%llx size=0x%llx\n",
			 taken_paddr, taken_size);
	}

	list_add(&run->node, &ne_pci_dev->slot_pool_mem_runs);
	ne_pci_dev->slot_pool_mem_nr++;

	return 0;
}

/**
 * ne_slot_pool_limits() - Read how many slots each half of the slot pool has
 *			   room for.
 * @pdev:	PCI device to read the slot pool limits of.
 * @cmd_reply:	Reply the limits are read out of, valid on success.
 *
 * The reply is a snapshot. A caller that donates on the strength of it and then
 * reads it again holds the enclaves list mutex across both.
 *
 * Context: Process context.
 * Return:
 * * 0 on success.
 * * Negative return value on failure.
 */
static int ne_slot_pool_limits(struct pci_dev *pdev,
			       struct ne_pci_dev_cmd_reply *cmd_reply)
{
	u8 unused = 0;

	return ne_do_request(pdev, SLOT_POOL_GET_LIMITS,
			     &unused, sizeof(unused),
			     cmd_reply, sizeof(*cmd_reply));
}

/**
 * ne_slot_pool_effective_limit() - Read how many slots the parent can use out
 *				    of a reply the device filled.
 * @cmd_reply:	Reply a SLOT_POOL_GET_LIMITS filled.
 *
 * A slot needs room in both halves of the pool, so the number of slots the
 * parent can use is the smaller of the two the device reports.
 *
 * Context: Process context.
 * Return: the number of slots the parent can use.
 */
static u16 ne_slot_pool_effective_limit(const struct ne_pci_dev_cmd_reply *cmd_reply)
{
	return min(cmd_reply->limits.meta_limit, cmd_reply->limits.mem_limit);
}

/**
 * ne_slot_pool_grow() - Grow the slot pool until it holds @target slots.
 * @pdev:	PCI device to donate to.
 * @target:	Number of slots the pool is to hold.
 *
 * The device hands out the smaller of the slots its records support and the
 * slots its memory supports, so each round donates to whichever of the two is
 * behind and then asks the device for both counts again. Neither is behind
 * when the two are level, and a round donates to both then, because a
 * donation to one half of a level pair leaves the smaller count where it was.
 *
 * A round that leaves both counts where they were ends the growth: the device
 * took every donation the round offered and got no further with any of them,
 * and another round would allocate again for the same answer.
 *
 * The pool only grows. A run the device accepted cannot be taken back on its
 * own, so growth that stops short leaves the pool at the size it reached.
 *
 * Context: Process context. This function is called with the enclaves list
 *	    mutex held.
 * Return:
 * * 0 once the pool holds @target slots or more.
 * * -EOPNOTSUPP on a device that takes no donation.
 * * -EINVAL where @target is above the number of slots the device allows.
 * * -ENOSPC where a round raised neither count and the pool is below @target.
 * * -EINTR if a fatal signal arrived while a run was being zeroed.
 * * Negative return value on failure.
 */
int ne_slot_pool_grow(struct pci_dev *pdev, u16 target)
{
	struct ne_pci_dev *ne_pci_dev = pci_get_drvdata(pdev);
	struct ne_pci_dev_cmd_reply cmd_reply = {};
	u16 effective;
	int rc;

	if (!ne_pci_dev->slot_pool_max)
		return -EOPNOTSUPP;

	if (target > ne_pci_dev->slot_pool_max)
		return -EINVAL;

	rc = ne_slot_pool_donate_base(pdev);
	if (rc < 0)
		return rc;

	rc = ne_slot_pool_limits(pdev, &cmd_reply);
	if (rc < 0)
		return rc;

	effective = ne_slot_pool_effective_limit(&cmd_reply);

	while (effective < target) {
		u16 meta_before = cmd_reply.limits.meta_limit;
		u16 mem_before = cmd_reply.limits.mem_limit;

		if (cmd_reply.limits.mem_limit <= cmd_reply.limits.meta_limit) {
			rc = ne_slot_pool_mem_donate(pdev);
			if (rc < 0)
				return rc;
		}

		if (cmd_reply.limits.meta_limit <= cmd_reply.limits.mem_limit) {
			rc = ne_slot_pool_donate(pdev);
			if (rc < 0)
				return rc;
		}

		rc = ne_slot_pool_limits(pdev, &cmd_reply);
		if (rc < 0)
			return rc;

		if (cmd_reply.limits.meta_limit <= meta_before &&
		    cmd_reply.limits.mem_limit <= mem_before)
			return -ENOSPC;

		effective = ne_slot_pool_effective_limit(&cmd_reply);
	}

	return 0;
}

/**
 * enum ne_slot_pool_runs_owner - Who keeps the runs of a drained list.
 * @NE_RUNS_TO_ALLOCATOR:	The device handed the runs back, so they go back
 *				to the allocator.
 * @NE_RUNS_STAY_WITH_DEVICE:	The device may still use the runs, so only the
 *				records of them go away.
 */
enum ne_slot_pool_runs_owner {
	NE_RUNS_TO_ALLOCATOR,
	NE_RUNS_STAY_WITH_DEVICE,
};

/**
 * ne_slot_pool_runs_drain() - Empty a list of donated runs.
 * @runs:	List of runs to empty.
 * @nr:		Count of runs on @runs, set to zero.
 * @owner:	Who keeps the runs.
 *
 * Context: Process context. This function is called with the enclaves list
 *	    mutex held.
 */
static void ne_slot_pool_runs_drain(struct list_head *runs, unsigned int *nr,
				    enum ne_slot_pool_runs_owner owner)
{
	struct ne_slot_pool_run *run, *next;

	list_for_each_entry_safe(run, next, runs, node) {
		if (owner == NE_RUNS_TO_ALLOCATOR)
			ne_contig_free_run(run->cma, run->page, run->nr_pages);

		list_del(&run->node);
		kfree(run);
	}

	*nr = 0;
}

/**
 * ne_slot_pool_release() - Take the whole slot pool back from the device.
 * @pdev:	PCI device to take the pool back from.
 *
 * The device keeps a slot's descriptor in a page the parent donated, and
 * SLOT_POOL_SHUTDOWN names no slot, so a pool taken back while the device still
 * has a slot is parent memory the device goes on writing after the allocator has
 * handed it to somebody else. ne_pci_dev_detach_enclaves() frees the slot of
 * every enclave before this runs, and the device refuses SLOT_POOL_SHUTDOWN
 * while a slot it would not free is still in use. A SLOT_POOL_SHUTDOWN that
 * fails leaves the pages with the device whatever the failure was: a refusal
 * means the device still has the pool, and an answer that never came means it
 * may still have it.
 *
 * A donation that was never answered is recorded as donated, and the pages stay
 * with the device: ne_do_request() sends no command after one that went
 * unanswered, so SLOT_POOL_SHUTDOWN fails as well.
 *
 * Context: Process context.
 */
static void ne_slot_pool_release(struct pci_dev *pdev)
{
	struct ne_pci_dev *ne_pci_dev = pci_get_drvdata(pdev);
	struct ne_pci_dev_cmd_reply cmd_reply = {};
	struct slot_pool_shutdown_req shutdown_req = {};
	int rc;

	if (!ne_pci_dev->slot_pool_base_page)
		return;

	mutex_lock(&ne_pci_dev->enclaves_list_mutex);

	rc = ne_do_request(pdev, SLOT_POOL_SHUTDOWN,
			   &shutdown_req, sizeof(shutdown_req),
			   &cmd_reply, sizeof(cmd_reply));
	if (rc < 0) {
		dev_err(&pdev->dev, "Error in slot pool shutdown [rc=%d]\n", rc);

		goto forget_runs;
	}

	ne_slot_pool_runs_drain(&ne_pci_dev->slot_pool_meta_runs,
				&ne_pci_dev->slot_pool_meta_nr,
				NE_RUNS_TO_ALLOCATOR);
	ne_slot_pool_runs_drain(&ne_pci_dev->slot_pool_mem_runs,
				&ne_pci_dev->slot_pool_mem_nr,
				NE_RUNS_TO_ALLOCATOR);

	ne_contig_free_run(ne_pci_dev->slot_pool_base_cma,
			   ne_pci_dev->slot_pool_base_page,
			   ne_pci_dev->slot_pool_base_nr_pages);

	ne_pci_dev->slot_pool_base_page = NULL;
	ne_pci_dev->slot_pool_base_cma = NULL;

	goto unlock_mutex;

forget_runs:
	/*
	 * The device keeps these runs, so only the records of them go, and the
	 * pages they name stay the device's for as long as it is bound.
	 */
	ne_slot_pool_runs_drain(&ne_pci_dev->slot_pool_meta_runs,
				&ne_pci_dev->slot_pool_meta_nr,
				NE_RUNS_STAY_WITH_DEVICE);
	ne_slot_pool_runs_drain(&ne_pci_dev->slot_pool_mem_runs,
				&ne_pci_dev->slot_pool_mem_nr,
				NE_RUNS_STAY_WITH_DEVICE);

unlock_mutex:
	mutex_unlock(&ne_pci_dev->enclaves_list_mutex);
}

/**
 * ne_slot_pool_in_use() - Count the enclaves holding a slot.
 * @ne_pci_dev:	Device whose enclaves to count.
 *
 * An enclave holds one slot from the moment the device allocates it until the
 * device frees it, so the enclaves the driver has a record of are the slots
 * in use, including those whose slot the device did not free when their file
 * was closed.
 *
 * Context: Process context. This function is called with the enclaves list
 *	    mutex held.
 * Return: Number of enclaves holding a slot.
 */
static unsigned int ne_slot_pool_in_use(struct ne_pci_dev *ne_pci_dev)
{
	struct ne_enclave *ne_enclave;
	unsigned int n = 0;

	list_for_each_entry(ne_enclave, &ne_pci_dev->enclaves_list,
			    enclave_list_entry)
		n++;

	return n;
}

/*
 * slot_pool/ sysfs group on the Nitro Enclaves misc device: report what the
 * driver donated to the device's slot pool, what the device asked for, and how
 * many enclaves the pools carry.
 *
 *   /sys/devices/virtual/misc/nitro_enclaves/slot_pool/
 *
 * The device counts each of its two pools in slots and an enclave needs one in
 * both, so the number of enclaves that can exist is whichever pool carries
 * fewer, and limit reports that number rather than either pool's own. Writing
 * limit donates to the pool that is behind until both carry what was asked
 * for. The other files say what was donated, how large the runs the device
 * asked for were and which allocator served them, which is what an operator
 * needs to decide whether a larger CMA reservation would have changed the
 * outcome. A device that keeps its slot descriptors itself asks for nothing
 * and reports max as 0, and then the group is not created at all, so nothing
 * here sends a command to a device that does not know it. limit is root only,
 * because even its read sends the device a command.
 *
 * Every file here takes the enclaves list mutex, and so does every donation
 * and ne_slot_pool_release(), so a read sees the pool between donations and
 * never part way through one, and a read during teardown sees it whole or
 * gone. Reads and writes land only between misc_register() and
 * misc_deregister(), and neither sits inside a region that mutex covers, so a
 * read waits on a donation, a write or an enclave and never on a teardown that
 * is waiting on the read. base_size is a device register and the mutex says
 * nothing about the device, so it is what the device reports at the moment of
 * the read. A read answers -ENODEV where no device is bound.
 */

#define NE_SLOT_POOL_ATTR(_name, _fmt, _expr)					\
static ssize_t _name##_show(struct device *dev,					\
			    struct device_attribute *attr, char *buf)		\
{										\
	struct ne_pci_dev *ne_pci_dev = ne_devs.ne_pci_dev;			\
	ssize_t n;								\
										\
	if (!ne_pci_dev)							\
		return -ENODEV;							\
										\
	n = mutex_lock_killable(&ne_pci_dev->enclaves_list_mutex);			\
	if (n)									\
		return n;							\
										\
	n = sysfs_emit(buf, _fmt "\n", _expr);					\
	mutex_unlock(&ne_pci_dev->enclaves_list_mutex);				\
										\
	return n;								\
}										\
static DEVICE_ATTR_RO(_name)

NE_SLOT_POOL_ATTR(max, "%u", ne_pci_dev->slot_pool_max);
NE_SLOT_POOL_ATTR(granularity, "%u", ne_pci_dev->slot_pool_gran);
NE_SLOT_POOL_ATTR(base_size, "%u",
		  ioread32(ne_pci_dev->iomem_base + NE_SLOT_POOL_BASE_SIZE));
NE_SLOT_POOL_ATTR(base_donated, "%d", !!ne_pci_dev->slot_pool_base_page);
NE_SLOT_POOL_ATTR(gran_donated, "%u", ne_pci_dev->slot_pool_meta_nr);
NE_SLOT_POOL_ATTR(in_use, "%u", ne_slot_pool_in_use(ne_pci_dev));

#undef NE_SLOT_POOL_ATTR

/*
 * limit is hand-written rather than generated: its read issues a command that
 * can fail, which the macro's single expression has no way to return, and it
 * is the only file in the group that is written.
 */
static ssize_t limit_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	struct ne_pci_dev *ne_pci_dev = ne_devs.ne_pci_dev;
	struct ne_pci_dev_cmd_reply cmd_reply = {};
	ssize_t rc;

	if (!ne_pci_dev)
		return -ENODEV;

	rc = mutex_lock_killable(&ne_pci_dev->enclaves_list_mutex);
	if (rc)
		return rc;

	rc = ne_slot_pool_limits(ne_pci_dev->pdev, &cmd_reply);
	if (rc >= 0)
		rc = sysfs_emit(buf, "%u\n",
				ne_slot_pool_effective_limit(&cmd_reply));

	mutex_unlock(&ne_pci_dev->enclaves_list_mutex);

	return rc;
}

static ssize_t limit_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	struct ne_pci_dev *ne_pci_dev = ne_devs.ne_pci_dev;
	struct ne_pci_dev_cmd_reply cmd_reply = {};
	u16 target;
	ssize_t rc;

	if (!ne_pci_dev)
		return -ENODEV;

	rc = kstrtou16(buf, 0, &target);
	if (rc < 0)
		return rc;

	rc = mutex_lock_killable(&ne_pci_dev->enclaves_list_mutex);
	if (rc)
		return rc;

	rc = ne_slot_pool_limits(ne_pci_dev->pdev, &cmd_reply);
	if (rc < 0)
		goto unlock;

	if (target < ne_slot_pool_effective_limit(&cmd_reply)) {
		rc = -EOPNOTSUPP;
		goto unlock;
	}

	rc = ne_slot_pool_grow(ne_pci_dev->pdev, target);
	if (rc < 0)
		goto unlock;

	rc = count;
unlock:
	mutex_unlock(&ne_pci_dev->enclaves_list_mutex);

	return rc;
}
static DEVICE_ATTR_ADMIN_RW(limit);

static struct attribute *ne_slot_pool_attrs[] = {
	&dev_attr_max.attr,
	&dev_attr_limit.attr,
	&dev_attr_granularity.attr,
	&dev_attr_base_size.attr,
	&dev_attr_base_donated.attr,
	&dev_attr_gran_donated.attr,
	&dev_attr_in_use.attr,
	NULL,
};

/*
 * Visibility is evaluated when the misc device registers, which probe does
 * only after it has read the slot pool geometry. A device without the vendor
 * capability reports max as 0, so it has no group, and base_size is a register
 * with no defined value on such a device.
 */
static bool ne_slot_pool_group_visible(struct kobject *kobj)
{
	struct ne_pci_dev *ne_pci_dev = ne_devs.ne_pci_dev;

	return ne_pci_dev && ne_pci_dev->slot_pool_max;
}

static umode_t ne_slot_pool_attr_visible(struct kobject *kobj,
					 struct attribute *attr, int n)
{
	struct ne_pci_dev *ne_pci_dev = ne_devs.ne_pci_dev;

	if (attr == &dev_attr_base_size.attr && !ne_pci_dev->has_vendor_cap)
		return 0;

	return attr->mode;
}

DEFINE_SYSFS_GROUP_VISIBLE(ne_slot_pool);

const struct attribute_group ne_slot_pool_group = {
	.name		= "slot_pool",
	.attrs		= ne_slot_pool_attrs,
	.is_visible	= SYSFS_GROUP_VISIBLE(ne_slot_pool),
};

/**
 * ne_pci_probe() - Probe function for the NE PCI device.
 * @pdev:	PCI device to match with the NE PCI driver.
 * @id :	PCI device id table associated with the NE PCI driver.
 *
 * Context: Process context.
 * Return:
 * * 0 on success.
 * * Negative return value on failure.
 */
static int ne_pci_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct ne_pci_dev *ne_pci_dev = NULL;
	int rc = -EINVAL;

	ne_pci_dev = kzalloc_obj(*ne_pci_dev);
	if (!ne_pci_dev)
		return -ENOMEM;

	rc = pci_enable_device(pdev);
	if (rc < 0) {
		dev_err(&pdev->dev, "Error in pci dev enable [rc=%d]\n", rc);

		goto free_ne_pci_dev;
	}

	pci_set_master(pdev);

	rc = pci_request_regions_exclusive(pdev, "nitro_enclaves");
	if (rc < 0) {
		dev_err(&pdev->dev, "Error in pci request regions [rc=%d]\n", rc);

		goto disable_pci_dev;
	}

	ne_pci_dev->iomem_base = pci_iomap(pdev, PCI_BAR_NE, 0);
	if (!ne_pci_dev->iomem_base) {
		rc = -ENOMEM;

		dev_err(&pdev->dev, "Error in pci iomap [rc=%d]\n", rc);

		goto release_pci_regions;
	}

	/*
	 * A device without a doorbell window serves every enclave operation
	 * that does not involve a virtqueue, so carry on without one.
	 */
	ne_pci_dev->doorbell_base = pci_iomap(pdev, PCI_BAR_NE_DOORBELL, 0);
	if (ne_pci_dev->doorbell_base)
		ne_pci_dev->doorbell_len =
			pci_resource_len(pdev, PCI_BAR_NE_DOORBELL);

	pci_set_drvdata(pdev, ne_pci_dev);

	atomic_set(&ne_pci_dev->cmd_reply_avail, 0);
	init_waitqueue_head(&ne_pci_dev->cmd_reply_wait_q);
	INIT_LIST_HEAD(&ne_pci_dev->enclaves_list);
	INIT_LIST_HEAD(&ne_pci_dev->slot_pool_meta_runs);
	INIT_LIST_HEAD(&ne_pci_dev->slot_pool_mem_runs);
	mutex_init(&ne_pci_dev->enclaves_list_mutex);
	mutex_init(&ne_pci_dev->pci_dev_mutex);
	ne_pci_dev->pdev = pdev;

	/*
	 * Launch flags, the multiplexer and the slot pool registers are
	 * implemented by a device that publishes a vendor-specific capability,
	 * and a read of a register the device does not implement has no defined
	 * value. The answer holds
	 * for the life of the device, so look it up once here.
	 */
	ne_pci_dev->has_vendor_cap =
		pci_find_capability(pdev, PCI_CAP_ID_VNDR) != 0;

	rc = ne_setup_msix(pdev);
	if (rc < 0) {
		dev_err(&pdev->dev, "Error in pci dev msix setup [rc=%d]\n", rc);

		goto iounmap_pci_bar;
	}

	ne_pci_dev_disable(pdev);

	rc = ne_pci_dev_enable(pdev);
	if (rc < 0) {
		dev_err(&pdev->dev, "Error in ne_pci_dev enable [rc=%d]\n", rc);

		goto teardown_msix;
	}

	rc = ne_mux_setup(pdev);
	if (rc < 0) {
		dev_err(&pdev->dev, "Error in mux setup [rc=%d]\n", rc);

		goto pci_dev_disable;
	}

	down_write(&ne_devs.lock);

	/*
	 * The driver keeps a single device in ne_devs, and the enclaves and the
	 * misc device belong to it.
	 */
	if (ne_devs.ne_pci_dev) {
		dev_err(&pdev->dev, "Another NE PCI device is bound already\n");

		rc = -EBUSY;

		goto unlock_ne_devs;
	}

	ne_devs.ne_pci_dev = ne_pci_dev;

	ne_slot_pool_read_geometry(pdev);

	if (ne_pci_dev->slot_pool_max) {
		const char *stage;

		mutex_lock(&ne_pci_dev->enclaves_list_mutex);

		rc = ne_slot_pool_donate_base(pdev);
		if (rc < 0) {
			stage = "base";
		} else {
			rc = ne_slot_pool_donate(pdev);
			stage = "granularity";
		}

		mutex_unlock(&ne_pci_dev->enclaves_list_mutex);

		if (rc < 0)
			dev_warn(&pdev->dev,
				 "No slot donated to the slot pool [stage=%s rc=%d]\n",
				 stage, rc);
	}

	rc = misc_register(ne_devs.ne_misc_dev);
	if (rc < 0) {
		dev_err(&pdev->dev, "Error in misc dev register [rc=%d]\n", rc);

		goto disable_ne_pci_dev;
	}

	up_write(&ne_devs.lock);

	rc = ne_cpu_pool_sysfs_init();
	if (rc < 0) {
		dev_err(&pdev->dev, "Error in cpu pool sysfs init [rc=%d]\n",
			rc);

		goto deregister_misc_dev;
	}

	return 0;

deregister_misc_dev:
	down_write(&ne_devs.lock);
	ne_pci_dev_detach_enclaves(ne_pci_dev);
	misc_deregister(ne_devs.ne_misc_dev);
disable_ne_pci_dev:
	ne_slot_pool_release(pdev);
	ne_devs.ne_pci_dev = NULL;
unlock_ne_devs:
	up_write(&ne_devs.lock);
pci_dev_disable:
	ne_mux_teardown(pdev);
	ne_pci_dev_disable(pdev);
teardown_msix:
	ne_teardown_msix(pdev);
iounmap_pci_bar:
	pci_set_drvdata(pdev, NULL);
	if (ne_pci_dev->doorbell_base)
		pci_iounmap(pdev, ne_pci_dev->doorbell_base);
	pci_iounmap(pdev, ne_pci_dev->iomem_base);
release_pci_regions:
	pci_release_regions(pdev);
disable_pci_dev:
	pci_disable_device(pdev);
free_ne_pci_dev:
	kfree(ne_pci_dev);

	return rc;
}

/**
 * ne_pci_remove() - Remove function for the NE PCI device.
 * @pdev:	PCI device associated with the NE PCI driver.
 *
 * Context: Process context.
 */
static void ne_pci_remove(struct pci_dev *pdev)
{
	struct ne_pci_dev *ne_pci_dev = pci_get_drvdata(pdev);

	ne_cpu_pool_sysfs_exit();

	down_write(&ne_devs.lock);

	ne_pci_dev_detach_enclaves(ne_pci_dev);

	misc_deregister(ne_devs.ne_misc_dev);

	ne_slot_pool_release(pdev);

	ne_devs.ne_pci_dev = NULL;

	ne_mux_teardown(pdev);

	ne_pci_dev_disable(pdev);

	ne_teardown_msix(pdev);

	pci_set_drvdata(pdev, NULL);

	if (ne_pci_dev->doorbell_base)
		pci_iounmap(pdev, ne_pci_dev->doorbell_base);

	pci_iounmap(pdev, ne_pci_dev->iomem_base);

	pci_release_regions(pdev);

	pci_disable_device(pdev);

	kfree(ne_pci_dev);

	up_write(&ne_devs.lock);
}

/**
 * ne_pci_shutdown() - Shutdown function for the NE PCI device.
 * @pdev:	PCI device associated with the NE PCI driver.
 *
 * Context: Process context.
 */
static void ne_pci_shutdown(struct pci_dev *pdev)
{
	struct ne_pci_dev *ne_pci_dev = pci_get_drvdata(pdev);

	if (!ne_pci_dev)
		return;

	ne_cpu_pool_sysfs_exit();

	down_write(&ne_devs.lock);

	ne_pci_dev_detach_enclaves(ne_pci_dev);

	misc_deregister(ne_devs.ne_misc_dev);

	ne_slot_pool_release(pdev);

	ne_devs.ne_pci_dev = NULL;

	ne_mux_teardown(pdev);

	ne_pci_dev_disable(pdev);

	ne_teardown_msix(pdev);

	pci_set_drvdata(pdev, NULL);

	if (ne_pci_dev->doorbell_base)
		pci_iounmap(pdev, ne_pci_dev->doorbell_base);

	pci_iounmap(pdev, ne_pci_dev->iomem_base);

	pci_release_regions(pdev);

	pci_disable_device(pdev);

	kfree(ne_pci_dev);

	up_write(&ne_devs.lock);
}

/*
 * TODO: Add suspend / resume functions for power management w/ CONFIG_PM, if
 * needed.
 */
/* NE PCI device driver. */
struct pci_driver ne_pci_driver = {
	.name		= "nitro_enclaves",
	.id_table	= ne_pci_ids,
	.probe		= ne_pci_probe,
	.remove		= ne_pci_remove,
	.shutdown	= ne_pci_shutdown,
};
