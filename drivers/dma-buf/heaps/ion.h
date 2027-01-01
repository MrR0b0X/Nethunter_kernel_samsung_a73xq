/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _DMA_BUF_HEAPS_ION_H
#define _DMA_BUF_HEAPS_ION_H

#include <linux/dma-heap.h>

int __init ion_system_heap_register(struct dma_heap *cached,
				    struct dma_heap *uncached,
				    const struct dma_heap_ops *ops);

#endif
