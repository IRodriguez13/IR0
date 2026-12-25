/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: input.c
 * Description: Input core, Linux drivers/input/input.c model: the device
 *              and handler lists, the per-device key/LED/switch state, event
 *              filtering against the capability bits, and delivery to the
 *              attached handles (only the grabbing one while grabbed); and
 *              each device as inputN of /sys/class/input, with its identity,
 *              capabilities and uevent variables.
 */

#include <ir0/input.h>
#include <ir0/cpu.h>
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/mutex.h>
#include <ir0/spinlock.h>
#include <ir0/timekeeping.h>
#include <string.h>

/* Linux input_register_device(): the soft autorepeat rate. */
#define INPUT_REP_DELAY_MS 250
#define INPUT_REP_PERIOD_MS 33

/* Handlers with deferred work, at most (kbd, mousedev, evdev today). */
#define INPUT_DEFERRED_MAX 4
/* "input" and the decimal digits of an unsigned long. */
#define INPUT_NAME_MAX 32

#define INPUT_CAP(_name, _var, _type, _field, _max, _alias, _min)                       \
	{                                                                               \
		.var = _var, .type = _type, .offset = offsetof(struct input_dev, _field),  \
		.max = _max, .alias = _alias, .alias_min = _min,                           \
		.attr = { .name = _name, .mode = 0444, .show = input_cap_show },          \
	}
#define INPUT_ID_ATTR(_field)                                                         \
	static const struct attribute input_id_##_field = {                           \
		.name = #_field, .mode = 0444, .show = input_id_show,                  \
	}

/*
 * One capability bitmap: capabilities/<name> in sysfs, <var>= in the
 * uevent when the device has events of @type, <alias> in the modalias.
 */
struct input_cap
{
	const char *var;
	unsigned int type;
	size_t offset;
	unsigned int max;
	char alias;
	unsigned int alias_min;
	struct attribute attr;
};

/*
 * Guards the device and handler lists, every device's handle list, grab,
 * state bitmaps and pending count, and event delivery. Handlers run under
 * it with interrupts masked.
 */
static ir0_spinlock_t input_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS_OUTER);
static struct input_dev *input_dev_list;
static struct input_handler *input_handler_list;
/*
 * One registration at a time (Linux input_mutex): connect() and
 * disconnect() may sleep, and walk lists that only this lock changes.
 */
static DEFINE_MUTEX(input_mutex);

/* The N of the next inputN (Linux input_no); under input_mutex. */
static unsigned long input_no;

static struct input_dev *to_input_dev(struct device *dev)
{
	return (struct input_dev *)((char *)dev - offsetof(struct input_dev, dev));
}

static struct input_dev *kobj_to_input(struct kobject *kobj)
{
	return to_input_dev(kobj_to_dev(kobj));
}

static size_t room(size_t size, size_t len)
{
	return len < size ? size - len : 0;
}

/*
 * Linux input_print_bitmap(): the words of @bitmap in hex from the top,
 * space-separated, the empty ones above the first set left out; "0" when
 * none is set.
 */
static size_t input_print_bitmap(char *buf, size_t size, const unsigned long *bitmap,
				 unsigned int max)
{
	size_t len = 0;
	int i;

	for (i = (int)BITS_TO_LONGS(max) - 1; i >= 0; i--)
	{
		if (!len && !bitmap[i])
			continue;
		len += (size_t)snprintf(buf + len, room(size, len), len ? " %lx" : "%lx", bitmap[i]);
	}
	if (!len)
		len = (size_t)snprintf(buf, size, "0");
	return len;
}

static ssize_t input_cap_show(struct kobject *kobj, const struct attribute *attr, char *buf)
{
	const struct input_cap *cap =
		(const struct input_cap *)((const char *)attr - offsetof(struct input_cap, attr));
	const struct input_dev *dev = kobj_to_input(kobj);
	size_t len;

	len = input_print_bitmap(buf, SYSFS_ATTR_SIZE,
				 (const unsigned long *)((const char *)dev + cap->offset), cap->max);
	len += (size_t)snprintf(buf + len, room(SYSFS_ATTR_SIZE, len), "\n");
	return len < SYSFS_ATTR_SIZE ? (ssize_t)len : -EIO;
}

