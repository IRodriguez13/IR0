/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: tty.h
 * Description: Terminals (Linux struct tty_struct): the console and the pty
 *              slaves are the same class, with one line discipline, one set
 *              of ioctls and one kind of open file. Serial ports copy what
 *              the console shows and type into it.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <ir0/console.h>
#include <ir0/mutex.h>
#include <ir0/spinlock.h>
#include <ir0/types.h>
#include <ir0/wait.h>

#define N_TTY_BUF_SIZE	4096U	/* a power of two */
/* Bytes of output processed under the tty lock at a time. */
#define TTY_OUTPUT_CHUNK 64U

struct file;
struct process;
struct tty_struct;

/*
 * What a terminal does its own way. Every op but write is optional.
 * write, write_room, flush_output and get_winsize run with tty->lock held
 * and interrupts masked; the others in process context, without it.
 */
struct tty_operations
{
	/* Takes bytes already processed; returns how many had room. */
	size_t (*write)(struct tty_struct *tty, const char *buf, size_t len);
	size_t (*write_room)(struct tty_struct *tty);
	void (*flush_output)(struct tty_struct *tty);
	/* The size while nobody set one. */
	void (*get_winsize)(struct tty_struct *tty, struct ir0_winsize *ws);
	/* Pending input was dropped (TCFLSH, TCSETSF, end of the session). */
	void (*input_flushed)(struct tty_struct *tty);
	/* The leader of the session it belonged to exited. */
	void (*session_ended)(struct tty_struct *tty);
	int (*open)(struct tty_struct *tty);
	void (*close)(struct tty_struct *tty);
	/* Requests the tty class does not know; -ENOTTY when neither does it. */
	int64_t (*ioctl)(struct tty_struct *tty, uint32_t request, void *arg);
};

/*
 * Input of the line discipline (Linux struct n_tty_data). The indexes grow
 * without wrapping. Bytes before canon_head belong to complete lines, whose
 * last byte has its bit in read_flags; a '\0' there is a VEOF, which ends
 * the line and is not part of it.
 */
struct n_tty_data
{
	size_t read_tail;
	size_t canon_head;
	size_t read_head;
	uint8_t read_flags[N_TTY_BUF_SIZE / 8];
	char read_buf[N_TTY_BUF_SIZE];
};

struct tty_struct
{
	/*
	 * Guards everything below but write_lock. Taken by the receive
	 * interrupt; signals and wakeups of other tasks happen outside.
	 */
	ir0_spinlock_t lock;
	struct mutex write_lock;	/* one write(2) at a time */
	const struct tty_operations *ops;
	struct tty_struct *next;	/* all terminals, since boot */
	dev_t dev;			/* /proc/<pid>/stat tty_nr */
	int hung_up;			/* the other side left for good */
	struct ir0_termios termios;
	struct ir0_winsize winsize;
	pid_t session;			/* whose controlling terminal it is */
	pid_t pgrp;			/* its foreground process group */
	struct n_tty_data ldata;
	/*
	 * Readers, writers and pollers (Linux read_wait and write_wait): a
	 * pty master sleeps here too.
	 */
	wait_queue_head_t wait;
};

/* Linux tty_std_termios. */
#define TTY_TERMIOS_INIT						\
	{								\
		.c_iflag = IR0_CONSOLE_IFLAG_DEFAULT,			\
		.c_oflag = IR0_CONSOLE_OFLAG_DEFAULT,			\
		.c_cflag = IR0_CONSOLE_CFLAG_DEFAULT,			\
		.c_lflag = IR0_CONSOLE_LFLAG_DEFAULT,			\
		.c_cc = {						\
			[IR0_CC_VINTR] = 3, [IR0_CC_VQUIT] = 28,	\
			[IR0_CC_VERASE] = 127, [IR0_CC_VEOF] = 4,	\
			[IR0_CC_VMIN] = 1,				\
		},							\
	}

