// SPDX-License-Identifier: GPL-2.0
/*
 * /dev/ion compatibility layer for the CAF 4.4 vendor user space.
 *
 * The vendor blobs used by this device (gralloc.sdm660.so, libQSEEComAPI.so)
 * talk the old CAF ION UAPI: /dev/ion with ION_IOC_ALLOC/MAP/FREE/SHARE/IMPORT
 * plus the msm cache maintenance ioctls.  On top of that the ported CAF
 * qseecom driver uses the in-kernel ION API (ion_client_create(), ion_alloc(),
 * ion_phys(), ion_map_kernel(), ion_sg_table(), ...) and needs to know the
 * physical address of every buffer it hands over to the TrustZone.
 *
 * This file provides both:
 *
 *  - the user space ABI on top of dma-buf heaps.  Heap id 27 (qseecom) is
 *    served from the CMA heap so that the buffer is physically contiguous
 *    and its physical address is known to the kernel; every other heap id is
 *    served from the uncached system heap (the vendor blobs expect
 *    uncached memory for graphics buffers).
 *
 *  - the kernel API used by the qseecom driver.  The physical address is
 *    resolved by attaching the dma-buf to a dummy device and mapping the
 *    attachment, which yields the dma address (= physical address on arm64)
 *    of the first (and, for contiguous buffers, only) segment.
 */

#include <linux/cma.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/dma-map-ops.h>
#include <linux/fs.h>
#include <linux/idr.h>
#include <linux/ioctl.h>
#include <linux/iosys-map.h>
#include <linux/kref.h>
#include <linux/list.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/msm_ion.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

/* Old (CAF 4.4) ION ABI as used by gralloc.sdm660.so */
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
#define ION_COMPAT_CUSTOM	_IOWR('I', 6, struct ion_custom_v1)
#define ION_COMPAT_SYNC		_IOWR('I', 7, struct ion_fd_v1)

/*
 * User space handle table.  A handle only owns the dma-buf reference, the
 * dma-buf itself is shared with the kernel side ION clients.
 */
struct ion_compat_handle {
	struct kref ref;
	struct dma_buf *dmabuf;
};

static DEFINE_IDR(ion_compat_idr);
static DEFINE_MUTEX(ion_compat_lock);
static bool ion_compat_logged;

/* Dummy device used to resolve the physical address of a dma-buf */
static struct device *ion_compat_dev;

/*
 * Kernel side ION objects
 */
struct ion_client {
	char name[32];
	struct mutex lock;
	struct list_head handles;
};

struct ion_handle {
	struct ion_client *client;
	struct dma_buf *dmabuf;
	struct dma_buf_attachment *attach;
	struct sg_table *sgt;
	struct iosys_map vmap;
	bool mapped;
	size_t len;
	ion_phys_addr_t phys;
	bool phys_valid;
	struct list_head node;
};

/*
 * Heap selection
 *
 * The CMA heap is registered under the name of the CMA area it serves, so
 * look it up dynamically instead of hard coding "cma0".
 */
static struct dma_heap *ion_compat_find_cma_heap(void)
{
	struct cma *cma = dma_contiguous_default_area;
	struct dma_heap *heap;

	if (!cma)
		return NULL;

	heap = dma_heap_find(cma_get_name(cma));
	if (!heap)
		return NULL;

	return heap;
}

static struct dma_heap *ion_compat_pick_heap(unsigned int heap_id_mask)
{
	struct dma_heap *heap;

	if (heap_id_mask & ION_HEAP(ION_QSECOM_HEAP_ID)) {
		heap = ion_compat_find_cma_heap();
		if (heap)
			return heap;
	}

	heap = dma_heap_find("system-uncached");
	if (!heap)
		heap = dma_heap_find("system");

	return heap;
}

/*
 * Kernel ION API
 */
static void ion_handle_release(struct ion_handle *handle)
{
	if (!handle)
		return;

	if (handle->mapped) {
		dma_buf_vunmap(handle->dmabuf, &handle->vmap);
		handle->mapped = false;
	}

	if (handle->attach) {
		if (handle->sgt)
			dma_buf_unmap_attachment(handle->attach,
						handle->sgt, DMA_TO_DEVICE);
		dma_buf_detach(handle->dmabuf, handle->attach);
		handle->attach = NULL;
		handle->sgt = NULL;
	}

	if (handle->dmabuf) {
		dma_buf_put(handle->dmabuf);
		handle->dmabuf = NULL;
	}

	kfree(handle);
}

