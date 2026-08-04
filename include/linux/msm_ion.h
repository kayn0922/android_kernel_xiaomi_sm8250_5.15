/* ION → DMA-BUF heaps compat for 5.15 */
#ifndef _LINUX_MSM_ION_H
#define _LINUX_MSM_ION_H
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <uapi/linux/dma-heap.h>

/* Map ION heap IDs to DMA-BUF heap names */
#define ION_HEAP_TYPE_SYSTEM    0
#define ION_HEAP_TYPE_DMA       1  
#define ION_HEAP_TYPE_CARVEOUT  2

/* ION fd → dma-buf fd (transparent in 5.15) */
struct ion_handle { int fd; };
#define ion_alloc(fd, len, heap_id, flags) ({ int _fd = dma_heap_buffer_alloc(dma_heap_find("system"), len, O_RDWR, 0); _fd; })
#define ion_free(fd, handle) close(handle->fd)

#endif
