// SPDX-License-Identifier: GPL-2.0
/*
 * QSEE listener bridge for the Galaxy Book2 Egis fingerprint trusted app.
 *
 * The Egisfp64 TA has no storage of its own: every qsee_sfs_* operation is
 * forwarded by QSEE to a normal-world listener service.  The mainline QSEECOM
 * code cannot answer those requests, so qcom_scm was extended with listener
 * registration/servicing.  This module registers the two file listeners the
 * TA uses (FS 10 and GPFS 28672) and relays their shared buffers to a single
 * userspace supplicant through /dev/qsee_listener.
 */
#include <linux/completion.h>
#include <linux/fs.h>
#include <linux/firmware.h>
#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/firmware/qcom/qcom_tzmem.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#include "qsee_listener.h"

#define QL_GPFS_ID		28672u
#define QL_FS_ID		10u
#define QL_RPMB_ID		8192u
#define QL_GPFS_SIZE		(504u * 1024u)
#define QL_FS_SIZE		(20u * 1024u)
#define QL_RPMB_SIZE		20480u
#define QL_TIMEOUT_MS		20000

struct ql_request {
	struct mutex lock;
	wait_queue_head_t wq;
	bool pending;		/* request copied out to userspace */
	bool busy;		/* TA is blocked on this request */
	u32 func;
	u32 id;
	u32 len;
	int status;
	void *buf;
	struct completion done;
};

static struct {
	struct qcom_tzmem_pool *pool;
	struct qcom_scm_qseecom_listener gpfs;
	struct qcom_scm_qseecom_listener fs;
	struct qcom_scm_qseecom_listener rpmb;
	struct ql_request req;
	struct miscdevice misc;
	bool opened;
	u32 seq;
	struct qcom_tzmem_pool *img_pool;
	void *img_buf;
	size_t img_size;
} ql;

static int ql_service(struct qcom_scm_qseecom_listener *listener)
{
	struct ql_request *r = &ql.req;
	long left;

	pr_info("qsee_listener: request on listener %u (%zu bytes)\n",
		listener->id, listener->sb_len);
	mutex_lock(&r->lock);
	r->busy = true;
	r->func = listener->id;
	r->id = ++ql.seq;
	r->len = listener->sb_len;
	memcpy(r->buf, listener->sb, r->len);
	r->pending = true;
	reinit_completion(&r->done);
	wake_up_interruptible(&r->wq);
	mutex_unlock(&r->lock);

	left = wait_for_completion_interruptible_timeout(&r->done,
							 msecs_to_jiffies(QL_TIMEOUT_MS));
	if (left <= 0) {
		pr_warn("qsee_listener: listener %u timed out (%ld)\n",
			listener->id, left);
		mutex_lock(&r->lock);
		r->pending = false;
		r->busy = false;
		mutex_unlock(&r->lock);
		return QSEECOM_LISTENER_FAILURE;
	}

	mutex_lock(&r->lock);
	memcpy(listener->sb, r->buf, r->len);
	r->pending = false;
	r->busy = false;
	mutex_unlock(&r->lock);

	return r->status ? QSEECOM_LISTENER_FAILURE : QSEECOM_LISTENER_SUCCESS;
}


#define QL_TA_NAME		"egisfp64.mbn"
#define QL_TA_IMG_SIZE		(0x130000u)

static long ql_reload(struct ql_reload __user *uarg)
{
	const struct firmware *fw;
	struct ql_reload out = {};
	u32 id;
	int ret;

	if (!ql.img_buf)
		return -ENOMEM;

	ret = request_firmware(&fw, QL_TA_NAME, ql.misc.this_device);
	if (ret)
		return ret;
	if (fw->size > ql.img_size) {
		ret = -E2BIG;
		goto out_fw;
	}
	memcpy(ql.img_buf, fw->data, fw->size);

	qcom_scm_qseecom_app_shutdown(1);
	ret = qcom_scm_qseecom_app_load(ql.img_buf, 0, fw->size, &id);
	if (ret)
		goto out_fw;

	out.app_id = id;
	if (copy_to_user(uarg, &out, sizeof(out)))
		ret = -EFAULT;
	pr_info("qsee_listener: reloaded %s as app id %u\n", QL_TA_NAME, id);
out_fw:
	release_firmware(fw);
	return ret;
}