/* The console, /dev/console and /dev/tty1: the serial ports type into it. */
extern struct tty_struct console_tty;

/* Boot: the console, the ptys and their nodes. */
int tty_init(void);

/*
 * The line discipline (drivers/tty/n_tty.c). All with tty->lock held.
 *
 * n_tty_receive_char(): one byte typed or sent by the other side. 0 when it
 * was taken, or dropped as the termios says, -ENOSPC when there is no room
 * yet. *@sig is the signal it stands for, or 0.
 */
int n_tty_receive_char(struct tty_struct *tty, char c, int *sig);
/*
 * Output processing (OPOST, ONLCR) of @len bytes up to the first NL, and
 * out. Returns how many bytes were consumed: 0 when there is no room.
 */
size_t n_tty_output(struct tty_struct *tty, const char *buf, size_t len);
/*
 * Copy up to @count bytes of input: raw bytes, or at most one line, with
 * *@end set when that finished it. 0 is a VEOF on an empty line, -EAGAIN no
 * input.
 */
int64_t n_tty_copy_input(struct tty_struct *tty, char *buf, size_t count,
			 int *end);
/* Bytes read(2) could take now (TIOCINQ). */
size_t n_tty_readable(const struct tty_struct *tty);
/* There is input: a line or a VEOF, or at least @min raw bytes. */
int n_tty_input_available(const struct tty_struct *tty, size_t min);
/* n_tty_receive_char() takes another byte, whichever it is. */
int n_tty_has_room(const struct tty_struct *tty);
void n_tty_flush_input(struct tty_struct *tty);
void n_tty_set_termios(struct tty_struct *tty, const struct ir0_termios *new);

/*
 * Bytes received from the keyboard, a serial port or a pty master: they
 * echo, signal and wake readers. Returns how many had room. Safe from
 * interrupt context; never schedules.
 */
size_t tty_receive_buf(struct tty_struct *tty, const char *buf, size_t len);
/* Kernel text for a terminal; stops when it has no room. */
size_t tty_kernel_write(struct tty_struct *tty, const char *buf, size_t len);
/* Drop the input nobody read. */
void tty_flush_input(struct tty_struct *tty);
/* The other side left: readers get end of file, writers EIO. */
void tty_hangup(struct tty_struct *tty);

/* An open file of @tty (the pty master forwards what it does not know). */
int64_t tty_ioctl_common(struct tty_struct *tty, uint32_t request, void *arg);
/* An open /dev/console that needs no /dev, or NULL without memory. */
struct file *console_file_open(void);

/* The controlling terminal of session @sid, or NULL. */
struct tty_struct *tty_of_session(pid_t sid);
/*
 * /proc/<pid>/stat of a task of session @sid: the number of its terminal
 * and that one's foreground group; 0 and -1 without one.
 */
void tty_session_info(pid_t sid, uint32_t *tty_nr, int32_t *tpgid);
/* @task exits: its session or its process group may leave a terminal. */
void tty_task_exit(struct process *task);

/* A serial port under the console, with one path for every driver. */
struct tty_driver
{
	const char *name;	/* "ttyS", "ttyAMA" */
	unsigned int major;	/* of its first port's node: 4, 204 */
	unsigned int minor_start;	/* 64 */
	/* Bytes as given: the line discipline already added the CRs. */
	void (*write)(const char *buf, size_t len);
	struct tty_driver *next;
};

/* -EINVAL without a name or write. */
int tty_register_driver(struct tty_driver *drv);
/* Boot: register the platform's table. */
int tty_register_drivers(void);
/* Send bytes to the first port, if there is one. */
void tty_serial_write(const char *buf, size_t len);
/*
 * Bytes the first port received: to its terminal while it is open, else
 * to the console. Safe from interrupt context.
 */
void tty_serial_receive(const char *buf, size_t len);
/* The first port's terminal, "ttyS0", and its number in *@devt; NULL: none. */
const char *tty_serial_device(uint32_t *devt);
