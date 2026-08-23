// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal /dev/ion compatibility device for legacy user space (libion,
 * QTI libQSEEComAPI) that only uses ION_IOC_ALLOC to obtain a dma-buf fd.
 *
 * The buffer is sub-allocated from the QTI shared-memory bridge
 * (qtee_shmbridge), which is already registered with the hypervisor/TZ -
 * unlike plain CMA/system heaps, TZ can access this memory (QSEECOM
 * listeners and keymaster shared buffers require it).
 *
 * The returned fd is a real dma-buf (qseecom consumes it via dma_buf_get()),
 * with a single sg entry pointing at the bridge memory.
 */
#include <linux/miscdevice.h>
#include <linux/dma-buf.h>
#include <linux/fdtable.h>
#include <linux/scatterlist.h>
#include <linux/mm.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/module.h>
#include <linux/fs.h>
#include <linux/genalloc.h>
#include <linux/of_reserved_mem.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/dma-mapping.h>
#include <linux/cma.h>
#include <asm/cacheflush.h>
#include <soc/qcom/qtee_shmbridge.h>

/* Legacy ION userspace ABI (struct ion_allocation_data from libion) */
struct ion_allocation_data {
	__u64 len;
	__u32 heap_id_mask;
	__u32 flags;
	__u32 fd;
};

#define ION_IOC_ALLOC	_IOWR('I', 0, struct ion_allocation_data)

#define ION_FLAG_CACHED	(1 << 0)

struct ion_compat_buf {
	struct qtee_shm shm;
	struct dma_buf *dmabuf;
	bool from_bridge;
	/* PORT-FIX(umi): CMA-backed big buffers (gralloc system heap) */
	bool from_cma;
	struct cma *cma;
	unsigned long nr_pages;
	void *cpu_addr;
	dma_addr_t dma_handle;
};

/*
 * Large buffers (display framebuffers ~10MB each, camera) don't need TZ
 * visibility. The qseecom shmbridge pool is small and every allocation in
 * it must stay TZ-registrable, so big allocations are served from a plain
 * reserved-memory region (disp_ion_region, reserved+linear-mapped, no
 * hypervisor registration).
 */
#define ION_COMPAT_BRIDGE_MAX	SZ_4M

static struct gen_pool *disp_pool;

/* PORT-FIX(umi): pseudo-device for the CMA fallback path, and the
 * dedicated display carveout (secure_display_region, 164MB shared-dma-pool
 * in the frozen DTB) used as a big-buffer pool when no disp_ion_region
 * exists. */
static struct platform_device *ion_compat_pdev;
static struct cma *disp_cma;

static struct sg_table *ion_compat_map_dma_buf(struct dma_buf_attachment *att,
					       enum dma_data_direction dir)
{
	struct ion_compat_buf *buf = att->dmabuf->priv;
	struct sg_table *sgt;
	struct page *page;

	sgt = kzalloc(sizeof(*sgt), GFP_KERNEL);
	if (!sgt)
		return ERR_PTR(-ENOMEM);

	if (sg_alloc_table(sgt, 1, GFP_KERNEL)) {
		kfree(sgt);
		return ERR_PTR(-ENOMEM);
	}

	/*
	 * The shm is carved from the qseecom_region, a "reusable" shared-dma-pool
	 * so it is regular linear-mapped RAM with struct pages. Give the consumer
	 * a real page instead of sg_page=NULL: iommu consumers call sg_phys()
	 * (which is page_to_phys(sg_page)) and kgsl's dmabuf import calls
	 * sg_page() (dedup key, PagePrivate secure check, set_page_dirty), and a
	 * NULL page NULL-derefs in all of those. The DMA address stays the shm PA
	 * so iommu/smmu mapping still points at the bridge memory.
	 */
	page = pfn_to_page(PHYS_PFN(buf->shm.paddr));
	sg_set_page(sgt->sgl, page, buf->shm.size, 0);

