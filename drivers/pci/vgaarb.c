/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: vgaarb.c
 * Description: The VGA arbiter (Linux drivers/pci/vgaarb.c): the legacy VGA
 *              I/O ports and memory window are decoded by one card at a
 *              time, and /dev/vga_arbiter lets userspace take and give
 *              back that decoding.
 */

#include <ir0/vgaarb.h>
#include <ir0/atomic.h>
#include <ir0/copy_user.h>
#include <ir0/device.h>
#include <ir0/devfs.h>
#include <ir0/errno.h>
#include <ir0/file.h>
#include <ir0/kmem.h>
#include <ir0/mutex.h>
#include <ir0/pci.h>
#include <ir0/poll.h>
#include <ir0/process.h>
#include <ir0/sched.h>
#include <ir0/wait.h>
#include <string.h>

/* Linux include/linux/vgaarb.h: the legacy resources a card may decode. */
#define VGA_RSRC_NONE		0x00u
#define VGA_RSRC_LEGACY_IO	0x01u
#define VGA_RSRC_LEGACY_MEM	0x02u
#define VGA_RSRC_LEGACY_MASK	(VGA_RSRC_LEGACY_IO | VGA_RSRC_LEGACY_MEM)
#define PCI_CLASS_DISPLAY_VGA	0x030000u
#define PCI_COMMAND		0x04u
#define PCI_COMMAND_IO		0x1u
#define PCI_COMMAND_MEMORY	0x2u
#define VGA_MAX_DEVICES		8
/* Linux MAX_USER_CARDS and the write buffer of vga_arb_write(). */
#define VGA_MAX_USER_CARDS	16
#define VGA_CMD_MAX		64
#define VGA_READ_MAX		128
#define VGA_ARB_DEVICE_ID	0x122u
#define VGA_ARB_MAJOR		10u	/* misc */
#define VGA_ARB_MINOR		63u

struct vga_device
{
	struct device *dev;
	uint8_t bus;
	uint8_t slot;
	uint8_t func;
	unsigned int decodes;	/* what the card answers to */
	unsigned int owns;	/* what it decodes now */
	unsigned int locks;	/* what is held for it */
	unsigned int io_lock_cnt;
	unsigned int mem_lock_cnt;
};

/* What one open file holds of one card (Linux struct vga_arb_user_card). */
struct vga_user_card
{
	struct vga_device *vgadev;
	unsigned int io_cnt;
	unsigned int mem_cnt;
};

struct vga_arb_private
{
	struct vga_device *target;
	struct vga_user_card cards[VGA_MAX_USER_CARDS];
};

static struct vga_device vga_devices[VGA_MAX_DEVICES];
static int vga_count;
static int vga_decode_count;
static struct vga_device *vga_default;
static DEFINE_MUTEX(vga_lock);
/* Bumped by every unlock: a waiter that saw it unchanged may sleep. */
static atomic_t vga_unlocks;
static wait_queue_head_t vga_wait_queue = WAIT_QUEUE_HEAD_INIT;

static uint32_t vga_command(const struct vga_device *vgadev)
{
	return pci_config_read(vgadev->bus, vgadev->slot, vgadev->func, PCI_COMMAND);
}

/*
 * Turn @vgadev's decoding of @rsrc on or off (Linux pci_set_vga_state() on
 * the card itself). The dword write leaves the status half alone: its ones
 * would clear error bits nobody has read.
 */
static void vga_set_decoding(struct vga_device *vgadev, unsigned int rsrc, int on)
{
	uint32_t cmd = vga_command(vgadev) & 0xffffu;
	uint32_t bits = 0;

	if (rsrc & VGA_RSRC_LEGACY_IO)
		bits |= PCI_COMMAND_IO;
	if (rsrc & VGA_RSRC_LEGACY_MEM)
		bits |= PCI_COMMAND_MEMORY;
	cmd = on ? cmd | bits : cmd & ~bits;
	pci_config_write(vgadev->bus, vgadev->slot, vgadev->func, PCI_COMMAND, cmd);
}