/* In the order of Linux's uevent variables and modalias. */
static const struct input_cap input_caps[] = {
	INPUT_CAP("ev", "EV", EV_SYN, evbit, EV_MAX, 'e', 0),
	INPUT_CAP("key", "KEY", EV_KEY, keybit, KEY_MAX, 'k', KEY_MIN_INTERESTING),
	INPUT_CAP("rel", "REL", EV_REL, relbit, REL_MAX, 'r', 0),
	INPUT_CAP("abs", "ABS", EV_ABS, absbit, ABS_MAX, 'a', 0),
	INPUT_CAP("msc", "MSC", EV_MSC, mscbit, MSC_MAX, 'm', 0),
	INPUT_CAP("led", "LED", EV_LED, ledbit, LED_MAX, 'l', 0),
	INPUT_CAP("snd", "SND", EV_SND, sndbit, SND_MAX, 's', 0),
	INPUT_CAP("ff", "FF", EV_FF, ffbit, FF_MAX, 'f', 0),
	INPUT_CAP("sw", "SW", EV_SW, swbit, SW_MAX, 'w', 0),
};

/*
 * Linux input_print_modalias(): "input:b<bus>v<vendor>p<product>e<version>-"
 * and, for each bitmap, its letter and every set code in hex and a comma.
 */
static size_t input_print_modalias(char *buf, size_t size, const struct input_dev *dev)
{
	size_t len;
	size_t c;
	unsigned int i;

	len = (size_t)snprintf(buf, size, "input:b%04Xv%04Xp%04Xe%04X-", dev->id.bustype,
			       dev->id.vendor, dev->id.product, dev->id.version);
	for (c = 0; c < sizeof(input_caps) / sizeof(input_caps[0]); c++)
	{
		const struct input_cap *cap = &input_caps[c];
		const unsigned long *bits =
			(const unsigned long *)((const char *)dev + cap->offset);

		len += (size_t)snprintf(buf + len, room(size, len), "%c", cap->alias);
		for (i = cap->alias_min; i < cap->max; i++)
		{
			if (test_bit(i, bits))
				len += (size_t)snprintf(buf + len, room(size, len), "%X,", i);
		}
	}
	return len;
}

static ssize_t input_string_show(struct kobject *kobj, const struct attribute *attr, char *buf)
{
	const struct input_dev *dev = kobj_to_input(kobj);
	const char *text;

	if (strcmp(attr->name, "name") == 0)
		text = dev->name;
	else if (strcmp(attr->name, "phys") == 0)
		text = dev->phys;
	else
		text = dev->uniq;
	return snprintf(buf, SYSFS_ATTR_SIZE, "%s\n", text ? text : "");
}

static ssize_t input_modalias_show(struct kobject *kobj, const struct attribute *attr, char *buf)
{
	size_t len = input_print_modalias(buf, SYSFS_ATTR_SIZE, kobj_to_input(kobj));

	(void)attr;
	len += (size_t)snprintf(buf + len, room(SYSFS_ATTR_SIZE, len), "\n");
	return len < SYSFS_ATTR_SIZE ? (ssize_t)len : -EIO;
}

static ssize_t input_properties_show(struct kobject *kobj, const struct attribute *attr,
				     char *buf)
{
	size_t len = input_print_bitmap(buf, SYSFS_ATTR_SIZE, kobj_to_input(kobj)->propbit,
					INPUT_PROP_MAX);

	(void)attr;
	len += (size_t)snprintf(buf + len, room(SYSFS_ATTR_SIZE, len), "\n");
	return len < SYSFS_ATTR_SIZE ? (ssize_t)len : -EIO;
}

