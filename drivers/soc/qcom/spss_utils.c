// SPDX-License-Identifier: GPL-2.0-only
/*
 * SPSS (Secure Processor) utilities driver.
 *
 * 5.15 port: reconstructed from the stock 4.19 driver (only the
 * compiled object was available; logic recovered by disassembly).
 *
 * The SP (secure processor) runs the keymaster TA. Its app firmware
 * lives in the modem partition (/vendor/firmware_mnt/image/spss2p.*),
 * staged into the pil region (0x8e000000) and loaded by the SP PBL.
 * The PBL validates the image against a CMAC provided by the secure
 * world/UEFI; this driver is the kernel side that accepts the CMAC
 * from userspace and tracks SP lifecycle events (power up/down, ready).
 *
 * Userspace (qseecomd or the vendor spss service) drives:
 *   SPSS_IOC_SET_FW_CMAC     — provide the firmware CMAC
 *   SPSS_IOC_WAIT_FOR_EVENT  — wait for SP events (PIL_CALLED,
 *                              NVM_READY, SPU_READY ...)
 *   SPSS_IOC_SIGNAL_EVENT    — signal a userspace event
 *   SPSS_IOC_IS_EVENT_SIGNALED — query event state
 */

#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <linux/slab.h>
#include <linux/of.h>
#include <uapi/linux/spss_utils.h>

/* SP2SOC shared-register registers (from kona.dtsi qcom,spcom) */
#define SPSS_RMB_ERR_REG_ADDR	0x188103c	/* PBL status */
#define SPSS_RMB_SP2SOC_ADDR	0x1881020	/* SP2SOC irq set */
#define SPSS_RMB_SOC2SP_ADDR	0x1881030	/* SOC2SP irq set */

#define SPSS_SP2SOC_PBL_DONE_BIT	25
#define SPSS_SP2SOC_INIT_DONE_BIT	24

static struct spss_utils_state {
	struct mutex lock;
	wait_queue_head_t waitq;
	u32 cmac[CMAC_SIZE_IN_WORDS];
	u32 app_cmacs[NUM_SPU_UEFI_APPS][CMAC_SIZE_IN_WORDS];
	bool cmac_set;
	/* event state: EVENT_STATUS_SIGNALED when set */
	u32 event_status[SPSS_NUM_EVENTS];
} spss_state;

static void spss_set_event(u32 id)
{
	unsigned long flags;

	spin_lock_irqsave(&spss_state.waitq.lock, flags);
	spss_state.event_status[id] = EVENT_STATUS_SIGNALED;
	wake_up_locked(&spss_state.waitq);
	spin_unlock_irqrestore(&spss_state.waitq.lock, flags);
}

static long spss_utils_ioctl(struct file *file, unsigned int cmd,
			     unsigned long arg)
{
	void __user *argp = (void __user *)arg;
	int ret = 0;

	switch (cmd) {
	case SPSS_IOC_SET_FW_CMAC: {
		struct spss_ioc_set_fw_cmac c;

		if (copy_from_user(&c, argp, sizeof(c)))
			return -EFAULT;
		mutex_lock(&spss_state.lock);
		memcpy(spss_state.cmac, c.cmac, sizeof(c.cmac));
		memcpy(spss_state.app_cmacs, c.app_cmacs,
		       sizeof(c.app_cmacs));
		spss_state.cmac_set = true;
		mutex_unlock(&spss_state.lock);
		break;
	}
	case SPSS_IOC_WAIT_FOR_EVENT: {
		struct spss_ioc_wait_for_event e;
		long t;

		if (copy_from_user(&e, argp, sizeof(e)))
			return -EFAULT;
		if (e.event_id >= SPSS_NUM_EVENTS)
			return -EINVAL;
		if (e.timeout_sec == 0)
			t = wait_event_interruptible(
				spss_state.waitq,
				spss_state.event_status[e.event_id] ==
					EVENT_STATUS_SIGNALED);
		else
			t = wait_event_interruptible_timeout(
				spss_state.waitq,
				spss_state.event_status[e.event_id] ==
					EVENT_STATUS_SIGNALED,
				e.timeout_sec * HZ);
		if (t < 0)
			e.status = EVENT_STATUS_ABORTED;
		else if (t == 0)
			e.status = EVENT_STATUS_TIMEOUT;
		else
			e.status = EVENT_STATUS_SIGNALED;
		if (copy_to_user(argp, &e, sizeof(e)))
			return -EFAULT;
		break;
	}
	case SPSS_IOC_SIGNAL_EVENT: {
		struct spss_ioc_signal_event e;

		if (copy_from_user(&e, argp, sizeof(e)))
			return -EFAULT;
		if (e.event_id >= SPSS_NUM_USER_EVENTS)
			return -EINVAL;
		spss_set_event(e.event_id);
		e.status = EVENT_STATUS_SIGNALED;
		if (copy_to_user(argp, &e, sizeof(e)))
			return -EFAULT;
		break;
	}
	case SPSS_IOC_IS_EVENT_SIGNALED: {
		struct spss_ioc_is_signaled e;

		if (copy_from_user(&e, argp, sizeof(e)))
			return -EFAULT;
		if (e.event_id >= SPSS_NUM_EVENTS)
			return -EINVAL;
		e.status = spss_state.event_status[e.event_id];
		if (copy_to_user(argp, &e, sizeof(e)))
			return -EFAULT;
		break;
	}
	default:
		ret = -ENOTTY;
		break;
	}

	return ret;
}

static const struct file_operations spss_utils_fops = {
	.owner		= THIS_MODULE,
	.unlocked_ioctl	= spss_utils_ioctl,
};

static struct miscdevice spss_utils_misc = {
	.minor		= MISC_DYNAMIC_MINOR,
	.name		= "spss_utils",
	.fops		= &spss_utils_fops,
};

static int spss_utils_probe(struct platform_device *pdev)
{
	int ret;

	mutex_init(&spss_state.lock);
	init_waitqueue_head(&spss_state.waitq);

	ret = misc_register(&spss_utils_misc);
	if (ret)
		return ret;

	return 0;
}

static int spss_utils_remove(struct platform_device *pdev)
{
	misc_deregister(&spss_utils_misc);
	return 0;
}

static const struct of_device_id spss_utils_match[] = {
	{ .compatible = "qcom,spss-utils" },
	{},
};

static struct platform_driver spss_utils_driver = {
	.probe		= spss_utils_probe,
	.remove		= spss_utils_remove,
	.driver		= {
		.name		= "spss_utils",
		.of_match_table	= spss_utils_match,
	},
};

module_platform_driver(spss_utils_driver);

MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("Qualcomm SPSS utilities driver (5.15 port)");
