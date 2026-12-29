/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: console.c
 * Description: The virtual console terminals, /dev/tty1 to /dev/tty<N>
 *              (Linux drivers/tty/vt/vt.c con_ops): the keyboard types
 *              into the foreground one, the screen shows it. The first is
 *              the console: the serial ports type into it and the serial
 *              port copies it. Their nodes, /dev/tty0 and /dev/tty.
 */

#include "tty_internal.h"
#include <ir0/atomic.h>
#include <ir0/console_backend.h>
#include <ir0/copy_user.h>
#include <ir0/devfs.h>
#include <ir0/err.h>
#include <ir0/errno.h>
#include <ir0/fcntl.h>
#include <ir0/file.h>
#include <ir0/kbd.h>
#include <ir0/klog.h>
#include <ir0/kmem.h>
#include <ir0/paging.h>
#include <ir0/printk_console.h>
#include <ir0/process.h>
#include <ir0/sched.h>
#include <ir0/signals.h>
#include <ir0/video_console.h>
#include <ir0/kobject.h>
#include <ir0/vt.h>
#include <string.h>

#define CONSOLE_COLOR	0x07U	/* until an escape sequence changes it */
#define CONSOLE_ROWS	25U
#define CONSOLE_COLUMNS	80U
#define CONSOLE_CELL_W	8U
#define CONSOLE_CELL_H	16U
#define SERIAL_BOUNCE	64
#define VT_NAME_SIZE	8	/* "tty63" */
#define VT_DEVICE_ID	0x180U	/* tty1; the next ones follow */
/* Linux show_cons_active()'s limit of consoles listed. */
#define CONS_ACTIVE_MAX	16U

#define CON_TTY_INIT							\
	{								\
		.lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS_OUTER),	\
		.write_lock = MUTEX_INIT,				\
		.ops = &console_tty_ops,				\
		.termios = TTY_TERMIOS_INIT,				\
		.wait = WAIT_QUEUE_HEAD_INIT,				\
	}

static atomic_t userspace_attached;
/* Opens of each console's terminal (Linux tty_port.count). */
static atomic_t vt_opens[VT_NR_CONSOLES];

/* The console of @tty: /dev/tty<n> is console n - 1. */
static unsigned int vc_num(const struct tty_struct *tty)
{
	return IR0_MINOR(tty->dev) - 1U;
}

/*
 * While a program owns the screen (KD_GRAPHICS) only the serial side of
 * the console goes.
 */
static size_t con_write(struct tty_struct *tty, const char *buf, size_t len)
{
	unsigned int console = vc_num(tty);

	if (console == 0 && vt_is_graphics(console))
		console_backend_write_serial(buf, len);
	else if (console == 0)
		console_backend_write(buf, len, CONSOLE_COLOR);
	else if (!vt_is_graphics(console))
		vt_write(console, buf, len, CONSOLE_COLOR);
	return len;
}

static void console_get_winsize(struct tty_struct *tty, struct ir0_winsize *ws)
{
	struct console_geometry geo;
	int rows = console_get_height();
	int columns = console_get_width();
	unsigned int scale;

	(void)tty;
	console_get_geometry(&geo);
	scale = geo.scale ? geo.scale : 1U;
	ws->ws_row = (uint16_t)(rows > 0 ? (unsigned int)rows : CONSOLE_ROWS);
	ws->ws_col = (uint16_t)(columns > 0 ? (unsigned int)columns
					    : CONSOLE_COLUMNS);
	ws->ws_xpixel = (uint16_t)(ws->ws_col *
				   (geo.cell_width ? geo.cell_width
						   : CONSOLE_CELL_W * scale));
	ws->ws_ypixel = (uint16_t)(ws->ws_row *
				   (geo.cell_height ? geo.cell_height
						    : CONSOLE_CELL_H * scale));
}

/*
 * A prompt or a session can end with a modifier held, and its release go
 * to nobody: the next one starts with none.
 */
static void console_input_flushed(struct tty_struct *tty)
{
	static atomic_t tagged;

	(void)tty;
	kbd_reset();
	if (atomic_cmpxchg(&tagged, 0, 1) == 0)
		klog_notice_fmt("TTY", "KBD_STATE_RESYNC (session flush)");
}

/* The next session finds a usable terminal (Linux TTY_DRIVER_RESET_TERMIOS). */
static void console_session_ended(struct tty_struct *tty)
{
	static const struct ir0_termios std = TTY_TERMIOS_INIT;
	unsigned long flags;

	tty_flush_input(tty);
	flags = ir0_spin_lock_irqsave(&tty->lock);
	n_tty_set_termios(tty, &std);
	ir0_spin_unlock_irqrestore(&tty->lock, flags);
}

