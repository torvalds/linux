// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marvell Message Handling Unit
 *
 * Copyright (c) 2023, 2026 Marvell
 */

#define DRIVER_NAME	"marvell-mhu"

#define pr_fmt(fmt)	DRIVER_NAME ": " fmt

#include <linux/device/devres.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/mailbox_controller.h>
#include <linux/pci.h>

#define XCP_IS_SCP		0x0
#define DEV_IS_AP0		0x2
#define SCP_TO_AP_INTERRUPT	2
#define INT_VECS		3
#define ARBITRARY_VALUE		0xff

/* Device->XCP mailbox */
#define DEV_TO_XCP_MBOX			0xE1000

/* Device->XCP Interrupt status register */
#define DEV_TO_XCP_MBOX_INT		0xE1C00

/* XCP->Device mailbox */
#define XCP_TO_DEV_MBOX			0xD1000

/* XCP->Device Interrupt status register */
#define XCP_TO_DEV_MBOX_INT		0xD1C00

/* XCP->Device Interrupt Enable register */
#define XCP_TO_DEV_MBOX_INT_EN_W1S	0xD1C40

/* XCP->Device Interrupt Disable register */
#define XCP_TO_DEV_MBOX_INT_EN_W1C	0xD1CC0

#define MBOX_IRQ			BIT(0)

struct mrvl_mhu {
	/* SCP link information */
	void __iomem *base; /* tx_reg, rx_reg */
	int irq;
	struct mbox_controller ctrl;
	struct mbox_chan chan;
};

static inline u64 xcp_dev_reg_offset(u64 offt, u64 xcp, u64 dev)
{
	return offt | xcp << 36 | dev << 4;
}

/* Get the register offset used for the AP0 (main processor) <-> SCP co-processor mailbox */
static inline u64 scp_ap0(u64 offt)
{
	return xcp_dev_reg_offset(offt, XCP_IS_SCP, DEV_IS_AP0);
}

static inline void mrvl_mhu_flush(struct mrvl_mhu *mhu)
{
	/* Flush posted PCI writes with a readq() */
	readq(mhu->base + scp_ap0(XCP_TO_DEV_MBOX_INT));
}

static void mrvl_mhu_irq_ack(struct mrvl_mhu *mhu)
{
	/* Clear any pending interrupt. */
	writeq(MBOX_IRQ, mhu->base + scp_ap0(XCP_TO_DEV_MBOX_INT));
	mrvl_mhu_flush(mhu);
}

static irqreturn_t mrvl_mhu_rx_interrupt(int irq, void *p)
{
	struct mrvl_mhu *mhu = p;
	u64 val;

	/* Read interrupt status register */
	val = readq(mhu->base + scp_ap0(XCP_TO_DEV_MBOX_INT));
	if (!(val & MBOX_IRQ))
		return IRQ_NONE;

	/* Poke mbox */
	mbox_chan_received_data(&mhu->chan, NULL);

	mrvl_mhu_irq_ack(mhu);

	return IRQ_HANDLED;
}

static int mrvl_mhu_send_data(struct mbox_chan *chan, void *data)
{
	struct mrvl_mhu *mhu = chan->con_priv;

	/* signal SCP */
	writeq(ARBITRARY_VALUE, mhu->base + scp_ap0(DEV_TO_XCP_MBOX));

	return 0;
}

static bool mrvl_mhu_last_tx_done(struct mbox_chan *chan)
{
	struct mrvl_mhu *mhu = chan->con_priv;

	return !readq(mhu->base + scp_ap0(DEV_TO_XCP_MBOX_INT));
}

static int mrvl_mhu_startup(struct mbox_chan *chan)
{
	struct mrvl_mhu *mhu = chan->con_priv;

	mrvl_mhu_irq_ack(mhu);
	enable_irq(mhu->irq);

	writeq(MBOX_IRQ, mhu->base + scp_ap0(XCP_TO_DEV_MBOX_INT_EN_W1S));
	mrvl_mhu_flush(mhu);

	return 0;
}

