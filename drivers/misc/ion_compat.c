// SPDX-License-Identifier: GPL-2.0
/*
 * Minimal /dev/ion compatibility shim backed by dma-buf heaps.
 *
 * The Qualcomm gralloc blob used by this device (gralloc.sdm660.so) talks
 * the old ION UAPI directly: /dev/ion + ION_IOC_ALLOC/MAP/FREE/IMPORT plus
 * two msm specific cache ioctls.  Newer kernels dropped ION in favour of
 * dma-buf heaps, so expose just enough of the old ABI on top of the
 * "system" heap to keep the blob happy.  Buffers are allocated uncached,
 * which makes the cache maintenance ioctls no-ops.
 */

#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/fs.h>
#include <linux/idr.h>
#include <linux/ioctl.h>
#include <linux/kref.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

/* Old (Android P) ION ABI as used by gralloc.sdm660.so */
struct ion_alloc_v1 {
	__u64 len;
	__u64 align;
	__u32 heap_id_mask;
	__u32 flags;
	__u32 handle;
	__u32 unused;
};

struct ion_fd_v1 {
	__u32 handle;
	__u32 fd;
};

struct ion_handle_v1 {
	__u32 handle;
};

struct ion_custom_v1 {
	__u32 cmd;
	__u64 arg;
};

/* 24 byte arg of the msm cache ioctls, layout does not matter to us */
struct ion_cache_ops_v1 {
	__u32 offset;
	__u32 pad;
	__u64 vaddr;
	__u32 size;
	__u32 flags;
};

#define ION_COMPAT_ALLOC	_IOWR('I', 0, struct ion_alloc_v1)
#define ION_COMPAT_FREE		_IOWR('I', 1, struct ion_handle_v1)
#define ION_COMPAT_MAP		_IOWR('I', 2, struct ion_fd_v1)
#define ION_COMPAT_SHARE	_IOWR('I', 4, struct ion_fd_v1)
#define ION_COMPAT_IMPORT	_IOWR('I', 5, struct ion_fd_v1)
#define ION_COMPAT_CUSTOM	_IOW('I', 6, struct ion_custom_v1)
#define ION_COMPAT_SYNC		_IOW('I', 7, struct ion_fd_v1)

struct ion_compat_handle {
	struct kref ref;
	struct dma_buf *dmabuf;
};

static DEFINE_IDR(ion_compat_idr);
static DEFINE_MUTEX(ion_compat_lock);
static bool ion_compat_logged;

static void ion_compat_handle_release(struct kref *ref)
{
	struct ion_compat_handle *handle =
		container_of(ref, struct ion_compat_handle, ref);

	dma_buf_put(handle->dmabuf);
	kfree(handle);
}

static struct ion_compat_handle *ion_compat_lookup(__u32 id)
{
	struct ion_compat_handle *handle;

	mutex_lock(&ion_compat_lock);
	handle = idr_find(&ion_compat_idr, id);
	if (handle)
		kref_get(&handle->ref);
	mutex_unlock(&ion_compat_lock);

	return handle;
}

static int ion_compat_alloc(unsigned long arg)
{
	struct ion_alloc_v1 data;
	struct ion_compat_handle *handle;
	struct dma_heap *heap;
	struct dma_buf *dmabuf;
	int id;

	if (copy_from_user(&data, (void __user *)arg, sizeof(data)))
		return -EFAULT;

	if (!data.len)
		return -EINVAL;

	heap = dma_heap_find("system-uncached");
	if (!heap)
		heap = dma_heap_find("system");
	if (!heap)
		return -ENODEV;

	dmabuf = dma_heap_buffer_alloc(heap, (size_t)data.len,
				       O_RDWR | O_CLOEXEC, 0);
	dma_heap_put(heap);
	if (IS_ERR(dmabuf))
		return PTR_ERR(dmabuf);

	handle = kzalloc(sizeof(*handle), GFP_KERNEL);
	if (!handle) {
		dma_buf_put(dmabuf);
		return -ENOMEM;
	}
	kref_init(&handle->ref);
	handle->dmabuf = dmabuf;

	mutex_lock(&ion_compat_lock);
	id = idr_alloc(&ion_compat_idr, handle, 1, 0, GFP_KERNEL);
	mutex_unlock(&ion_compat_lock);
	if (id < 0) {
		dma_buf_put(dmabuf);
		kfree(handle);
		return id;
	}

	if (!ion_compat_logged) {
		ion_compat_logged = true;
		pr_info("ion_compat: first allocation: len=%llu align=%llu mask=%#x flags=%#x handle=%d\n",
			(unsigned long long)data.len,
			(unsigned long long)data.align,
			data.heap_id_mask, data.flags, id);
	}

	data.handle = id;
	if (copy_to_user((void __user *)arg, &data, sizeof(data))) {
		mutex_lock(&ion_compat_lock);
		idr_remove(&ion_compat_idr, id);
		mutex_unlock(&ion_compat_lock);
		kref_put(&handle->ref, ion_compat_handle_release);
		return -EFAULT;
	}

	return 0;
}