static void vga_update_decode_count(void)
{
	int i;

	vga_decode_count = 0;
	for (i = 0; i < vga_count; i++)
	{
		if (vga_devices[i].decodes & VGA_RSRC_LEGACY_MASK)
			vga_decode_count++;
	}
}

/*
 * Linux __vga_tryget(), vga_lock held: 0 with @rsrc locked for @vgadev, or
 * -EBUSY while another card holds a lock on part of it. A card that only
 * decodes what is wanted loses that decoding to @vgadev.
 */
static int vga_tryget_locked(struct vga_device *vgadev, unsigned int rsrc)
{
	unsigned int wants = rsrc & ~vgadev->owns;
	int i;

	for (i = 0; wants && i < vga_count; i++)
	{
		struct vga_device *conflict = &vga_devices[i];

		if (conflict == vgadev || !(conflict->owns & wants))
			continue;
		if (conflict->locks & wants)
			return -EBUSY;
	}
	for (i = 0; wants && i < vga_count; i++)
	{
		struct vga_device *conflict = &vga_devices[i];
		unsigned int match = conflict->owns & wants;

		if (conflict == vgadev || !match)
			continue;
		vga_set_decoding(conflict, match, 0);
		conflict->owns &= ~match;
	}
	if (wants)
	{
		vga_set_decoding(vgadev, wants, 1);
		vgadev->owns |= wants;
	}
	vgadev->locks |= rsrc;
	if (rsrc & VGA_RSRC_LEGACY_IO)
		vgadev->io_lock_cnt++;
	if (rsrc & VGA_RSRC_LEGACY_MEM)
		vgadev->mem_lock_cnt++;
	return 0;
}

static int vga_tryget(struct vga_device *vgadev, unsigned int rsrc)
{
	int ret;

	mutex_lock(&vga_lock);
	ret = vga_tryget_locked(vgadev, rsrc);
	mutex_unlock(&vga_lock);
	return ret;
}

/* Linux vga_get_uninterruptible(): wait for the other cards' locks to go. */
static void vga_get(struct vga_device *vgadev, unsigned int rsrc)
{
	struct wait_queue_entry entry;

	init_waitqueue_entry(&entry, process_get_current());
	for (;;)
	{
		int seen = atomic_read(&vga_unlocks);

		if (vga_tryget(vgadev, rsrc) == 0)
			return;
		add_wait_queue(&vga_wait_queue, &entry);
		set_current_state(PROCESS_BLOCKED);
		if (atomic_read(&vga_unlocks) == seen)
			schedule();
		__set_current_state(PROCESS_RUNNING);
		remove_wait_queue(&vga_wait_queue, &entry);
	}
}

/* Linux vga_put(). */
static void vga_put(struct vga_device *vgadev, unsigned int rsrc)
{
	mutex_lock(&vga_lock);
	if ((rsrc & VGA_RSRC_LEGACY_IO) && vgadev->io_lock_cnt && !--vgadev->io_lock_cnt)
		vgadev->locks &= ~VGA_RSRC_LEGACY_IO;
	if ((rsrc & VGA_RSRC_LEGACY_MEM) && vgadev->mem_lock_cnt && !--vgadev->mem_lock_cnt)
		vgadev->locks &= ~VGA_RSRC_LEGACY_MEM;
	mutex_unlock(&vga_lock);
	atomic_add(1, &vga_unlocks);
	wake_up(&vga_wait_queue);
}

/* Linux vga_iostate_to_str(). */
static const char *vga_iostate_to_str(unsigned int iostate)
{
	switch (iostate & VGA_RSRC_LEGACY_MASK)
	{
	case VGA_RSRC_LEGACY_IO | VGA_RSRC_LEGACY_MEM:
		return "io+mem";
	case VGA_RSRC_LEGACY_IO:
		return "io";
	case VGA_RSRC_LEGACY_MEM:
		return "mem";
	}
	return "none";
}

