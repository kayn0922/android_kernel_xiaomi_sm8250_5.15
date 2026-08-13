// SPDX-License-Identifier: GPL-2.0-only
/*
 * Qualcomm ICE (Inline Crypto Engine) support.
 *
 * Copyright (c) 2014-2019, The Linux Foundation. All rights reserved.
 * Copyright 2019 Google LLC
 */

#include <linux/delay.h>
#include <linux/platform_device.h>
#include <linux/qcom_scm.h>
#include <linux/blk-crypto.h>
#include <soc/qcom/scm.h>
#include <soc/qcom/qseecomi.h>
#include <soc/qcom/qtee_shmbridge.h>
#include <linux/dma-direction.h>
#include <asm/cacheflush.h>

#include "ufs-qcom.h"

#define AES_256_XTS_KEY_SIZE			64

/* 5.15 port: program ICE keys through the legacy TZ ES (Enterprise
 * Security) SCM interface, same as 4.19 drivers/soc/qcom/crypto-qti-tz.c.
 * The upstream firmware qcom_scm path is unusable here (the stock 4.19 DT
 * has no qcom,scm node, so __scm never probes), and the standard UFSHCI
 * key programming interface doesn't work on these SoCs. */
#define TZ_ES_CONFIG_SET_ICE_KEY_CE_TYPE	0x5
#define TZ_ES_INVALIDATE_ICE_KEY_CE_TYPE	0x6
#define TZ_ES_RETRIEVE_RAW_SECRET_CE_TYPE	0x7

#define TZ_ES_CONFIG_SET_ICE_KEY_CE_TYPE_ID \
	TZ_SYSCALL_CREATE_SMC_ID(TZ_OWNER_SIP, TZ_SVC_ES, \
				 TZ_ES_CONFIG_SET_ICE_KEY_CE_TYPE)
#define TZ_ES_INVALIDATE_ICE_KEY_CE_TYPE_ID \
	TZ_SYSCALL_CREATE_SMC_ID(TZ_OWNER_SIP, TZ_SVC_ES, \
				 TZ_ES_INVALIDATE_ICE_KEY_CE_TYPE)
#define TZ_ES_RETRIEVE_RAW_SECRET_CE_TYPE_ID \
	TZ_SYSCALL_CREATE_SMC_ID(TZ_OWNER_SIP, TZ_SVC_ES, \
				 TZ_ES_RETRIEVE_RAW_SECRET_CE_TYPE)

#define TZ_ES_CONFIG_SET_ICE_KEY_CE_TYPE_PARAM_ID \
	TZ_SYSCALL_CREATE_PARAM_ID_6(TZ_SYSCALL_PARAM_TYPE_VAL, \
		TZ_SYSCALL_PARAM_TYPE_BUF_RW, TZ_SYSCALL_PARAM_TYPE_VAL, \
		TZ_SYSCALL_PARAM_TYPE_VAL, TZ_SYSCALL_PARAM_TYPE_VAL, \
		TZ_SYSCALL_PARAM_TYPE_VAL)
#define TZ_ES_INVALIDATE_ICE_KEY_CE_TYPE_PARAM_ID \
	TZ_SYSCALL_CREATE_PARAM_ID_2(TZ_SYSCALL_PARAM_TYPE_VAL, \
		TZ_SYSCALL_PARAM_TYPE_VAL)
#define TZ_ES_RETRIEVE_RAW_SECRET_CE_TYPE_PARAM_ID \
	TZ_SYSCALL_CREATE_PARAM_ID_4(TZ_SYSCALL_PARAM_TYPE_BUF_RW, \
		TZ_SYSCALL_PARAM_TYPE_VAL, TZ_SYSCALL_PARAM_TYPE_BUF_RW, \
		TZ_SYSCALL_PARAM_TYPE_VAL)

#define ICE_CIPHER_MODE_XTS_256	3
#define UFS_CE			10

