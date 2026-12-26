/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: uinput.c
 * Description: /dev/uinput, Linux drivers/input/misc/uinput.c model. Each
 *              open describes one input device (UI_SET_*BIT, UI_DEV_SETUP or
 *              a write of the older struct uinput_user_dev),
 *              registers it (UI_DEV_CREATE) and feeds it with write() of
 *              struct input_event. Closing the descriptor removes it.
 */

#include <ir0/input.h>
#include <ir0/copy_user.h>
#include <ir0/devfs.h>
#include <ir0/errno.h>
#include <ir0/file.h>
#include <ir0/kmem.h>
#include <ir0/mutex.h>
#include <ir0/poll.h>
#include <ir0/sched.h>
#include <ir0/types.h>
#include <linux/uinput.h>
#include <string.h>

#define UINPUT_DEVICE_ID	0x120u
#define UINPUT_MISC_MAJOR	10
#define UINPUT_MINOR		223
#define UINPUT_PHYS_MAX		64

enum uinput_state
{
	UIST_NEW_DEVICE,
	UIST_SETUP_COMPLETE,
	UIST_CREATED,
};

struct uinput_device
{
	struct mutex lock;	/* everything below */
	struct input_dev *dev;
	enum uinput_state state;
	char name[UINPUT_MAX_NAME_SIZE];
	char phys[UINPUT_PHYS_MAX];
};

static int uinput_open(struct file *f)
{
	struct uinput_device *udev = kmalloc(sizeof(*udev));

	if (!udev)
	{
		return -ENOMEM;
	}
	mutex_init(&udev->lock);
	udev->state = UIST_NEW_DEVICE;
	f->private_data = udev;
	return 0;
}

/* udev->lock held, or the last user of @udev. */
static void uinput_destroy_device(struct uinput_device *udev)
{
	if (udev->dev && udev->state == UIST_CREATED)
	{
		/* Frees the device once every handler let go of it. */
		input_unregister_device(udev->dev);
	}
	else if (udev->dev)
	{
		input_free_device(udev->dev);
	}
	udev->dev = NULL;
	udev->state = UIST_NEW_DEVICE;
}

static void uinput_release(struct file *f)
{
	struct uinput_device *udev = f->private_data;

	uinput_destroy_device(udev);
	kfree(udev);
}

/* No device output (LEDs, force feedback) is forwarded: nothing to read. */
static int64_t uinput_read(struct file *f, void *buf, size_t count)
{
	struct uinput_device *udev = f->private_data;
	int64_t ret;
	int created;

	(void)buf;
	if (count != 0 && count < sizeof(struct input_event))
	{
		return -EINVAL;
	}
	for (;;)
	{
		mutex_lock(&udev->lock);
		created = udev->state == UIST_CREATED;
		mutex_unlock(&udev->lock);
		if (!created)
		{
			return -ENODEV;
		}
		if (file_nonblock(f))
		{
			return -EAGAIN;
		}
		if (count == 0)
		{
			return 0;
		}
		ret = file_wait_event(f, POLLIN, 0);
		if (ret < 0)
		{
			return ret;
		}
	}
}

static unsigned int uinput_poll(struct file *f, poll_table *pt)
{
	(void)pt;
	(void)f;
	return POLL_WRITABLE;
}

static struct input_dev *uinput_get_dev(struct uinput_device *udev)
{
	if (!udev->dev)
	{
		udev->dev = input_allocate_device();
	}
	return udev->dev;
}

/* Linux uinput_validate_absbits(): the ranges of the axes @dev has. */
static int uinput_validate_absbits(const struct input_dev *dev)
{
	const struct input_absinfo *abs;
	unsigned int code;

	if (!test_bit(EV_ABS, dev->evbit))
	{
		return 0;
	}
	for (code = 0; code < ABS_CNT; code++)
	{
		if (!test_bit(code, dev->absbit))
		{
			continue;
		}
		if (!dev->absinfo)
		{
			return -EINVAL;
		}
		abs = &dev->absinfo[code];
		if (abs->maximum < abs->minimum ||
		    abs->flat > (int64_t)abs->maximum - abs->minimum ||
		    (code == ABS_MT_SLOT && abs->maximum > 99))
		{
			return -EINVAL;
		}
	}
	return 0;
}

