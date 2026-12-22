// SPDX-License-Identifier: GPL-2.0

#include <linux/pm_runtime.h>

#ifndef CONFIG_PM
__rust_helper
int rust_helper___pm_runtime_resume(struct device *dev, int rpmflags)
{
	return __pm_runtime_resume(dev, rpmflags);
}

__rust_helper
int rust_helper___pm_runtime_idle(struct device *dev, int rpmflags)
{
	return __pm_runtime_idle(dev, rpmflags);
}
#endif /* CONFIG_PM */