static int ql_open(struct inode *inode, struct file *file)
{
	return 0;
}

static int ql_release(struct inode *inode, struct file *file)
{
	struct ql_request *r = &ql.req;

	mutex_lock(&r->lock);
	ql.opened = false;
	if (r->busy) {
		r->pending = false;
		r->status = -EIO;
		complete(&r->done);
	}
	mutex_unlock(&r->lock);
	return 0;
}

static long ql_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct ql_request *r = &ql.req;
	u32 len;
	int status;

	switch (cmd) {
	case QL_IOC_RECV: {
		struct ql_recv recv;

		if (copy_from_user(&recv, (void __user *)arg, sizeof(recv)))
			return -EFAULT;
		if (!recv.buf || recv.len < QL_FS_SIZE)
			return -EINVAL;

		if (wait_event_interruptible(r->wq, r->pending))
			return -ERESTARTSYS;

		mutex_lock(&r->lock);
		if (!r->pending) {
			mutex_unlock(&r->lock);
			return -EAGAIN;
		}
		recv.func = r->func;
		recv.id = r->id;
		len = min(recv.len, r->len);
		recv.len = len;
		if (copy_to_user((void __user *)(uintptr_t)recv.buf, r->buf, len)) {
			mutex_unlock(&r->lock);
			return -EFAULT;
		}
		r->pending = false;
		mutex_unlock(&r->lock);

		if (copy_to_user((void __user *)arg, &recv, sizeof(recv)))
			return -EFAULT;
		return 0;
	}
	case QL_IOC_RELOAD:
		return ql_reload((struct ql_reload __user *)arg);
	case QL_IOC_SEND: {
		struct ql_send send;

		if (copy_from_user(&send, (void __user *)arg, sizeof(send)))
			return -EFAULT;
		if (!send.buf || send.len > r->len)
			return -EINVAL;

		mutex_lock(&r->lock);
		if (!r->busy || send.id != r->id) {
			mutex_unlock(&r->lock);
			return -ESTALE;
		}
		if (copy_from_user(r->buf, (const void __user *)(uintptr_t)send.buf, send.len)) {
			mutex_unlock(&r->lock);
			return -EFAULT;
		}
		r->len = send.len;
		status = send.status;
		r->status = status;
		complete(&r->done);
		mutex_unlock(&r->lock);
		return 0;
	}
	default:
		return -ENOTTY;
	}
}

static const struct file_operations ql_fops = {
	.owner = THIS_MODULE,
	.open = ql_open,
	.release = ql_release,
	.unlocked_ioctl = ql_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
	.llseek = noop_llseek,
};

