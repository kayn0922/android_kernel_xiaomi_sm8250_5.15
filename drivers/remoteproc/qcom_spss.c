// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2020-2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2022-2023 Qualcomm Innovation Center, Inc. All rights reserved.
 * Qualcomm Technologies, Inc. SPSS Peripheral Image Loader
 *
 */

#include <linux/clk.h>
#include <linux/firmware.h>
#include <linux/interrupt.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of_address.h>
#include <linux/of_device.h>
#include <linux/io.h>
#include <linux/platform_device.h>
#include <linux/qcom_scm.h>
#include <linux/regulator/consumer.h>
#include <linux/remoteproc.h>
#include <linux/remoteproc/qcom_spss.h>
#include <linux/rpmsg/qcom_glink.h>
#include <linux/soc/qcom/mdt_loader.h>

#include "qcom_common.h"
#include "remoteproc_internal.h"

#define ERR_READY	0
#define PBL_DONE	1
#define SPSS_WDOG_ERR	0x44554d50
#define SPSS_TIMEOUT	5000

/* err_status definitions                       */
#define PBL_LOG_VALUE                 (0xef000000)
#define PBL_LOG_MASK                  (0xff000000)

#define to_glink_subdev(d) container_of(d, struct qcom_rproc_glink, subdev)

#define SP_SCSR_MB0_SP2CL_GP0_ADDR 0x1886020
#define SP_SCSR_MB1_SP2CL_GP0_ADDR 0x1888020
#define SP_SCSR_MB3_SP2CL_GP0_ADDR 0x188C020

#define NUM_OF_DEBUG_REGISTERS_READ 0x3
struct spss_data {
	const char *firmware_name;
	int pas_id;
	const char *ssr_name;
	bool auto_boot;
	const char *qmp_name;
};

struct qcom_spss {
	struct device *dev;
	struct rproc *rproc;

	struct clk *xo;

	struct reg_info cx;

	int pas_id;

	struct completion start_done;

	phys_addr_t mem_phys;
	phys_addr_t mem_reloc;
	void *mem_region;
	size_t mem_size;
	int generic_irq;

	const char *qmp_name;
	struct qmp *qmp;

	struct qcom_rproc_glink glink_subdev;
	struct qcom_rproc_ssr ssr_subdev;
	struct qcom_sysmon *sysmon_subdev;
	void __iomem *irq_status;
	void __iomem *irq_clr;
	void __iomem *irq_mask;
	void __iomem *err_status;
	void __iomem *err_status_spare;
	void __iomem *rmb_gpm;
	u32 bits_arr[2];
};

static void read_sp2cl_debug_registers(struct qcom_spss *spss);

static void read_sp2cl_debug_registers(struct qcom_spss *spss)
{
	uint32_t iter;
	void __iomem *addr = NULL;
	uint32_t debug_register_addr[NUM_OF_DEBUG_REGISTERS_READ] = {SP_SCSR_MB0_SP2CL_GP0_ADDR,
	  SP_SCSR_MB1_SP2CL_GP0_ADDR, SP_SCSR_MB3_SP2CL_GP0_ADDR};
	for (iter = 0; iter < NUM_OF_DEBUG_REGISTERS_READ; iter++) {
		addr = ioremap(debug_register_addr[iter], sizeof(uint32_t)*2);
		if (!addr) {
			dev_err(spss->dev, "Iteration: [0x%x], addr: %px\n", iter, addr);
			continue;
		}
		dev_info(spss->dev, "Iteration: [0x%x], Debug Data1: [0x%x], Debug Data2: [0x%x]\n",
		iter, readl_relaxed(addr), readl_relaxed(((char *) addr) + sizeof(uint32_t)));
		iounmap(addr);
	}
}

static int glink_spss_subdev_start(struct rproc_subdev *subdev)
{
	struct qcom_rproc_glink *glink = to_glink_subdev(subdev);

	/*
	 * 5.15 port: the SPSS edge is registered by the 4.19 glink
	 * probe helper (glink_probe.c) directly — the SP firmware runs
	 * its glink service without a remoteproc attach on this device.
	 * Registering it again here would create a duplicate
	 * "qcom,glink:spss" device (sysfs EEXIST).
	 */
	glink->edge = NULL;

	return 0;
}

static void glink_spss_subdev_stop(struct rproc_subdev *subdev, bool crashed)
{
	struct qcom_rproc_glink *glink = to_glink_subdev(subdev);

	qcom_glink_spss_unregister(glink->edge);
	glink->edge = NULL;
}