/* QCOM ICE registers */

#define QCOM_ICE_REG_CONTROL			0x0000
#define QCOM_ICE_REG_RESET			0x0004
#define QCOM_ICE_REG_VERSION			0x0008
#define QCOM_ICE_REG_FUSE_SETTING		0x0010
#define QCOM_ICE_REG_PARAMETERS_1		0x0014
#define QCOM_ICE_REG_PARAMETERS_2		0x0018
#define QCOM_ICE_REG_PARAMETERS_3		0x001C
#define QCOM_ICE_REG_PARAMETERS_4		0x0020
#define QCOM_ICE_REG_PARAMETERS_5		0x0024

/* QCOM ICE v3.X only */
#define QCOM_ICE_GENERAL_ERR_STTS		0x0040
#define QCOM_ICE_INVALID_CCFG_ERR_STTS		0x0030
#define QCOM_ICE_GENERAL_ERR_MASK		0x0044

/* QCOM ICE v2.X only */
#define QCOM_ICE_REG_NON_SEC_IRQ_STTS		0x0040
#define QCOM_ICE_REG_NON_SEC_IRQ_MASK		0x0044

#define QCOM_ICE_REG_NON_SEC_IRQ_CLR		0x0048
#define QCOM_ICE_REG_STREAM1_ERROR_SYNDROME1	0x0050
#define QCOM_ICE_REG_STREAM1_ERROR_SYNDROME2	0x0054
#define QCOM_ICE_REG_STREAM2_ERROR_SYNDROME1	0x0058
#define QCOM_ICE_REG_STREAM2_ERROR_SYNDROME2	0x005C
#define QCOM_ICE_REG_STREAM1_BIST_ERROR_VEC	0x0060
#define QCOM_ICE_REG_STREAM2_BIST_ERROR_VEC	0x0064
#define QCOM_ICE_REG_STREAM1_BIST_FINISH_VEC	0x0068
#define QCOM_ICE_REG_STREAM2_BIST_FINISH_VEC	0x006C
#define QCOM_ICE_REG_BIST_STATUS		0x0070
#define QCOM_ICE_REG_BYPASS_STATUS		0x0074
#define QCOM_ICE_REG_ADVANCED_CONTROL		0x1000
#define QCOM_ICE_REG_ENDIAN_SWAP		0x1004
#define QCOM_ICE_REG_TEST_BUS_CONTROL		0x1010
#define QCOM_ICE_REG_TEST_BUS_REG		0x1014

/* BIST ("built-in self-test"?) status flags */
#define QCOM_ICE_BIST_STATUS_MASK		0xF0000000

#define QCOM_ICE_FUSE_SETTING_MASK		0x1
#define QCOM_ICE_FORCE_HW_KEY0_SETTING_MASK	0x2
#define QCOM_ICE_FORCE_HW_KEY1_SETTING_MASK	0x4

#define qcom_ice_writel(host, val, reg)	\
	writel((val), (host)->ice_mmio + (reg))
#define qcom_ice_readl(host, reg)	\
	readl((host)->ice_mmio + (reg))

static bool qcom_ice_supported(struct ufs_qcom_host *host)
{
	struct device *dev = host->hba->dev;
	u32 regval = qcom_ice_readl(host, QCOM_ICE_REG_VERSION);
	int major = regval >> 24;
	int minor = (regval >> 16) & 0xFF;
	int step = regval & 0xFFFF;

	/* For now this driver only supports ICE version 3. */
	if (major != 3) {
		dev_warn(dev, "Unsupported ICE version: v%d.%d.%d\n",
			 major, minor, step);
		return false;
	}

	dev_info(dev, "Found QC Inline Crypto Engine (ICE) v%d.%d.%d\n",
		 major, minor, step);

	/* PORT-FIX(2026-08-13, 4.19 对比): 4.19 的 ice_check_fuse_setting
	 * 对 ICE >= 3.2 跳过 fuse 检查(高版本 fuse 位语义不同,
	 * 照抄检查会误判禁用)。 */
	if (minor < 2) {
		/* If fuses are blown, ICE might not work in the standard
		 * way. */
		regval = qcom_ice_readl(host, QCOM_ICE_REG_FUSE_SETTING);
		if (regval & (QCOM_ICE_FUSE_SETTING_MASK |
			      QCOM_ICE_FORCE_HW_KEY0_SETTING_MASK |
			      QCOM_ICE_FORCE_HW_KEY1_SETTING_MASK)) {
			dev_warn(dev, "Fuses are blown; ICE is unusable!\n");
			return false;
		}
	}
	return true;
}

