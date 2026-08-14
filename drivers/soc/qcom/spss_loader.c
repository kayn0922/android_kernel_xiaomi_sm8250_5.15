// SPDX-License-Identifier: GPL-2.0-only
/*
 * SPSS (Secure Processor) firmware loader.
 *
 * The SP apps firmware lives in the modem partition (mounted at
 * /vendor/firmware_mnt) as spss2p.mdt + spss2p.b00..b02. On stock 4.19 it
 * was loaded by the qcom,pil-tz-generic driver (subsystem_restart/pil
 * framework, not ported here). Without the firmware loaded and the PAS
 * auth/reset done, the SP never starts and keymaster 4.0 HAL hangs
 * waiting for the SP link (spcom/glink).
 *
 * This loader replicates the minimal sequence: read the mdt + segments,
 * copy them into the pil memory (0x8e000000), then auth + start via the
 * PAS SCM interface (pas_id 0x0e).
 */

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/fs.h>
#include <linux/elf.h>
#include <linux/io.h>
#include <linux/io.h>
#include <linux/workqueue.h>
#include <linux/delay.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/qcom_scm.h>
#include <linux/soc/qcom/mdt_loader.h>

#define SPSS_PAS_ID		0x0e
#define SPSS_MEM_ADDR		0x8e000000UL
#define SPSS_MEM_SIZE		0xf0000UL
/* The modem partition (mounted at /vendor/firmware_mnt) keeps all
 * firmware under an image/ subdirectory: /vendor/firmware_mnt/image/
 * contains adsp.*, spss2p.*, ... (verified on the modem partition) */
#define SPSS_FW_PATH		"/vendor/firmware_mnt/image/spss2p"

static void *spss_read_file(const char *path, size_t *len)
{
	struct file *f;
	void *buf;
	loff_t pos = 0;
	ssize_t ret;

	f = filp_open(path, O_RDONLY, 0);
	if (IS_ERR(f))
		return NULL;

	buf = kzalloc(i_size_read(f->f_inode), GFP_KERNEL);
	if (!buf) {
		filp_close(f, NULL);
		return NULL;
	}

	ret = kernel_read(f, buf, i_size_read(f->f_inode), &pos);
	filp_close(f, NULL);
	if (ret < 0) {
		kfree(buf);
		return NULL;
	}

	*len = ret;
	return buf;
}

static bool spss_phdr_valid(const struct elf32_phdr *phdr)
{
	if (phdr->p_type != PT_LOAD)
		return false;
	if ((phdr->p_flags & QCOM_MDT_TYPE_MASK) == QCOM_MDT_TYPE_HASH)
		return false;
	if (!phdr->p_memsz)
		return false;
	return true;
}

static void spss_load_work_fn(struct work_struct *work);
static DECLARE_DELAYED_WORK(spss_load_work, spss_load_work_fn);

