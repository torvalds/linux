// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2015, Sony Mobile Communications Inc.
 * Copyright (c) 2013, The Linux Foundation. All rights reserved.
 */

#include <linux/delay.h>
#include <linux/module.h>
#include <linux/skbuff.h>
#include <linux/rpmsg.h>

#include "qrtr.h"

struct qrtr_smd_dev {
	struct qrtr_endpoint ep;
	struct rpmsg_endpoint *channel;
	struct device *dev;
};

/* The rpmsg core opens the channel before it calls our probe, so the remote
 * may send packets before the QRTR endpoint is registered. SMD retries a
 * packet whose callback fails, but GLINK drops it, and losing the remote's
 * HELLO this way leaves the link without any service announcements. Packets
 * that arrive while the driver data is not set are therefore held in a
 * device resource. Once the endpoint is registered, probe posts them under
 * the lock and sets the driver data in the same section when none is left;
 * if probe fails or the driver is unbound, the driver core frees them.
 *
 * One lock for all devices is enough: the callback takes it only while the
 * driver data is not set, and before probe there is no per-device place to
 * keep a lock.
 */
static DEFINE_SPINLOCK(qrtr_smd_held_lock);

/* Packets are held only until probe posts them. Usually that is the
 * remote's HELLO and a few NEW_SERVER messages. Once this many packets are
 * held, the callback returns -EAGAIN, as it did before packets were held:
 * SMD keeps the packet in its FIFO and stops reading, GLINK drops it.
 */
#define QRTR_SMD_MAX_HELD	32

/* qrtr_endpoint_post() allocates with GFP_ATOMIC. When that failed before
 * packets were held, SMD kept the packet in its FIFO and tried it again
 * later. So probe tries a held packet again too, after a short sleep
 * without the lock that gives reclaim a chance. The sleeps are counted for
 * the whole drain, not per packet: at most nine (0.1 to 0.2 s, depending on
 * HZ). After the last one, a packet that still fails is dropped.
 */
#define QRTR_SMD_POST_SLEEPS	9
#define QRTR_SMD_POST_SLEEP_MS	10

static void qcom_smd_qrtr_held_release(struct device *dev, void *res)
{
	__skb_queue_purge(res);
}

static int qcom_smd_qrtr_post(struct qrtr_smd_dev *qdev, void *data, int len)
{
	int rc;

	rc = qrtr_endpoint_post(&qdev->ep, data, len);
	if (rc == -EINVAL) {
		dev_err(qdev->dev, "invalid ipcrouter packet\n");
		/* return 0 to let smd drop the packet */
		rc = 0;
	}

	return rc;
}

static int qcom_smd_qrtr_hold(struct rpmsg_device *rpdev, void *data, int len)
{
	struct qrtr_smd_dev *qdev;
	struct sk_buff_head *held;
	struct sk_buff *skb;
	unsigned long flags;
	int rc = 0;

	spin_lock_irqsave(&qrtr_smd_held_lock, flags);

	/* probe may have finished in the meantime */
	qdev = dev_get_drvdata(&rpdev->dev);
	if (qdev) {
		rc = qcom_smd_qrtr_post(qdev, data, len);
		goto out;
	}

	/* alloc_skb() takes an unsigned size; drop it as an invalid packet */
	if (len <= 0) {
		dev_err(&rpdev->dev, "invalid ipcrouter packet\n");
		goto out;
	}

	held = devres_find(&rpdev->dev, qcom_smd_qrtr_held_release, NULL, NULL);
	if (!held) {
		held = devres_alloc(qcom_smd_qrtr_held_release, sizeof(*held),
				    GFP_ATOMIC);
		if (!held) {
			rc = -ENOMEM;
			goto out;
		}
		__skb_queue_head_init(held);
		devres_add(&rpdev->dev, held);
	}

	if (skb_queue_len(held) >= QRTR_SMD_MAX_HELD) {
		rc = -EAGAIN;
		goto out;
	}

	skb = alloc_skb(len, GFP_ATOMIC);
	if (!skb) {
		rc = -ENOMEM;
		goto out;
	}
	skb_put_data(skb, data, len);
	__skb_queue_tail(held, skb);

out:
	spin_unlock_irqrestore(&qrtr_smd_held_lock, flags);

	return rc;
}

/* Post the packets held during probe, then publish @qdev. This runs under
 * qrtr_smd_held_lock with interrupts disabled, as qrtr_endpoint_post() runs
 * in the transports' interrupt handlers, and the driver data is set in the
 * same section once no held packet is left. While the lock is held, the
 * callback can't hold anything new, so one pass takes at most
 * QRTR_SMD_MAX_HELD packets. The lock is dropped only for the sleeps after
 * -ENOMEM, so there are at most QRTR_SMD_POST_SLEEPS + 1 passes.
 */