int ufs_qcom_ice_init(struct ufs_qcom_host *host)
{
	struct ufs_hba *hba = host->hba;
	struct device *dev = hba->dev;
	struct platform_device *pdev = to_platform_device(dev);
	struct resource *res;
	int err;

	if (!(ufshcd_readl(hba, REG_CONTROLLER_CAPABILITIES) &
	      MASK_CRYPTO_SUPPORT))
		return 0;

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "ice");
	if (!res)
		/* 5.15 port: the stock 4.19 DT names the region "ufs_ice" */
		res = platform_get_resource_byname(pdev, IORESOURCE_MEM,
						   "ufs_ice");
	if (!res) {
		dev_warn(dev, "ICE registers not found\n");
		goto disable;
	}

	host->ice_mmio = devm_ioremap_resource(dev, res);
	if (IS_ERR(host->ice_mmio)) {
		err = PTR_ERR(host->ice_mmio);
		return err;
	}

	if (!qcom_ice_supported(host))
		goto disable;

	return 0;

disable:
	dev_warn(dev, "Disabling inline encryption support\n");
	hba->caps &= ~UFSHCD_CAP_CRYPTO;
	return 0;
}

static void qcom_ice_low_power_mode_enable(struct ufs_qcom_host *host)
{
	u32 regval;

	regval = qcom_ice_readl(host, QCOM_ICE_REG_ADVANCED_CONTROL);
	/*
	 * Enable low power mode sequence
	 * [0]-0, [1]-0, [2]-0, [3]-E, [4]-0, [5]-0, [6]-0, [7]-0
	 */
	regval |= 0x7000;
	qcom_ice_writel(host, regval, QCOM_ICE_REG_ADVANCED_CONTROL);
}

static void qcom_ice_optimization_enable(struct ufs_qcom_host *host)
{
	u32 regval;

	/* ICE Optimizations Enable Sequence */
	regval = qcom_ice_readl(host, QCOM_ICE_REG_ADVANCED_CONTROL);
	regval |= 0xD807100;
	/* ICE HPG requires delay before writing */
	udelay(5);
	qcom_ice_writel(host, regval, QCOM_ICE_REG_ADVANCED_CONTROL);
	udelay(5);
}

int ufs_qcom_ice_enable(struct ufs_qcom_host *host)
{
	if (!(host->hba->caps & UFSHCD_CAP_CRYPTO))
		return 0;
	qcom_ice_low_power_mode_enable(host);
	qcom_ice_optimization_enable(host);
	return ufs_qcom_ice_resume(host);
}

/* Poll until all BIST bits are reset */
static int qcom_ice_wait_bist_status(struct ufs_qcom_host *host)
{
	int count;
	u32 reg;

	for (count = 0; count < 100; count++) {
		reg = qcom_ice_readl(host, QCOM_ICE_REG_BIST_STATUS);
		if (!(reg & QCOM_ICE_BIST_STATUS_MASK))
			break;
		udelay(50);
	}
	if (reg)
		return -ETIMEDOUT;
	return 0;
}

