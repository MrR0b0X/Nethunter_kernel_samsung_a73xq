/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _DMA_BUF_HEAPS_ION_H
#define _DMA_BUF_HEAPS_ION_H

#include <linux/dma-heap.h>

void __init ion_system_heap_register(struct dma_heap *cached,
				     struct dma_heap *uncached,
				     const struct dma_heap_ops *ops);

void __init ion_cma_heap_register(struct dma_heap *heap);
struct dma_buf *ion_cma_heap_allocate(struct dma_heap *heap, unsigned long len,
				      bool uncached);

#endif
