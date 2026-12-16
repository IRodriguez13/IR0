/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: tty_internal.h
 * Description: What the files of the tty class share.
 */

#pragma once

#include <ir0/tty.h>

/* The platform's serial ports, NULL-terminated (tty_drivers_<platform>.c). */
extern struct tty_driver *const tty_drivers[];
extern struct tty_driver serial8250_tty_driver;
extern struct tty_driver pl011_tty_driver;

extern const struct file_operations tty_fops;

/* Boot: add @tty to the terminals a session may control. */
void tty_register(struct tty_struct *tty);
int pty_init(void);

/* An open(2) of @tty by @f may make it the controlling terminal. */
void tty_open_session(const struct file *f, struct tty_struct *tty);
/* TIOCSCTTY, TIOCSPGRP, TIOCGPGRP, TIOCGSID; -ENOTTY for the rest. */
int64_t tty_session_ioctl(struct tty_struct *tty, uint32_t request, void *arg);
/* console_ioctl(2): the VT_* and KD* requests. */
int64_t vt_ioctl(struct tty_struct *tty, uint32_t request, void *arg);
/* A KD_GRAPHICS program owns the screen. */
int vt_is_graphics(void);