static void uinput_set_name(struct uinput_device *udev, const char *name)
{
	memcpy(udev->name, name, sizeof(udev->name));
	udev->name[sizeof(udev->name) - 1] = '\0';
	udev->dev->name = udev->name;
}

/* The setup from before UI_DEV_SETUP (Linux uinput_setup_device_legacy()). */
static int64_t uinput_setup_legacy(struct uinput_device *udev, const void *buf,
				   size_t count)
{
	struct uinput_user_dev *user __free(kfree) = NULL;
	struct input_dev *dev = uinput_get_dev(udev);
	unsigned int i;
	int ret;

	if (count != sizeof(*user))
	{
		return -EINVAL;
	}
	user = kmalloc(sizeof(*user));
	if (!dev || !user)
	{
		return -ENOMEM;
	}
	if (copy_from_user(user, buf, sizeof(*user)) != 0)
	{
		return -EFAULT;
	}
	if (!user->name[0])
	{
		return -EINVAL;
	}
	if (!dev->absinfo)
	{
		dev->absinfo = kcalloc(ABS_CNT, sizeof(*dev->absinfo));
		if (!dev->absinfo)
		{
			return -ENOMEM;
		}
	}
	uinput_set_name(udev, user->name);
	dev->id = user->id;
	for (i = 0; i < ABS_CNT; i++)
	{
		dev->absinfo[i].maximum = user->absmax[i];
		dev->absinfo[i].minimum = user->absmin[i];
		dev->absinfo[i].fuzz = user->absfuzz[i];
		dev->absinfo[i].flat = user->absflat[i];
	}
	ret = uinput_validate_absbits(dev);
	if (ret)
	{
		return ret;
	}
	udev->state = UIST_SETUP_COMPLETE;
	return (int64_t)count;
}

/* Events of the device it made; before that, what the device is. */
static int64_t uinput_write(struct file *f, const void *buf, size_t count)
{
	struct uinput_device *udev = f->private_data;
	const struct input_event *in = buf;
	struct input_event ev;
	size_t done = 0;
	int64_t ret = 0;

	if (count == 0)
	{
		return 0;
	}
	mutex_lock(&udev->lock);
	if (udev->state != UIST_CREATED)
	{
		ret = uinput_setup_legacy(udev, buf, count);
		mutex_unlock(&udev->lock);
		return ret;
	}
	if (count < sizeof(ev))
	{
		ret = -EINVAL;
	}
	while (ret == 0 && done + sizeof(ev) <= count)
	{
		if (copy_from_user(&ev, in++, sizeof(ev)) != 0)
		{
			ret = -EFAULT;
			break;
		}
		input_event(udev->dev, ev.type, ev.code, ev.value);
		done += sizeof(ev);
		cond_resched();
	}
	mutex_unlock(&udev->lock);
	return done ? (int64_t)done : ret;
}

static int uinput_create_device(struct uinput_device *udev)
{
	int ret;

	if (udev->state != UIST_SETUP_COMPLETE)
	{
		return -EINVAL;
	}
	if (test_bit(EV_ABS, udev->dev->evbit) && !udev->dev->absinfo)
	{
		udev->dev->absinfo = kcalloc(ABS_CNT,
					     sizeof(struct input_absinfo));
		if (!udev->dev->absinfo)
		{
			return -ENOMEM;
		}
	}
	ret = input_register_device(udev->dev);
	if (ret)
	{
		return ret;
	}
	udev->state = UIST_CREATED;
	return 0;
}

static int uinput_dev_setup(struct uinput_device *udev, void *arg)
{
	struct uinput_setup setup;

	if (udev->state == UIST_CREATED)
	{
		return -EINVAL;
	}
	if (copy_from_user(&setup, arg, sizeof(setup)) != 0)
	{
		return -EFAULT;
	}
	if (!setup.name[0])
	{
		return -EINVAL;
	}
	udev->dev->id = setup.id;
	uinput_set_name(udev, setup.name);
	udev->state = UIST_SETUP_COMPLETE;
	return 0;
}

