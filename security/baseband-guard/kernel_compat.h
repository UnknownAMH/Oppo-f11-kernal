#ifndef _BBG_KERNEL_COMPAT_H
#define _BBG_KERNEL_COMPAT_H

#include <linux/blkdev.h>
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/string.h>
#include <linux/version.h>

/*
 * Linux < 5.11 has no blkdev_get_no_open(); open the device by dev_t and
 * inspect bd_disk directly instead.
 */
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 11, 0)

static inline bool bbg_is_named_device(dev_t dev, const char *name_prefix)
{
	struct block_device *bdev;
	bool match = false;

	bdev = blkdev_get_by_dev(dev, FMODE_READ, THIS_MODULE);
	if (IS_ERR(bdev))
		return false;

	if (bdev->bd_disk && name_prefix)
		match = !strncmp(bdev->bd_disk->disk_name, name_prefix,
				 strlen(name_prefix));

	blkdev_put(bdev, FMODE_READ);
	return match;
}

#else

static inline bool bbg_is_named_device(dev_t dev, const char *name_prefix)
{
	struct block_device *bdev;
	bool match = false;

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 15, 0)
	bdev = blkdev_get_no_open(dev);
#else
	bdev = blkdev_get_no_open(dev, true);
#endif
	if (IS_ERR(bdev))
		return false;

	if (bdev->bd_disk && name_prefix)
		match = !strncmp(bdev->bd_disk->disk_name, name_prefix,
				 strlen(name_prefix));

	blkdev_put_no_open(bdev);
	return match;
}

#endif

#endif /* _BBG_KERNEL_COMPAT_H */
