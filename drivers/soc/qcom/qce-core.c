// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2026 Qualcomm Technologies, Inc. and/or its subsidiaries
 */

#include <linux/auxiliary_bus.h>
#include <linux/device.h>
#include <linux/device-id/of.h>
#include <linux/err.h>
#include <linux/interconnect.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>

#define QCE_DEFAULT_MEM_BANDWIDTH 393600

static const char *const qce_core_aux_devs[] = { "crypto" };

#define QCE_CORE_NUM_SUBDEVS ARRAY_SIZE(qce_core_aux_devs)

struct qce_core_data {
	struct icc_path *mem_path;
	struct auxiliary_device *subdevs[QCE_CORE_NUM_SUBDEVS];
};

static void qce_core_destroy_subdevs(struct qce_core_data *data)
{
	for (int i = QCE_CORE_NUM_SUBDEVS - 1; i >= 0; i--) {
		if (data->subdevs[i])
			auxiliary_device_destroy(data->subdevs[i]);
	}
}

static int qce_core_probe(struct platform_device *pdev)
{
	struct auxiliary_device *auxdev;
	struct device *dev = &pdev->dev;
	struct qce_core_data *data;
	int ret;

	data = devm_kzalloc(dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	data->mem_path = devm_of_icc_get(dev, "memory");
	if (IS_ERR(data->mem_path))
		return PTR_ERR(data->mem_path);

	platform_set_drvdata(pdev, data);

	ret = devm_pm_runtime_enable(dev);
	if (ret)
		return ret;

	PM_RUNTIME_ACQUIRE(dev, pm);
	ret = PM_RUNTIME_ACQUIRE_ERR(&pm);
	if (ret)
		return ret;

	for (int i = 0; i < QCE_CORE_NUM_SUBDEVS; i++) {
		auxdev = auxiliary_device_create(dev, "qce", qce_core_aux_devs[i], NULL, 0);
		if (!auxdev) {
			qce_core_destroy_subdevs(data);
			return -ENOMEM;
		}

		data->subdevs[i] = auxdev;
	}

	return 0;
}

static void qce_core_remove(struct platform_device *pdev)
{
	struct qce_core_data *data = platform_get_drvdata(pdev);

	qce_core_destroy_subdevs(data);
}

static int qce_core_runtime_suspend(struct device *dev)
{
	struct qce_core_data *data = dev_get_drvdata(dev);

	return icc_set_bw(data->mem_path, 0, 0);
}

static int qce_core_runtime_resume(struct device *dev)
{
	struct qce_core_data *data = dev_get_drvdata(dev);

	return icc_set_bw(data->mem_path, QCE_DEFAULT_MEM_BANDWIDTH,
			  QCE_DEFAULT_MEM_BANDWIDTH);
}

static const struct dev_pm_ops qce_core_pm_ops = {
	RUNTIME_PM_OPS(qce_core_runtime_suspend, qce_core_runtime_resume, NULL)
	SYSTEM_SLEEP_PM_OPS(pm_runtime_force_suspend, pm_runtime_force_resume)
};

static const struct of_device_id qce_core_of_match[] = {
	{ .compatible = "qcom,crypto-v5.1" },
	{ .compatible = "qcom,crypto-v5.4" },
	{ .compatible = "qcom,qce" },
	{ }
};
MODULE_DEVICE_TABLE(of, qce_core_of_match);

static struct platform_driver qce_core_driver = {
	.probe = qce_core_probe,
	.remove = qce_core_remove,
	.driver = {
		.name = KBUILD_MODNAME,
		.of_match_table = qce_core_of_match,
		.pm = pm_ptr(&qce_core_pm_ops),
	},
};
module_platform_driver(qce_core_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Qualcomm crypto engine core driver");
MODULE_AUTHOR("Bartosz Golaszewski <bartosz.golaszewski@oss.qualcomm.com>");