static ssize_t input_id_show(struct kobject *kobj, const struct attribute *attr, char *buf)
{
	const struct input_dev *dev = kobj_to_input(kobj);
	unsigned int value;

	if (strcmp(attr->name, "bustype") == 0)
		value = dev->id.bustype;
	else if (strcmp(attr->name, "vendor") == 0)
		value = dev->id.vendor;
	else if (strcmp(attr->name, "product") == 0)
		value = dev->id.product;
	else
		value = dev->id.version;
	return snprintf(buf, SYSFS_ATTR_SIZE, "%04x\n", value);
}

static const struct attribute input_attr_name = {
	.name = "name", .mode = 0444, .show = input_string_show,
};
static const struct attribute input_attr_phys = {
	.name = "phys", .mode = 0444, .show = input_string_show,
};
static const struct attribute input_attr_uniq = {
	.name = "uniq", .mode = 0444, .show = input_string_show,
};
static const struct attribute input_attr_modalias = {
	.name = "modalias", .mode = 0444, .show = input_modalias_show,
};
static const struct attribute input_attr_properties = {
	.name = "properties", .mode = 0444, .show = input_properties_show,
};
INPUT_ID_ATTR(bustype);
INPUT_ID_ATTR(vendor);
INPUT_ID_ATTR(product);
INPUT_ID_ATTR(version);

static const struct attribute *const input_dev_attrs[] = {
	&input_attr_name, &input_attr_phys, &input_attr_uniq, &input_attr_modalias,
	&input_attr_properties, NULL,
};
static const struct attribute *const input_id_attrs[] = {
	&input_id_bustype, &input_id_vendor, &input_id_product, &input_id_version, NULL,
};
static const struct attribute *const input_cap_attrs[] = {
	&input_caps[0].attr, &input_caps[1].attr, &input_caps[2].attr, &input_caps[3].attr,
	&input_caps[4].attr, &input_caps[5].attr, &input_caps[6].attr, &input_caps[7].attr,
	&input_caps[8].attr, NULL,
};
static const struct attribute_group input_dev_group = { .attrs = input_dev_attrs };
static const struct attribute_group input_id_group = { .name = "id", .attrs = input_id_attrs };
static const struct attribute_group input_cap_group = {
	.name = "capabilities", .attrs = input_cap_attrs,
};
static const struct attribute_group *const input_dev_groups[] = {
	&input_dev_group, &input_id_group, &input_cap_group, NULL,
};

/*
 * Linux input_dev_uevent(): PRODUCT, NAME, PHYS, UNIQ, PROP, the bitmaps
 * of the event types the device has, and MODALIAS. A handler's node
 * (eventN) has a dev number and no variables of its own.
 */
static ssize_t input_dev_uevent(struct device *device, char *buf, size_t size)
{
	const struct input_dev *dev;
	size_t len;
	size_t c;

	if (device->devt)
		return 0;
	dev = to_input_dev(device);
	len = (size_t)snprintf(buf, size, "PRODUCT=%x/%x/%x/%x\n", dev->id.bustype,
			       dev->id.vendor, dev->id.product, dev->id.version);
	if (dev->name)
		len += (size_t)snprintf(buf + len, room(size, len), "NAME=\"%s\"\n", dev->name);
	if (dev->phys)
		len += (size_t)snprintf(buf + len, room(size, len), "PHYS=\"%s\"\n", dev->phys);
	if (dev->uniq)
		len += (size_t)snprintf(buf + len, room(size, len), "UNIQ=\"%s\"\n", dev->uniq);
	len += (size_t)snprintf(buf + len, room(size, len), "PROP=");
	len += input_print_bitmap(buf + len, room(size, len), dev->propbit, INPUT_PROP_MAX);
	for (c = 0; c < sizeof(input_caps) / sizeof(input_caps[0]); c++)
	{
		const struct input_cap *cap = &input_caps[c];

		if (!test_bit(cap->type, dev->evbit))
			continue;
		len += (size_t)snprintf(buf + len, room(size, len), "\n%s=", cap->var);
		len += input_print_bitmap(buf + len, room(size, len),
					  (const unsigned long *)((const char *)dev + cap->offset),
					  cap->max);
	}
	len += (size_t)snprintf(buf + len, room(size, len), "\nMODALIAS=");
	len += input_print_modalias(buf + len, room(size, len), dev);
	len += (size_t)snprintf(buf + len, room(size, len), "\n");
	return len < size ? (ssize_t)len : -ENOMEM;
}

