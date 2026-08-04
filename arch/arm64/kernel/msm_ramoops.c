// SPDX-License-Identifier: GPL-2.0-only
/*
 * Qualcomm bootloader-reserved ramoops support.
 *
 * The Xiaomi ABL reserves 4MB at 0xB0000000 (cmdline ramoops_memreserve=4M)
 * for pstore/ramoops. Upstream 5.15 has no ramoops_memreserve parser, so
 * register the ramoops platform device here with the same address so that
 * panic/console logs survive reboots and can be read from the stock
 * recovery (which has CAF ramoops support at the same address).
 */

#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/memblock.h>
#include <linux/platform_device.h>
#include <linux/pstore_ram.h>

#define MSM_RAMOOPS_ADDR	0xb0000000UL
#define MSM_RAMOOPS_SIZE	0x400000UL

static struct ramoops_platform_data msm_ramoops_data = {
	.mem_address	= MSM_RAMOOPS_ADDR,
	.mem_size	= MSM_RAMOOPS_SIZE,
	.record_size	= 0x20000,
	.console_size	= 0x100000,
	.pmsg_size	= 0x100000,
};

static struct platform_device msm_ramoops_pdev = {
	.name		= "ramoops",
	.dev = {
		.platform_data = &msm_ramoops_data,
	},
};

static int __init msm_ramoops_pdev_init(void)
{
	memblock_reserve(MSM_RAMOOPS_ADDR, MSM_RAMOOPS_SIZE);
	return platform_device_register(&msm_ramoops_pdev);
}
core_initcall(msm_ramoops_pdev_init);
