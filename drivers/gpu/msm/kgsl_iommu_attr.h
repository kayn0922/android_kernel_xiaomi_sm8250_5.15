/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Port note (4.19 -> 5.15): kgsl_iommu.c was written against the 4.19 QCOM
 * arm-smmu fork, which exposed per-domain attributes for context-bank
 * self-programming (DOMAIN_ATTR_TTBR0 / DOMAIN_ATTR_CONTEXTIDR /
 * DOMAIN_ATTR_CONTEXT_BANK), secure VMIDs, dynamic domains, PROCID and LLC
 * hints, plus the IOMMU_USE_UPSTREAM_HINT / IOMMU_USE_LLC_NWA protection
 * flags. Mainline 5.15 arm-smmu exposes none of these.
 *
 * The stubs below keep the driver compiling. They report success and hand
 * back zeroed values, which has the following functional consequences until
 * a real CB-programming path is wired up (kgsl already ioremaps the SMMU
 * and writes most CB registers itself):
 *
 *  - kgsl_iommu_set_pt() programs CB TTBR0 with the value cached here (0),
 *    so per-process pagetable switches are no-ops and the GPU keeps
 *    translating through whatever TTBR0 the SMMU driver last installed;
 *  - fault attribution via CONTEXTIDR reads back 0;
 *  - LLC/upstream-hint prot flags are never set;
 *  - secure-context (VMID) setup pretends to succeed.
 */
#ifndef __KGSL_IOMMU_ATTR_H
#define __KGSL_IOMMU_ATTR_H

#include <linux/iommu.h>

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
	/* Stub: pretend success, see the header note above */
	return 0;
}

static inline int iommu_domain_get_attr(struct iommu_domain *domain,
					enum iommu_attr attr, void *data)
{
	/* Stub: hand back zeroed values, see the header note above */
	switch (attr) {
	case DOMAIN_ATTR_CONTEXT_BANK:
		*(unsigned int *)data = 0;
		break;
	case DOMAIN_ATTR_TTBR0:
		*(u64 *)data = 0;
		break;
	case DOMAIN_ATTR_CONTEXTIDR:
		*(u32 *)data = 0;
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