int ufs_qcom_ice_resume(struct ufs_qcom_host *host)
{
	int err;

	if (!(host->hba->caps & UFSHCD_CAP_CRYPTO))
		return 0;

	err = qcom_ice_wait_bist_status(host);
	if (err) {
		dev_err(host->hba->dev, "BIST status error (%d)\n", err);
		return err;
	}
	return 0;
}

/*
 * Program a key into a QC ICE keyslot, or evict a keyslot.  QC ICE requires
 * vendor-specific TZ SCM calls for this; it doesn't support the standard way.
 *
 * Hardware-wrapped keys are passed to TZ as-is (TZ unwraps and programs
 * them); standard keys are byte-swapped first, because the TZ call swaps
 * the 32-bit words of the key.  Mirrors 4.19 crypto_qti_program_key().
 */
static int ufs_qcom_ice_invalidate_key(int slot);

static int ufs_qcom_ice_set_key(struct ufs_hba *hba,
				const struct blk_crypto_key *key, int slot,
				u32 data_unit_mask)
{
	bool wrapped = key->crypto_cfg.key_type == BLK_CRYPTO_KEY_TYPE_HW_WRAPPED;
	union {
		u8 bytes[BLK_CRYPTO_MAX_HW_WRAPPED_KEY_SIZE];
		u32 words[BLK_CRYPTO_MAX_HW_WRAPPED_KEY_SIZE / sizeof(u32)];
	} key_buf;
	struct qtee_shm shm;
	struct scm_desc desc = {0};
	int err, i;

	if (key->size > sizeof(key_buf.bytes))
		return -EINVAL;

	err = qtee_shmbridge_allocate_shm(key->size, &shm);
	if (err)
		return err;

	memset(&key_buf, 0, sizeof(key_buf));
	memcpy(key_buf.bytes, key->raw, key->size);
	if (!wrapped) {
		for (i = 0; i < key->size / sizeof(u32); i++)
			__cpu_to_be32s(&key_buf.words[i]);
	}
	memcpy(shm.vaddr, key_buf.bytes, key->size);
	__dma_map_area(shm.vaddr, key->size, DMA_TO_DEVICE);

	desc.arginfo = TZ_ES_CONFIG_SET_ICE_KEY_CE_TYPE_PARAM_ID;
	desc.args[0] = slot;
	desc.args[1] = shm.paddr;
	desc.args[2] = key->size;
	desc.args[3] = ICE_CIPHER_MODE_XTS_256;
	desc.args[4] = data_unit_mask;
	desc.args[5] = UFS_CE;

	/* PORT-FIX(2026-08-13, 4.19 对比): 4.19 在 TZ 调用前后
	 * pm_runtime_get_sync/put 保证 UFS 时钟在线(ufshcd-crypto-qti.c) */
	if (!hba->pm_op_in_progress)
		pm_runtime_get_sync(hba->dev);
	err = scm_call2_noretry(TZ_ES_CONFIG_SET_ICE_KEY_CE_TYPE_ID, &desc);
	if (!hba->pm_op_in_progress)
		pm_runtime_put_sync(hba->dev);
	if (err) {
		dev_err(hba->dev, "KDBG-ICE: set %skey slot %d failed: %d\n",
			wrapped ? "wrapped " : "", slot, err);
		/* PORT-FIX(4.19 crypto_qti_program_key 回滚语义): 失败后
		 * invalidate 该 slot,避免半写入 key 残留 */
		ufs_qcom_ice_invalidate_key(slot);
	}

	qtee_shmbridge_free_shm(&shm);
	memzero_explicit(&key_buf, sizeof(key_buf));
	return err;
}

static int ufs_qcom_ice_invalidate_key(int slot)
{
	struct scm_desc desc = {0};

	desc.arginfo = TZ_ES_INVALIDATE_ICE_KEY_CE_TYPE_PARAM_ID;
	desc.args[0] = slot;
	desc.args[1] = UFS_CE;

	return scm_call2_noretry(TZ_ES_INVALIDATE_ICE_KEY_CE_TYPE_ID, &desc);
}

