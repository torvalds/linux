// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2025-2026, Intel Corporation. All rights reserved.
 * Intel Management Engine Interface (Intel MEI) Linux driver
 * for CSC platforms.
 */

#include <linux/cleanup.h>
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/interrupt.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/pm_runtime.h>
#include <linux/sched.h>
#include <linux/types.h>

#include "client.h"
#include "hw-me-regs.h"
#include "hw-me.h"
#include "mei_dev.h"
#include "mei-trace.h"

#define MEI_CSC_HECI2_OFFSET 0x1000

static bool use_polling = true;
module_param(use_polling, bool, 0600);
MODULE_PARM_DESC(use_polling, "Use polling instead of interrupts");

static int mei_csc_read_fws(const struct mei_device *mdev, int where, const char *name, u32 *val)
{
	struct mei_me_hw *hw = to_me_hw(mdev);

	*val = ioread32(hw->mem_addr + where + 0xC00);
	trace_mei_reg_read(&mdev->dev, name, where, *val);
	return 0;
}

static int mei_csc_probe(struct pci_dev *pdev, const struct pci_device_id *ent)
{
	struct mei_dev_timeouts timeouts;
	struct device *dev = &pdev->dev;
	const struct mei_cfg *cfg;
	char __iomem *registers;
	struct mei_device *mdev;
	struct mei_me_hw *hw;
	int err;

	cfg = mei_me_get_cfg(ent->driver_data);
	if (!cfg)
		return -ENODEV;

	err = pcim_enable_device(pdev);
	if (err)
		return dev_err_probe(dev, err, "Failed to enable PCI device.\n");

	pci_set_master(pdev);

	registers = pcim_iomap_region(pdev, 0, KBUILD_MODNAME);
	if (IS_ERR(registers))
		return dev_err_probe(dev, PTR_ERR(registers), "Failed to get PCI region.\n");

	err = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(64));
	if (err)
		return dev_err_probe(dev, err, "No usable DMA configuration.\n");

	mei_fill_default_timeouts(&timeouts);
	timeouts.hw_ready = mei_secs_to_jiffies(MEI_HW_READY_TIMEOUT_EXTENDED_SEC);

	/* allocates and initializes the mei dev structure */
	mdev = mei_me_dev_init(dev, cfg, &timeouts);
	if (!mdev)
		return -ENOMEM;

	mdev->read_fws_need_resume = true;

	hw = to_me_hw(mdev);

	/*
	 * Both HECI1 and HECI2 are on this device, but only HECI2 is supported.
	 */
	hw->mem_addr = registers + MEI_CSC_HECI2_OFFSET;
	hw->read_fws = mei_csc_read_fws;

	/*
	 * mei_register() assumes ownership of mdev.
	 * No need to release it explicitly in error path.
	 */
	err = mei_register(mdev, dev);
	if (err)
		return err;

	pci_set_drvdata(pdev, mdev);

	if (use_polling) {
		dev_dbg(dev, "Using polling thread\n");
		hw->irq = -1;
	}

	/* use polling */
	if (mei_me_hw_use_polling(hw)) {
		mei_disable_interrupts(mdev);
		mei_clear_interrupts(mdev);
		init_waitqueue_head(&hw->wait_active);
		hw->is_active = true; /* start in active mode for initialization */
		hw->polling_thread = kthread_run(mei_me_polling_thread, mdev,
						 "kmecscirqd/%s", dev_name(dev));
		if (IS_ERR(hw->polling_thread)) {
			err = PTR_ERR(hw->polling_thread);
			dev_err_probe(dev, err, "unable to create kernel thread.\n");
			goto err_mei_unreg;
		}
	} else {
		err = pci_alloc_irq_vectors(pdev, 1, 1, PCI_IRQ_INTX | PCI_IRQ_MSI);
		if (err < 0) {
			dev_err_probe(dev, err, "Failed to allocate IRQ.\n");
			goto err_mei_unreg;
		}

		hw->irq = pci_irq_vector(pdev, 0);

		/* request and enable interrupt */
		err = request_threaded_irq(hw->irq,
					   mei_me_irq_quick_handler, mei_me_irq_thread_handler,
					   IRQF_SHARED | IRQF_ONESHOT, KBUILD_MODNAME, mdev);
		if (err)
			goto err_free_irq_vectors;
	}

	/*
	 * Continue to char device setup in spite of firmware handshake failure.
	 * In order to provide access to the firmware status registers to the user
	 * space via sysfs. The firmware status registers required to understand
	 * firmware error state and possible recovery flow.
	 */
	if (mei_start(mdev))
		dev_warn(dev, "Failed to initialize HECI hardware.\n");

	pm_runtime_set_autosuspend_delay(dev, MEI_ME_RPM_TIMEOUT);
	pm_runtime_use_autosuspend(dev);

	/*
	 * MEI requires to resume from runtime suspend mode
	 * in order to perform link reset flow upon system suspend.
	 */
	dev_pm_set_driver_flags(dev, DPM_FLAG_NO_DIRECT_COMPLETE);

	pm_runtime_allow(dev);
	pm_runtime_put_noidle(dev);

	return 0;