struct class input_class = { .name = "input", .dev_uevent = input_dev_uevent };

struct input_dev *input_allocate_device(void)
{
	return kmalloc(sizeof(struct input_dev));
}

void input_set_capability(struct input_dev *dev, unsigned int type,
			  unsigned int code)
{
	unsigned long *bits = NULL;
	unsigned int max = 0;

	switch (type)
	{
	case EV_KEY:
		bits = dev->keybit;
		max = KEY_MAX;
		break;
	case EV_REL:
		bits = dev->relbit;
		max = REL_MAX;
		break;
	case EV_ABS:
		bits = dev->absbit;
		max = ABS_MAX;
		break;
	case EV_MSC:
		bits = dev->mscbit;
		max = MSC_MAX;
		break;
	case EV_SW:
		bits = dev->swbit;
		max = SW_MAX;
		break;
	case EV_LED:
		bits = dev->ledbit;
		max = LED_MAX;
		break;
	case EV_SND:
		bits = dev->sndbit;
		max = SND_MAX;
		break;
	case EV_FF:
		bits = dev->ffbit;
		max = FF_MAX;
		break;
	case EV_REP:
	case EV_PWR:
		break;
	default:
		return;
	}
	if (bits && code > max)
		return;
	__set_bit(type, dev->evbit);
	if (bits)
		__set_bit(code, bits);
}

void input_set_abs_params(struct input_dev *dev, unsigned int axis, int min,
			  int max, int fuzz, int flat)
{
	if (axis > ABS_MAX)
		return;
	if (!dev->absinfo)
		dev->absinfo = kcalloc(ABS_CNT, sizeof(*dev->absinfo));
	if (!dev->absinfo)
		return;
	dev->absinfo[axis].minimum = min;
	dev->absinfo[axis].maximum = max;
	dev->absinfo[axis].fuzz = fuzz;
	dev->absinfo[axis].flat = flat;
	input_set_capability(dev, EV_ABS, axis);
}

void input_abs_set_res(struct input_dev *dev, unsigned int axis, int res)
{
	if (axis <= ABS_MAX && dev->absinfo)
		dev->absinfo[axis].resolution = res;
}

void input_free_device(struct input_dev *dev)
{
	if (!dev || dev->registered)
	{
		return;
	}
	kfree(dev->absinfo);
	kfree(dev);
}

static int is_event_supported(unsigned int code, const unsigned long *bits,
			      unsigned int max)
{
	return code <= max && test_bit(code, bits);
}

/* Flip @code in @state when @value differs from it; 1 if it changed. */
static int change_state(unsigned long *state, unsigned int code, int value)
{
	if ((test_bit(code, state) != 0) == (value != 0))
	{
		return 0;
	}
	if (value)
	{
		__set_bit(code, state);
	}
	else
	{
		__clear_bit(code, state);
	}
	return 1;
}

/*
 * input_get_disposition(): pass the event to the handlers only when the
 * device declares it and it changes something. Autorepeat (value 2) of a
 * key bypasses the state.
 */