/* uinput_set_bit(): only before the device exists, only in range. */
static int uinput_set_bit(struct uinput_device *udev, unsigned long *bits,
			  uint64_t bit, unsigned int max)
{
	if (udev->state == UIST_CREATED || bit > max)
	{
		return -EINVAL;
	}
	__set_bit((unsigned long)bit, bits);
	return 0;
}

/* udev->lock held. */
static int64_t uinput_do_ioctl(struct uinput_device *udev, uint32_t request,
			       void *arg)
{
	struct input_dev *dev;
	uint64_t bit = (uint64_t)(uintptr_t)arg;
	unsigned int version = UINPUT_VERSION;

	dev = uinput_get_dev(udev);
	if (!dev)
	{
		return -ENOMEM;
	}

	switch (request)
	{
	case UI_GET_VERSION:
		return copy_to_user(arg, &version, sizeof(version)) ? -EFAULT : 0;
	case UI_DEV_CREATE:
		return uinput_create_device(udev);
	case UI_DEV_DESTROY:
		uinput_destroy_device(udev);
		return 0;
	case UI_DEV_SETUP:
		return uinput_dev_setup(udev, arg);
	case UI_SET_EVBIT:
		return uinput_set_bit(udev, dev->evbit, bit, EV_MAX);
	case UI_SET_KEYBIT:
		return uinput_set_bit(udev, dev->keybit, bit, KEY_MAX);
	case UI_SET_RELBIT:
		return uinput_set_bit(udev, dev->relbit, bit, REL_MAX);
	case UI_SET_ABSBIT:
		return uinput_set_bit(udev, dev->absbit, bit, ABS_MAX);
	case UI_SET_MSCBIT:
		return uinput_set_bit(udev, dev->mscbit, bit, MSC_MAX);
	case UI_SET_LEDBIT:
		return uinput_set_bit(udev, dev->ledbit, bit, LED_MAX);
	case UI_SET_SNDBIT:
		return uinput_set_bit(udev, dev->sndbit, bit, SND_MAX);
	case UI_SET_SWBIT:
		return uinput_set_bit(udev, dev->swbit, bit, SW_MAX);
	case UI_SET_PROPBIT:
		return uinput_set_bit(udev, dev->propbit, bit, INPUT_PROP_MAX);
	case UI_SET_PHYS:
	{
		long n;

		if (udev->state == UIST_CREATED)
		{
			return -EINVAL;
		}
		n = strncpy_from_user(udev->phys, arg, sizeof(udev->phys));
		if (n < 0)
		{
			return n;
		}
		udev->phys[sizeof(udev->phys) - 1] = '\0';
		dev->phys = udev->phys;
		return 0;
	}
	default:
		/* Force feedback, UI_ABS_SETUP, UI_GET_SYSNAME: not provided. */
		return -EINVAL;
	}
}

static int64_t uinput_ioctl(struct file *f, uint32_t request, void *arg)
{
	struct uinput_device *udev = f->private_data;
	int64_t ret;

	mutex_lock(&udev->lock);
	ret = uinput_do_ioctl(udev, request, arg);
	mutex_unlock(&udev->lock);
	return ret;
}

static const struct file_operations uinput_fops = {
	.type = FILE_DEVFS,
	.name = "uinput",
	.open = uinput_open,
	.read = uinput_read,
	.write = uinput_write,
	.poll = uinput_poll,
	.ioctl = uinput_ioctl,
	.release = uinput_release,
};

static devfs_node_t uinput_node = {
	.entry = { .name = "uinput", .mode = 0600,
		   .device_id = UINPUT_DEVICE_ID,
		   .rdev = IR0_MKDEV(UINPUT_MISC_MAJOR, UINPUT_MINOR) },
	.file_ops = &uinput_fops,
};

int uinput_init(void)
{
	return devfs_register_node(&uinput_node);
}
