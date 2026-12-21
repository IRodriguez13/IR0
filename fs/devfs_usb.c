/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — /dev/bus/usb/001/001, published only after a descriptor.
 */

#include <ir0/copy_user.h>
#include <ir0/devfs.h>
#include <ir0/errno.h>
#include <ir0/file.h>
#include <ir0/usb_host.h>
#include <linux/fs.h>
#include <string.h>

static int64_t usb_pread(struct file *f, void *buf, size_t count, uint64_t pos)
{
	uint8_t desc[18];
	int n;

	(void)f;
	n = ir0_usb_device_descriptor(desc, sizeof(desc));
	if (n < 0)
		return n;
	if (pos >= (uint64_t)n)
		return 0;
	if (count > (size_t)n - (size_t)pos)
		count = (size_t)n - (size_t)pos;
	return copy_to_user(buf, desc + pos, count) != 0 ? -EFAULT : (int64_t)count;
}

static const struct file_operations usb_fops = {
	.type = FILE_DEVFS,
	.name = "usbfs",
	.read = file_pos_read,
	.pread = usb_pread,
};

static char usb_node_name[32];

static devfs_node_t usb_node = {
	.entry = {
		.name = usb_node_name,
		.mode = S_IFCHR | 0664,
		.rdev = (189u << 8) | 1u,
		.device_id = 200,
	},
	.file_ops = &usb_fops,
};

void ir0_usb_publish_node(void)
{
	if (!ir0_usb_device_enumerated())
		return;
	/* Linux usbfs: /dev/bus/usb/BBB/DDD, bus 1 and the first device number. */
	snprintf(usb_node_name, sizeof(usb_node_name), "bus/usb/%03u/%03u", 1u, 1u);
	devfs_register_node(&usb_node);
}