static void glink_spss_subdev_unprepare(struct rproc_subdev *subdev)
{
	struct qcom_rproc_glink *glink = to_glink_subdev(subdev);

	qcom_glink_ssr_notify(glink->ssr_name);
}

/**
 * qcom_add_glink_spss_subdev() - try to add a GLINK SPSS subdevice to rproc
 * @rproc:	rproc handle to parent the subdevice
 * @glink:	reference to a GLINK subdev context
 * @ssr_name:	identifier of the associated remoteproc for ssr notifications
 */
static void qcom_add_glink_spss_subdev(struct rproc *rproc,
				       struct qcom_rproc_glink *glink,
				       const char *ssr_name)
{
	struct device *dev = &rproc->dev;

	glink->node = of_get_child_by_name(dev->parent->of_node, "glink-edge");
	if (!glink->node)
		return;

	glink->ssr_name = kstrdup_const(ssr_name, GFP_KERNEL);
	if (!glink->ssr_name)
		return;

	glink->dev = dev;
	glink->subdev.start = glink_spss_subdev_start;
	glink->subdev.stop = glink_spss_subdev_stop;
	glink->subdev.unprepare = glink_spss_subdev_unprepare;

	rproc_add_subdev(rproc, &glink->subdev);
}

/**
 * qcom_remove_glink_spss_subdev() - remove a GLINK SPSS subdevice from rproc
 * @rproc:	rproc handle
 * @glink:	reference to a GLINK subdev context
 */
static void qcom_remove_glink_spss_subdev(struct rproc *rproc,
					  struct qcom_rproc_glink *glink)
{
	if (!glink->node)
		return;

	rproc_remove_subdev(rproc, &glink->subdev);
	kfree_const(glink->ssr_name);
	of_node_put(glink->node);
}

static void clear_pbl_done(struct qcom_spss *spss)
{
	uint32_t err_value, rmb_err_spare0, rmb_err_spare1, rmb_err_spare2;

	err_value =  __raw_readl(spss->err_status);
	rmb_err_spare2 =  __raw_readl(spss->err_status_spare);
	rmb_err_spare1 =  __raw_readl(spss->err_status_spare-4);
	rmb_err_spare0 =  __raw_readl(spss->err_status_spare-8);

	if (err_value) {
		dev_err(spss->dev, "PBL error status register: 0x%08x, spare0 register: 0x%08x, spare1 register: 0x%08x, spare2 register: 0x%08x\n",
			err_value, rmb_err_spare0, rmb_err_spare1, rmb_err_spare2);
	} else
		dev_info(spss->dev, "PBL_DONE - 1st phase loading [%s] completed ok\n",
			 spss->rproc->name);

	__raw_writel(BIT(spss->bits_arr[PBL_DONE]), spss->irq_clr);
}

static void clear_err_ready(struct qcom_spss *spss)
{
	dev_info(spss->dev, "SW_INIT_DONE - 2nd phase loading [%s] completed ok\n",
		 spss->rproc->name);

	__raw_writel(BIT(spss->bits_arr[ERR_READY]), spss->irq_clr);
	complete(&spss->start_done);
}

static void clear_sw_init_done_error(struct qcom_spss *spss, int err)
{
	uint32_t rmb_err_spare0;
	uint32_t rmb_err_spare1;
	uint32_t rmb_err_spare2;

	dev_info(spss->dev, "SW_INIT_DONE - ERROR [%s] [0x%x].\n", spss->rproc->name, err);

	rmb_err_spare2 =  __raw_readl(spss->err_status_spare);
	rmb_err_spare1 =  __raw_readl(spss->err_status_spare-4);
	rmb_err_spare0 =  __raw_readl(spss->err_status_spare-8);

	dev_err(spss->dev, "spare0 register: 0x%08x, spare1 register: 0x%08x, spare2 register: 0x%08x\n",
		rmb_err_spare0, rmb_err_spare1, rmb_err_spare2);

	/* Clear the interrupt source */
	__raw_writel(BIT(spss->bits_arr[ERR_READY]), spss->irq_clr);
}



static void clear_wdog(struct qcom_spss *spss)
{
	dev_err(spss->dev, "wdog bite received from %s!\n", spss->rproc->name);
	dev_err(spss->dev, "rproc recovery state: %s\n", spss->rproc->recovery_disabled ?
		"disabled and lead to device crash" : "enabled and kick reovery process");
	if (spss->rproc->recovery_disabled) {
		spss->rproc->state = RPROC_CRASHED;
		panic("Panicking, remoterpoc %s crashed\n", spss->rproc->name);
	}

	__raw_writel(BIT(spss->bits_arr[ERR_READY]), spss->irq_clr);
	rproc_report_crash(spss->rproc, RPROC_WATCHDOG);
}