	/* PORT-FIX(umi): map into the attaching device's IOMMU domain
	 * instead of handing out the raw PA. Display attaches with the
	 * SDE unsec context-bank device (msm_gem_prime_import), and its
	 * MDP fetches through that CB: with dma_address = PA it scanned
	 * out unmapped "iovas" (SMMU faults at 0xe0bcXXXX = PAs inside
	 * secure_display_region, garbled first frame, panel underrun).
	 * dma_map_sg_attrs resolves to iommu-dma ops for SMMU-backed
	 * consumers and to the direct mapping (dma addr == PA) for the
	 * rest, so qseecom/TZ users see no change.
	 */
	if (dma_map_sg_attrs(att->dev, sgt->sgl, sgt->orig_nents, dir,
			     att->dma_map_attrs) <= 0) {
		pr_err("ion_compat: dma_map_sg failed dev=%s size=%zu\n",
		       dev_name(att->dev), buf->shm.size);
		sg_free_table(sgt);
		kfree(sgt);
		return ERR_PTR(-ENOMEM);
	}
	return sgt;
}

static void ion_compat_unmap_dma_buf(struct dma_buf_attachment *att,
				     struct sg_table *sgt,
				     enum dma_data_direction dir)
{
	dma_unmap_sg_attrs(att->dev, sgt->sgl, sgt->orig_nents, dir,
			   att->dma_map_attrs);
	sg_free_table(sgt);
	kfree(sgt);
}

static int ion_compat_vmap(struct dma_buf *dmabuf, struct dma_buf_map *map)
{
	struct ion_compat_buf *buf = dmabuf->priv;

	dma_buf_map_set_vaddr(map, buf->shm.vaddr);
	return 0;
}

static void ion_compat_vunmap(struct dma_buf *dmabuf, struct dma_buf_map *map)
{
}

static void ion_compat_release(struct dma_buf *dmabuf)
{
	struct ion_compat_buf *buf = dmabuf->priv;

	if (buf->from_cma) {
		if (buf->cma) {
			cma_release(buf->cma, virt_to_page(buf->shm.vaddr),
				    buf->nr_pages);
		} else if (ion_compat_pdev) {
			dma_free_coherent(&ion_compat_pdev->dev,
					  buf->shm.size, buf->shm.vaddr,
					  buf->shm.paddr);
		}
	} else if (buf->from_bridge) {
		qtee_shmbridge_free_shm(&buf->shm);
	} else {
		gen_pool_free(disp_pool, (unsigned long)buf->shm.vaddr,
			      buf->shm.size);
	}
	kfree(buf);
}

static int ion_compat_begin_cpu_access(struct dma_buf *dmabuf,
				       enum dma_data_direction dir)
{
	struct ion_compat_buf *buf = dmabuf->priv;

	/* CMA buffers are coherent/uncached - no cache maintenance */
	if (buf->from_cma)
		return 0;

	__dma_map_area(buf->shm.vaddr, buf->shm.size, dir);
	return 0;
}

static int ion_compat_end_cpu_access(struct dma_buf *dmabuf,
				     enum dma_data_direction dir)
{
	struct ion_compat_buf *buf = dmabuf->priv;

	if (buf->from_cma)
		return 0;

	__dma_map_area(buf->shm.vaddr, buf->shm.size, dir);
	return 0;
}

/* Map the (contiguous) bridge memory into userspace - QSEECom sb mmap */
static int ion_compat_mmap(struct dma_buf *dmabuf, struct vm_area_struct *vma)
{
	struct ion_compat_buf *buf = dmabuf->priv;
	unsigned long size = vma->vm_end - vma->vm_start;

	if (vma->vm_pgoff + (size >> PAGE_SHIFT) >
	    buf->shm.size >> PAGE_SHIFT)
		return -EINVAL;

	if (buf->from_cma)
		return dma_mmap_coherent(&ion_compat_pdev->dev, vma,
				buf->shm.vaddr, buf->shm.paddr,
				vma->vm_end - vma->vm_start);

	return remap_pfn_range(vma, vma->vm_start,
			       (buf->shm.paddr >> PAGE_SHIFT) + vma->vm_pgoff,
			       size, vma->vm_page_prot);
}

/*
 * Report ION_FLAG_CACHED so qseecom's cache maintenance
 * (qseecom_dmabuf_cache_operations) actually runs before/after SCM calls -
 * otherwise SEND_CMD data written by userspace stays dirty in CPU caches and
 * the TZ reads stale command content (keymaster64 hangs, SMC never returns).
 */