err_free_irq_vectors:
	if (!mei_me_hw_use_polling(hw))
		pci_free_irq_vectors(pdev);
err_mei_unreg:
	mei_deregister(mdev);
	return err;
}

static void mei_csc_shutdown(struct pci_dev *pdev)
{
	struct mei_device *mdev = pci_get_drvdata(pdev);
	struct mei_me_hw *hw = to_me_hw(mdev);

	pm_runtime_get_noresume(&pdev->dev);

	mei_stop(mdev);

	if (mei_me_hw_use_polling(hw))
		kthread_stop(hw->polling_thread);

	mei_disable_interrupts(mdev);
	if (!mei_me_hw_use_polling(hw)) {
		free_irq(hw->irq, mdev);
		pci_free_irq_vectors(pdev);
	}
}

static void mei_csc_remove(struct pci_dev *pdev)
{
	struct mei_device *mdev = pci_get_drvdata(pdev);

	mei_csc_shutdown(pdev);

	mei_deregister(mdev);
}

static void mei_csc_stop(struct mei_device *mdev)
{
	struct mei_me_hw *hw = to_me_hw(mdev);

	scoped_guard(mutex, &mdev->device_lock) {
		if (mei_me_hw_use_polling(hw))
			hw->is_active = false;
	}

	mei_stop(mdev);

	mei_disable_interrupts(mdev);
}

static int mei_csc_restart(struct mei_device *mdev)
{
	struct mei_me_hw *hw = to_me_hw(mdev);
	int err;

	scoped_guard(mutex, &mdev->device_lock) {
		if (mei_me_hw_use_polling(hw)) {
			hw->is_active = true;
			wake_up_interruptible(&hw->wait_active);
		}
	}

	err = mei_restart(mdev);
	if (err)
		return err;

	/* Start timer if stopped in stop */
	schedule_delayed_work(&mdev->timer_work, HZ);
	return 0;
}

static int mei_csc_pci_prepare(struct device *dev)
{
	pm_runtime_resume(dev);
	return 0;
}

static int mei_csc_pci_suspend(struct device *dev)
{
	struct mei_device *mdev = dev_get_drvdata(dev);

	mei_csc_stop(mdev);

	return 0;
}

static int mei_csc_pci_resume(struct device *dev)
{
	struct mei_device *mdev = dev_get_drvdata(dev);

	return mei_csc_restart(mdev);
}

static void mei_csc_pci_complete(struct device *dev)
{
	pm_runtime_suspend(dev);
}

static int mei_csc_pm_runtime_idle(struct device *dev)
{
	struct mei_device *mdev = dev_get_drvdata(dev);

	return mei_write_is_idle(mdev) ? 0 : -EBUSY;
}

static int mei_csc_pm_runtime_suspend(struct device *dev)
{
	struct mei_device *mdev = dev_get_drvdata(dev);
	struct mei_me_hw *hw = to_me_hw(mdev);

	guard(mutex)(&mdev->device_lock);

	if (!mei_write_is_idle(mdev))
		return -EAGAIN;

	hw->pg_state = MEI_PG_ON;
	if (mei_me_hw_use_polling(hw))
		hw->is_active = false;

	return 0;
}

static int mei_csc_pm_runtime_resume(struct device *dev)
{
	struct mei_device *mdev = dev_get_drvdata(dev);
	struct mei_me_hw *hw = to_me_hw(mdev);
	irqreturn_t irq_ret;

	scoped_guard(mutex, &mdev->device_lock) {
		hw->pg_state = MEI_PG_OFF;
		if (mei_me_hw_use_polling(hw)) {
			hw->is_active = true;
			wake_up_interruptible(&hw->wait_active);
		}
	}

	/* Process all queues that wait for resume */
	irq_ret = mei_me_irq_thread_handler(1, mdev);
	if (irq_ret != IRQ_HANDLED)
		dev_err(dev, "thread handler fail %d\n", irq_ret);

	return 0;
}