static irqreturn_t spss_generic_handler(int irq, void *dev_id)
{
	struct qcom_spss *spss = dev_id;
	uint32_t status_val, err_value;

	err_value =  __raw_readl(spss->err_status_spare);
	status_val = __raw_readl(spss->irq_status);

	if (status_val & BIT(spss->bits_arr[ERR_READY])) {
		if (!err_value)
			clear_err_ready(spss);
		else if (err_value == SPSS_WDOG_ERR)
			clear_wdog(spss);
		else
			clear_sw_init_done_error(spss, err_value);
	}

	if (status_val & BIT(spss->bits_arr[PBL_DONE]))
		clear_pbl_done(spss);

	return IRQ_HANDLED;
}

static void mask_scsr_irqs(struct qcom_spss *spss)
{
	uint32_t mask_val;

	/* PORT-FIX(2026-08-13): 4.19 masks ~BIT24 & ~BIT25 (all but
	 * initdone/pbldone); masking ~0 hides the initdone interrupt
	 * from a UEFI-booted SP and blocks the handshake. */
	mask_val = ~BIT(spss->bits_arr[ERR_READY]) &
		   ~BIT(spss->bits_arr[PBL_DONE]);
	__raw_writel(mask_val,  spss->irq_mask);
}

static void unmask_scsr_irqs(struct qcom_spss *spss)
{
	uint32_t mask_val;

	/* unmasking interrupts handled by HLOS */
	mask_val = ~0;
	__raw_writel(mask_val & ~BIT(spss->bits_arr[ERR_READY]) &
		     ~BIT(spss->bits_arr[PBL_DONE]), spss->irq_mask);
}


static bool check_status(struct qcom_spss *spss, int *ret_error)
{
	uint32_t status_val, err_value, rmb_err;

	err_value =  __raw_readl(spss->err_status_spare);
	status_val = __raw_readl(spss->irq_status);
	rmb_err = __raw_readl(spss->err_status);

	if ((rmb_err & PBL_LOG_MASK) == PBL_LOG_VALUE) {
		dev_err(spss->dev, "PBL error detected\n");
		*ret_error = rmb_err;
		return true;
	}

	if ((status_val & BIT(spss->bits_arr[ERR_READY])) && err_value == SPSS_WDOG_ERR) {
		dev_err(spss->dev, "wdog bite is pending\n");
		__raw_writel(BIT(spss->bits_arr[ERR_READY]), spss->irq_clr);
		return true;
	}
	return false;
}

static int spss_load(struct rproc *rproc, const struct firmware *fw)
{
	struct qcom_spss *spss = (struct qcom_spss *)rproc->priv;

	return qcom_mdt_load(spss->dev, fw, rproc->firmware, spss->pas_id,
			     spss->mem_region, spss->mem_phys, spss->mem_size,
			     &spss->mem_reloc);
}

static int spss_stop(struct rproc *rproc)
{
	struct qcom_spss *spss = (struct qcom_spss *)rproc->priv;
	int ret;

	ret = qcom_scm_pas_shutdown(spss->pas_id);
	if (ret)
		panic("Panicking, remoteproc %s failed to shutdown.\n", rproc->name);

	mask_scsr_irqs(spss);
	if (spss->qmp)
		qcom_rproc_toggle_load_state(spss->qmp, spss->qmp_name, false);

	/* Set state as OFFLINE */
	rproc->state = RPROC_OFFLINE;
	reinit_completion(&spss->start_done);

	return ret;
}

