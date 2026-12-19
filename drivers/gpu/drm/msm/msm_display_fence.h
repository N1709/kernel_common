/* SPDX-License-Identifier: GPL-2.0 */
/*
 * whyred: CAF compatible display fences for the vendor SDM/HWC HAL.
 *
 * The downstream Qualcomm display stack (SDE) hands out release fences with
 * a userspace pointer handshake: the client stores -1 into the uint64_t the
 * property points at, the kernel creates a fence and writes the new fence
 * descriptor back into that very address.  The vendor HAL (libsdedrm /
 * libsdmcore) relies on this contract.  Without it the HAL has no release
 * fence to give back to SurfaceFlinger, the fence it hands over is not a
 * sync_file and every present fails with HWC_ERROR_NO_RESOURCES.
 */
#ifndef _MSM_DISPLAY_FENCE_H_
#define _MSM_DISPLAY_FENCE_H_

#include <linux/list.h>
#include <linux/spinlock.h>
#include <linux/types.h>

struct msm_drm_private;
struct drm_connector;

/*
 * One fence timeline for the whole display.  The fences are created while
 * the atomic request is assembled and are signalled together with the next
 * vblank, that is when the frame they belong to has been scanned out.
 */
struct msm_display_fence_ctx {
	spinlock_t lock;
	struct list_head pending;
	struct list_head armed;
	unsigned int nr_pending;
};

void msm_display_fence_ctx_init(struct msm_display_fence_ctx *ctx);
void msm_display_fence_ctx_fini(struct msm_display_fence_ctx *ctx);

/*
 * CAF handshake: "user_ptr" points at a uint64_t which holds -1.  The new
 * fence descriptor is written back to the same address.
 */
int msm_display_fence_request(struct msm_drm_private *priv,
			       void __user *user_ptr);

/* Called when the commit carrying the fence is applied to the hardware. */
void msm_display_fence_arm(struct msm_drm_private *priv);

/* Called when the frame has been scanned out. */
void msm_display_fence_signal(struct msm_drm_private *priv);

/*
 * Install the CAF "RETIRE_FENCE" connector property and the matching
 * atomic property callbacks.
 */
int msm_display_connector_init_props(struct drm_connector *connector);

#endif /* _MSM_DISPLAY_FENCE_H_ */