/*
 * Linux vga_str_to_iostate(): userspace locks both resources or neither,
 * since locking them apart can deadlock; "io" and "mem" mean both.
 */
static int vga_str_to_iostate(const char *buf, unsigned int *io_state)
{
	if (strncmp(buf, "none", 4) == 0)
	{
		*io_state = VGA_RSRC_NONE;
		return 1;
	}
	if (strncmp(buf, "io", 2) == 0 || strncmp(buf, "mem", 3) == 0)
	{
		*io_state = VGA_RSRC_LEGACY_MASK;
		return 1;
	}
	return 0;
}

/* Hex digits up to @stop; NULL unless at least one was read and @stop ends them. */
static const char *vga_parse_hex(const char *s, char stop, unsigned int *out)
{
	unsigned int v = 0;
	const char *start = s;

	for (; *s && *s != stop; s++)
	{
		unsigned int d;

		if (*s >= '0' && *s <= '9')
			d = (unsigned int)(*s - '0');
		else if (*s >= 'a' && *s <= 'f')
			d = (unsigned int)(*s - 'a' + 10);
		else if (*s >= 'A' && *s <= 'F')
			d = (unsigned int)(*s - 'A' + 10);
		else
			break;
		if (v > 0xffffu)
			return NULL;
		v = v * 16 + d;
	}
	if (s == start || (stop && *s != stop))
		return NULL;
	*out = v;
	return stop ? s + 1 : s;
}

/* Linux vga_pci_str_to_vars(): "PCI:domain:bus:slot.func", in hex. */
static struct vga_device *vga_find_by_str(const char *buf, int *found)
{
	unsigned int domain;
	unsigned int bus;
	unsigned int slot;
	unsigned int func;
	int i;

	*found = 0;
	if (strncmp(buf, "PCI:", 4) != 0)
		return NULL;
	buf = vga_parse_hex(buf + 4, ':', &domain);
	buf = buf ? vga_parse_hex(buf, ':', &bus) : NULL;
	buf = buf ? vga_parse_hex(buf, '.', &slot) : NULL;
	buf = buf ? vga_parse_hex(buf, 0, &func) : NULL;
	if (!buf)
		return NULL;
	*found = 1;
	if (domain != 0 || bus > 0xff || slot > 0x1f || func > 7)
		return NULL;
	for (i = 0; i < vga_count; i++)
	{
		if (vga_devices[i].bus == bus && vga_devices[i].slot == slot &&
		    vga_devices[i].func == func)
			return &vga_devices[i];
	}
	return NULL;
}

static struct vga_user_card *vga_user_card(struct vga_arb_private *priv,
					   struct vga_device *vgadev)
{
	int i;

	for (i = 0; i < VGA_MAX_USER_CARDS; i++)
	{
		if (priv->cards[i].vgadev == vgadev)
			return &priv->cards[i];
	}
	return NULL;
}

/* Linux vga_arb_open(): the default card is the target, and the first card. */
static int vga_arb_open(struct file *f)
{
	struct vga_arb_private *priv = kcalloc(1, sizeof(*priv));

	if (!priv)
		return -ENOMEM;
	priv->target = vga_default;
	priv->cards[0].vgadev = vga_default;
	f->private_data = priv;
	return 0;
}

/* Linux vga_arb_release(): the locks this file still holds go back. */
static void vga_arb_release(struct file *f)
{
	struct vga_arb_private *priv = f->private_data;
	int i;

	if (!priv)
		return;
	for (i = 0; i < VGA_MAX_USER_CARDS; i++)
	{
		struct vga_user_card *uc = &priv->cards[i];

		if (!uc->vgadev)
			continue;
		while (uc->io_cnt--)
			vga_put(uc->vgadev, VGA_RSRC_LEGACY_IO);
		while (uc->mem_cnt--)
			vga_put(uc->vgadev, VGA_RSRC_LEGACY_MEM);
	}
	kfree(priv);
	f->private_data = NULL;
}

