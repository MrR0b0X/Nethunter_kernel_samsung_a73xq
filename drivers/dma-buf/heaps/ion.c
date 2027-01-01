// SPDX-License-Identifier: GPL-2.0-only
/*
 * SM7325 ION heap compatibility for Android.
 * Adapted from the legacy SDM845 ION front end by uwu-gl.
 */
#include <linux/compat.h>
#include <linux/dma-buf.h>
#include <linux/file.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/uaccess.h>
#include <uapi/linux/ion.h>
#include <uapi/linux/msm_ion.h>

#include "ion.h"

#define ION_CURRENT_ABI_VERSION 2

static struct dma_heap *system_heap __ro_after_init;
static struct dma_heap *uncached_heap __ro_after_init;
static const struct dma_heap_ops *system_ops __ro_after_init;

/* Keep stock heap priority and only advertise pools supplied by the DT. */
static struct {
	const char *region;
	const char *name;
	u32 mask;
	struct dma_heap *heap;
} ion_pools[] __ro_after_init = {
	{ "qseecom_region", "qsecom", ION_QSECOM_HEAP_ID },
	{ "user_contig_region", "user_contig", ION_USER_CONTIG_HEAP_ID },
	{ "audio_cma_region", "audio_ml", ION_AUDIO_ML_HEAP_ID },
	{ "qseecom_ta_region", "qsecom_ta", ION_QSECOM_TA_HEAP_ID },
};

void __init ion_cma_heap_register(struct dma_heap *heap)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(ion_pools); i++) {
		if (!strcmp(dma_heap_get_name(heap), ion_pools[i].region)) {
			ion_pools[i].heap = heap;
			return;
		}
	}
}

static struct dma_buf *ion_allocate(u32 mask, unsigned long len, bool cached)
{
	unsigned int i;

	if (mask == ION_SYSTEM_HEAP_ID)
		return system_ops->allocate(cached ? system_heap : uncached_heap,
					    len, O_RDWR | O_CLOEXEC, 0);

	if (IS_BUILTIN(CONFIG_DMABUF_HEAPS_CMA)) {
		for (i = 0; i < ARRAY_SIZE(ion_pools); i++) {
			if (mask == ion_pools[i].mask && ion_pools[i].heap)
				return ion_cma_heap_allocate(ion_pools[i].heap, len, !cached);
		}
	}

	return ERR_PTR(-EOPNOTSUPP);
}

static int ion_alloc(void __user *arg)
{
	struct ion_allocation_data data;
	struct dma_buf *buffer;
	int fd;

	if (copy_from_user(&data, arg, sizeof(data)))
		return -EFAULT;
	if (!data.len || data.len > SIZE_MAX - (PAGE_SIZE - 1) || data.unused)
		return -EINVAL;

	/* Never substitute system pages for secure or reserved memory. */
	if (data.flags & ~(ION_FLAG_CACHED | ION_FLAG_POOL_FORCE_ALLOC))
		return -EOPNOTSUPP;

	if (PAGE_ALIGN(data.len) / PAGE_SIZE > totalram_pages())
		return -ENOMEM;

	buffer = ion_allocate(data.heap_id_mask, PAGE_ALIGN(data.len),
			      data.flags & ION_FLAG_CACHED);
	if (IS_ERR(buffer))
		return PTR_ERR(buffer);

	fd = get_unused_fd_flags(O_CLOEXEC);
	if (fd < 0) {
		dma_buf_put(buffer);
		return fd;
	}

	data.fd = fd;
	if (copy_to_user(arg, &data, sizeof(data))) {
		put_unused_fd(fd);
		dma_buf_put(buffer);
		return -EFAULT;
	}

	dma_buf_fd_install(buffer, fd);
	return 0;
}

static int ion_heap_query(void __user *arg)
{
	struct ion_heap_data heaps[1 + ARRAY_SIZE(ion_pools)] = { {
		.name = "system",
		.type = ION_HEAP_TYPE_MSM_SYSTEM,
		.heap_id = __builtin_ctz(ION_SYSTEM_HEAP_ID),
	} };
	struct ion_heap_query query;
	unsigned int count = 1, i;

	if (copy_from_user(&query, arg, sizeof(query)))
		return -EFAULT;
	if (query.reserved0 || query.reserved1 || query.reserved2)
		return -EINVAL;

	for (i = 0; i < ARRAY_SIZE(ion_pools); i++) {
		if (!ion_pools[i].heap)
			continue;
		strscpy(heaps[count].name, ion_pools[i].name);
		heaps[count].type = ION_HEAP_TYPE_DMA;
		heaps[count].heap_id = __ffs(ion_pools[i].mask);
		count++;
	}

	if (query.heaps) {
		if (!query.cnt)
			return -EINVAL;
		count = min(query.cnt, count);
		if (copy_to_user(u64_to_user_ptr(query.heaps), heaps,
				 count * sizeof(*heaps)))
			return -EFAULT;
	}
	query.cnt = count;
	return copy_to_user(arg, &query, sizeof(query)) ? -EFAULT : 0;
}

static long ion_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	void __user *argp = (void __user *)arg;

	switch (cmd) {
	case ION_IOC_ALLOC:
		return ion_alloc(argp);
	case ION_IOC_HEAP_QUERY:
		return ion_heap_query(argp);
	case ION_IOC_ABI_VERSION:
		return put_user(ION_CURRENT_ABI_VERSION, (__u32 __user *)argp);
	default:
		return -ENOTTY;
	}
}

static const struct file_operations ion_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = ion_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static struct miscdevice ion_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "ion",
	.fops = &ion_fops,
};

void __init ion_system_heap_register(struct dma_heap *cached,
				     struct dma_heap *uncached,
				     const struct dma_heap_ops *ops)
{
	system_heap = cached;
	uncached_heap = uncached;
	system_ops = ops;
}

/* Wait for the built-in system and CMA exporters before publishing /dev/ion. */
static int __init ion_init(void)
{
	if (!system_heap)
		return -ENODEV;
	return misc_register(&ion_misc);
}
late_initcall(ion_init);
