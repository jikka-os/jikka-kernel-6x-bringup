// SPDX-License-Identifier: GPL-2.0-only
/*
 * Mainline Linux 6.17 /dev/qseecom bridge backed by upstream qcom_scm & qcom_tzmem.
 * Supports:
 *  - Preloaded TZ apps (keymaster64, uefisecapp)
 *  - Single contiguous SHMBridge shared buffer matching QSEECOM ABI
 *  - Full QSEECOM userspace listener callbacks (RPMB, SSD, FS, GPFS, Time) for qseecomd
 */

#include <linux/completion.h>
#include <linux/fs.h>
#include <linux/ioctl.h>
#include <linux/list.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/firmware/qcom/qcom_tzmem.h>

#define MAX_ION_FD         4
#define MAX_APP_NAME_SIZE  64
#define QSEECOM_IOC_MAGIC  0x97

struct qseecom_register_listener_req {
	u32 listener_id;
	s32 ifd_data_fd;
	void __user *virt_sb_base;
	u32 sb_size;
};

struct qseecom_send_cmd_req {
	void __user *cmd_req_buf;
	unsigned int cmd_req_len;
	void __user *resp_buf;
	unsigned int resp_len;
};

struct qseecom_ion_fd_info {
	s32 fd;
	u32 cmd_buf_offset;
};

struct qseecom_send_modfd_cmd_req {
	void __user *cmd_req_buf;
	unsigned int cmd_req_len;
	void __user *resp_buf;
	unsigned int resp_len;
	struct qseecom_ion_fd_info ifd_data[MAX_ION_FD];
};

struct qseecom_send_modfd_listener_resp {
	void __user *resp_buf_ptr;
	unsigned int resp_len;
	struct qseecom_ion_fd_info ifd_data[MAX_ION_FD];
};

struct qseecom_load_img_req {
	u32 mdt_len;
	u32 img_len;
	s32 ifd_data_fd;
	char img_name[MAX_APP_NAME_SIZE];
	u32 app_arch;
	u32 app_id;
};

struct qseecom_set_sb_mem_param_req {
	s32 ifd_data_fd;
	void __user *virt_sb_base;
	u32 sb_len;
};

struct qseecom_qseos_version_req {
	unsigned int qseos_version;
};

struct qseecom_qseos_app_load_query {
	char app_name[MAX_APP_NAME_SIZE];
	u32 app_id;
	u32 app_arch;
};

struct qseecom_is_es_activated_req {
	int is_activated;
};

#define QSEECOM_IOCTL_REGISTER_LISTENER_REQ \
	_IOWR(QSEECOM_IOC_MAGIC, 1, struct qseecom_register_listener_req)
#define QSEECOM_IOCTL_UNREGISTER_LISTENER_REQ \
	_IO(QSEECOM_IOC_MAGIC, 2)
#define QSEECOM_IOCTL_SEND_CMD_REQ \
	_IOWR(QSEECOM_IOC_MAGIC, 3, struct qseecom_send_cmd_req)
#define QSEECOM_IOCTL_SEND_MODFD_CMD_REQ \
	_IOWR(QSEECOM_IOC_MAGIC, 4, struct qseecom_send_modfd_cmd_req)
#define QSEECOM_IOCTL_RECEIVE_REQ \
	_IO(QSEECOM_IOC_MAGIC, 5)
#define QSEECOM_IOCTL_SEND_RESP_REQ \
	_IO(QSEECOM_IOC_MAGIC, 6)
#define QSEECOM_IOCTL_LOAD_APP_REQ \
	_IOWR(QSEECOM_IOC_MAGIC, 7, struct qseecom_load_img_req)
#define QSEECOM_IOCTL_SET_MEM_PARAM_REQ \
	_IOWR(QSEECOM_IOC_MAGIC, 8, struct qseecom_set_sb_mem_param_req)
#define QSEECOM_IOCTL_UNLOAD_APP_REQ \
	_IO(QSEECOM_IOC_MAGIC, 9)
#define QSEECOM_IOCTL_GET_QSEOS_VERSION_REQ \
	_IOWR(QSEECOM_IOC_MAGIC, 10, struct qseecom_qseos_version_req)
