/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Port note (4.19 -> 5.15): ION was removed from 5.15. This minimal shim
 * keeps the legacy ION dmabuf flag definitions that 4.19-era drivers (kgsl)
 * still consult when importing dmabufs from userspace. The flags were
 * originally passed via the now-removed ION_IOC_IMPORT/alloc plumbing; on
 * 5.15 kgsl relies on dma_buf_get_flags() best effort instead.
 */
#ifndef _LINUX_ION_H
#define _LINUX_ION_H

/*
 * Guarded so techpack compat headers (e.g. drm_compat_5_15.h) that define
 * their own ION_FLAG_* values can coexist with this header.
 */
#ifndef ION_FLAG_CACHED
#define ION_FLAG_CACHED 1		/* mappings of this buffer should be cached, ion will do cache maintenance */
#endif
#ifndef ION_FLAG_CACHED_NEEDS_SYNC
#define ION_FLAG_CACHED_NEEDS_SYNC 2	/* mappings of this buffer should be cached, userspace manages cache maintenance */
#endif

#endif /* _LINUX_ION_H */