static int __init ql_init(void)
{
	struct qcom_tzmem_pool_config cfg = {
		.initial_size = QL_GPFS_SIZE + QL_FS_SIZE + QL_RPMB_SIZE + 0x1000,
		.policy = QCOM_TZMEM_POLICY_STATIC,
	};
	int ret;

	if (!of_machine_is_compatible("samsung,w737") || !qcom_scm_is_available())
		return -ENODEV;

	ql.pool = qcom_tzmem_pool_new(&cfg);
	if (IS_ERR(ql.pool))
		return PTR_ERR(ql.pool);

	ql.gpfs.id = QL_GPFS_ID;
	ql.gpfs.sb_len = QL_GPFS_SIZE;
	ql.gpfs.service = ql_service;
	ql.gpfs.sb = qcom_tzmem_alloc(ql.pool, QL_GPFS_SIZE, GFP_KERNEL);
	if (!ql.gpfs.sb) {
		ret = -ENOMEM;
		goto err_pool;
	}

	ql.fs.id = QL_FS_ID;
	ql.fs.sb_len = QL_FS_SIZE;
	ql.fs.service = ql_service;
	ql.fs.sb = qcom_tzmem_alloc(ql.pool, QL_FS_SIZE, GFP_KERNEL);
	if (!ql.fs.sb) {
		ret = -ENOMEM;
		goto err_gpfs;
	}

	ql.rpmb.id = QL_RPMB_ID;
	ql.rpmb.sb_len = QL_RPMB_SIZE;
	ql.rpmb.service = ql_service;
	ql.rpmb.sb = qcom_tzmem_alloc(ql.pool, QL_RPMB_SIZE, GFP_KERNEL);
	if (!ql.rpmb.sb) {
		ret = -ENOMEM;
		goto err_fs;
	}

	ql.req.buf = kzalloc(QL_GPFS_SIZE, GFP_KERNEL);
	if (!ql.req.buf) {
		ret = -ENOMEM;
		goto err_fs;
	}
	mutex_init(&ql.req.lock);
	init_waitqueue_head(&ql.req.wq);
	init_completion(&ql.req.done);

	{
		struct qcom_tzmem_pool_config icfg = {
			.initial_size = QL_TA_IMG_SIZE,
			.policy = QCOM_TZMEM_POLICY_STATIC,
		};

		ql.img_pool = qcom_tzmem_pool_new(&icfg);
		if (!IS_ERR(ql.img_pool)) {
			ql.img_buf = qcom_tzmem_alloc(ql.img_pool, QL_TA_IMG_SIZE,
						      GFP_KERNEL);
			if (ql.img_buf)
				ql.img_size = QL_TA_IMG_SIZE;
		} else {
			ql.img_pool = NULL;
		}
	}

	ret = qcom_scm_qseecom_listener_register(&ql.gpfs);
	if (ret)
		goto err_buf;

	ret = qcom_scm_qseecom_listener_register(&ql.fs);
	if (ret)
		goto err_unreg_gpfs;

	ret = qcom_scm_qseecom_listener_register(&ql.rpmb);
	if (ret)
		goto err_unreg_fs;

	ql.misc.minor = MISC_DYNAMIC_MINOR;
	ql.misc.name = "qsee_listener";
	ql.misc.fops = &ql_fops;
	ql.misc.mode = 0600;
	ret = misc_register(&ql.misc);
	if (ret)
		goto err_unreg_fs;

	pr_info("qsee_listener: GPFS and FS listeners ready\n");
	return 0;

err_unreg_fs:
	qcom_scm_qseecom_listener_unregister(&ql.fs);
	qcom_tzmem_free(ql.rpmb.sb);
err_unreg_gpfs:
	qcom_scm_qseecom_listener_unregister(&ql.gpfs);
err_buf:
	kfree(ql.req.buf);
err_fs:
	qcom_tzmem_free(ql.fs.sb);
err_gpfs:
	qcom_tzmem_free(ql.gpfs.sb);
err_pool:
	qcom_tzmem_pool_free(ql.pool);
	return ret;
}

static void __exit ql_exit(void)
{
	misc_deregister(&ql.misc);
	qcom_scm_qseecom_listener_unregister(&ql.fs);
	qcom_scm_qseecom_listener_unregister(&ql.rpmb);
	qcom_scm_qseecom_listener_unregister(&ql.gpfs);
	kfree(ql.req.buf);
	if (ql.img_buf)
		qcom_tzmem_free(ql.img_buf);
	if (ql.img_pool)
		qcom_tzmem_pool_free(ql.img_pool);
	qcom_tzmem_free(ql.fs.sb);
	qcom_tzmem_free(ql.rpmb.sb);
	qcom_tzmem_free(ql.gpfs.sb);
	qcom_tzmem_pool_free(ql.pool);
}

module_init(ql_init);
module_exit(ql_exit);
MODULE_DESCRIPTION("QSEE listener bridge for Galaxy Book2 fingerprint TA");
MODULE_LICENSE("GPL");
