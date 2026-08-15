/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Port note (4.19 -> 5.15): 4.19 exposed of_fdt_get_ddrtype() /
 * of_fdt_get_ddrhbb() from include/linux/of_fdt.h (CAF). 5.15 dropped
 * them. This port only targets kona (LPDDR5, DDR type 7), matching the
 * "qcom,gpu-bus-table-ddr7" compatible in kona-gpu.dtsi, and does not
 * support the hybrid-bandwidth-boost fuse, so return constants.
 */
#ifndef __KGSL_OF_FDT_H
#define __KGSL_OF_FDT_H

static inline int of_fdt_get_ddrtype(void)
{
	return 7;	/* DDR_TYPE_LPDDR5 */
}

static inline int of_fdt_get_ddrhbb(int addr, int size)
{
	return 0;
}

#endif /* __KGSL_OF_FDT_H */