#define QSEECOM_IOCTL_PERF_ENABLE_REQ \
	_IO(QSEECOM_IOC_MAGIC, 11)
#define QSEECOM_IOCTL_PERF_DISABLE_REQ \
	_IO(QSEECOM_IOC_MAGIC, 12)
#define QSEECOM_IOCTL_APP_LOADED_QUERY_REQ \
	_IOWR(QSEECOM_IOC_MAGIC, 15, struct qseecom_qseos_app_load_query)
#define QSEECOM_IOCTL_IS_ES_ACTIVATED_REQ \
	_IOWR(QSEECOM_IOC_MAGIC, 20, struct qseecom_is_es_activated_req)
#define QSEECOM_IOCTL_SEND_MODFD_RESP \
	_IOWR(QSEECOM_IOC_MAGIC, 21, struct qseecom_send_modfd_listener_resp)
#define QSEECOM_IOCTL_SET_BUS_SCALING_REQ \
	_IOWR(QSEECOM_IOC_MAGIC, 23, int)
#define QSEECOM_IOCTL_SEND_MODFD_CMD_64_REQ \
	_IOWR(QSEECOM_IOC_MAGIC, 35, struct qseecom_send_modfd_cmd_req)
#define QSEECOM_IOCTL_SEND_MODFD_RESP_64 \
	_IOWR(QSEECOM_IOC_MAGIC, 36, struct qseecom_send_modfd_listener_resp)

struct qseecom_listener {
	struct list_head list;
	u32 id;
	void __user *virt_sb_base;
	u32 sb_size;
	void *tz_sb;
	wait_queue_head_t req_wq;
	struct completion resp_done;
	bool has_req;
	bool closing;
};

struct qseecom_char_priv {
	u32 app_id;
	char app_name[MAX_APP_NAME_SIZE];
	void __user *virt_sb_base;
	u32 sb_len;
	struct qseecom_listener *listener;
};

static struct qcom_tzmem_pool *g_tzpool;
static DEFINE_MUTEX(g_qsee_lock);
static DEFINE_MUTEX(g_listener_lock);
static LIST_HEAD(g_listeners);

static int qseecom_listener_callback(u32 listener_id, void *ctx)
{
	struct qseecom_listener *l = NULL, *iter;
	unsigned long rem;

	mutex_lock(&g_listener_lock);
	list_for_each_entry(iter, &g_listeners, list) {
		if (iter->id == listener_id && !iter->closing) {
			l = iter;
			break;
		}
	}
	if (!l) {
		mutex_unlock(&g_listener_lock);
		pr_warn("qseecom_char: TZ requested unregistered listener 0x%x\n", listener_id);
		return -ENOENT;
	}
	reinit_completion(&l->resp_done);
	l->has_req = true;
	wake_up_interruptible(&l->req_wq);
	mutex_unlock(&g_listener_lock);

	pr_info("qseecom_char: listener 0x%x woken, waiting for userspace resp\n", listener_id);
	rem = wait_for_completion_timeout(&l->resp_done, msecs_to_jiffies(10000));
	if (rem == 0) {
		pr_err("qseecom_char: listener 0x%x timed out!\n", listener_id);
		return -ETIMEDOUT;
	}
	return l->closing ? -ECANCELED : 0;
}