int ufs_qcom_ice_program_key(struct ufs_hba *hba,
			     const union ufs_crypto_cfg_entry *cfg,
			     const struct blk_crypto_key *key, int slot)
{
	union ufs_crypto_cap_entry cap;

	if (!(cfg->config_enable & UFS_CRYPTO_CONFIGURATION_ENABLE))
		return ufs_qcom_ice_invalidate_key(slot);

	/* Only AES-256-XTS has been tested so far. */
	cap = hba->crypto_cap_array[cfg->crypto_cap_idx];
	if (cap.algorithm_id != UFS_CRYPTO_ALG_AES_XTS ||
	    cap.key_size != UFS_CRYPTO_KEY_SIZE_256) {
		dev_err_ratelimited(hba->dev,
				    "Unhandled crypto capability; algorithm_id=%d, key_size=%d\n",
				    cap.algorithm_id, cap.key_size);
		return -EINVAL;
	}

	return ufs_qcom_ice_set_key(hba, key, slot, cfg->data_unit_size);
}

/*
 * Derive the software secret from a hardware-wrapped key.  Needed by
 * fscrypt for per-file keys when the contents are encrypted inline.
 * Mirrors 4.19 crypto_qti_tz_raw_secret().
 */
int ufs_qcom_ice_derive_sw_secret(struct ufs_hba *hba, const u8 *eph_key,
				  size_t eph_key_size,
				  u8 sw_secret[BLK_CRYPTO_SW_SECRET_SIZE])
{
	struct qtee_shm shm_key, shm_secret;
	struct scm_desc desc = {0};
	int err;

	err = qtee_shmbridge_allocate_shm(eph_key_size, &shm_key);
	if (err)
		return err;
	err = qtee_shmbridge_allocate_shm(BLK_CRYPTO_SW_SECRET_SIZE,
					  &shm_secret);
	if (err)
		goto out_key;

	memcpy(shm_key.vaddr, eph_key, eph_key_size);
	__dma_map_area(shm_key.vaddr, eph_key_size, DMA_TO_DEVICE);
	memset(shm_secret.vaddr, 0, BLK_CRYPTO_SW_SECRET_SIZE);
	__dma_map_area(shm_secret.vaddr, BLK_CRYPTO_SW_SECRET_SIZE,
		       DMA_FROM_DEVICE);

	desc.arginfo = TZ_ES_RETRIEVE_RAW_SECRET_CE_TYPE_PARAM_ID;
	desc.args[0] = shm_key.paddr;
	desc.args[1] = eph_key_size;
	desc.args[2] = shm_secret.paddr;
	desc.args[3] = BLK_CRYPTO_SW_SECRET_SIZE;

	/* PORT-FIX(2026-08-13, 4.19 对比): TZ 调用加 runtime PM 保护 */
	if (!hba->pm_op_in_progress)
		pm_runtime_get_sync(hba->dev);
	err = scm_call2(TZ_ES_RETRIEVE_RAW_SECRET_CE_TYPE_ID, &desc);
	if (!hba->pm_op_in_progress)
		pm_runtime_put_sync(hba->dev);
	if (err) {
		dev_err(hba->dev, "KDBG-ICE: retrieve raw secret failed: %d\n",
			err);
		goto out;
	}
	__dma_map_area(shm_secret.vaddr, BLK_CRYPTO_SW_SECRET_SIZE,
		       DMA_FROM_DEVICE);
	memcpy(sw_secret, shm_secret.vaddr, BLK_CRYPTO_SW_SECRET_SIZE);
	dev_info(hba->dev, "KDBG-ICE: raw secret derived (%zu-byte key)\n",
		 eph_key_size);

out:
	qtee_shmbridge_free_shm(&shm_secret);
out_key:
	qtee_shmbridge_free_shm(&shm_key);
	return err;
}