static int event_passes(struct input_dev *dev, unsigned int type,
			unsigned int code, int value)
{
	switch (type)
	{
	case EV_SYN:
		return 1;
	case EV_KEY:
		if (!is_event_supported(code, dev->keybit, KEY_MAX))
		{
			return 0;
		}
		if (value == 2)
		{
			return 1;
		}
		return change_state(dev->key, code, value);
	case EV_REL:
		return is_event_supported(code, dev->relbit, REL_MAX) &&
		       value != 0;
	case EV_ABS:
		if (!dev->absinfo || !is_event_supported(code, dev->absbit,
							 ABS_MAX))
		{
			return 0;
		}
		if (dev->absinfo[code].value == value)
		{
			return 0;
		}
		dev->absinfo[code].value = value;
		return 1;
	case EV_MSC:
		return is_event_supported(code, dev->mscbit, MSC_MAX);
	case EV_LED:
		return is_event_supported(code, dev->ledbit, LED_MAX) &&
		       change_state(dev->led, code, value);
	case EV_SND:
		return is_event_supported(code, dev->sndbit, SND_MAX) &&
		       change_state(dev->snd, code, value);
	case EV_SW:
		return is_event_supported(code, dev->swbit, SW_MAX) &&
		       change_state(dev->sw, code, value);
	case EV_REP:
		if (code > REP_MAX || value < 0 || dev->rep[code] == value)
		{
			return 0;
		}
		dev->rep[code] = value;
		return 1;
	default:
		return 0;
	}
}

/* Caller holds input_lock. */
static void pass_event(struct input_handle *h, unsigned int type,
		       unsigned int code, int value)
{
	h->handler->event(h, type, code, value);
	if (h->handler->deferred)
	{
		h->handler->deferred_pending = 1;
	}
}

/* Linux input_start_autorepeat(): @code repeats after the delay. */
static void start_autorepeat(struct input_dev *dev, unsigned int code)
{
	if (dev->rep[REP_DELAY] <= 0 || dev->rep[REP_PERIOD] <= 0)
	{
		return;
	}
	dev->repeat_key = code;
	mod_timer(&dev->timer, ktime_get_ns() + (uint64_t)dev->rep[REP_DELAY] * 1000000ULL);
}

/* Caller holds input_lock. */
static void handle_event(struct input_dev *dev, unsigned int type,
			 unsigned int code, int value)
{
	struct input_handle *h;

	if (!event_passes(dev, type, code, value))
	{
		return;
	}
	/* Linux input_pass_values(): a press starts the repeat, any key stops it. */
	if (type == EV_KEY && value != 2 && dev->timer.function)
	{
		if (value)
		{
			start_autorepeat(dev, code);
		}
		else
		{
			del_timer(&dev->timer);
		}
	}
	if (type == EV_SYN && code == SYN_REPORT)
	{
		/* A report with nothing before it is not passed on. */
		if (dev->pending == 0)
		{
			return;
		}
		dev->pending = 0;
	}
	else if (type != EV_SYN)
	{
		dev->pending++;
	}

	if (dev->grab)
	{
		pass_event(dev->grab, type, code, value);
		return;
	}
	for (h = dev->h_list; h; h = h->d_next)
	{
		pass_event(h, type, code, value);
	}
}

/*
 * Caller holds input_lock: collect the handlers whose deferred work is
 * due. Handlers are never unregistered, so the pointers outlive the lock.
 */
static size_t take_deferred(struct input_handler **run)
{
	struct input_handler *handler;
	size_t n = 0;

	for (handler = input_handler_list; handler; handler = handler->next)
	{
		if (!handler->deferred_pending || n == INPUT_DEFERRED_MAX)
		{
			continue;
		}
		handler->deferred_pending = 0;
		run[n++] = handler;
	}
	return n;
}

/* No input lock held: the deferred work may take outer locks. */
static void run_deferred(struct input_handler **run, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++)
	{
		run[i]->deferred(run[i]);
	}
}

/* Linux input_repeat_key(): the held key again, every period. */
static void repeat_key(struct timer_list *timer)
{
	struct input_dev *dev = from_timer(dev, timer, timer);
	struct input_handler *run[INPUT_DEFERRED_MAX];
	unsigned long flags;
	size_t n;

	flags = ir0_spin_lock_irqsave(&input_lock);
	if (dev->registered && test_bit(dev->repeat_key, dev->key) &&
	    is_event_supported(dev->repeat_key, dev->keybit, KEY_MAX))
	{
		handle_event(dev, EV_KEY, dev->repeat_key, 2);
		handle_event(dev, EV_SYN, SYN_REPORT, 1);
		if (dev->rep[REP_PERIOD] > 0)
		{
			mod_timer(&dev->timer, ktime_get_ns() +
				  (uint64_t)dev->rep[REP_PERIOD] * 1000000ULL);
		}
	}
	n = take_deferred(run);
	ir0_spin_unlock_irqrestore(&input_lock, flags);
	run_deferred(run, n);
}

