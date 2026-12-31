// SPDX-License-Identifier: GPL-2.0
/*
 * DMA-BUF heaps (/dev/dma_heap/<name>) on top of ION
 *
 * Android 12 and newer ask for shared buffers through /dev/dma_heap. This
 * kernel only has ION, and newer systems ship a libion that does nothing.
 * Offer the same character devices as the DMA-BUF heaps framework and take
 * the memory from the MediaTek ION multimedia heap.
 *
 * The buffers are ordinary ION buffers: every driver and vendor library that
 * imports them with ION_IOC_IMPORT or through the dma-buf API keeps working,
 * and the caching attributes are the ones the vendor uses for the same heap
 * names on ION.
 */
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/dma-buf.h>
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <uapi/linux/dma-heap.h>

#include "ion.h"
#include "ion_priv.h"
#include "mtk_ion.h"

struct ion_dma_heap {
	const char *name;
	unsigned int flags;
};

#define ION_DMA_HEAP_CACHED	(ION_FLAG_CACHED | ION_FLAG_CACHED_NEEDS_SYNC)

/* the index is the minor number */
static const struct ion_dma_heap ion_dma_heaps[] = {
	{ .name = "system",		.flags = ION_DMA_HEAP_CACHED },
	{ .name = "mtk_mm",		.flags = ION_DMA_HEAP_CACHED },
	{ .name = "mtk_mm-uncached",	.flags = 0 },
};

static dev_t ion_dma_heap_devt;
static struct cdev ion_dma_heap_cdev;
static struct class *ion_dma_heap_class;

static int ion_dma_heap_open(struct inode *inode, struct file *file)
{
	unsigned int minor = iminor(inode);

	if (minor >= ARRAY_SIZE(ion_dma_heaps))
		return -ENODEV;

	file->private_data = (void *)&ion_dma_heaps[minor];
	return nonseekable_open(inode, file);
}

static long ion_dma_heap_ioctl_allocate(const struct ion_dma_heap *heap,
					struct dma_heap_allocation_data __user *arg)
{
	struct dma_heap_allocation_data data;
	struct dma_buf *dmabuf;
	int fd;

	if (copy_from_user(&data, arg, sizeof(data)))
		return -EFAULT;

	if (data.fd)
		return -EINVAL;
	if (data.fd_flags & ~DMA_HEAP_VALID_FD_FLAGS)
		return -EINVAL;
	if (data.heap_flags & ~DMA_HEAP_VALID_HEAP_FLAGS)
		return -EINVAL;
	/* PAGE_ALIGN() of the length must not wrap */
	if (!data.len || data.len > SIZE_MAX - PAGE_SIZE)
		return -EINVAL;

	dmabuf = ion_alloc_dma_buf(g_ion_device, data.len,
				   ION_HEAP_MULTIMEDIA_MASK, heap->flags);
	if (IS_ERR(dmabuf))
		return PTR_ERR(dmabuf);

	fd = get_unused_fd_flags(data.fd_flags);
	if (fd < 0) {
		dma_buf_put(dmabuf);
		return fd;
	}

	data.fd = fd;
	/* publish the fd last, nothing can fail after fd_install() */
	if (copy_to_user(arg, &data, sizeof(data))) {
		put_unused_fd(fd);
		dma_buf_put(dmabuf);
		return -EFAULT;
	}
	fd_install(fd, dmabuf->file);

	return 0;
}

static long ion_dma_heap_ioctl(struct file *file, unsigned int cmd,
			       unsigned long arg)
{
	switch (cmd) {
	case DMA_HEAP_IOCTL_ALLOC:
		return ion_dma_heap_ioctl_allocate(file->private_data,
						   (void __user *)arg);
	default:
		return -ENOTTY;
	}
}

#ifdef CONFIG_COMPAT
/* the structure has the same layout for 32-bit callers */
static long ion_dma_heap_compat_ioctl(struct file *file, unsigned int cmd,
				      unsigned long arg)
{
	return ion_dma_heap_ioctl(file, cmd, (unsigned long)compat_ptr(arg));
}
#endif

static const struct file_operations ion_dma_heap_fops = {
	.owner		= THIS_MODULE,
	.open		= ion_dma_heap_open,
	.unlocked_ioctl	= ion_dma_heap_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl	= ion_dma_heap_compat_ioctl,
#endif
	.llseek		= no_llseek,
};

static char *ion_dma_heap_devnode(struct device *dev, umode_t *mode)
{
	return kasprintf(GFP_KERNEL, "dma_heap/%s", dev_name(dev));
}

static int __init ion_dma_heap_init(void)
{
	const int count = ARRAY_SIZE(ion_dma_heaps);
	struct device *dev;
	int i, ret;

	/* the ION driver has not probed: there is no memory to hand out */
	if (IS_ERR_OR_NULL(g_ion_device))
		return -ENODEV;

	ret = alloc_chrdev_region(&ion_dma_heap_devt, 0, count, "dma_heap");
	if (ret)
		return ret;

	ion_dma_heap_class = class_create(THIS_MODULE, "dma_heap");
	if (IS_ERR(ion_dma_heap_class)) {
		ret = PTR_ERR(ion_dma_heap_class);
		goto err_region;
	}
	ion_dma_heap_class->devnode = ion_dma_heap_devnode;

	cdev_init(&ion_dma_heap_cdev, &ion_dma_heap_fops);
	ion_dma_heap_cdev.owner = THIS_MODULE;
	ret = cdev_add(&ion_dma_heap_cdev, ion_dma_heap_devt, count);
	if (ret)
		goto err_class;

	for (i = 0; i < count; i++) {
		dev = device_create(ion_dma_heap_class, NULL,
				    ion_dma_heap_devt + i, NULL, "%s",
				    ion_dma_heaps[i].name);
		if (IS_ERR(dev)) {
			ret = PTR_ERR(dev);
			goto err_devices;
		}
	}

	pr_info("ion: %d dma-buf heaps registered\n", count);
	return 0;

err_devices:
	while (--i >= 0)
		device_destroy(ion_dma_heap_class, ion_dma_heap_devt + i);
	cdev_del(&ion_dma_heap_cdev);
err_class:
	class_destroy(ion_dma_heap_class);
err_region:
	unregister_chrdev_region(ion_dma_heap_devt, count);
	pr_err("ion: could not register the dma-buf heaps: %d\n", ret);
	return ret;
}
/* after a deferred probe of the ION device, before ueventd starts */
late_initcall_sync(ion_dma_heap_init);
