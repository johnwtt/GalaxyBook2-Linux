// SPDX-License-Identifier: GPL-2.0
/*
 * Galaxy Book2 (SM-W737) Egis ET510 fingerprint transport.
 *
 * The sensor sits behind TrustZone: secure firmware preloads the Egisfp64
 * trusted app, which owns the SPI bus, the sensor GPIOs, matching and the
 * template store. Windows only passes command buffers to it. This driver does
 * the same for Linux: /dev/egisfp takes a request buffer, hands it to the app
 * through QSEECOM and returns the response. The WBF protocol on top lives in
 * userspace.
 */
#include <linux/firmware.h>
#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/firmware/qcom/qcom_tzmem.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/sizes.h>
#include <linux/uaccess.h>

#include "gb2_egisfp.h"

#define GB2_EGISFP_APP	"Egisfp64"

static struct {
	struct qcom_tzmem_pool *pool;
	void *req;
	void *rsp;
	u32 app_id;
	struct mutex lock;	/* one exchange at a time; the TA is stateful */
	struct qcom_tzmem_pool *img_pool;
	void *img_buf;
	size_t img_size;
} egis;

static unsigned int force_app_id;
module_param(force_app_id, uint, 0444);
MODULE_PARM_DESC(force_app_id, "Use this QSEE app id instead of looking up Egisfp64");

static long gb2_egisfp_xfer(struct gb2_egisfp_xfer __user *uarg)
{
	struct gb2_egisfp_xfer x;
	int ret;

	if (copy_from_user(&x, uarg, sizeof(x)))
		return -EFAULT;
	if (!x.req_len || x.req_len > GB2_EGISFP_MAX_LEN ||
	    !x.rsp_len || x.rsp_len > GB2_EGISFP_MAX_LEN)
		return -EINVAL;

	guard(mutex)(&egis.lock);

	memset(egis.req, 0, GB2_EGISFP_MAX_LEN);
	memset(egis.rsp, 0, GB2_EGISFP_MAX_LEN);
	if (copy_from_user(egis.req, u64_to_user_ptr(x.req), x.req_len))
		return -EFAULT;

	ret = qcom_scm_qseecom_app_send(egis.app_id, egis.req, x.req_len,
					egis.rsp, x.rsp_len);
	if (ret)
		return ret;

	if (copy_to_user(u64_to_user_ptr(x.rsp), egis.rsp, x.rsp_len))
		return -EFAULT;
	return 0;
}


static struct miscdevice gb2_egisfp_misc;

static long gb2_egisfp_reload(void)
{
	const struct firmware *fw;
	u32 app_id;
	int ret;

	if (!egis.img_buf)
		return -ENOMEM;

	ret = request_firmware(&fw, "egisfp64.mbn", gb2_egisfp_misc.this_device);
	if (ret)
		return ret;
	if (fw->size > egis.img_size) {
		ret = -E2BIG;
		goto out;
	}
	memcpy(egis.img_buf, fw->data, fw->size);

	/* The boot chain loaded the app before Linux listeners existed. */
	qcom_scm_qseecom_app_shutdown(egis.app_id);
	ret = qcom_scm_qseecom_app_load(egis.img_buf, 0, fw->size, &app_id);
	if (!ret) {
		egis.app_id = app_id;
		pr_info("gb2-egisfp: reloaded Egisfp64, app id %u\n", app_id);
	}
out:
	release_firmware(fw);
	return ret;
}

static long gb2_egisfp_ioctl(struct file *file, unsigned int cmd,
			     unsigned long arg)
{
	if (cmd == GB2_EGISFP_IOC_XFER)
		return gb2_egisfp_xfer((void __user *)arg);
	if (cmd == GB2_EGISFP_IOC_RELOAD)
		return gb2_egisfp_reload();
	return -ENOTTY;
}

static const struct file_operations gb2_egisfp_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = gb2_egisfp_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static struct miscdevice gb2_egisfp_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "egisfp",
	.fops = &gb2_egisfp_fops,
	.mode = 0600,
};

static int __init gb2_egisfp_init(void)
{
	struct qcom_tzmem_pool_config cfg = {
		/* two page-aligned GB2_EGISFP_MAX_LEN buffers */
		.initial_size = 2 * GB2_EGISFP_MAX_LEN,
		.policy = QCOM_TZMEM_POLICY_STATIC,
	};
	int ret;

	if (!of_machine_is_compatible("samsung,w737"))
		return -ENODEV;
	if (!qcom_scm_is_available())
		return -ENODEV;

	if (force_app_id) {
		egis.app_id = force_app_id;
	} else {
		ret = qcom_scm_qseecom_app_get_id(GB2_EGISFP_APP, &egis.app_id);
		if (ret) {
			pr_err("gb2-egisfp: %s not loaded by firmware (%d)\n",
			       GB2_EGISFP_APP, ret);
			return ret;
		}
	}

	egis.pool = qcom_tzmem_pool_new(&cfg);
	if (IS_ERR(egis.pool))
		return PTR_ERR(egis.pool);
	egis.req = qcom_tzmem_alloc(egis.pool, GB2_EGISFP_MAX_LEN, GFP_KERNEL);
	egis.rsp = qcom_tzmem_alloc(egis.pool, GB2_EGISFP_MAX_LEN, GFP_KERNEL);
	if (!egis.req || !egis.rsp) {
		ret = -ENOMEM;
		goto err_free;
	}
	mutex_init(&egis.lock);

	{
		struct qcom_tzmem_pool_config icfg = {
			.initial_size = 0x130000,
			.policy = QCOM_TZMEM_POLICY_STATIC,
		};

		egis.img_pool = qcom_tzmem_pool_new(&icfg);
		if (!IS_ERR(egis.img_pool)) {
			egis.img_buf = qcom_tzmem_alloc(egis.img_pool, 0x130000,
							GFP_KERNEL);
			if (egis.img_buf)
				egis.img_size = 0x130000;
		} else {
			egis.img_pool = NULL;
		}
	}

	ret = misc_register(&gb2_egisfp_misc);
	if (ret)
		goto err_free;

	pr_info("gb2-egisfp: %s is app id %u, /dev/egisfp ready\n",
		GB2_EGISFP_APP, egis.app_id);
	return 0;

err_free:
	if (egis.rsp)
		qcom_tzmem_free(egis.rsp);
	if (egis.req)
		qcom_tzmem_free(egis.req);
	qcom_tzmem_pool_free(egis.pool);
	return ret;
}
module_init(gb2_egisfp_init);

static void __exit gb2_egisfp_exit(void)
{
	misc_deregister(&gb2_egisfp_misc);
	if (egis.img_buf)
		qcom_tzmem_free(egis.img_buf);
	if (egis.img_pool)
		qcom_tzmem_pool_free(egis.img_pool);
	qcom_tzmem_free(egis.rsp);
	qcom_tzmem_free(egis.req);
	qcom_tzmem_pool_free(egis.pool);
}
module_exit(gb2_egisfp_exit);

MODULE_DESCRIPTION("Galaxy Book2 Egis fingerprint TrustZone transport");
MODULE_LICENSE("GPL");