static int spss_attach(struct rproc *rproc)
{
	struct qcom_spss *spss = (struct qcom_spss *)rproc->priv;
	int ret = 0;

	/* If rproc already crashed stop it and propagate error */
	if (check_status(spss, &ret)) {
		dev_err(spss->dev, "Failed to attach SPSS remote proc and shutdown\n");
		spss_stop(rproc);
		return ret;
	}

	/* signal AOP about spss status.*/
	if (spss->qmp) {
		ret = qcom_rproc_toggle_load_state(spss->qmp, spss->qmp_name, true);
		if (ret) {
			dev_err(spss->dev, "Failed to signal AOP about spss status [%d]\n", ret);
			spss_stop(rproc);
			return ret;
		}
	}

	/* If booted successfully then wait for init_done*/

	unmask_scsr_irqs(spss);

	/* PORT-FIX(2026-08-13): a UEFI-booted SP (RPROC_DETACHED,
	 * rmb_gpm BIT0==0) already asserted init_done; waiting on this
	 * device's SP2SOC irq path just burns the 5s timeout. Treat
	 * DETACHED as ready so rproc_boot fires the ssr/sysmon/glink
	 * subdev chain (4.19's AFTER_POWERUP equivalent). */
	if (rproc->state == RPROC_DETACHED) {
		dev_info(spss->dev,
			 "SP preloaded by UEFI, skipping init_done wait\n");
		ret = 1;
	} else {
		ret = wait_for_completion_timeout(&spss->start_done,
					msecs_to_jiffies(SPSS_TIMEOUT));
	}
	read_sp2cl_debug_registers(spss);
	if (rproc->recovery_disabled && !ret) {
		dev_err(spss->dev, "%d ms timeout poked\n", SPSS_TIMEOUT);
		/* 5.15 port: dump the SCSR state that decides whether the SP
		 * is up before panicking — PBL status, pending SP2SOC irq
		 * bits, and the staged firmware area. */
		{
			void __iomem *st = ioremap(0x188101c, 0x10);
			void __iomem *err = ioremap(0x188103c, 0x10);
			void __iomem *gpm = ioremap(0x1881030, 0x10);
			u32 fwv[5];
			int fi;

			dev_err(spss->dev, "DBG scsr irq_status=%08x "
				"rmb_err=%08x rmb_gpm=%08x\n",
				st ? readl_relaxed(st) : 0,
				err ? readl_relaxed(err) : 0,
				gpm ? readl_relaxed(gpm) : 0);
			/* ioremap of the no-map region only maps the first page
			 * here; probe each offset with its own 4K mapping. */
			for (fi = 0; fi < 5; fi++) {
				static const u32 fwoffs[5] = {0x0, 0x1000,
							      0x2000, 0x3000,
							      0xf000};
				void __iomem *fw =
					ioremap(0x8e000000 + fwoffs[fi], 0x1000);

				fwv[fi] = fw ? readl_relaxed(fw) : 0xdeadbeef;
				if (fw)
					iounmap(fw);
			}
			dev_err(spss->dev, "DBG fw: [0x0]=%08x [0x1000]=%08x "
				"[0x2000]=%08x [0x3000]=%08x [0xf000]=%08x\n",
				fwv[0], fwv[1], fwv[2], fwv[3], fwv[4]);
			/* ELF header words 0-15 at 0x8e000000, to compare with
			 * the modem-partition spss2p.mdt header */
			{
				void __iomem *eh =
					ioremap(0x8e000000, 0x1000);

				if (eh) {
					u32 w[16];
					int wi;

					for (wi = 0; wi < 16; wi++)
						w[wi] = readl_relaxed(eh + wi * 4);
					dev_err(spss->dev,
						"DBG elf hdr: %08x %08x %08x %08x "
						"%08x %08x %08x %08x\n",
						w[0], w[1], w[2], w[3],
						w[4], w[5], w[6], w[7]);
					dev_err(spss->dev,
						"DBG elf hdr: %08x %08x %08x %08x "
						"%08x %08x %08x %08x\n",
						w[8], w[9], w[10], w[11],
						w[12], w[13], w[14], w[15]);
					iounmap(eh);
				}
			}
			/* IAR/CMAC buffer (pil_addr + pil_size; pil_size is read
			 * from the code-size register which is 0 while the SP
			 * is down, so probe the presumed offsets directly). */
			{
				static const u32 cmac_offs[6] = {0x0, 0x10, 0x20,
							       0x40, 0x60, 0x80};
				u32 cmv[6];
				int ci;

				for (ci = 0; ci < 6; ci++) {
					void __iomem *cm =
						ioremap(0x8e0f0000 + cmac_offs[ci],
							0x1000);

					cmv[ci] = cm ?
						readl_relaxed(cm) : 0xdeadbeef;
					if (cm)
						iounmap(cm);
				}
				dev_err(spss->dev,
					"DBG cmac@8e0f0000: +0x0=%08x +0x10=%08x "
					"+0x20=%08x +0x40=%08x +0x60=%08x +0x80=%08x\n",
					cmv[0], cmv[1], cmv[2], cmv[3],
					cmv[4], cmv[5]);
			}
			if (st) iounmap(st);
			if (err) iounmap(err);
			if (gpm) iounmap(gpm);
		}
		/* 5.15 port: no panic — on this device the attach never
		 * completes (the SP2SOC irq path differs from the stock
		 * 5.15 platform); SP communication runs through the
		 * glink edge registered by glink_probe.c instead. */
	} else if (!ret) {
		dev_err(spss->dev, "recovery disabled (after timeout)\n");
	}

	ret = ret ? 0 : -ETIMEDOUT;

	/* if attach fails, signal AOP about spss status.*/
	if (ret && spss->qmp)
		qcom_rproc_toggle_load_state(spss->qmp, spss->qmp_name, false);

	return ret;
}

