/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: tty_internal.h
 * Description: What the files of the tty class share.
 */

#pragma once

#include <ir0/device.h>
#include <ir0/tty.h>

/* The platform's serial ports, NULL-terminated (tty_drivers_<platform>.c). */
extern struct tty_driver *const tty_drivers[];
extern struct tty_driver serial8250_tty_driver;
extern struct tty_driver pl011_tty_driver;

extern const struct file_operations tty_fops;
/* /sys/class/tty: every terminal with a node in /dev (Linux tty_class). */
extern struct class tty_class;

/* Boot: add @tty to the terminals a session may control. */
void tty_register(struct tty_struct *tty);
int pty_init(void);
/* The first registered serial port, or NULL. */
struct tty_driver *tty_serial_driver(void);
/* Boot: the first port's terminal and its node, if there is a port. */
int serial_tty_init(void);

/* An open(2) of @tty by @f may make it the controlling terminal. */
void tty_open_session(const struct file *f, struct tty_struct *tty);
/* TIOCSCTTY, TIOCSPGRP, TIOCGPGRP, TIOCGSID; -ENOTTY for the rest. */
int64_t tty_session_ioctl(struct tty_struct *tty, uint32_t request, void *arg);
/* console_ioctl(2): the VT_* and KD* requests. */
int64_t vt_ioctl(struct tty_struct *tty, uint32_t request, void *arg);
/* A KD_GRAPHICS program owns @console's screen. */
int vt_is_graphics(unsigned int console);
/*
 * Make allocated @console the foreground one (Linux set_console()): a
 * VT_PROCESS owner of the current one is asked first, and a KD_GRAPHICS
 * one under VT_AUTO keeps the screen. Safe from interrupt context.
 */
void set_console(unsigned int console);

/* The terminal of @console, below VT_NR_CONSOLES (/dev/tty<console + 1>). */
struct tty_struct *vc_tty(unsigned int console);
/* Linux VT_IS_IN_USE(): allocated and open. */
int vt_in_use(unsigned int console);
/* sysfs_notify() of /sys/class/tty/tty0/active after a VT switch. */
void cons_active_notify(void);