/*
 * Attach the dma-buf to the dummy device and map the attachment.  The dma
 * address of the first segment is the physical address of the buffer on
 * arm64; it is only meaningful for physically contiguous buffers.
 */
static int ion_handle_map(struct ion_handle *handle)
{
	struct dma_buf_attachment *attach;
	struct sg_table *sgt;

	if (handle->attach)
		return handle->sgt ? 0 : -EINVAL;

	if (!ion_compat_dev)
		return -ENODEV;

	attach = dma_buf_attach(handle->dmabuf, ion_compat_dev);
	if (!attach)
		return -ENOMEM;

	sgt = dma_buf_map_attachment(attach, DMA_TO_DEVICE);
	if (!sgt || IS_ERR(sgt)) {
		dma_buf_detach(handle->dmabuf, attach);
		return IS_ERR(sgt) ? PTR_ERR(sgt) : -EINVAL;
	}

	handle->attach = attach;
	handle->sgt = sgt;
	handle->len = sg_dma_len(sgt->sgl);

	if (sgt->nents == 1) {
		handle->phys = sg_dma_address(sgt->sgl);
		handle->phys_valid = true;
	}

	return 0;
}

struct ion_client *ion_client_create(const char *name)
{
	struct ion_client *client;

	client = kzalloc(sizeof(*client), GFP_KERNEL);
	if (!client)
		return ERR_PTR(-ENOMEM);

	strscpy(client->name, name ? name : "ion", sizeof(client->name));
	mutex_init(&client->lock);
	INIT_LIST_HEAD(&client->handles);

	return client;
}
EXPORT_SYMBOL_GPL(ion_client_create);

void ion_client_destroy(struct ion_client *client)
{
	struct ion_handle *handle, *tmp;

	if (!client)
		return;

	mutex_lock(&client->lock);
	list_for_each_entry_safe(handle, tmp, &client->handles, node) {
		list_del(&handle->node);
		mutex_unlock(&client->lock);
		ion_handle_release(handle);
		mutex_lock(&client->lock);
	}
	mutex_unlock(&client->lock);

	kfree(client);
}
EXPORT_SYMBOL_GPL(ion_client_destroy);

static struct ion_handle *ion_handle_new(struct ion_client *client,
					 struct dma_buf *dmabuf)
{
	struct ion_handle *handle;

	handle = kzalloc(sizeof(*handle), GFP_KERNEL);
	if (!handle) {
		dma_buf_put(dmabuf);
		return ERR_PTR(-ENOMEM);
	}

	handle->client = client;
	handle->dmabuf = dmabuf;
	handle->len = dmabuf->size;

	mutex_lock(&client->lock);
	list_add(&handle->node, &client->handles);
	mutex_unlock(&client->lock);

	return handle;
}

struct ion_handle *ion_alloc(struct ion_client *client, size_t len,
			     size_t align, unsigned int heap_id_mask,
			     unsigned int flags)
{
	struct dma_heap *heap;
	struct dma_buf *dmabuf;
	struct ion_handle *handle;

	if (!client || !len)
		return ERR_PTR(-EINVAL);

	heap = ion_compat_pick_heap(heap_id_mask);
	if (!heap)
		return ERR_PTR(-ENODEV);

	dmabuf = dma_heap_buffer_alloc(heap, len, O_RDWR | O_CLOEXEC, 0);
	dma_heap_put(heap);
	if (IS_ERR(dmabuf))
		return ERR_CAST(dmabuf);

	handle = ion_handle_new(client, dmabuf);
	if (IS_ERR(handle))
		return handle;

	ion_handle_map(handle);

	return handle;
}
EXPORT_SYMBOL_GPL(ion_alloc);

void ion_free(struct ion_client *client, struct ion_handle *handle)
{
	if (!handle)
		return;

	if (client) {
		mutex_lock(&client->lock);
		list_del(&handle->node);
		mutex_unlock(&client->lock);
	}

	ion_handle_release(handle);
}
EXPORT_SYMBOL_GPL(ion_free);

struct ion_handle *ion_import_dma_buf(struct ion_client *client, int fd)
{
	struct dma_buf *dmabuf;
	struct ion_handle *handle;

	if (!client || fd < 0)
		return ERR_PTR(-EINVAL);

	dmabuf = dma_buf_get(fd);
	if (IS_ERR(dmabuf))
		return ERR_CAST(dmabuf);

