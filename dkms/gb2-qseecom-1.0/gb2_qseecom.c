// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Samsung Galaxy Book2 (W737) QSEECOM platform device enabler.
 *
 * Stock Linux 6.12 includes CONFIG_QCOM_QSEECOM=y and
 * CONFIG_QCOM_QSEECOM_UEFISECAPP=y, but qcom_scm_qseecom_init() skips
 * registering the "qcom_qseecom" platform device on machines not listed in
 * qcom_scm_qseecom_allowlist[]. Registering it here lets the built-in
 * qcom_qseecom + qcom_qseecom_uefisecapp drivers bind and expose UEFI NVRAM
 * variables via /sys/firmware/efi/efivars.
 */
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>

static struct platform_device *gb2_qseecom_dev;
static struct platform_device *gb2_scm_pdev;

static int __init gb2_qseecom_init(void)
{
	struct device_node *np;
	int ret;

	np = of_find_compatible_node(NULL, NULL, "qcom,scm");
	if (!np)
		return -ENODEV;

	gb2_scm_pdev = of_find_device_by_node(np);
	of_node_put(np);
	if (!gb2_scm_pdev)
		return -EPROBE_DEFER;

	gb2_qseecom_dev = platform_device_alloc("qcom_qseecom", -1);
	if (!gb2_qseecom_dev) {
		put_device(&gb2_scm_pdev->dev);
		gb2_scm_pdev = NULL;
		return -ENOMEM;
	}

	gb2_qseecom_dev->dev.parent = &gb2_scm_pdev->dev;

	ret = platform_device_add(gb2_qseecom_dev);
	if (ret) {
		platform_device_put(gb2_qseecom_dev);
		gb2_qseecom_dev = NULL;
		put_device(&gb2_scm_pdev->dev);
		gb2_scm_pdev = NULL;
		return ret;
	}

	pr_info("gb2_qseecom: registered qcom_qseecom platform device\n");
	return 0;
}

static void __exit gb2_qseecom_exit(void)
{
	if (gb2_qseecom_dev) {
		platform_device_unregister(gb2_qseecom_dev);
		gb2_qseecom_dev = NULL;
	}
	if (gb2_scm_pdev) {
		put_device(&gb2_scm_pdev->dev);
		gb2_scm_pdev = NULL;
	}
}

module_init(gb2_qseecom_init);
module_exit(gb2_qseecom_exit);

MODULE_DESCRIPTION("Samsung Galaxy Book2 (W737) QSEECOM platform device enabler");
MODULE_LICENSE("GPL");