/* Linux vga_arb_read(): the target's state, whole on every read. */
static int64_t vga_arb_read(struct file *f, void *buf, size_t count)
{
	struct vga_arb_private *priv = f->private_data;
	struct vga_device *vgadev = priv->target;
	char line[VGA_READ_MAX];
	size_t len;

	mutex_lock(&vga_lock);
	if (!vgadev)
		snprintf(line, sizeof(line), "invalid\n");
	else
		snprintf(line, sizeof(line),
			 "count:%d,PCI:%s,decodes=%s,owns=%s,locks=%s(%u:%u)\n",
			 vga_decode_count, dev_name(vgadev->dev),
			 vga_iostate_to_str(vgadev->decodes),
			 vga_iostate_to_str(vgadev->owns),
			 vga_iostate_to_str(vgadev->locks), vgadev->io_lock_cnt,
			 vgadev->mem_lock_cnt);
	mutex_unlock(&vga_lock);
	len = strlen(line);
	if (len > count)
		len = count;
	if (copy_to_user(buf, line, len))
		return -EFAULT;
	return (int64_t)len;
}

static int64_t vga_arb_lock(struct vga_arb_private *priv, const char *arg, int trylock)
{
	struct vga_user_card *uc;
	unsigned int io_state;

	if (!vga_str_to_iostate(arg, &io_state) || io_state == VGA_RSRC_NONE)
		return -EPROTO;
	if (!priv->target)
		return -ENODEV;
	if (!trylock)
		vga_get(priv->target, io_state);
	else if (vga_tryget(priv->target, io_state) != 0)
		return -EBUSY;
	uc = vga_user_card(priv, priv->target);
	if (uc)
	{
		uc->io_cnt++;
		uc->mem_cnt++;
	}
	return 0;
}

static int64_t vga_arb_unlock(struct vga_arb_private *priv, const char *arg)
{
	struct vga_user_card *uc;
	unsigned int io_state;

	if (strncmp(arg, "all", 3) == 0)
		io_state = VGA_RSRC_LEGACY_MASK;
	else if (!vga_str_to_iostate(arg, &io_state))
		return -EPROTO;
	if (!priv->target)
		return -ENODEV;
	uc = vga_user_card(priv, priv->target);
	if (!uc || ((io_state & VGA_RSRC_LEGACY_IO) && !uc->io_cnt) ||
	    ((io_state & VGA_RSRC_LEGACY_MEM) && !uc->mem_cnt))
		return -EINVAL;
	vga_put(priv->target, io_state);
	if (io_state & VGA_RSRC_LEGACY_IO)
		uc->io_cnt--;
	if (io_state & VGA_RSRC_LEGACY_MEM)
		uc->mem_cnt--;
	return 0;
}

static int64_t vga_arb_target(struct vga_arb_private *priv, const char *arg)
{
	struct vga_device *vgadev;
	int i;

	if (strncmp(arg, "default", 7) == 0)
		vgadev = vga_default;
	else
	{
		int parsed;

		vgadev = vga_find_by_str(arg, &parsed);
		if (!parsed)
			return -EPROTO;
	}
	/* Not a VGA function, or no such function. */
	if (!vgadev)
		return -ENODEV;
	priv->target = vgadev;
	if (vga_user_card(priv, vgadev))
		return 0;
	for (i = 0; i < VGA_MAX_USER_CARDS; i++)
	{
		if (!priv->cards[i].vgadev)
		{
			priv->cards[i].vgadev = vgadev;
			priv->cards[i].io_cnt = 0;
			priv->cards[i].mem_cnt = 0;
			return 0;
		}
	}
	return -ENOMEM;
}

