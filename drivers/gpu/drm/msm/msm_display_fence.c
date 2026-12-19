// SPDX-License-Identifier: GPL-2.0
/*
 * whyred: CAF compatible display fences for the vendor SDM/HWC HAL.
 *
 * See msm_display_fence.h for the userspace contract.
 */
#include <linux/dma-fence.h>
#include <linux/err.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/sync_file.h>
#include <linux/uaccess.h>

#include <drm/drm_connector.h>
#include <drm/drm_property.h>

#include "msm_display_fence.h"
#include "msm_drv.h"

/* Do not let a stuck client pile up fences. */
#define MSM_DISPLAY_FENCE_MAX_PENDING	16

struct msm_display_fence {
	struct dma_fence base;
	spinlock_t lock;
	struct list_head node;
};

static const char *msm_display_fence_get_driver_name(struct dma_fence *fence)
{
	return "msm";
}

static const char *msm_display_fence_get_timeline_name(struct dma_fence *fence)
{
	return "msm-display";
}

static const struct dma_fence_ops msm_display_fence_ops = {
	.use_64bit_seqno = true,
	.get_driver_name = msm_display_fence_get_driver_name,
	.get_timeline_name = msm_display_fence_get_timeline_name,
};

void msm_display_fence_ctx_init(struct msm_display_fence_ctx *ctx)
{
	spin_lock_init(&ctx->lock);
	INIT_LIST_HEAD(&ctx->pending);
	INIT_LIST_HEAD(&ctx->armed);
	ctx->nr_pending = 0;
}

static void msm_display_fence_free(struct msm_display_fence *fence)
{
	dma_fence_signal(&fence->base);
	dma_fence_put(&fence->base);
}

void msm_display_fence_ctx_fini(struct msm_display_fence_ctx *ctx)
{
	struct msm_display_fence *fence, *tmp;
	unsigned long flags;

	spin_lock_irqsave(&ctx->lock, flags);
	list_for_each_entry_safe(fence, tmp, &ctx->pending, node) {
		list_del_init(&fence->node);
		msm_display_fence_free(fence);
	}
	list_for_each_entry_safe(fence, tmp, &ctx->armed, node) {
		list_del_init(&fence->node);
		msm_display_fence_free(fence);
	}
	ctx->nr_pending = 0;
	spin_unlock_irqrestore(&ctx->lock, flags);
}

static struct msm_display_fence *msm_display_fence_alloc(void)
{
	struct msm_display_fence *fence;

	fence = kzalloc(sizeof(*fence), GFP_KERNEL);
	if (!fence)
		return NULL;

	spin_lock_init(&fence->lock);
	INIT_LIST_HEAD(&fence->node);
	dma_fence_init(&fence->base, &msm_display_fence_ops, &fence->lock, 0, 0);

	return fence;
}

/*
 * CAF contract: the client asks for a fence by storing -1 into the memory
 * the property points at.  The kernel creates the fence and writes the new
 * descriptor back to the very same address.
 */
int msm_display_fence_request(struct msm_drm_private *priv,
			       void __user *user_ptr)
{
	struct msm_display_fence *fence;
	struct msm_display_fence *oldest = NULL;
	struct sync_file *sync_file;
	unsigned long flags;
	uint64_t prev_fd = 0;
	uint64_t user_fd;
	int fd, ret;

	if (!user_ptr)
		return -EINVAL;

	ret = copy_from_user(&prev_fd, user_ptr, sizeof(prev_fd));
	if (ret)
		return -EFAULT;

	/* The client only asks for a fence when the slot holds -1. */
	if (prev_fd != (uint64_t)-1)
		return 0;

	fence = msm_display_fence_alloc();
	if (!fence)
		return -ENOMEM;

	sync_file = sync_file_create(&fence->base);
	if (!sync_file) {
		kfree(fence);
		return -ENOMEM;
	}

	fd = get_unused_fd_flags(O_CLOEXEC);
	if (fd < 0) {
		fput(sync_file->file);
		kfree(fence);
		return fd;
	}
	fd_install(fd, sync_file->file);

	/*
	 * The fence is signalled together with the next vblank, that is when
	 * the frame it belongs to has been scanned out.  The reference taken
	 * here is dropped when the fence is signalled, the sync file keeps
	 * its own reference.
	 */
	spin_lock_irqsave(&priv->fence_ctx.lock, flags);
	if (priv->fence_ctx.nr_pending >= MSM_DISPLAY_FENCE_MAX_PENDING) {
		oldest = list_first_entry_or_null(&priv->fence_ctx.pending,
						  struct msm_display_fence,
						  node);
		if (oldest) {
			list_del_init(&oldest->node);
			priv->fence_ctx.nr_pending--;
		}
	}
	list_add_tail(&fence->node, &priv->fence_ctx.pending);
	priv->fence_ctx.nr_pending++;
	spin_unlock_irqrestore(&priv->fence_ctx.lock, flags);

	if (oldest)
		msm_display_fence_free(oldest);

	pr_info("whyred fence: request, fd=%d\n", fd);

	user_fd = fd;
	if (copy_to_user(user_ptr, &user_fd, sizeof(user_fd))) {
		spin_lock_irqsave(&priv->fence_ctx.lock, flags);
		list_del_init(&fence->node);
		priv->fence_ctx.nr_pending--;
		spin_unlock_irqrestore(&priv->fence_ctx.lock, flags);
		msm_display_fence_free(fence);
		put_unused_fd(fd);
		return -EFAULT;
	}

	return 0;
}

