// SPDX-License-Identifier: GPL-2.0-only
/*
 * Qualcomm SPCS (Secure Processor Communication System) mailbox.
 *
 * Minimal mbox controller for the "qcom,kona-spcs-global" node
 * (mailbox@188501c). The SP (secure processor) is notified by writing a
 * single 32-bit value to this register — there is no tx/rx channel
 * protocol beyond that. keymaster 4.0 HAL waits on the SP glink link
 * (spcom); the glink native driver requests this mbox channel, without
 * which it returns -EPROBE_DEFER and the SP channel never comes up.
 *
 * 5.15 port: stock 4.19 shipped this as part of QTI's mailbox glue which
 * was not carried into this tree.
 */

#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/mailbox_controller.h>

#define SPCS_MBOX_CELLS	1

struct qcom_spcs_mbox {
	struct mbox_controller mbox;
	struct mbox_chan chan;
	void __iomem *base;
};

static int qcom_spcs_mbox_send_data(struct mbox_chan *chan, void *data)
{
	struct qcom_spcs_mbox *spcs = container_of(chan->mbox,
						   struct qcom_spcs_mbox,
						   mbox);

	/* PORT-FIX(2026-08-13, 4.19 对比): 4.19 的 apcs-ipc-mailbox
	 * 写 BIT(0)=1 到 0x188501c 唤醒 SP;写 0 可能被 SP 侧忽略。 */
	writel_relaxed(BIT(0), spcs->base);
	return 0;
}

static int qcom_spcs_mbox_startup(struct mbox_chan *chan)
{
	return 0;
}

static void qcom_spcs_mbox_shutdown(struct mbox_chan *chan)
{
}

static bool qcom_spcs_mbox_last_tx_done(struct mbox_chan *chan)
{
	return true;
}

static struct mbox_chan *qcom_spcs_mbox_of_xlate(struct mbox_controller *mbox,
						 const struct of_phandle_args *pa)
{
	struct qcom_spcs_mbox *spcs = container_of(mbox,
						   struct qcom_spcs_mbox,
						   mbox);

	if (pa->args_count != SPCS_MBOX_CELLS)
		return ERR_PTR(-EINVAL);

	return &spcs->chan;
}

static const struct mbox_chan_ops qcom_spcs_mbox_ops = {
	.send_data = qcom_spcs_mbox_send_data,
	.startup = qcom_spcs_mbox_startup,
	.shutdown = qcom_spcs_mbox_shutdown,
	.last_tx_done = qcom_spcs_mbox_last_tx_done,
};

static int qcom_spcs_mbox_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct qcom_spcs_mbox *spcs;
	struct resource *res;

	spcs = devm_kzalloc(dev, sizeof(*spcs), GFP_KERNEL);
	if (!spcs)
		return -ENOMEM;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	spcs->base = devm_ioremap_resource(dev, res);
	if (IS_ERR(spcs->base))
		return PTR_ERR(spcs->base);

	spcs->chan.mbox = &spcs->mbox;
	spcs->mbox.dev = dev;
	spcs->mbox.ops = &qcom_spcs_mbox_ops;
	spcs->mbox.chans = &spcs->chan;
	spcs->mbox.num_chans = 1;
	spcs->mbox.txdone_irq = false;
	spcs->mbox.txdone_poll = true;
	spcs->mbox.of_xlate = qcom_spcs_mbox_of_xlate;

	dev_info(dev, "DBG-SPCS: probe, base=%p, registering controller\n",
		 spcs->base);

	return devm_mbox_controller_register(dev, &spcs->mbox);
}

static const struct of_device_id qcom_spcs_mbox_of_match[] = {
	{ .compatible = "qcom,kona-spcs-global" },
	{},
};
MODULE_DEVICE_TABLE(of, qcom_spcs_mbox_of_match);

static struct platform_driver qcom_spcs_mbox_driver = {
	.probe = qcom_spcs_mbox_probe,
	.driver = {
		.name = "qcom-spcs-mbox",
		.of_match_table = qcom_spcs_mbox_of_match,
	},
};

/* arch_initcall: register before glink_probe (arch_initcall) so the
 * spss channel's mbox_request_channel() does not see -EPROBE_DEFER. */
static int __init qcom_spcs_mbox_init(void)
{
	return platform_driver_register(&qcom_spcs_mbox_driver);
}
arch_initcall(qcom_spcs_mbox_init);

MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("Qualcomm SPCS mailbox driver");
