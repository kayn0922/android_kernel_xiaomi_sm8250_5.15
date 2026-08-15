/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2026, port for the sm8250 5.15 kernel.
 *
 * Port note (4.19 -> 5.15): kgsl used the 4.19 pm_qos framework including
 * QCOM extensions (PM_QOS_REQ_AFFINE_IRQ / PM_QOS_REQ_AFFINE_CORES,
 * pm_qos_update_request_timeout). 5.15 replaced the CPU-DMA-latency pm_qos
 * class with the cpu_latency_qos framework. This header maps the old calls
 * onto the new API.
 *
 * Deliberately dropped:
 *  - per-IRQ-affinity / per-cpu-mask vote scoping: cpu_latency_qos votes
 *    are global on 5.15,
 *  - pm_qos_update_request_timeout() auto-revert: the vote stays until kgsl
 *    updates it back to PM_QOS_DEFAULT_VALUE (which it does on sleep).
 */
#ifndef __KGSL_PM_QOS_H
#define __KGSL_PM_QOS_H

#include <linux/pm_qos.h>

/* 4.19 pm_qos class id; unused on 5.15, kept for call-site compatibility */
#define PM_QOS_CPU_DMA_LATENCY 0

static inline void pm_qos_add_request(struct pm_qos_request *req,
				      int pm_qos_class, s32 value)
{
	cpu_latency_qos_add_request(req, value);
}

static inline void pm_qos_remove_request(struct pm_qos_request *req)
{
	cpu_latency_qos_remove_request(req);
}

static inline void pm_qos_update_request(struct pm_qos_request *req,
					 s32 value)
{
	cpu_latency_qos_update_request(req, value);
}

static inline void pm_qos_update_request_timeout(struct pm_qos_request *req,
		s32 value, unsigned long timeout_us)
{
	cpu_latency_qos_update_request(req, value);
}

#endif /* __KGSL_PM_QOS_H */