void input_event(struct input_dev *dev, unsigned int type,
		 unsigned int code, int value)
{
	struct input_handler *run[INPUT_DEFERRED_MAX];
	unsigned long flags;
	size_t n;

	if (!dev || type > EV_MAX || !test_bit(type, dev->evbit))
	{
		return;
	}
	flags = ir0_spin_lock_irqsave(&input_lock);
	if (dev->registered)
	{
		handle_event(dev, type, code, value);
	}
	n = take_deferred(run);
	ir0_spin_unlock_irqrestore(&input_lock, flags);
	run_deferred(run, n);
}

void input_inject_event(struct input_handle *handle, unsigned int type,
			unsigned int code, int value)
{
	struct input_handler *run[INPUT_DEFERRED_MAX];
	struct input_dev *dev;
	unsigned long flags;
	size_t n;

	if (!handle || type > EV_MAX)
	{
		return;
	}
	flags = ir0_spin_lock_irqsave(&input_lock);
	dev = handle->dev;
	if (dev && dev->registered && test_bit(type, dev->evbit) &&
	    (!dev->grab || dev->grab == handle))
	{
		handle_event(dev, type, code, value);
	}
	n = take_deferred(run);
	ir0_spin_unlock_irqrestore(&input_lock, flags);
	run_deferred(run, n);
}

int input_handle_locked(struct input_handle *handle,
			void (*fn)(struct input_dev *dev, void *arg), void *arg)
{
	unsigned long flags;
	int ret = -ENODEV;

	if (!handle || !fn)
	{
		return -EINVAL;
	}
	flags = ir0_spin_lock_irqsave(&input_lock);
	if (handle->dev && handle->dev->registered)
	{
		fn(handle->dev, arg);
		ret = 0;
	}
	ir0_spin_unlock_irqrestore(&input_lock, flags);
	return ret;
}

int input_register_handle(struct input_handle *handle)
{
	unsigned long flags;

	if (!handle || !handle->dev || !handle->handler ||
	    !handle->handler->event)
	{
		return -EINVAL;
	}
	flags = ir0_spin_lock_irqsave(&input_lock);
	handle->d_next = handle->dev->h_list;
	handle->dev->h_list = handle;
	ir0_spin_unlock_irqrestore(&input_lock, flags);
	return 0;
}

void input_unregister_handle(struct input_handle *handle)
{
	struct input_handle **pp;
	unsigned long flags;

	if (!handle)
	{
		return;
	}
	flags = ir0_spin_lock_irqsave(&input_lock);
	if (handle->dev)
	{
		if (handle->dev->grab == handle)
		{
			handle->dev->grab = NULL;
		}
		for (pp = &handle->dev->h_list; *pp; pp = &(*pp)->d_next)
		{
			if (*pp == handle)
			{
				*pp = handle->d_next;
				break;
			}
		}
		/* Later calls through the handle see no device. */
		handle->dev = NULL;
	}
	ir0_spin_unlock_irqrestore(&input_lock, flags);
}

int input_grab_device(struct input_handle *handle)
{
	unsigned long flags;
	int ret = 0;

	if (!handle)
	{
		return -EINVAL;
	}
	flags = ir0_spin_lock_irqsave(&input_lock);
	if (!handle->dev)
	{
		ret = -ENODEV;
	}
	else if (handle->dev->grab)
	{
		ret = -EBUSY;
	}
	else
	{
		handle->dev->grab = handle;
	}
	ir0_spin_unlock_irqrestore(&input_lock, flags);
	return ret;
}