static inline void disable_regulator(struct reg_info *regulator)
{
	if (!regulator->reg)
		return;
	regulator_set_voltage(regulator->reg, 0, INT_MAX);
	regulator_set_load(regulator->reg, 0);
	regulator_disable(regulator->reg);
}

static inline int enable_regulator(struct reg_info *regulator)
{
	if (!regulator->reg)
		return 0;
	regulator_set_voltage(regulator->reg, regulator->uV, INT_MAX);
	regulator_set_load(regulator->reg, regulator->uA);
	return regulator_enable(regulator->reg);
}

static int spss_start(struct rproc *rproc)
{
	struct qcom_spss *spss = (struct qcom_spss *)rproc->priv;
	int ret = 0;
	int status = 0;

	ret = clk_prepare_enable(spss->xo);
	if (ret)
		return ret;

	ret = enable_regulator(&spss->cx);
	if (ret)
		goto disable_xo_clk;

	/* Signal AOP about spss status. */
	if (spss->qmp) {
		status = qcom_rproc_toggle_load_state(spss->qmp, spss->qmp_name, true);
		if (status) {
			dev_err(spss->dev,
			"Failed to signal AOP about spss status [%d]\n", status);
			goto disable_xo_clk;
		}
	}

	ret = qcom_scm_pas_auth_and_reset(spss->pas_id);
	if (ret)
		panic("Panicking, auth and reset failed for remoteproc %s\n", rproc->name);

	unmask_scsr_irqs(spss);
	dev_err(spss->dev, "trying to read spss registers\n");
	ret = wait_for_completion_timeout(&spss->start_done, msecs_to_jiffies(SPSS_TIMEOUT));
	read_sp2cl_debug_registers(spss);
	if (rproc->recovery_disabled && !ret)
		panic("Panicking, %s start timed out\n", rproc->name);
	else if (!ret)
		dev_err(spss->dev, "start timed out\n");
	ret = ret ? 0 : -ETIMEDOUT;

	/* if SPSS fails to start, signal AOP about spss status. */
	if (ret && spss->qmp) {
		status = qcom_rproc_toggle_load_state(spss->qmp, spss->qmp_name, false);
		if (status)
			dev_err(spss->dev,
			"Failed to signal AOP about spss status [%d]\n", status);
	}

	disable_regulator(&spss->cx);
disable_xo_clk:
	clk_disable_unprepare(spss->xo);
	return ret;
}

static void *spss_da_to_va(struct rproc *rproc, u64 da, size_t len, bool *is_iomem)
{
	struct qcom_spss *spss = (struct qcom_spss *)rproc->priv;
	int offset;

	offset = da - spss->mem_reloc;
	if (offset < 0 || offset + len > spss->mem_size) {
		dev_err(&rproc->dev, "offset: %d, da: %llx, len: %zx\n",
			offset, da, len);
		return NULL;
	}

	return spss->mem_region + offset;
}

static const struct rproc_ops spss_ops = {
	.stop = spss_stop,
	.da_to_va = spss_da_to_va,
	.load = spss_load,
	.attach = spss_attach,
	.parse_fw = qcom_register_dump_segments,
	.start = spss_start,
};

static int spss_init_clock(struct qcom_spss *spss)
{
	int ret;

	spss->xo = devm_clk_get(spss->dev, "xo");
	if (IS_ERR(spss->xo)) {
		ret = PTR_ERR(spss->xo);
		if (ret != -EPROBE_DEFER)
			dev_err(spss->dev, "failed to get xo clock\n");
		return ret;
	}

	return 0;
}