static int qseecom_do_send(struct qseecom_char_priv *priv,
			   void __user *req_u, u32 req_len,
			   void __user *rsp_u, u32 rsp_len)
{
	void *tz_buf = NULL;
	size_t total_alloc;
	size_t req_off = 0, rsp_off = 0;
	bool use_single_sb = false;
	int ret;

	if (!priv->app_id || !req_u || !rsp_u || !req_len || !rsp_len)
		return -EINVAL;
	if (req_len > SZ_1M || rsp_len > SZ_1M)
		return -EINVAL;

	/* Use ONE contiguous SHMBridge buffer matching userspace ion_sbuffer layout */
	if (priv->virt_sb_base && priv->sb_len >= req_len + rsp_len &&
	    (uintptr_t)req_u >= (uintptr_t)priv->virt_sb_base &&
	    (uintptr_t)rsp_u >= (uintptr_t)priv->virt_sb_base) {
		size_t r_o = (uintptr_t)req_u - (uintptr_t)priv->virt_sb_base;
		size_t p_o = (uintptr_t)rsp_u - (uintptr_t)priv->virt_sb_base;
		if (r_o + req_len <= priv->sb_len && p_o + rsp_len <= priv->sb_len) {
			req_off = r_o;
			rsp_off = p_o;
			total_alloc = ALIGN(priv->sb_len, PAGE_SIZE);
			use_single_sb = true;
		}
	}

	if (!use_single_sb) {
		req_off = 0;
		rsp_off = ALIGN(req_len, 64);
		total_alloc = ALIGN(rsp_off + rsp_len, PAGE_SIZE);
	}

	mutex_lock(&g_qsee_lock);

	tz_buf = qcom_tzmem_alloc(g_tzpool, total_alloc, GFP_KERNEL);
	if (!tz_buf) {
		ret = -ENOMEM;
		goto out_unlock;
	}

	memset(tz_buf, 0, total_alloc);

	if (use_single_sb) {
		if (copy_from_user(tz_buf, priv->virt_sb_base, priv->sb_len)) {
			ret = -EFAULT;
			goto out_free;
		}
	} else {
		if (copy_from_user((u8 *)tz_buf + req_off, req_u, req_len)) {
			ret = -EFAULT;
			goto out_free;
		}
	}

	ret = qcom_scm_qseecom_app_send_cb(priv->app_id,
					   (u8 *)tz_buf + req_off, req_len,
					   (u8 *)tz_buf + rsp_off, rsp_len,
					   qseecom_listener_callback, NULL);
	pr_info("qseecom_char: send app=%u req=%u(off=%zu) rsp=%u(off=%zu) contig=%d -> ret=%d rsp0=%d\n",
		priv->app_id, req_len, req_off, rsp_len, rsp_off, use_single_sb,
		ret, *(s32 *)((u8 *)tz_buf + rsp_off));
	if (ret == 0) {
		if (copy_to_user(rsp_u, (u8 *)tz_buf + rsp_off, rsp_len))
			ret = -EFAULT;
	}

out_free:
	qcom_tzmem_free(tz_buf);
out_unlock:
	mutex_unlock(&g_qsee_lock);
	return ret;
}

static void qseecom_unregister_listener_priv(struct qseecom_char_priv *priv)
{
	struct qseecom_listener *l = priv->listener;
	if (!l)
		return;
	priv->listener = NULL;

	mutex_lock(&g_listener_lock);
	l->closing = true;
	list_del(&l->list);
	wake_up_interruptible(&l->req_wq);
	complete_all(&l->resp_done);
	mutex_unlock(&g_listener_lock);

	qcom_scm_qseecom_deregister_listener(l->id);
	if (l->tz_sb)
		qcom_tzmem_free(l->tz_sb);
	kfree(l);
}