static void spss_load_work_fn(struct work_struct *work)
{
	const struct elf32_hdr *ehdr;
	const struct elf32_phdr *phdrs;

	void *mdt, *metadata, *mem;
	size_t mdt_len, metadata_len;
	phys_addr_t min_addr = PHYS_ADDR_MAX;
	phys_addr_t max_addr = 0;
	bool relocate = false;
	int i, ret;

	/* PORT-FIX(2026-08-13, 4.19 对比): 4.19 内核从不对已运行的 SP 做
	 * PAS auth_and_reset —— SP 固件由 UEFI 装载并运行 glink。这里若
	 * 检测到 SP 已在跑(code-size 寄存器非 0)就完全跳过加载,防止
	 * 把活着的 SP 强制重置。 */
	{
		void __iomem *cs = ioremap(0x1881008, 0x10);

		if (cs) {
			u32 code_size = readl_relaxed(cs);

			iounmap(cs);
			/* PORT-FIX(2026-08-14): code_size stays 0 in the
			 * UEFI-loaded flow even when the SP is up; check the
			 * SP-published SMEM address register instead — a
			 * PAS reload of a running SP corrupts its state. */
			{
				void __iomem *addr_reg = ioremap(0x1885008, 0x10);
				u32 sp_addr = addr_reg ? readl_relaxed(addr_reg) : 0;

				if (addr_reg)
					iounmap(addr_reg);
				if (code_size || sp_addr) {
					pr_info("spss: SP already running "
						"(code_size=0x%x spss_addr=0x%x), "
						"skip PAS load\n",
						code_size, sp_addr);
					return;
				}
			}
		}
	}

	/* wait for the modem partition to be mounted */
	mdt = spss_read_file(SPSS_FW_PATH ".mdt", &mdt_len);
	if (!mdt) {
		pr_info("spss: firmware not ready yet, retrying in 10s\n");
		schedule_delayed_work(&spss_load_work, 10 * HZ);
		return;
	}

	ehdr = mdt;
	phdrs = (struct elf32_phdr *)(ehdr + 1);
	if (mdt_len < sizeof(*ehdr) || ehdr->e_phnum == 0) {
		pr_err("spss: bad mdt (len %zu, phnum %u)\n", mdt_len,
		       ehdr->e_phnum);
		kfree(mdt);
		return;
	}

	for (i = 0; i < ehdr->e_phnum; i++) {
		const struct elf32_phdr *phdr = &phdrs[i];

		if (!spss_phdr_valid(phdr))
			continue;
		/* The SPSS mdt's LOAD phdr has paddr=0x0 (offset relative to the
		 * pil region base), so the image is effectively relocatable:
		 * force relocation so segments land at pil_base + paddr and the
		 * region gets registered with TZ via pas_mem_setup. */
		relocate = true;
		if (phdr->p_paddr < min_addr)
			min_addr = phdr->p_paddr;
		if (phdr->p_paddr + phdr->p_memsz > max_addr)
			max_addr = ALIGN(phdr->p_paddr + phdr->p_memsz, SZ_4K);
	}

	pr_info("spss: mdt ok, %d phdrs, size 0x%llx, reloc=%d\n",
		ehdr->e_phnum, (u64)(max_addr - min_addr), relocate);

	/* Authenticate the firmware metadata with TZ. The SPSS mdt packs the
	 * auth metadata (ELF header + hash segment) at its start:
	 * phdr0.filesz + phdr1.filesz == mdt size (148 + 6712 == 6860).
	 * qcom_mdt_read_metadata() (5.15) does not handle this split-image
	 * layout (it trusts phdr1.p_offset, which points into the segment
	 * files, and takes a struct firmware *, not a raw buffer), so pass
	 * the mdt blob itself after verifying the packed layout. */
	if (ehdr->e_phnum < 2 ||
	    phdrs[0].p_filesz + phdrs[1].p_filesz != mdt_len) {
		pr_err("spss: mdt not in packed metadata layout (len %zu)\n",
		       mdt_len);
		kfree(mdt);
		return;
	}
	/* 修正(2026-08-12):TZ 期望 ehdr 与 hash 段紧密相连无 padding
	 * (qcom_mdt_read_metadata 语义);packed mdt 本身就是
	 * [ehdr 148B][hash 6712B] 连续布局,原样整包传入即可。
	 * 之前按 phdr1.p_offset=0x1000 重建(中间塞 0 padding)被 TZ 拒 -EINVAL。 */
	metadata = kmemdup(mdt, mdt_len, GFP_KERNEL);
	if (!metadata) {
		kfree(mdt);
		return;
	}
	metadata_len = mdt_len;
	pr_info("spss: metadata packed: %zu bytes\n", metadata_len);

	/* DBG: UEFI staging — region + CMAC buffer (before any early return) */
	{
		void __iomem *rm = ioremap(SPSS_MEM_ADDR, SPSS_MEM_SIZE);
		if (rm) {
			pr_info("spss: region: [0x3000]=%08x [0x3010]=%08x "
				"[0x8000]=%08x [0x10000]=%08x [0x70000]=%08x\n",
				readl_relaxed(rm + 0x3000),
				readl_relaxed(rm + 0x3010),
				readl_relaxed(rm + 0x8000),
				readl_relaxed(rm + 0x10000),
				readl_relaxed(rm + 0x70000));
			iounmap(rm);
		}
	}
	{
		void __iomem *iar = ioremap(0x8e0f0000, 0x100);
		if (iar) {
			pr_info("spss: IAR buf: +0x00=%08x +0x10=%08x "
				"+0x20=%08x +0x40=%08x +0x60=%08x\n",
				readl_relaxed(iar + 0x00),
				readl_relaxed(iar + 0x10),
				readl_relaxed(iar + 0x20),
				readl_relaxed(iar + 0x40),
				readl_relaxed(iar + 0x60));
			iounmap(iar);
		}
	}

	ret = qcom_scm_pas_init_image(SPSS_PAS_ID, metadata, metadata_len);
	pr_info("spss: pas_init_image(spss 0x0e) ret=%d\n", ret);
	if (ret) {
		/* DBG: try the SPSS metadata against every PAS ID */
		{
			int id;
			for (id = 0; id < 0x40; id++) {
				int r3 = qcom_scm_pas_init_image(id, metadata,
								   metadata_len);
				if (r3 != -22)
					pr_info("spss: metadata via PAS %#x "
						"ret=%d\n", id, r3);
			}
		}
		kfree(metadata);
		pr_err("spss: pas_init_image failed %d\n", ret);
		kfree(mdt);
		return;
	}
	kfree(metadata);
	pr_info("spss: pas_init_image ok\n");

	if (relocate) {
		ret = qcom_scm_pas_mem_setup(SPSS_PAS_ID, SPSS_MEM_ADDR,
					     max_addr - min_addr);
		if (ret) {
			pr_err("spss: pas_mem_setup failed %d\n", ret);
			kfree(mdt);
			return;
		}
		pr_info("spss: pas_mem_setup ok\n");
	}

	mem = ioremap(SPSS_MEM_ADDR, SPSS_MEM_SIZE);
	if (!mem) {
		pr_err("spss: ioremap failed\n");
		kfree(mdt);
		return;
	}

	/* DBG: is the ABL-staged firmware complete? dump the LOAD segment
	 * area (phdr2.offset ~0x3000) and the region head */
	pr_info("spss: pil region dump: [0x0]=%08x [0x1000]=%08x "
		"[0x3000]=%08x [0x3100]=%08x [0x10000]=%08x [0xf0000-4]=%08x\n",
		readl_relaxed(mem + 0x0000), readl_relaxed(mem + 0x1000),
		readl_relaxed(mem + 0x3000), readl_relaxed(mem + 0x3100),
		readl_relaxed(mem + 0x10000), readl_relaxed(mem + 0xefffc));
	/* DBG: CMAC buffer (pil_addr+pil_size=0x8e0f0000; PBL reads CMAC) */
	{
		void __iomem *iar = ioremap(0x8e0f0000, 0x100);
		if (iar) {
			pr_info("spss: IAR buf: +0x00=%08x +0x10=%08x "
				"+0x20=%08x +0x40=%08x +0x60=%08x\n",
				readl_relaxed(iar + 0x00),
				readl_relaxed(iar + 0x10),
				readl_relaxed(iar + 0x20),
				readl_relaxed(iar + 0x40),
				readl_relaxed(iar + 0x60));
			iounmap(iar);
		}
	}

	for (i = 0; i < ehdr->e_phnum; i++) {
		const struct elf32_phdr *phdr = &phdrs[i];
		phys_addr_t offset;
		void *seg;
		size_t seg_len;

		if (!spss_phdr_valid(phdr))
			continue;

		/* relocate is forced on: segments land at pil_base + (paddr - min_addr) */
		offset = phdr->p_paddr - min_addr;

		if (phdr->p_filesz) {
			char path[64];

			snprintf(path, sizeof(path), SPSS_FW_PATH ".b%02d", i);
			seg = spss_read_file(path, &seg_len);
			if (!seg) {
				pr_err("spss: failed to read %s\n", path);
				continue;
			}
			memcpy(mem + offset, seg, min_t(size_t, seg_len, phdr->p_filesz));
			kfree(seg);
		}
		if (phdr->p_memsz > phdr->p_filesz)
			memset(mem + offset + phdr->p_filesz, 0,
			       phdr->p_memsz - phdr->p_filesz);
		pr_info("spss: seg %d loaded at 0x%llx (0x%x)\n", i,
			(u64)(SPSS_MEM_ADDR + offset), phdr->p_memsz);
	}
	iounmap(mem);

	ret = qcom_scm_pas_auth_and_reset(SPSS_PAS_ID);
	pr_info("spss: pas_auth_and_reset ret=%d\n", ret);

	kfree(mdt);
}

static int __init spss_loader_init(void)
{
	schedule_delayed_work(&spss_load_work, 40 * HZ);
	return 0;
}
late_initcall(spss_loader_init);

MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("Qualcomm SPSS firmware loader");