static int init_regulator(struct device *dev, struct reg_info *regulator, const char *reg_name)
{
	int len, rc;
	char uv_ua[50];
	u32 uv_ua_vals[2];

	regulator->reg = devm_regulator_get(dev, reg_name);
	if (IS_ERR(regulator->reg))
		return PTR_ERR(regulator->reg);

	snprintf(uv_ua, sizeof(uv_ua), "%s-uV-uA", reg_name);
	if (!of_find_property(dev->of_node, uv_ua, &len))
		return -EINVAL;

	rc = of_property_read_u32_array(dev->of_node, uv_ua,
					uv_ua_vals,
					ARRAY_SIZE(uv_ua_vals));
	if (rc) {
		dev_err(dev, "Failed to read uV-uA value(rc:%d)\n", rc);
		return rc;
	}
	if (uv_ua_vals[0] > 0)
		regulator->uV = uv_ua_vals[0];
	if (uv_ua_vals[1] > 0)
		regulator->uA = uv_ua_vals[1];

	return 0;
}

static int spss_alloc_memory_region(struct qcom_spss *spss)
{
	struct device_node *node;
	struct resource r;
	int ret, extra_size = 0;

	node = of_parse_phandle(spss->dev->of_node, "memory-region", 0);
	if (!node) {
		dev_err(spss->dev, "no memory-region specified\n");
		return -EINVAL;
	}

	ret = of_address_to_resource(node, 0, &r);
	if (ret)
		return ret;

	ret = of_property_read_u32(spss->dev->of_node, "qcom,extra-size", &extra_size);

	spss->mem_phys = spss->mem_reloc = r.start;
	spss->mem_size = resource_size(&r) + extra_size;
	spss->mem_region = devm_ioremap_wc(spss->dev, spss->mem_phys, spss->mem_size);
	if (!spss->mem_region) {
		dev_err(spss->dev, "unable to map memory region: %pa+%zx\n",
			&r.start, spss->mem_size);
		return -EBUSY;
	}

	return 0;
}

static int qcom_spss_init_mmio(struct platform_device *pdev, struct qcom_spss *spss)
{
	struct resource *res;
	int ret;

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "rmb_general_purpose");
	/* PORT-FIX(2026-08-14): the frozen 4.19 DT lacks the
	 * rmb_general_purpose reg entry (the soc2sp RMB lives at
	 * 0x1881030, see the qcom,spcom node). Fall back to the fixed
	 * address instead of failing the probe. */
	if (!res)
		spss->rmb_gpm = devm_ioremap(&pdev->dev, 0x1881030, 0x4);
	else
		spss->rmb_gpm = devm_ioremap_resource(&pdev->dev, res);
	if (IS_ERR(spss->rmb_gpm))
		return PTR_ERR(spss->rmb_gpm);

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "sp2soc_irq_status");
	spss->irq_status = devm_ioremap_resource(&pdev->dev, res);
	if (IS_ERR(spss->irq_status))
		return PTR_ERR(spss->irq_status);

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "sp2soc_irq_clr");
	spss->irq_clr = devm_ioremap_resource(&pdev->dev, res);
	if (IS_ERR(spss->irq_clr))
		return PTR_ERR(spss->irq_clr);

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "sp2soc_irq_mask");
	spss->irq_mask = devm_ioremap_resource(&pdev->dev, res);
	if (IS_ERR(spss->irq_mask))
		return PTR_ERR(spss->irq_mask);

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "rmb_err");
	spss->err_status = devm_ioremap_resource(&pdev->dev, res);
	if (IS_ERR(spss->err_status))
		return PTR_ERR(spss->err_status);

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "rmb_err_spare2");
	spss->err_status_spare = devm_ioremap_resource(&pdev->dev, res);
	if (IS_ERR(spss->err_status_spare))
		return PTR_ERR(spss->err_status_spare);

	ret = of_property_read_u32_array(pdev->dev.of_node, "qcom,spss-scsr-bits", spss->bits_arr,
					 ARRAY_SIZE(spss->bits_arr));
	if (ret)
		return ret;

	return 0;

}

int qcom_spss_set_fw_name(struct rproc *rproc, const char *fw_name)
{
	const char *p;

	p = kstrdup_const(fw_name, GFP_KERNEL);
	if (!p)
		return -ENOMEM;

	mutex_lock(&rproc->lock);
	/*
	 * 5.15 port: rproc_alloc stored the default firmware name via
	 * kstrdup_const(), which aliases the rodata literal ("spss.mdt")
	 * instead of copying it. kfree() on that pointer crashes (the
	 * stock code gets away with it only without strict slab/KASAN
	 * checking), so only free the old name when it is a heap copy.
	 */
	if (!is_kernel_rodata((unsigned long)rproc->firmware))
		kfree(rproc->firmware);
	rproc->firmware = p;
	mutex_unlock(&rproc->lock);

	return 0;
}
EXPORT_SYMBOL(qcom_spss_set_fw_name);

