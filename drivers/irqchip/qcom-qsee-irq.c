// SPDX-License-Identifier: GPL-2.0-only
/*
 * Qualcomm QSEE IRQ controller (qcom,kona-qsee-irq).
 *
 * Minimal irqchip for the SP (secure processor) IPC interrupts. The
 * controller forwards two parent GIC interrupts (sp_ipc0/sp_ipc1) to
 * child irqs that SP-facing nodes (spss, qsee_irq_bridge) request via
 * interrupt-parent = <intsp>.
 *
 * 5.15 port: QTI shipped this as part of its irqchip glue which was not
 * carried into this tree. keymaster 4.0 HAL waits on the SP glink link;
 * without this irqchip the spss channel fails to request its IRQ and the
 * link never comes up.
 */

#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/interrupt.h>

#define QSEE_IRQ_CNT		2

struct qcom_qsee_irq_chip {
	struct device *dev;
	struct irq_domain *domain;
	int parent_irqs[QSEE_IRQ_CNT];
};

static void qcom_qsee_irq_mask(struct irq_data *d)
{
}

static void qcom_qsee_irq_unmask(struct irq_data *d)
{
}

static struct irq_chip qcom_qsee_irq_chip = {
	.name = "qsee-irq",
	.irq_mask = qcom_qsee_irq_mask,
	.irq_unmask = qcom_qsee_irq_unmask,
};

static int qcom_qsee_irq_domain_map(struct irq_domain *domain,
				    unsigned int irq, irq_hw_number_t hwirq)
{
	irq_set_chip_and_handler(irq, &qcom_qsee_irq_chip,
				 handle_simple_irq);
	irq_set_chip_data(irq, domain->host_data);
	return 0;
}

static const struct irq_domain_ops qcom_qsee_irq_domain_ops = {
	.map = qcom_qsee_irq_domain_map,
	.xlate = irq_domain_xlate_twocell,
};

static irqreturn_t qcom_qsee_irq_handler(int irq, void *data)
{
	struct qcom_qsee_irq_chip *chip = data;
	int i;

	/* DBG: does TZ poke the SP IPC early (boot wedge suspicion) */
	pr_warn_once("qsee-irq: parent irq %d fired\n", irq);
	for (i = 0; i < QSEE_IRQ_CNT; i++) {
		if (irq == chip->parent_irqs[i])
			generic_handle_domain_irq(chip->domain, i);
	}
	return IRQ_HANDLED;
}

static int qcom_qsee_irq_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct qcom_qsee_irq_chip *chip;
	int i, ret;

	chip = devm_kzalloc(dev, sizeof(*chip), GFP_KERNEL);
	if (!chip)
		return -ENOMEM;
	chip->dev = dev;
	platform_set_drvdata(pdev, chip);

	chip->domain = irq_domain_add_linear(dev->of_node, QSEE_IRQ_CNT,
					     &qcom_qsee_irq_domain_ops, chip);
	if (!chip->domain)
		return -ENOMEM;

	for (i = 0; i < QSEE_IRQ_CNT; i++) {
		chip->parent_irqs[i] = irq_of_parse_and_map(dev->of_node, i);
		if (!chip->parent_irqs[i]) {
			dev_err(dev, "failed to parse parent irq %d\n", i);
			ret = -EINVAL;
			goto err_domain;
		}
		ret = devm_request_irq(dev, chip->parent_irqs[i],
				       qcom_qsee_irq_handler,
				       IRQF_SHARED, "qsee-irq", chip);
		if (ret) {
			dev_err(dev, "failed to request irq %d (%d)\n", i, ret);
			goto err_domain;
		}
	}

	dev_info(dev, "qsee-irq: registered %d interrupts\n", QSEE_IRQ_CNT);
	return 0;

err_domain:
	irq_domain_remove(chip->domain);
	return ret;
}

static const struct of_device_id qcom_qsee_irq_of_match[] = {
	{ .compatible = "qcom,kona-qsee-irq" },
	{},
};
MODULE_DEVICE_TABLE(of, qcom_qsee_irq_of_match);

static struct platform_driver qcom_qsee_irq_driver = {
	.probe = qcom_qsee_irq_probe,
	.driver = {
		.name = "qcom-qsee-irq",
		.of_match_table = qcom_qsee_irq_of_match,
	},
};

/* arch_initcall: register before glink_probe needs the spss IRQ */
static int __init qcom_qsee_irq_init(void)
{
	return platform_driver_register(&qcom_qsee_irq_driver);
}
arch_initcall(qcom_qsee_irq_init);

MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("Qualcomm QSEE IRQ controller");
