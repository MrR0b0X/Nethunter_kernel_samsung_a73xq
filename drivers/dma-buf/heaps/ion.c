// SPDX-License-Identifier: GPL-2.0-only
/*
 * SM7325 ION system heap compatibility for Android.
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

static int ion_alloc(void __user *arg)
{
	struct ion_allocation_data data;
	struct dma_heap *heap;
	struct dma_buf *buffer;
	int fd;

	if (copy_from_user(&data, arg, sizeof(data)))
		return -EFAULT;
	if (!data.len || data.len > SIZE_MAX - (PAGE_SIZE - 1) || data.unused)
		return -EINVAL;

	/* Never substitute system pages for secure or reserved memory. */
	if (data.heap_id_mask != ION_SYSTEM_HEAP_ID ||
	    data.flags & ~(ION_FLAG_CACHED | ION_FLAG_POOL_FORCE_ALLOC))
		return -EOPNOTSUPP;

	if (PAGE_ALIGN(data.len) / PAGE_SIZE > totalram_pages())
		return -ENOMEM;

	/* Both heaps allocate directly from the page allocator. */
	heap = data.flags & ION_FLAG_CACHED ? system_heap : uncached_heap;
	buffer = system_ops->allocate(heap, PAGE_ALIGN(data.len), O_RDWR | O_CLOEXEC, 0);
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
	static const struct ion_heap_data system = {
		.name = "system",
		.type = ION_HEAP_TYPE_MSM_SYSTEM,
		.heap_id = __builtin_ctz(ION_SYSTEM_HEAP_ID),
	};
	struct ion_heap_query query;

	if (copy_from_user(&query, arg, sizeof(query)))
		return -EFAULT;
	if (query.reserved0 || query.reserved1 || query.reserved2)
		return -EINVAL;

	if (query.heaps) {
		if (!query.cnt)
			return -EINVAL;
		if (copy_to_user(u64_to_user_ptr(query.heaps), &system, sizeof(system)))
			return -EFAULT;
	}
	query.cnt = 1;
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

int __init ion_system_heap_register(struct dma_heap *cached,
				    struct dma_heap *uncached,
				    const struct dma_heap_ops *ops)
{
	system_heap = cached;
	uncached_heap = uncached;
	system_ops = ops;
	return misc_register(&ion_misc);
}