static int qcom_spss_probe(struct platform_device *pdev)
{
	const struct spss_data *desc;
	struct qcom_spss *spss;
	struct rproc *rproc;
	const char *fw_name;
	int ret;
	bool signal_aop;

	desc = of_device_get_match_data(&pdev->dev);
	if (!desc)
		return -EINVAL;

	/* PORT-FIX(2026-08-14): "qcom,pil-tz-generic" also matches the
	 * cvpss node in the frozen DT; only claim the SPSS one (pas-id 0x0e). */
	{
		u32 pas_id = 0;

		of_property_read_u32(pdev->dev.of_node, "qcom,pas-id", &pas_id);
		if (pas_id && pas_id != desc->pas_id) {
			dev_dbg(&pdev->dev, "pas-id %u is not spss, skip\n", pas_id);
			return -ENODEV;
		}
	}

	/*
	 * 5.15 port: this platform has no qcom,scm DT node, so the
	 * qcom_scm platform driver never probes and qcom_scm_is_available()
	 * is always false here. SCM works through the legacy scm_call2
	 * shim (qcom_scm_pas_* etc. all live in drivers/soc/qcom/scm.c),
	 * which needs no DT node. SPSS is booted by UEFI and attached via
	 * the SCSR registers, so the gate is not needed.
	 */
	if (!qcom_scm_is_available() && !IS_ENABLED(CONFIG_QCOM_SCM))
		return -EPROBE_DEFER;

	fw_name = desc->firmware_name;
	rproc = rproc_alloc(&pdev->dev, pdev->name, &spss_ops, fw_name, sizeof(*spss));
	if (!rproc) {
		dev_err(&pdev->dev, "unable to allocate remoteproc\n");
		return -ENOMEM;
	}

	spss = (struct qcom_spss *)rproc->priv;
	spss->dev = &pdev->dev;
	spss->rproc = rproc;
	spss->pas_id = desc->pas_id;
	init_completion(&spss->start_done);
	platform_set_drvdata(pdev, spss);
	rproc->auto_boot = desc->auto_boot;
	spss->qmp_name = desc->qmp_name;
	rproc->recovery_disabled = true;
	rproc_coredump_set_elf_info(rproc, ELFCLASS32, EM_NONE);

	ret = device_init_wakeup(spss->dev, true);
	if (ret)
		goto free_rproc;

	ret = qcom_spss_init_mmio(pdev, spss);
	if (ret)
		goto deinit_wakeup_source;

	if (!(__raw_readl(spss->rmb_gpm) & BIT(0)))
		rproc->state = RPROC_DETACHED;
	else
		rproc->state = RPROC_OFFLINE;

	ret = spss_alloc_memory_region(spss);
	if (ret)
		goto deinit_wakeup_source;

	ret = spss_init_clock(spss);
	if (ret)
		goto deinit_wakeup_source;

	ret = init_regulator(spss->dev, &spss->cx, "cx");
	if (ret) {
		/*
		 * 5.15 port: the 4.19 DT declares the CX rail as
		 * "qcom,rpmh-arc-regulator" (rpmh-regulator-cxlvl), which the
		 * 5.15 qcom-rpmh-regulator driver does not bind (it only
		 * handles qcom,pm8150-rpmh-regulators style nodes), so cx is
		 * permanently unavailable. The start (OFFLINE) path needs it,
		 * but on this device the SP is booted by UEFI and we only
		 * attach — degrade gracefully and leave cx disabled.
		 */
		dev_warn(spss->dev,
			 "cx regulator unavailable (4.19 DT format), "
			 "continuing without it (ret=%d)\n", ret);
		memset(&spss->cx, 0, sizeof(spss->cx));
	}

	signal_aop = of_property_read_bool(pdev->dev.of_node,
			"qcom,signal-aop");

	if (signal_aop) {
		/*
		 * 5.15 port: the DT node for AOP on this device uses the
		 * 4.19 compatible (qcom,qmp-mbox), which the 5.15 qcom_aoss
		 * driver does not bind, so qmp_get() fails. AOP load-state
		 * sync is optional here — the SP is booted by UEFI and the
		 * attach path does not require it — so degrade gracefully
		 * instead of failing the probe.
		 */
		spss->qmp = qmp_get(spss->dev);
		if (IS_ERR_OR_NULL(spss->qmp)) {
			dev_warn(spss->dev,
				 "qmp not available, continuing without AOP load-state sync\n");
			spss->qmp = NULL;
		}
	}

	qcom_add_glink_spss_subdev(rproc, &spss->glink_subdev, "spss");
	/* PORT-FIX(2026-08-14): the frozen 4.19 DT has no interrupt-names,
	 * so qcom_sysmon cannot get its shutdown-ack IRQ. The UEFI-loaded
	 * SP model (4.19 semantics) has no kernel sysmon QMI anyway — make
	 * the subdevice optional instead of failing the whole probe. */
	spss->sysmon_subdev = qcom_add_sysmon_subdev(rproc, desc->ssr_name, -EINVAL);
	if (IS_ERR(spss->sysmon_subdev)) {
		dev_warn(spss->dev, "sysmon subdevice unavailable (%ld), "
			 "continuing without it\n",
			 PTR_ERR(spss->sysmon_subdev));
		spss->sysmon_subdev = NULL;
	}

	qcom_add_ssr_subdev(rproc, &spss->ssr_subdev, desc->ssr_name);
	mask_scsr_irqs(spss);
	spss->generic_irq = platform_get_irq(pdev, 0);
	ret = devm_request_threaded_irq(&pdev->dev, spss->generic_irq, NULL, spss_generic_handler,
					IRQF_TRIGGER_RISING | IRQF_ONESHOT, "generic-irq", spss);
	if (ret) {
		dev_err(&pdev->dev, "failed to acquire generic IRQ\n");
		goto remove_subdev;
	}

	ret = rproc_add(rproc);
	if (ret)
		goto remove_subdev;

	/*
	 * PORT-FIX(2026-08-13): rproc_boot fires the ssr/sysmon/glink
	 * subdev chain (SPU_POWER_UP event, sysmon QMI, SSR notifier —
	 * 4.19's AFTER_POWERUP equivalent). The DETACHED path skips the
	 * 5s wait in spss_attach. Failure is non-fatal: SP comms run
	 * through the glink_probe direct-registration path (pure SMEM
	 * FIFO, 4.19 semantics). */
	ret = rproc_boot(rproc);
	if (ret)
		dev_info(&pdev->dev,
			 "rproc_boot ret=%d (SP event chain not fired)\n", ret);

	return 0;

remove_subdev:
	/* PORT-FIX(2026-08-14): sysmon may be absent, see above */
	if (spss->sysmon_subdev)
		qcom_remove_sysmon_subdev(spss->sysmon_subdev);
deinit_wakeup_source:
	device_init_wakeup(spss->dev, false);
free_rproc:
	rproc_free(rproc);

	return ret;
}