void input_release_device(struct input_handle *handle)
{
	unsigned long flags;

	if (!handle)
	{
		return;
	}
	flags = ir0_spin_lock_irqsave(&input_lock);
	if (handle->dev && handle->dev->grab == handle)
	{
		handle->dev->grab = NULL;
	}
	ir0_spin_unlock_irqrestore(&input_lock, flags);
}

/*
 * Registration runs in process context (boot or a uinput ioctl), never
 * from an interrupt; connect() may allocate, so it runs unlocked. The
 * device is in sysfs before its handlers make their nodes below it.
 */
int input_register_device(struct input_dev *dev)
{
	struct input_handler *handler;
	char name[INPUT_NAME_MAX];
	unsigned long flags;
	int ret;

	if (!dev || !dev->name || dev->registered)
	{
		return -EINVAL;
	}
	/* Every device can report a sync; none reports KEY_RESERVED. */
	__set_bit(EV_SYN, dev->evbit);
	__clear_bit(KEY_RESERVED, dev->keybit);
	/* Linux input_register_device(): a repeating device that set no rate. */
	if (test_bit(EV_REP, dev->evbit) && !dev->rep[REP_DELAY] && !dev->rep[REP_PERIOD])
	{
		timer_setup(&dev->timer, repeat_key);
		dev->rep[REP_DELAY] = INPUT_REP_DELAY_MS;
		dev->rep[REP_PERIOD] = INPUT_REP_PERIOD_MS;
	}

	mutex_lock(&input_mutex);
	snprintf(name, sizeof(name), "input%lu", input_no++);
	dev->dev.init_name = name;
	dev->dev.class = &input_class;
	dev->dev.groups = input_dev_groups;
	ret = device_register(&dev->dev);
	/* The kobject keeps its own copy of the name. */
	dev->dev.init_name = NULL;
	if (ret)
	{
		mutex_unlock(&input_mutex);
		return ret;
	}
	flags = ir0_spin_lock_irqsave(&input_lock);
	dev->registered = 1;
	dev->next = input_dev_list;
	input_dev_list = dev;
	ir0_spin_unlock_irqrestore(&input_lock, flags);

	for (handler = input_handler_list; handler; handler = handler->next)
	{
		(void)handler->connect(handler, dev);
	}
	mutex_unlock(&input_mutex);
	return 0;
}

void input_unregister_device(struct input_dev *dev)
{
	struct input_dev **pp;
	unsigned long flags;

	if (!dev || !dev->registered)
	{
		return;
	}
	mutex_lock(&input_mutex);
	flags = ir0_spin_lock_irqsave(&input_lock);
	dev->registered = 0;
	dev->grab = NULL;
	for (pp = &input_dev_list; *pp; pp = &(*pp)->next)
	{
		if (*pp == dev)
		{
			*pp = dev->next;
			break;
		}
	}
	ir0_spin_unlock_irqrestore(&input_lock, flags);
	del_timer_sync(&dev->timer);

	/* disconnect() unregisters its handle, which pops the list head. */
	while (dev->h_list)
	{
		struct input_handle *h = dev->h_list;

		h->handler->disconnect(h);
		if (dev->h_list == h)
		{
			input_unregister_handle(h);
		}
	}
	device_unregister(&dev->dev);
	mutex_unlock(&input_mutex);
	kfree(dev->absinfo);
	kfree(dev);
}

int input_register_handler(struct input_handler *handler)
{
	struct input_dev *dev;
	unsigned long flags;

	if (!handler || !handler->event || !handler->connect ||
	    !handler->disconnect)
	{
		return -EINVAL;
	}
	mutex_lock(&input_mutex);
	flags = ir0_spin_lock_irqsave(&input_lock);
	handler->deferred_pending = 0;
	handler->next = input_handler_list;
	input_handler_list = handler;
	ir0_spin_unlock_irqrestore(&input_lock, flags);

	for (dev = input_dev_list; dev; dev = dev->next)
	{
		(void)handler->connect(handler, dev);
	}
	mutex_unlock(&input_mutex);
	return 0;
}