/* Linux __vga_set_legacy_decoding(): a card that stops decoding stops owning. */
static int64_t vga_arb_decodes(struct vga_arb_private *priv, const char *arg)
{
	unsigned int io_state;

	if (!vga_str_to_iostate(arg, &io_state))
		return -EPROTO;
	if (!priv->target)
		return -ENODEV;
	mutex_lock(&vga_lock);
	priv->target->decodes = io_state;
	priv->target->owns &= io_state;
	vga_update_decode_count();
	mutex_unlock(&vga_lock);
	return 0;
}

/* Linux vga_arb_write(): one command per write. */
static int64_t vga_arb_write(struct file *f, const void *buf, size_t count)
{
	struct vga_arb_private *priv = f->private_data;
	char cmd[VGA_CMD_MAX];
	int64_t ret;

	if (count >= sizeof(cmd))
		return -EINVAL;
	if (copy_from_user(cmd, buf, count))
		return -EFAULT;
	cmd[count] = '\0';
	if (strncmp(cmd, "lock ", 5) == 0)
		ret = vga_arb_lock(priv, cmd + 5, 0);
	else if (strncmp(cmd, "unlock ", 7) == 0)
		ret = vga_arb_unlock(priv, cmd + 7);
	else if (strncmp(cmd, "trylock ", 8) == 0)
		ret = vga_arb_lock(priv, cmd + 8, 1);
	else if (strncmp(cmd, "target ", 7) == 0)
		ret = vga_arb_target(priv, cmd + 7);
	else if (strncmp(cmd, "decodes ", 8) == 0)
		ret = vga_arb_decodes(priv, cmd + 8);
	else
		ret = -EPROTO;
	return ret < 0 ? ret : (int64_t)count;
}

/* Linux vga_arb_fpoll(): always readable. */
static unsigned int vga_arb_poll(struct file *f, poll_table *pt)
{
	(void)f;
	(void)pt;
	return POLLIN;
}

static const struct file_operations vga_arb_fops = {
	.type = FILE_DEVFS,
	.name = "vga_arbiter",
	.open = vga_arb_open,
	.read = vga_arb_read,
	.write = vga_arb_write,
	.poll = vga_arb_poll,
	.release = vga_arb_release,
};

static devfs_node_t vga_arb_node = {
	.entry = { .name = "vga_arbiter", .mode = 0600,
		   .device_id = VGA_ARB_DEVICE_ID,
		   .rdev = IR0_MKDEV(VGA_ARB_MAJOR, VGA_ARB_MINOR) },
	.file_ops = &vga_arb_fops,
};

/*
 * Linux vga_arbiter_add_pci_device(): every VGA function decodes the legacy
 * resources; it owns those its command register enables, and the first that
 * owns both is the default (the one the firmware set up), else the first.
 */
static void vga_arbiter_add_devices(void)
{
	struct device *dev = NULL;
	uint8_t bus;
	uint8_t slot;
	uint8_t func;

	while (vga_count < VGA_MAX_DEVICES &&
	       (dev = pci_get_class(PCI_CLASS_DISPLAY_VGA, dev, &bus, &slot, &func)))
	{
		struct vga_device *vgadev = &vga_devices[vga_count++];
		uint32_t cmd;

		vgadev->dev = dev;
		vgadev->bus = bus;
		vgadev->slot = slot;
		vgadev->func = func;
		vgadev->decodes = VGA_RSRC_LEGACY_MASK;
		cmd = vga_command(vgadev);
		if (cmd & PCI_COMMAND_IO)
			vgadev->owns |= VGA_RSRC_LEGACY_IO;
		if (cmd & PCI_COMMAND_MEMORY)
			vgadev->owns |= VGA_RSRC_LEGACY_MEM;
		if (!vga_default && vgadev->owns == VGA_RSRC_LEGACY_MASK)
			vga_default = vgadev;
	}
	if (!vga_default && vga_count)
		vga_default = &vga_devices[0];
	vga_update_decode_count();
}

int vga_arb_device_init(void)
{
	vga_arbiter_add_devices();
	return devfs_register_node(&vga_arb_node);
}