static pci_ers_result_t mei_csc_pci_error_detected(struct pci_dev *pdev, pci_channel_state_t state)
{
	struct mei_device *mdev = pci_get_drvdata(pdev);
	struct mei_me_hw *hw = to_me_hw(mdev);

	dev_info(&pdev->dev, "error recovery: error detected. state %d\n", state);

	scoped_guard(mutex, &mdev->device_lock)
		if (mei_me_hw_use_polling(hw))
			hw->is_active = false;

	mei_synchronize_irq(mdev);
	mei_stop_fast(mdev);
	/* Avoid double disable if upgraded to permanent failure */
	if (pci_is_enabled(pdev))
		pci_disable_device(pdev);

	switch (state) {
	case pci_channel_io_normal:
		return PCI_ERS_RESULT_CAN_RECOVER;
	case pci_channel_io_perm_failure:
		return PCI_ERS_RESULT_DISCONNECT;
	case pci_channel_io_frozen:
		return PCI_ERS_RESULT_NEED_RESET;
	default:
		dev_err(&pdev->dev, "Unknown state %d\n", state);
		return PCI_ERS_RESULT_NEED_RESET;
	}
}

static pci_ers_result_t mei_csc_pci_error_slot_reset(struct pci_dev *pdev)
{
	int err;

	pci_restore_state(pdev);
	pci_set_master(pdev);

	err = pci_enable_device(pdev);
	if (err < 0) {
		dev_err(&pdev->dev, "Cannot re-enable PCI device after reset. err = %d\n", err);
		return PCI_ERS_RESULT_DISCONNECT;
	}

	return PCI_ERS_RESULT_RECOVERED;
}

static void mei_csc_pci_error_resume(struct pci_dev *pdev)
{
	struct mei_device *mdev = pci_get_drvdata(pdev);

	dev_info(&pdev->dev, "error recovery: resume\n");

	mei_csc_restart(mdev);
}

static void mei_csc_reset_prepare(struct pci_dev *pdev)
{
	struct mei_device *mdev = pci_get_drvdata(pdev);

	mei_csc_stop(mdev);
}

static void mei_csc_reset_done(struct pci_dev *pdev)
{
	struct mei_device *mdev = pci_get_drvdata(pdev);

	pci_set_master(pdev);

	mei_csc_restart(mdev);
}

static const struct pci_error_handlers mei_csc_pci_error_handlers = {
	.error_detected = mei_csc_pci_error_detected,
	.slot_reset     = mei_csc_pci_error_slot_reset,
	.resume         = mei_csc_pci_error_resume,
	.reset_prepare  = mei_csc_reset_prepare,
	.reset_done     = mei_csc_reset_done,
};

static const struct dev_pm_ops mei_csc_pm_ops = {
	.prepare = pm_sleep_ptr(mei_csc_pci_prepare),
	.complete = pm_sleep_ptr(mei_csc_pci_complete),
	SYSTEM_SLEEP_PM_OPS(mei_csc_pci_suspend, mei_csc_pci_resume)
	RUNTIME_PM_OPS(mei_csc_pm_runtime_suspend,
		       mei_csc_pm_runtime_resume, mei_csc_pm_runtime_idle)
};

static const struct pci_device_id mei_csc_pci_tbl[] = {
	{ PCI_DEVICE_DATA(INTEL, MEI_CRI, MEI_ME_CSC_CFG) },
	{ }
};
MODULE_DEVICE_TABLE(pci, mei_csc_pci_tbl);

static struct pci_driver mei_csc_driver = {
	.name = KBUILD_MODNAME,
	.id_table = mei_csc_pci_tbl,
	.probe = mei_csc_probe,
	.remove = mei_csc_remove,
	.shutdown = mei_csc_shutdown,
	.err_handler = &mei_csc_pci_error_handlers,
	.driver = {
		.pm = &mei_csc_pm_ops,
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
	}
};
module_pci_driver(mei_csc_driver);

MODULE_DESCRIPTION("Intel(R) Management Engine Interface for discrete graphics (CSC)");
MODULE_LICENSE("GPL");