static int qcom_spss_remove(struct platform_device *pdev)
{
	struct qcom_spss *spss = platform_get_drvdata(pdev);

	rproc_del(spss->rproc);
	qcom_remove_glink_spss_subdev(spss->rproc, &spss->glink_subdev);
	qcom_remove_ssr_subdev(spss->rproc, &spss->ssr_subdev);
	/* PORT-FIX(2026-08-14): sysmon may be absent, see probe */
	if (spss->sysmon_subdev)
		qcom_remove_sysmon_subdev(spss->sysmon_subdev);
	device_init_wakeup(spss->dev, false);
	rproc_free(spss->rproc);

	return 0;
}

static const struct spss_data spss_resource_init = {
		.firmware_name = "spss.mdt",
		.pas_id = 14,
		.ssr_name = "spss",
		.auto_boot = false,
		.qmp_name = "spss",
};

static const struct of_device_id spss_of_match[] = {
	{ .compatible = "qcom,sm8250-spss-pas", .data = &spss_resource_init},
	{ .compatible = "qcom,waipio-spss-pas", .data = &spss_resource_init},
	{ .compatible = "qcom,kalama-spss-pas", .data = &spss_resource_init},
	/* PORT-FIX(2026-08-14): the frozen 4.19 DT names the spss node
	 * "qcom,pil-tz-generic" (same as cvpss). Probe-side pas-id guard
	 * keeps the cvpss node off this driver. */
	{ .compatible = "qcom,pil-tz-generic", .data = &spss_resource_init},
	{ },
};
MODULE_DEVICE_TABLE(of, spss_of_match);

static struct platform_driver spss_driver = {
	.probe = qcom_spss_probe,
	.remove = qcom_spss_remove,
	.driver = {
		.name = "qcom_spss",
		.of_match_table = spss_of_match,
	},
};

module_platform_driver(spss_driver);
MODULE_DESCRIPTION("QTI Peripheral Image Loader for Secure Subsystem");
MODULE_LICENSE("GPL v2");
