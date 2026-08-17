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
};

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
	sg_dma_address(sgt->sgl) = buf->shm.paddr;
	sg_dma_len(sgt->sgl) = buf->shm.size;
	return sgt;
}

static void ion_compat_unmap_dma_buf(struct dma_buf_attachment *att,
				     struct sg_table *sgt,
				     enum dma_data_direction dir)
{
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

	qtee_shmbridge_free_shm(&buf->shm);
	kfree(buf);
}

static int ion_compat_begin_cpu_access(struct dma_buf *dmabuf,
				       enum dma_data_direction dir)
{
	struct ion_compat_buf *buf = dmabuf->priv;

	__dma_map_area(buf->shm.vaddr, buf->shm.size, dir);
	return 0;
}

static int ion_compat_end_cpu_access(struct dma_buf *dmabuf,
				     enum dma_data_direction dir)
{
	struct ion_compat_buf *buf = dmabuf->priv;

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

	buf = kzalloc(sizeof(*buf), GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	if (qtee_shmbridge_allocate_shm(ALIGN(data.len, PAGE_SIZE),
					&buf->shm)) {
		kfree(buf);
		return -ENOMEM;
	}

	exp_info.ops = &ion_compat_ops;
	exp_info.size = buf->shm.size;
	exp_info.flags = O_RDWR;
	exp_info.priv = buf;

	dmabuf = dma_buf_export(&exp_info);
	if (IS_ERR(dmabuf)) {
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
	int ret = misc_register(&ion_compat_dev);

	return ret;
}

static void __exit ion_compat_exit(void)
{
	misc_deregister(&ion_compat_dev);
}

module_init(ion_compat_init);
module_exit(ion_compat_exit);
MODULE_LICENSE("GPL");
