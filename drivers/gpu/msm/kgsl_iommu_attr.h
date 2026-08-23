/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Port note (4.19 -> 5.15): kgsl_iommu.c was written against the 4.19 QCOM
 * arm-smmu fork, which exposed per-domain attributes for context-bank
 * self-programming (DOMAIN_ATTR_TTBR0 / DOMAIN_ATTR_CONTEXTIDR /
 * DOMAIN_ATTR_CONTEXT_BANK), secure VMIDs, dynamic domains, PROCID and LLC
 * hints, plus the IOMMU_USE_UPSTREAM_HINT / IOMMU_USE_LLC_NWA protection
 * flags. Mainline 5.15 arm-smmu exposes none of these.
 *
 * PORT-FIX(2026-08-22): The original stubs returned 0 for CB index and TTBR0,
 * which broke GPU rendering: kgsl_iommu_init() attaches the global pagetable
 * before the GPU CX GDSC is enabled, so the arm-smmu CB register writes are
 * lost (SMMU unpowered). When kgsl_iommu_start() runs later (CX GDSC on),
 * _attach_pt() is a no-op (already attached) and kgsl_iommu_set_pt() skipped
 * self-programming because ttbr0==0 — leaving TTBR0=0 in hardware → GPU page
 * fault on first render.
 *
 * Fix: access the real arm-smmu domain internals to return the actual CB
 * index and TTBR0/CONTEXTIDR values. kgsl_iommu_set_pt() then self-programs
 * the CB during kgsl_iommu_start() (after power-up), restoring the 4.19 flow.
 */
#ifndef __KGSL_IOMMU_ATTR_H
#define __KGSL_IOMMU_ATTR_H

#include <linux/iommu.h>
#include "arm-smmu.h"

/* 4.19 QCOM arm-smmu domain attributes (values are ours, names kept) */
enum iommu_attr {
	DOMAIN_ATTR_PROCID,
	DOMAIN_ATTR_DYNAMIC,
	DOMAIN_ATTR_CONTEXT_BANK,
	DOMAIN_ATTR_SECURE_VMID,
	DOMAIN_ATTR_TTBR0,
	DOMAIN_ATTR_CONTEXTIDR,
	DOMAIN_ATTR_USE_LLC_NWA,
	DOMAIN_ATTR_USE_UPSTREAM_HINT,
};

/* 4.19 MSM iommu protection flags dropped from 5.15 linux/iommu.h */
#define IOMMU_USE_UPSTREAM_HINT (1 << 12)
#define IOMMU_USE_LLC_NWA       (1 << 13)

static inline int iommu_domain_set_attr(struct iommu_domain *domain,
					enum iommu_attr attr, void *data)
{
	return 0;
}

static inline int iommu_domain_get_attr(struct iommu_domain *domain,
					enum iommu_attr attr, void *data)
{
	struct arm_smmu_domain *smmu_domain;

	if (!domain)
		return -ENODEV;

	/*
	 * kgsl only allocates domains via iommu_domain_alloc(&platform_bus_type)
	 * which creates arm_smmu_domain instances.  container_of is safe.
	 */
	smmu_domain = container_of(domain, struct arm_smmu_domain, domain);

	/* BYPASS/IDENTITY domains have no CB allocated */
	if (!smmu_domain->smmu ||
	    smmu_domain->stage == ARM_SMMU_DOMAIN_BYPASS)
		return -ENODEV;

	switch (attr) {
	case DOMAIN_ATTR_CONTEXT_BANK:
		*(unsigned int *)data = smmu_domain->cfg.cbndx;
		break;
	case DOMAIN_ATTR_TTBR0:
		*(u64 *)data =
			smmu_domain->smmu->cbs[smmu_domain->cfg.cbndx].ttbr[0];
		break;
	case DOMAIN_ATTR_CONTEXTIDR:
		*(u32 *)data = smmu_domain->cfg.asid;
		break;
	case DOMAIN_ATTR_USE_LLC_NWA:
	case DOMAIN_ATTR_USE_UPSTREAM_HINT:
		*(int *)data = 0;
		break;
	default:
		return -ENODEV;
	}

	return 0;
}

#endif /* __KGSL_IOMMU_ATTR_H */