/*
 * The commit carrying the fence has been applied to the hardware, the fence
 * may be signalled after the next vblank.
 */
void msm_display_fence_arm(struct msm_drm_private *priv)
{
	struct msm_display_fence *fence, *tmp;
	unsigned long flags;

	spin_lock_irqsave(&priv->fence_ctx.lock, flags);
	list_for_each_entry_safe(fence, tmp, &priv->fence_ctx.pending, node) {
		list_del_init(&fence->node);
		list_add_tail(&fence->node, &priv->fence_ctx.armed);
	}
	priv->fence_ctx.nr_pending = 0;
	spin_unlock_irqrestore(&priv->fence_ctx.lock, flags);
}

/*
 * The frame has been scanned out, release the buffers.
 */
void msm_display_fence_signal(struct msm_drm_private *priv)
{
	struct msm_display_fence *fence, *tmp;
	struct list_head done;
	unsigned long flags;

	INIT_LIST_HEAD(&done);

	spin_lock_irqsave(&priv->fence_ctx.lock, flags);
	list_for_each_entry_safe(fence, tmp, &priv->fence_ctx.armed, node) {
		list_del_init(&fence->node);
		list_add_tail(&fence->node, &done);
	}
	spin_unlock_irqrestore(&priv->fence_ctx.lock, flags);

	list_for_each_entry_safe(fence, tmp, &done, node) {
		list_del_init(&fence->node);
		pr_info("whyred fence: signal\n");
		msm_display_fence_free(fence);
	}
}

static int msm_display_connector_atomic_set_property(
		struct drm_connector *connector,
		struct drm_connector_state *state,
		struct drm_property *property, uint64_t val)
{
	struct msm_drm_private *priv = connector->dev->dev_private;

	if (property == priv->retire_fence_property)
		return msm_display_fence_request(priv,
						 (void __user *)(uintptr_t)val);

	return -EINVAL;
}

static int msm_display_connector_atomic_get_property(
		struct drm_connector *connector,
		const struct drm_connector_state *state,
		struct drm_property *property, uint64_t *val)
{
	struct msm_drm_private *priv = connector->dev->dev_private;

	if (property == priv->retire_fence_property) {
		/* The CAF driver reports the fence property as volatile. */
		*val = ~0ULL;
		return 0;
	}

	return -EINVAL;
}

int msm_display_connector_init_props(struct drm_connector *connector)
{
	struct msm_drm_private *priv = connector->dev->dev_private;
	struct drm_property *prop;
	struct drm_connector_funcs *funcs;

	if (!priv->retire_fence_property) {
		prop = drm_property_create_range(connector->dev,
						 DRM_MODE_PROP_ATOMIC,
						 "RETIRE_FENCE", 0,
						 (u64)~0ULL);
		if (!prop)
			return -ENOMEM;

		priv->retire_fence_property = prop;
	}

	drm_object_attach_property(&connector->base,
				   priv->retire_fence_property, 0);

	/*
	 * The connector is created by the DSI glue code, install the CAF
	 * property callbacks on top of whatever it registered.
	 */
	funcs = kmemdup(connector->funcs, sizeof(*funcs), GFP_KERNEL);
	if (!funcs)
		return -ENOMEM;

	funcs->atomic_set_property = msm_display_connector_atomic_set_property;
	funcs->atomic_get_property = msm_display_connector_atomic_get_property;

	connector->funcs = funcs;

	return 0;
}
