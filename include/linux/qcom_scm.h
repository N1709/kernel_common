/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Since 6.x the SCM header lives under linux/firmware/qcom/. Drivers
 * forward-ported from msm-4.x/5.x/6.1 (KGSL, icnss2, qseecom, the audio
 * techpack) still include <linux/qcom_scm.h>.
 */
#include <linux/firmware/qcom/qcom_scm.h>

/* msm-4.x/5.x aliases used by the forward-ported qtee_shmbridge driver */
#define qcom_scm_enable_shm_bridge() qcom_scm_shm_bridge_enable()
#define qcom_scm_create_shm_bridge(p, ip, sz, ns, h) \
	qcom_scm_shm_bridge_create(NULL, p, ip, sz, ns, h)
#define qcom_scm_delete_shm_bridge(h) qcom_scm_shm_bridge_delete(NULL, h)