	handle = ion_handle_new(client, dmabuf);
	if (IS_ERR(handle))
		return handle;

	ion_handle_map(handle);

	return handle;
}
EXPORT_SYMBOL_GPL(ion_import_dma_buf);

int ion_phys(struct ion_client *client, struct ion_handle *handle,
	     ion_phys_addr_t *addr, size_t *len)
{
	if (!handle || !handle->phys_valid)
		return -EINVAL;

	if (addr)
		*addr = handle->phys;
	if (len)
		*len = handle->len;

	return 0;
}
EXPORT_SYMBOL_GPL(ion_phys);

void *ion_map_kernel(struct ion_client *client, struct ion_handle *handle)
{
	if (!handle)
		return NULL;

	if (!handle->mapped) {
		handle->vmap = (struct iosys_map)IOSYS_MAP_INIT_VADDR(0);
		if (dma_buf_vmap(handle->dmabuf, &handle->vmap))
			return NULL;
		handle->mapped = true;
	}

	return handle->vmap.vaddr;
}
EXPORT_SYMBOL_GPL(ion_map_kernel);

void ion_unmap_kernel(struct ion_client *client, struct ion_handle *handle)
{
	if (!handle || !handle->mapped)
		return;

	dma_buf_vunmap(handle->dmabuf, &handle->vmap);
	handle->mapped = false;
}
EXPORT_SYMBOL_GPL(ion_unmap_kernel);

struct sg_table *ion_sg_table(struct ion_client *client,
			      struct ion_handle *handle)
{
	if (!handle)
		return ERR_PTR(-EINVAL);

	if (!handle->sgt && ion_handle_map(handle))
		return ERR_PTR(-EINVAL);

	return handle->sgt;
}
EXPORT_SYMBOL_GPL(ion_sg_table);

struct dma_buf *ion_share_dma_buf(struct ion_client *client,
				  struct ion_handle *handle)
{
	if (!handle)
		return NULL;

	return handle->dmabuf;
}
EXPORT_SYMBOL_GPL(ion_share_dma_buf);

int ion_share_dma_buf_fd(struct ion_client *client, struct ion_handle *handle)
{
	if (!handle)
		return -EINVAL;

	return dma_buf_fd(handle->dmabuf, O_CLOEXEC);
}
EXPORT_SYMBOL_GPL(ion_share_dma_buf_fd);

/*
 * User space ABI
 */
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
	const char *heap_name;
	struct dma_buf *dmabuf;
	int id;

	if (copy_from_user(&data, (void __user *)arg, sizeof(data)))
		return -EFAULT;

	if (!data.len)
		return -EINVAL;

	heap = ion_compat_pick_heap(data.heap_id_mask);
	if (!heap)
		return -ENODEV;

	heap_name = dma_heap_get_name(heap);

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
		pr_info("ion_compat: first allocation: len=%llu align=%llu mask=%#x flags=%#x heap=%s handle=%d\n",
			(unsigned long long)data.len,
			(unsigned long long)data.align,
			data.heap_id_mask, data.flags,
			heap_name, id);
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
	 * the standard ION_IOC_CUSTOM: the buffers handed out here are
	 * uncached, so the cache maintenance is a no-op.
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
	struct platform_device *pdev;
	int ret;

	/*
	 * A dummy device is needed to resolve the physical address of a
	 * dma-buf: mapping the attachment returns the dma address, which is
	 * the physical address on arm64.
	 */
	pdev = platform_device_register_simple("ion-compat", -1, NULL, 0);
	if (IS_ERR(pdev)) {
		pr_err("ion_compat: failed to register helper device: %ld\n",
			PTR_ERR(pdev));
		return PTR_ERR(pdev);
	}

	ion_compat_dev = &pdev->dev;
	dma_set_mask(ion_compat_dev, DMA_BIT_MASK(64));
	dma_set_coherent_mask(ion_compat_dev, DMA_BIT_MASK(64));

	ret = misc_register(&ion_compat_device);
	if (ret)
		pr_err("ion_compat: failed to register /dev/ion: %d\n", ret);
	else
		pr_info("ion_compat: /dev/ion shim registered over dma-buf heaps\n");

	return ret;
}
module_init(ion_compat_init);

static void __exit ion_compat_exit(void)
{
	misc_deregister(&ion_compat_device);
}
module_exit(ion_compat_exit);

MODULE_DESCRIPTION("ION compatibility shim backed by dma-buf heaps");
MODULE_LICENSE("GPL v2");