static int qseecom_char_open(struct inode *inode, struct file *file)
{
	struct qseecom_char_priv *priv = kzalloc(sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;
	file->private_data = priv;
	return 0;
}

static int qseecom_char_release(struct inode *inode, struct file *file)
{
	struct qseecom_char_priv *priv = file->private_data;
	qseecom_unregister_listener_priv(priv);
	kfree(priv);
	return 0;
}

static long qseecom_char_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct qseecom_char_priv *priv = file->private_data;
	void __user *argp = (void __user *)arg;
	int ret = 0;

	switch (cmd) {
	case QSEECOM_IOCTL_GET_QSEOS_VERSION_REQ: {
		struct qseecom_qseos_version_req req = { .qseos_version = 0x1400000 };
		if (copy_to_user(argp, &req, sizeof(req)))
			return -EFAULT;
		return 0;
	}
	case QSEECOM_IOCTL_IS_ES_ACTIVATED_REQ: {
		struct qseecom_is_es_activated_req req = { .is_activated = 0 };
		if (copy_to_user(argp, &req, sizeof(req)))
			return -EFAULT;
		return 0;
	}
	case QSEECOM_IOCTL_SET_MEM_PARAM_REQ: {
		struct qseecom_set_sb_mem_param_req req;
		if (copy_from_user(&req, argp, sizeof(req)))
			return -EFAULT;
		priv->virt_sb_base = req.virt_sb_base;
		priv->sb_len = req.sb_len;
		pr_info("qseecom_char: SET_MEM_PARAM fd=%d sb_len=%u\n", req.ifd_data_fd, req.sb_len);
		return 0;
	}
	case QSEECOM_IOCTL_APP_LOADED_QUERY_REQ: {
		struct qseecom_qseos_app_load_query q;
		u32 app_id = 0;
		if (copy_from_user(&q, argp, sizeof(q)))
			return -EFAULT;
		q.app_name[MAX_APP_NAME_SIZE - 1] = '\0';
		ret = qcom_scm_qseecom_app_get_id(q.app_name, &app_id);
		pr_info("qseecom_char: APP_LOADED_QUERY '%s' -> ret=%d id=%u\n",
			q.app_name, ret, app_id);
		if (ret == 0 && app_id != 0) {
			priv->app_id = app_id;
			strscpy(priv->app_name, q.app_name, sizeof(priv->app_name));
			q.app_id = app_id;
			q.app_arch = 0;
			if (copy_to_user(argp, &q, sizeof(q)))
				return -EFAULT;
			return -EEXIST;
		}
		return 0;
	}
	case QSEECOM_IOCTL_LOAD_APP_REQ: {
		struct qseecom_load_img_req req;
		u32 app_id = 0;
		if (copy_from_user(&req, argp, sizeof(req)))
			return -EFAULT;
		req.img_name[MAX_APP_NAME_SIZE - 1] = '\0';
		ret = qcom_scm_qseecom_app_get_id(req.img_name, &app_id);
		if (ret == 0 && app_id != 0) {
			priv->app_id = app_id;
			strscpy(priv->app_name, req.img_name, sizeof(priv->app_name));
			req.app_id = app_id;
			if (copy_to_user(argp, &req, sizeof(req)))
				return -EFAULT;
			return 0;
		}
		return -ENOENT;
	}
	case QSEECOM_IOCTL_SEND_CMD_REQ: {
		struct qseecom_send_cmd_req req;
		if (copy_from_user(&req, argp, sizeof(req)))
			return -EFAULT;
		return qseecom_do_send(priv,
				       req.cmd_req_buf, req.cmd_req_len,
				       req.resp_buf, req.resp_len);
	}
	case QSEECOM_IOCTL_SEND_MODFD_CMD_REQ:
	case QSEECOM_IOCTL_SEND_MODFD_CMD_64_REQ: {
		struct qseecom_send_modfd_cmd_req req;
		int i;
		if (copy_from_user(&req, argp, sizeof(req)))
			return -EFAULT;
		for (i = 0; i < MAX_ION_FD; i++) {
			if (req.ifd_data[i].fd > 0)
				pr_warn("qseecom_char: MODFD cmd fd[%d]=%d off=%u\n",
					i, req.ifd_data[i].fd, req.ifd_data[i].cmd_buf_offset);
		}
		return qseecom_do_send(priv,
				       req.cmd_req_buf, req.cmd_req_len,
				       req.resp_buf, req.resp_len);
	}
	case QSEECOM_IOCTL_REGISTER_LISTENER_REQ: {
		struct qseecom_register_listener_req req;
		struct qseecom_listener *l;
		size_t alloc_sz;

		if (copy_from_user(&req, argp, sizeof(req)))
			return -EFAULT;
		if (req.sb_size == 0 || req.sb_size > SZ_1M)
			return -EINVAL;

		l = kzalloc(sizeof(*l), GFP_KERNEL);
		if (!l)
			return -ENOMEM;

		alloc_sz = ALIGN(req.sb_size, PAGE_SIZE);
		l->tz_sb = qcom_tzmem_alloc(g_tzpool, alloc_sz, GFP_KERNEL);
		if (!l->tz_sb) {
			kfree(l);
			return -ENOMEM;
		}
		memset(l->tz_sb, 0, alloc_sz);
		l->id = req.listener_id;
		l->virt_sb_base = req.virt_sb_base;
		l->sb_size = req.sb_size;
		init_waitqueue_head(&l->req_wq);
		init_completion(&l->resp_done);

		ret = qcom_scm_qseecom_register_listener(l->id, l->tz_sb, alloc_sz);
		pr_info("qseecom_char: REGISTER_LISTENER id=0x%x sb_size=%u alloc=%zu -> ret=%d\n",
			l->id, l->sb_size, alloc_sz, ret);
		if (ret) {
			qcom_tzmem_free(l->tz_sb);
			kfree(l);
			return ret;
		}

		mutex_lock(&g_listener_lock);
		list_add_tail(&l->list, &g_listeners);
		mutex_unlock(&g_listener_lock);
		priv->listener = l;
		return 0;
	}
	case QSEECOM_IOCTL_UNREGISTER_LISTENER_REQ:
		qseecom_unregister_listener_priv(priv);
		return 0;
	case QSEECOM_IOCTL_RECEIVE_REQ: {
		struct qseecom_listener *l = priv->listener;
		if (!l)
			return -EINVAL;
		ret = wait_event_interruptible(l->req_wq, l->has_req || l->closing);
		if (ret)
			return ret;
		if (l->closing)
			return -ECANCELED;
		l->has_req = false;
		if (copy_to_user(l->virt_sb_base, l->tz_sb, l->sb_size))
			return -EFAULT;
		return 0;
	}
	case QSEECOM_IOCTL_SEND_RESP_REQ:
	case QSEECOM_IOCTL_SEND_MODFD_RESP:
	case QSEECOM_IOCTL_SEND_MODFD_RESP_64: {
		struct qseecom_listener *l = priv->listener;
		if (!l)
			return -EINVAL;
		if (copy_from_user(l->tz_sb, l->virt_sb_base, l->sb_size))
			return -EFAULT;
		complete(&l->resp_done);
		return 0;
	}
	case QSEECOM_IOCTL_UNLOAD_APP_REQ:
	case QSEECOM_IOCTL_PERF_ENABLE_REQ:
	case QSEECOM_IOCTL_PERF_DISABLE_REQ:
	case QSEECOM_IOCTL_SET_BUS_SCALING_REQ:
		return 0;
	default:
		pr_warn("qseecom_char: unhandled ioctl 0x%x (nr=%u)\n", cmd, _IOC_NR(cmd));
		return -ENOTTY;
	}
}

