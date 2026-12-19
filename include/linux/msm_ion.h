/*
 * Kernel-internal ION API (CAF compatible).
 *
 * The user space ABI implemented by drivers/misc/ion_caf.c follows the CAF
 * ION ioctl definitions; this header only exposes the in-kernel interface
 * used by the QSEECOM driver.
 */
#ifndef __LINUX_MSM_ION_H__
#define __LINUX_MSM_ION_H__

#include <linux/types.h>
#include <linux/dma-buf.h>
#include <linux/scatterlist.h>

#define ion_phys_addr_t dma_addr_t

struct ion_client;
struct ion_handle;
struct ion_device;
struct ion_buffer;

/* heap selection: heap ids are used as bit positions */
#define ION_HEAP(heap_id) (1u << (heap_id))

/* CAF heap ids as used by the device tree / vendor blobs */
#define ION_SYSTEM_HEAP_ID		25
#define ION_QSECOM_HEAP_ID		27
#define ION_QSECOM_TA_HEAP_ID		19
#define ION_USER_CONTIG_HEAP_ID		6

/* allocation flags */
#define ION_FLAG_CACHED			1
#define ION_FLAG_CACHED_NEEDS_SYNC	2

struct ion_client *ion_client_create(const char *name);
void ion_client_destroy(struct ion_client *client);

struct ion_handle *ion_alloc(struct ion_client *client, size_t len,
			     size_t align, unsigned int heap_id_mask,
			     unsigned int flags);
void ion_free(struct ion_client *client, struct ion_handle *handle);

struct ion_handle *ion_import_dma_buf(struct ion_client *client, int fd);

int ion_phys(struct ion_client *client, struct ion_handle *handle,
	     ion_phys_addr_t *addr, size_t *len);

void *ion_map_kernel(struct ion_client *client, struct ion_handle *handle);
void ion_unmap_kernel(struct ion_client *client, struct ion_handle *handle);

struct dma_buf *ion_share_dma_buf(struct ion_client *client,
				  struct ion_handle *handle);
int ion_share_dma_buf_fd(struct ion_client *client, struct ion_handle *handle);

struct sg_table *ion_sg_table(struct ion_client *client,
			      struct ion_handle *handle);

#endif /* __LINUX_MSM_ION_H__ */