static void qcom_smd_qrtr_post_held(struct rpmsg_device *rpdev,
				    struct qrtr_smd_dev *qdev,
				    unsigned int *posted, unsigned int *dropped,
				    int *last_err)
{
	struct sk_buff_head *held;
	unsigned int sleeps = 0;
	struct sk_buff *skb;
	unsigned long flags;
	int rc;

	spin_lock_irqsave(&qrtr_smd_held_lock, flags);

	for (;;) {
		held = devres_find(&rpdev->dev, qcom_smd_qrtr_held_release,
				   NULL, NULL);
		skb = held ? skb_peek(held) : NULL;
		if (!skb) {
			dev_set_drvdata(&rpdev->dev, qdev);
			break;
		}

		rc = qrtr_endpoint_post(&qdev->ep, skb->data, skb->len);
		if (rc == -ENOMEM && sleeps < QRTR_SMD_POST_SLEEPS) {
			/* keep it at the head and try again after a sleep */
			spin_unlock_irqrestore(&qrtr_smd_held_lock, flags);
			msleep(QRTR_SMD_POST_SLEEP_MS);
			sleeps++;
			spin_lock_irqsave(&qrtr_smd_held_lock, flags);
			continue;
		}

		__skb_unlink(skb, held);
		if (rc) {
			*last_err = rc;
			kfree_skb(skb);
			(*dropped)++;
		} else {
			consume_skb(skb);
			(*posted)++;
		}
	}

	spin_unlock_irqrestore(&qrtr_smd_held_lock, flags);
}

/* from smd to qrtr */
static int qcom_smd_qrtr_callback(struct rpmsg_device *rpdev,
				  void *data, int len, void *priv, u32 addr)
{
	struct qrtr_smd_dev *qdev = dev_get_drvdata(&rpdev->dev);

	if (!qdev)
		return qcom_smd_qrtr_hold(rpdev, data, len);

	return qcom_smd_qrtr_post(qdev, data, len);
}

/* from qrtr to smd */
static int qcom_smd_qrtr_send(struct qrtr_endpoint *ep, struct sk_buff *skb)
{
	struct qrtr_smd_dev *qdev = container_of(ep, struct qrtr_smd_dev, ep);
	int rc;

	rc = skb_linearize(skb);
	if (rc)
		goto out;

	rc = rpmsg_send(qdev->channel, skb->data, skb->len);

out:
	if (rc)
		kfree_skb(skb);
	else
		consume_skb(skb);
	return rc;
}

static int qcom_smd_qrtr_probe(struct rpmsg_device *rpdev)
{
	unsigned int posted = 0, dropped = 0;
	struct qrtr_smd_dev *qdev;
	int last_err = 0;
	int rc;

	qdev = devm_kzalloc_obj(&rpdev->dev, *qdev);
	if (!qdev)
		return -ENOMEM;

	qdev->channel = rpdev->ept;
	qdev->dev = &rpdev->dev;
	qdev->ep.xmit = qcom_smd_qrtr_send;

	rc = qrtr_endpoint_register(&qdev->ep, QRTR_EP_NID_AUTO);
	if (rc)
		return rc;

	qcom_smd_qrtr_post_held(rpdev, qdev, &posted, &dropped, &last_err);
	if (dropped)
		dev_warn(&rpdev->dev,
			 "dropped %u of %u packets held during probe, last error %d\n",
			 dropped, posted + dropped, last_err);

	dev_dbg(&rpdev->dev,
		"Qualcomm SMD QRTR driver probed, held packets: %u posted, %u dropped\n",
		posted, dropped);

	return 0;
}

static void qcom_smd_qrtr_remove(struct rpmsg_device *rpdev)
{
	struct qrtr_smd_dev *qdev = dev_get_drvdata(&rpdev->dev);

	qrtr_endpoint_unregister(&qdev->ep);

	dev_set_drvdata(&rpdev->dev, NULL);
}

static const struct rpmsg_device_id qcom_smd_qrtr_smd_match[] = {
	{ "IPCRTR" },
	{}
};

static struct rpmsg_driver qcom_smd_qrtr_driver = {
	.probe = qcom_smd_qrtr_probe,
	.remove = qcom_smd_qrtr_remove,
	.callback = qcom_smd_qrtr_callback,
	.id_table = qcom_smd_qrtr_smd_match,
	.drv = {
		.name = "qcom_smd_qrtr",
	},
};

module_rpmsg_driver(qcom_smd_qrtr_driver);

MODULE_ALIAS("rpmsg:IPCRTR");
MODULE_DESCRIPTION("Qualcomm IPC-Router SMD interface driver");
MODULE_LICENSE("GPL v2");