static const struct file_operations qseecom_char_fops = {
	.owner = THIS_MODULE,
	.open = qseecom_char_open,
	.release = qseecom_char_release,
	.unlocked_ioctl = qseecom_char_ioctl,
	.compat_ioctl = qseecom_char_ioctl,
};

static struct miscdevice qseecom_miscdev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "qseecom",
	.fops = &qseecom_char_fops,
	.mode = 0666,
};

static int __init qseecom_char_init(void)
{
	struct qcom_tzmem_pool_config cfg = {
		.initial_size = SZ_512K,
		.policy = QCOM_TZMEM_POLICY_ON_DEMAND,
		.max_size = SZ_4M,
	};
	int ret;

	if (!qcom_scm_is_available())
		return -EPROBE_DEFER;

	g_tzpool = qcom_tzmem_pool_new(&cfg);
	if (IS_ERR(g_tzpool)) {
		pr_err("qseecom_char: qcom_tzmem_pool_new failed: %ld\n", PTR_ERR(g_tzpool));
		return PTR_ERR(g_tzpool);
	}

	ret = misc_register(&qseecom_miscdev);
	if (ret) {
		qcom_tzmem_pool_free(g_tzpool);
		return ret;
	}

	pr_info("qseecom_char: /dev/qseecom bridge v2 ready (contiguous SHM + full listeners)\n");
	return 0;
}

static void __exit qseecom_char_exit(void)
{
	misc_deregister(&qseecom_miscdev);
	if (g_tzpool)
		qcom_tzmem_pool_free(g_tzpool);
}

module_init(qseecom_char_init);
module_exit(qseecom_char_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Mainline QSEECOM /dev/qseecom bridge with full listener support");