static int ion_compat_get_flags(struct dma_buf *dmabuf, unsigned long *flags)
{
	*flags = ION_FLAG_CACHED;
	return 0;
}

static const struct dma_buf_ops ion_compat_ops = {
	.map_dma_buf = ion_compat_map_dma_buf,
	.unmap_dma_buf = ion_compat_unmap_dma_buf,
	.vmap = ion_compat_vmap,
	.vunmap = ion_compat_vunmap,
	.release = ion_compat_release,
	.begin_cpu_access = ion_compat_begin_cpu_access,
	.end_cpu_access = ion_compat_end_cpu_access,
	.mmap = ion_compat_mmap,
	.get_flags = ion_compat_get_flags,
};

static int ion_compat_open(struct inode *inode, struct file *file)
{
	return 0;
}

static long ion_compat_ioctl(struct file *file, unsigned int cmd,
			     unsigned long arg)
{
	struct ion_allocation_data data;
	struct ion_compat_buf *buf;
	struct dma_buf *dmabuf;
	DEFINE_DMA_BUF_EXPORT_INFO(exp_info);
	int fd;

	if (cmd != ION_IOC_ALLOC)
		return -ENOTTY;

	if (copy_from_user(&data, (void __user *)arg, sizeof(data)))
		return -EFAULT;

	if (!data.len)
		return -EINVAL;

	/* TZ debug prints demoted to pr_debug - they flooded dmesg once
	 * gralloc started allocating in earnest. */
	pr_debug("ion_compat: alloc len=0x%zx flags=0x%x comm=%s(%d) enter\n",
		(size_t)data.len, data.flags, current->comm, current->pid);

	buf = kzalloc(sizeof(*buf), GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	if (ALIGN(data.len, PAGE_SIZE) <= ION_COMPAT_BRIDGE_MAX) {
		buf->from_bridge = true;
		if (qtee_shmbridge_allocate_shm(ALIGN(data.len, PAGE_SIZE),
						&buf->shm)) {
			pr_info("ion_compat: alloc shm failed comm=%s(%d)\n",
				current->comm, current->pid);
			kfree(buf);
			return -ENOMEM;
		}
	} else if (disp_pool) {
		unsigned long va;
		size_t size = ALIGN(data.len, PAGE_SIZE);

		va = gen_pool_alloc(disp_pool, size);
		if (!va) {
			pr_info("ion_compat: disp pool alloc %zu failed comm=%s(%d)\n",
				size, current->comm, current->pid);
			kfree(buf);
			return -ENOMEM;
		}
		memset((void *)va, 0, size);
		buf->shm.vaddr = (void *)va;
		buf->shm.paddr = gen_pool_virt_to_phys(disp_pool, va);
		buf->shm.size = size;
	} else if (disp_cma) {
		/* PORT-FIX(umi): no disp_ion_region in this DTB, but the
		 * frozen 4.19 DTB has secure_display_region (164MB
		 * shared-dma-pool = its own CMA area). Big gralloc buffers
		 * (system heap, heap_id 1<<25) don't need TZ access, so use
		 * that dedicated carveout instead of squeezing them into the
		 * 20MB TZ bridge pool (which exhausted and left the allocator
		 * HAL retrying forever) or the 32MB default CMA (too small). */
		size_t size = ALIGN(data.len, PAGE_SIZE);
		struct page *pages;

		pages = cma_alloc(disp_cma, size >> PAGE_SHIFT,
				  4 /* 64KB alignment */, GFP_KERNEL);
		if (!pages) {
			pr_info_ratelimited("ion_compat: cma alloc %zu failed comm=%s(%d)\n",
					    size, current->comm, current->pid);
			kfree(buf);
			return -ENOMEM;
		}
		buf->from_cma = true;
		buf->cma = disp_cma;
		buf->nr_pages = size >> PAGE_SHIFT;
		buf->shm.vaddr = page_address(pages);
		buf->shm.paddr = page_to_phys(pages);
		buf->shm.size = size;
	}
	pr_debug("ion_compat: alloc done paddr=0x%pa comm=%s(%d)\n",
		&buf->shm.paddr, current->comm, current->pid);

	exp_info.ops = &ion_compat_ops;
	exp_info.size = buf->shm.size;
	exp_info.flags = O_RDWR;
	exp_info.priv = buf;

	dmabuf = dma_buf_export(&exp_info);
	if (IS_ERR(dmabuf)) {
		if (buf->from_cma && buf->cma)
			cma_release(buf->cma,
				    virt_to_page(buf->shm.vaddr),
				    buf->nr_pages);
		else if (buf->from_cma && ion_compat_pdev)
			dma_free_coherent(&ion_compat_pdev->dev,
					  buf->shm.size, buf->shm.vaddr,
					  buf->shm.paddr);
		else
			qtee_shmbridge_free_shm(&buf->shm);
		kfree(buf);
		return PTR_ERR(dmabuf);
	}
	buf->dmabuf = dmabuf;

	fd = dma_buf_fd(dmabuf, O_CLOEXEC);
	if (fd < 0) {
		dma_buf_put(dmabuf);
		return fd;
	}

	data.fd = fd;
	if (copy_to_user((void __user *)arg, &data, sizeof(data))) {
		close_fd(fd);
		return -EFAULT;
	}
	return 0;
}

static const struct file_operations ion_compat_fops = {
	.owner		= THIS_MODULE,
	.open		= ion_compat_open,
	.unlocked_ioctl	= ion_compat_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl	= ion_compat_ioctl,
#endif
};

static struct miscdevice ion_compat_dev = {
	.minor	= MISC_DYNAMIC_MINOR,
	.name	= "ion",
	.fops	= &ion_compat_fops,
};

static int __init ion_compat_init(void)
{
	struct device_node *np;
	struct reserved_mem *rmem;
	int ret;

	np = of_find_node_by_name(NULL, "disp_ion_region");
	if (np) {
		rmem = of_reserved_mem_lookup(np);
		if (rmem && rmem->size) {
			disp_pool = gen_pool_create(PAGE_SHIFT, -1);
			if (disp_pool && gen_pool_add_virt(disp_pool,
					(unsigned long)phys_to_virt(rmem->base),
					rmem->base, rmem->size, -1)) {
				gen_pool_destroy(disp_pool);
				disp_pool = NULL;
			}
			if (disp_pool)
				pr_info("ion_compat: disp pool 0x%pa size 0x%llx\n",
					&rmem->base, (u64)rmem->size);
		}
		of_node_put(np);
	}
	if (!disp_pool)
		pr_warn("ion_compat: no disp_ion_region, big allocs use CMA\n");

	/* PORT-FIX(umi): the frozen 4.19 DTB has no disp_ion_region, but it
	 * does have secure_display_region - a 164MB "shared-dma-pool"
	 * (reusable CMA) carveout that 4.19's display ION heap used. Its cma
	 * is stashed in rmem->priv by rmem_cma_setup(). */
	if (!disp_cma) {
		struct device_node *np2;
		struct reserved_mem *rmem2;

		np2 = of_find_node_by_name(NULL, "secure_display_region");
		if (np2) {
			rmem2 = of_reserved_mem_lookup(np2);
			if (rmem2 && rmem2->size && rmem2->priv)
				disp_cma = rmem2->priv;
			of_node_put(np2);
		}
		pr_info("ion_compat: %s secure_display_region CMA pool\n",
			disp_cma ? "using" : "no");
	}
	/* PORT-FIX(umi): backing device for the CMA fallback path */
	ion_compat_pdev = platform_device_register_simple("ion-compat", -1,
							  NULL, 0);
	if (IS_ERR(ion_compat_pdev)) {
		ion_compat_pdev = NULL;
	} else if (dma_set_mask_and_coherent(&ion_compat_pdev->dev,
					     DMA_BIT_MASK(64))) {
		dma_set_mask_and_coherent(&ion_compat_pdev->dev,
					  DMA_BIT_MASK(32));
	}

	ret = misc_register(&ion_compat_dev);
	return ret;
}

static void __exit ion_compat_exit(void)
{
	misc_deregister(&ion_compat_dev);
}

module_init(ion_compat_init);
module_exit(ion_compat_exit);
MODULE_LICENSE("GPL");