/* Linux con_install(): the console exists from its first open. */
static int con_open(struct tty_struct *tty)
{
	unsigned int console = vc_num(tty);
	int ret = vt_allocate(console);

	if (ret == 0)
		atomic_add(1, &vt_opens[console]);
	return ret;
}

static void con_close(struct tty_struct *tty)
{
	atomic_sub(1, &vt_opens[vc_num(tty)]);
}

static const struct tty_operations console_tty_ops = {
	.write = con_write,
	.open = con_open,
	.close = con_close,
	.get_winsize = console_get_winsize,
	.input_flushed = console_input_flushed,
	.session_ended = console_session_ended,
	.ioctl = vt_ioctl,
};

struct tty_struct console_tty = CON_TTY_INIT;
/* Consoles 1 and up, allocated and numbered by tty_init(). */
static struct tty_struct *vc_ttys[VT_NR_CONSOLES - 1];

static devfs_node_t dev_console = {
	.entry = { .name = "console", .mode = 0620, .device_id = 3,
		   .rdev = IR0_MKDEV(5, 1), .driver_data = &console_tty },
	.file_ops = &tty_fops,
};

/* The foreground console, whichever it is when opened. */
static devfs_node_t dev_tty0 = {
	.entry = { .name = "tty0", .mode = 0620, .device_id = 46,
		   .rdev = IR0_MKDEV(4, 0) },
	.file_ops = &tty_fops,
};

static devfs_node_t vt_nodes[VT_NR_CONSOLES];
static char vt_names[VT_NR_CONSOLES][VT_NAME_SIZE];

/* The controlling terminal of whoever opens it. */
static devfs_node_t dev_tty = {
	.entry = { .name = "tty", .mode = 0666, .device_id = 4,
		   .rdev = IR0_MKDEV(5, 0) },
	.file_ops = &tty_fops,
};

/*
 * The bare serial port, for test markers that must not show on the console
 * terminal. Bytes go out as they are; nothing comes in.
 */
static int64_t serial_write(struct file *f, const void *buf, size_t count)
{
	char kbuf[SERIAL_BOUNCE];
	size_t done = 0;
	size_t n;

	(void)f;
	while (done < count)
	{
		n = count - done < sizeof(kbuf) ? count - done : sizeof(kbuf);
		if (copy_from_user(kbuf, (const char *)buf + done, n) != 0)
			return done ? (int64_t)done : -EFAULT;
		tty_serial_write(kbuf, n);
		done += n;
		if (signal_pending(process_get_current()))
			break;
		cond_resched();
	}
	return (int64_t)done;
}

static int64_t serial_read(struct file *f, void *buf, size_t count)
{
	(void)f;
	(void)buf;
	(void)count;
	return 0;
}

static const struct file_operations serial_fops = {
	.type = FILE_DEVFS,
	.name = "serial",
	.read = serial_read,
	.write = serial_write,
};

static devfs_node_t dev_serial = {
	.entry = { .name = "serial", .mode = 0220, .device_id = 42 },
	.file_ops = &serial_fops,
};

/*
 * /sys/class/tty/console/active (Linux show_cons_active()): the terminals
 * the kernel console writes to. A console with none is left out;
 * /dev/console's, registered last, comes last.
 */
static ssize_t cons_active_show(struct kobject *kobj, const struct attribute *attr, char *buf)
{
	const char *ttys[CONS_ACTIVE_MAX];
	struct console *con;
	uint32_t devt;
	size_t len = 0;
	size_t n = 0;
	size_t i;

	(void)kobj;
	(void)attr;
	for_each_console(con)
	{
		const char *tty = con->device ? con->device(&devt) : NULL;

		if (tty && n < CONS_ACTIVE_MAX)
			ttys[n++] = tty;
	}
	for (i = 0; i < n && len < SYSFS_ATTR_SIZE; i++)
		len += (size_t)snprintf(buf + len, SYSFS_ATTR_SIZE - len, "%s%c", ttys[i],
					i + 1 < n ? ' ' : '\n');
	return len < SYSFS_ATTR_SIZE ? (ssize_t)len : -EIO;
}

/* /sys/class/tty/tty0/active (Linux show_tty_active()): the foreground console. */
static ssize_t tty0_active_show(struct kobject *kobj, const struct attribute *attr, char *buf)
{
	(void)kobj;
	(void)attr;
	return snprintf(buf, SYSFS_ATTR_SIZE, "tty%u\n", vt_foreground() + 1U);
}