static int ion_compat_free(unsigned long arg)
{
	struct ion_handle_v1 data;
	struct ion_compat_handle *handle;

	if (copy_from_user(&data, (void __user *)arg, sizeof(data)))
		return -EFAULT;

	mutex_lock(&ion_compat_lock);
	handle = idr_find(&ion_compat_idr, data.handle);
	if (handle)
		idr_remove(&ion_compat_idr, data.handle);
	mutex_unlock(&ion_compat_lock);

	if (!handle)
		return -EINVAL;

	kref_put(&handle->ref, ion_compat_handle_release);
	return 0;
}

static int ion_compat_get_fd(unsigned long arg)
{
	struct ion_fd_v1 data;
	struct ion_compat_handle *handle;
	struct dma_buf *dmabuf;
	int fd;

	if (copy_from_user(&data, (void __user *)arg, sizeof(data)))
		return -EFAULT;

	handle = ion_compat_lookup(data.handle);
	if (!handle)
		return -EINVAL;

	dmabuf = handle->dmabuf;
	get_dma_buf(dmabuf);
	fd = dma_buf_fd(dmabuf, O_CLOEXEC);
	if (fd < 0) {
		dma_buf_put(dmabuf);
		kref_put(&handle->ref, ion_compat_handle_release);
		return fd;
	}

	data.fd = fd;
	if (copy_to_user((void __user *)arg, &data, sizeof(data))) {
		kref_put(&handle->ref, ion_compat_handle_release);
		return -EFAULT;
	}

	kref_put(&handle->ref, ion_compat_handle_release);
	return 0;
}

static int ion_compat_import(unsigned long arg)
{
	struct ion_fd_v1 data;
	struct ion_compat_handle *handle;
	struct dma_buf *dmabuf;
	int id;

	if (copy_from_user(&data, (void __user *)arg, sizeof(data)))
		return -EFAULT;

	dmabuf = dma_buf_get(data.fd);
	if (IS_ERR(dmabuf))
		return PTR_ERR(dmabuf);

	handle = kzalloc(sizeof(*handle), GFP_KERNEL);
	if (!handle) {
		dma_buf_put(dmabuf);
		return -ENOMEM;
	}
	kref_init(&handle->ref);
	handle->dmabuf = dmabuf;

	mutex_lock(&ion_compat_lock);
	id = idr_alloc(&ion_compat_idr, handle, 1, 0, GFP_KERNEL);
	mutex_unlock(&ion_compat_lock);
	if (id < 0) {
		dma_buf_put(dmabuf);
		kfree(handle);
		return id;
	}

	data.handle = id;
	if (copy_to_user((void __user *)arg, &data, sizeof(data))) {
		mutex_lock(&ion_compat_lock);
		idr_remove(&ion_compat_idr, id);
		mutex_unlock(&ion_compat_lock);
		kref_put(&handle->ref, ion_compat_handle_release);
		return -EFAULT;
	}

	return 0;
}

static long ion_compat_ioctl(struct file *file, unsigned int cmd,
			     unsigned long arg)
{
	/*
	 * msm cache maintenance ioctls (magic 'M'), plus prefetch/drain and
	 * the standard ION_IOC_CUSTOM: all no-ops on uncached dma-buf memory.
	 */
	if (_IOC_TYPE(cmd) == 'M')
		return 0;

	switch (cmd) {
	case ION_COMPAT_ALLOC:
		return ion_compat_alloc(arg);
	case ION_COMPAT_FREE:
		return ion_compat_free(arg);
	case ION_COMPAT_MAP:
	case ION_COMPAT_SHARE:
		return ion_compat_get_fd(arg);
	case ION_COMPAT_IMPORT:
		return ion_compat_import(arg);
	case ION_COMPAT_CUSTOM:
	case ION_COMPAT_SYNC:
		return 0;
	default:
		return -ENOTTY;
	}
}

static int ion_compat_open(struct inode *inode, struct file *file)
{
	return 0;
}

static const struct file_operations ion_compat_fops = {
	.owner		= THIS_MODULE,
	.open		= ion_compat_open,
	.unlocked_ioctl	= ion_compat_ioctl,
};

static struct miscdevice ion_compat_device = {
	.minor	= MISC_DYNAMIC_MINOR,
	.name	= "ion",
	.fops	= &ion_compat_fops,
	.mode	= 0666,
};

static int __init ion_compat_init(void)
{
	int ret;

	ret = misc_register(&ion_compat_device);
	if (ret)
		pr_err("ion_compat: failed to register /dev/ion: %d\n", ret);
	else
		pr_info("ion_compat: /dev/ion shim registered over dma-buf heaps\n");

	return ret;
}
module_init(ion_compat_init);

MODULE_DESCRIPTION("ION compatibility shim backed by dma-buf heaps");
MODULE_LICENSE("GPL v2");