static void mrvl_mhu_irq_disable(struct mrvl_mhu *mhu)
{
	writeq(MBOX_IRQ, mhu->base + scp_ap0(XCP_TO_DEV_MBOX_INT_EN_W1C));
	mrvl_mhu_flush(mhu);
}

static void mrvl_mhu_shutdown(struct mbox_chan *chan)
{
	struct mrvl_mhu *mhu = chan->con_priv;

	mrvl_mhu_irq_disable(mhu);
	synchronize_irq(mhu->irq);
	mrvl_mhu_irq_ack(mhu);

	disable_irq(mhu->irq);
}

static const struct mbox_chan_ops mrvl_mhu_chan_ops = {
	.startup = mrvl_mhu_startup,
	.shutdown = mrvl_mhu_shutdown,
	.send_data = mrvl_mhu_send_data,
	.last_tx_done = mrvl_mhu_last_tx_done,
};

static int mrvl_mhu_setup_irq(struct mrvl_mhu *mhu, struct pci_dev *pdev)
{
	struct device *dev = &pdev->dev;
	int nvec;

	/* Make sure IRQ generation is disabled */
	mrvl_mhu_irq_disable(mhu);
	mrvl_mhu_irq_ack(mhu);

	nvec = pci_alloc_irq_vectors(pdev, INT_VECS, INT_VECS, PCI_IRQ_MSIX);
	if (nvec < 0)
		return nvec;

	mhu->irq = pci_irq_vector(pdev, SCP_TO_AP_INTERRUPT);
	if (mhu->irq < 0)
		return mhu->irq;

	return devm_request_irq(dev, mhu->irq, mrvl_mhu_rx_interrupt,
				IRQF_NO_AUTOEN, "mvl-mhu", mhu);
}

static int mrvl_mhu_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct device *dev = &pdev->dev;
	struct mrvl_mhu *mhu;
	int ret;

	/* Only support PCI devices with a corresponding OF node. */
	if (!dev->of_node)
		return -ENODEV;
	if (!of_device_is_compatible(dev->of_node, "pci177d,a067"))
		return -EINVAL;

	mhu = devm_kzalloc(dev, sizeof(*mhu), GFP_KERNEL);
	if (!mhu)
		return -ENOMEM;

	mhu->chan = (struct mbox_chan) {
		.con_priv = mhu,
	};

	mhu->ctrl = (struct mbox_controller){
		.chans = &mhu->chan,
		.num_chans = 1,
		.txdone_poll = true,
		.txpoll_period = 5,
		.ops = &mrvl_mhu_chan_ops,
		.dev = dev,
	};

	ret = pcim_enable_device(pdev);
	if (ret)
		return ret;

	pci_set_master(pdev);

	mhu->base = pcim_iomap_region(pdev, 0, DRIVER_NAME);
	if (IS_ERR(mhu->base))
		return PTR_ERR(mhu->base);

	/* Configure IRQ from SCP to AP */
	ret = mrvl_mhu_setup_irq(mhu, pdev);
	if (ret)
		return ret;

	return devm_mbox_controller_register(dev, &mhu->ctrl);
}

#define PCI_DEVICE_ID_CAVIUM_OCTEON_MHU	0xa067
static const struct pci_device_id mrvl_mhu_ids[] = {
	{ PCI_VDEVICE(CAVIUM, PCI_DEVICE_ID_CAVIUM_OCTEON_MHU) },
	{ 0 },
};
MODULE_DEVICE_TABLE(pci, mrvl_mhu_ids);

static struct pci_driver mrvl_mhu_driver = {
	.name = DRIVER_NAME,
	.id_table = mrvl_mhu_ids,
	.probe = mrvl_mhu_probe,
};
module_pci_driver(mrvl_mhu_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Marvell Message Handling Unit");
MODULE_AUTHOR("Sujeet Baranwal <sbaranwal@marvell.com>");
MODULE_AUTHOR("George Cherian <gcherian@marvell.com>");
