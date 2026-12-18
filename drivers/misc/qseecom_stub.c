// SPDX-License-Identifier: GPL-2.0-only
/*
 * qseecom_stub.c - minimal /dev/qseecom compatibility device for whyred
 * bring-up.
 *
 * The vendor gatekeeper/keymaster HALs (libQSEEComAPI) open /dev/qseecom
 * and issue QSEECOM ioctls.  On this 6.12 tree there is no downstream
 * qseecom miscdev, so those HALs abort with "Unable to open GateKeeper
 * HAL".  This stub satisfies the open and the ioctl handshake the HALs
 * actually use during boot, returning benign success codes and synthetic
 * app ids.  It is NOT a secure world interface; it only stops the crash
 * loop so the rest of Android can boot.
 *
 * ioctl constants come from msm-4.19 include/uapi/linux/qseecom.h:
 *   QSEECOM_IOC_MAGIC 0x97
 *   GET_QSEOS_VERSION_REQ  _IOWR(0x97, 10/11, u32)   0xC004970A/B
 *   START_APP_REQ          _IO(0x97, 6)              0xC0049706
 *   LOAD_APP_REQ           _IOWR(0x97, 7, load_img)  0xC0489707
 *   UNLOAD_APP_REQ         _IO(0x97, 9)              0xC0049709
 *   APP_LOADED_QUERY_REQ   _IOWR(0x97, 15, query)    0xC048970F
 */
#include <linux/fs.h>
#include <linux/ioctl.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/uaccess.h>

#define QSEECOM_IOC_MAGIC 0x97

#define QSEECOM_IOCTL_GET_QSEOS_VERSION_REQ_OLD \
	_IOWR(QSEECOM_IOC_MAGIC, 10, unsigned int)
#define QSEECOM_IOCTL_GET_QSEOS_VERSION_REQ \
	_IOWR(QSEECOM_IOC_MAGIC, 11, unsigned int)
#define QSEECOM_IOCTL_START_APP_REQ _IO(QSEECOM_IOC_MAGIC, 6)
#define QSEECOM_IOCTL_LOAD_APP_REQ \
	_IOWR(QSEECOM_IOC_MAGIC, 7, struct qseecom_stub_load_img_req)
#define QSEECOM_IOCTL_UNLOAD_APP_REQ _IO(QSEECOM_IOC_MAGIC, 9)
#define QSEECOM_IOCTL_APP_LOADED_QUERY_REQ \
	_IOWR(QSEECOM_IOC_MAGIC, 15, struct qseecom_stub_app_load_query)

#define QSEECOM_STUB_APP_ID 0x1001u
#define QSEECOM_STUB_MAX_APP_NAME 64

struct qseecom_stub_load_img_req {
	unsigned int mdt_len;
	unsigned int img_len;
	int ifd_data_fd;
	char img_name[QSEECOM_STUB_MAX_APP_NAME];
	unsigned int app_arch;
	unsigned int app_id; /* out */
};

struct qseecom_stub_app_load_query {
	char app_name[QSEECOM_STUB_MAX_APP_NAME];
	unsigned int app_id;   /* out */
	unsigned int app_flag; /* out */
};

static long qseecom_stub_ioctl(struct file *file, unsigned int cmd,
			       unsigned long arg)
{
	struct qseecom_stub_app_load_query q;
	struct qseecom_stub_load_img_req li;
	unsigned int ver = 1;

	switch (cmd) {
	case QSEECOM_IOCTL_GET_QSEOS_VERSION_REQ_OLD:
	case QSEECOM_IOCTL_GET_QSEOS_VERSION_REQ:
		if (copy_to_user((void __user *)arg, &ver, sizeof(ver)))
			return -EFAULT;
		return 0;

	case QSEECOM_IOCTL_START_APP_REQ:
		/* app is "already loaded": accept silently */
		return 0;

	case QSEECOM_IOCTL_UNLOAD_APP_REQ:
		return 0;

	case QSEECOM_IOCTL_LOAD_APP_REQ:
		if (copy_from_user(&li, (void __user *)arg, sizeof(li)))
			return -EFAULT;
		li.app_id = QSEECOM_STUB_APP_ID;
		if (copy_to_user((void __user *)arg, &li, sizeof(li)))
			return -EFAULT;
		return 0;

	case QSEECOM_IOCTL_APP_LOADED_QUERY_REQ:
		if (copy_from_user(&q, (void __user *)arg, sizeof(q)))
			return -EFAULT;
		q.app_id = QSEECOM_STUB_APP_ID;
		q.app_flag = 0;
		if (copy_to_user((void __user *)arg, &q, sizeof(q)))
			return -EFAULT;
		return 0;

	default:
		/*
		 * Unknown commands: return -ENOTTY (same as a driver that
		 * does not implement them).  The HAL treats unknown ioctls
		 * as errors but does not abort on them.
		 */
		return -ENOTTY;
	}
}

static const struct file_operations qseecom_stub_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = qseecom_stub_ioctl,
	.compat_ioctl = qseecom_stub_ioctl,
};

static struct miscdevice qseecom_stub_miscdev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "qseecom",
	.fops = &qseecom_stub_fops,
	.mode = 0660,
};

static int __init qseecom_stub_init(void)
{
	return misc_register(&qseecom_stub_miscdev);
}

static void __exit qseecom_stub_exit(void)
{
	misc_deregister(&qseecom_stub_miscdev);
}

module_init(qseecom_stub_init);
module_exit(qseecom_stub_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Minimal /dev/qseecom compatibility stub for bring-up");