static const struct attribute cons_attr_active = {
	.name = "active", .mode = 0444, .show = cons_active_show,
};
static const struct attribute tty0_attr_active = {
	.name = "active", .mode = 0444, .show = tty0_active_show,
};
static const struct attribute *const cons_attrs[] = { &cons_attr_active, NULL };
static const struct attribute *const tty0_attrs[] = { &tty0_attr_active, NULL };
static const struct attribute_group cons_group = { .attrs = cons_attrs };
static const struct attribute_group tty0_group = { .attrs = tty0_attrs };
static const struct attribute_group *const cons_groups[] = { &cons_group, NULL };
static const struct attribute_group *const tty0_groups[] = { &tty0_group, NULL };

/* /sys/class/tty/<name> of /dev/console, /dev/tty0 and /dev/tty. */
static struct device console_dev = {
	.init_name = "console", .class = &tty_class, .devt = IR0_MKDEV(5, 1),
	.groups = cons_groups,
};
static struct device tty0_dev = {
	.init_name = "tty0", .class = &tty_class, .devt = IR0_MKDEV(4, 0),
	.groups = tty0_groups,
};
static struct device tty_dev = {
	.init_name = "tty", .class = &tty_class, .devt = IR0_MKDEV(5, 0),
};

/* Linux vt.c: a VT switch notifies /sys/class/tty/tty0/active. */
void cons_active_notify(void)
{
	sysfs_notify(&tty0_dev.kobj, NULL, "active");
}

struct tty_struct *vc_tty(unsigned int console)
{
	return console == 0 ? &console_tty : vc_ttys[console - 1];
}

int vt_in_use(unsigned int console)
{
	return console < VT_NR_CONSOLES && vt_allocated(console) &&
	       atomic_read(&vt_opens[console]) > 0;
}

/* /dev/tty<n>, its terminal and its node. */
static int vt_register(unsigned int console)
{
	static const struct tty_struct vc_tty_init = CON_TTY_INIT;
	struct tty_struct *tty;
	devfs_node_t *node = &vt_nodes[console];
	char *name = vt_names[console];
	unsigned int n = console + 1U;
	size_t i = 0;

	if (console != 0)
	{
		tty = kmalloc(sizeof(*tty));
		if (!tty)
			return -ENOMEM;
		*tty = vc_tty_init;
		vc_ttys[console - 1] = tty;
	}
	tty = vc_tty(console);
	tty->dev = IR0_MKDEV(4, n);
	tty_register(tty);
	name[i++] = 't';
	name[i++] = 't';
	name[i++] = 'y';
	if (n >= 10)
		name[i++] = (char)('0' + n / 10U);
	name[i++] = (char)('0' + n % 10U);
	name[i] = '\0';
	node->entry.name = name;
	node->entry.mode = 0620;
	node->entry.device_id = VT_DEVICE_ID + console;
	node->entry.rdev = tty->dev;
	node->entry.driver_data = tty;
	node->file_ops = &tty_fops;
	if (devfs_register_node(node) != 0)
		return -1;
	return device_create(&tty_class, NULL, tty->dev, tty, name) ? 0 : -ENOMEM;
}

int tty_init(void)
{
	devfs_node_t *const nodes[] = {
		&dev_console, &dev_tty, &dev_tty0, &dev_serial,
	};
	struct device *const devs[] = { &tty_dev, &console_dev, &tty0_dev };
	unsigned int console;
	size_t i;
	int ret;

	for (console = 0; console < VT_NR_CONSOLES; console++)
	{
		ret = vt_register(console);
		if (ret != 0)
			return ret;
	}
	for (i = 0; i < sizeof(nodes) / sizeof(nodes[0]); i++)
	{
		ret = devfs_register_node(nodes[i]);
		if (ret != 0)
			return ret;
	}
	for (i = 0; i < sizeof(devs) / sizeof(devs[0]); i++)
	{
		ret = device_register(devs[i]);
		if (ret != 0)
			return ret;
	}
	ret = serial_tty_init();
	if (ret != 0)
		return ret;
	return pty_init();
}

struct file *console_file_open(void)
{
	struct file *f = file_alloc(&tty_fops, &console_tty, O_RDWR,
				    "/dev/console");

	if (IS_ERR(f))
		return NULL;
	f->dev_node = &dev_console;
	/* Its release closes the terminal like any other open. */
	(void)con_open(&console_tty);
	return f;
}

void ir0_console_on_userspace_attach(void)
{
	if (atomic_cmpxchg(&userspace_attached, 0, 1) == 0)
		console_backend_userspace_handoff();
}

int ir0_console_in_userspace(void)
{
	return atomic_read(&userspace_attached);
}
