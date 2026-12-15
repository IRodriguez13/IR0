/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: tty.h
 * Description: tty class (struct tty_driver + struct tty_operations, as
 * in Linux) and the line discipline's output processing.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <ir0/console.h>
#include <ir0/spinlock.h>

/*
 * Where n_tty_output() sends processed bytes: one byte, or a CR NL pair
 * that must be taken whole. Returns 0 when it took them; anything else
 * stops the output (a full pty ring).
 */
typedef int (*tty_emit_fn)(void *ctx, const char *buf, size_t len);

/*
 * The one output-processing policy (Linux n_tty do_output_char()): with
 * OPOST|ONLCR a NL leaves as CR NL, otherwise bytes leave as written.
 * Every tty write (console, /dev/console, stdio, echo, pty slave) goes
 * through it, and drivers below it never add a CR. Returns the number of
 * input bytes consumed.
 */
size_t n_tty_output(const struct ir0_termios *termios, const char *buf,
		    size_t len, tty_emit_fn emit, void *ctx);

#define N_TTY_LINE_MAX  256	/* longest canonical line being edited */
#define N_TTY_BUF_SIZE  1024	/* bytes of completed lines a tty holds */
#define N_TTY_MAX_LINES 32	/* completed lines a tty holds */

struct n_tty_data;

#define N_TTY_LOCK_INIT IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS_OUTER)

/*
 * What a line discipline needs from the terminal it serves (the console,
 * a pty slave). echo is required; the others are optional.
 */
struct n_tty_ops
{
	/* Echo sink: n_tty_output() hands it the processed echo bytes. */
	tty_emit_fn echo;
	/*
	 * ISIG: VINTR/VQUIT signal the foreground process group. Runs with
	 * the discipline unlocked, because it takes the registry lock.
	 */
	void (*signal)(struct n_tty_data *ldata, int sig);
	/* Discard the bytes queued by receive_raw. */
	void (*flush_raw)(struct n_tty_data *ldata);
	/*
	 * Queue one non-canonical byte: 0 when taken, -ENOSPC when full.
	 * Without it the terminal queues its raw input itself.
	 */
	int (*receive_raw)(struct n_tty_data *ldata, char c);
	/* A canonical line (or a VEOF) is queued: wake the readers. */
	void (*line_done)(struct n_tty_data *ldata, const char *line,
			  size_t len);
};

/*
 * Line discipline input state (Linux struct n_tty_data). Bytes enter
 * through n_tty_receive_char(); completed canonical lines queue in
 * read_buf until read(2) takes them, one line per read; a line of length
 * 0 is a VEOF typed on an empty line. @lock guards all of it and the
 * termios: the receiver may be an interrupt on another CPU.
 */
struct n_tty_data
{
	ir0_spinlock_t lock;
	struct ir0_termios *termios;
	const struct n_tty_ops *ops;
	char line[N_TTY_LINE_MAX];		/* canonical line being edited */
	size_t line_len;
	char read_buf[N_TTY_BUF_SIZE];
	size_t read_head;			/* end of the queued bytes */
	size_t read_tail;			/* next byte read(2) returns */
	size_t line_end[N_TTY_MAX_LINES];	/* end of each queued line */
	unsigned int lines;
};

/* Bind @ldata to @termios and @ops with no input pending. */
void n_tty_init(struct n_tty_data *ldata, struct ir0_termios *termios,
		const struct n_tty_ops *ops);
/*
 * The one receive path (Linux n_tty_receive_char()): input mapping
 * (IGNCR, ICRNL, INLCR), ISIG, canonical editing with echo, or raw
 * delivery. Returns 0 when the byte was taken (or dropped as the termios
 * says), -ENOSPC when the terminal has no room for it yet.
 */
int n_tty_receive_char(struct n_tty_data *ldata, char c);
/* Input mapping of n_tty_receive_char(); 0 for a dropped byte. */
char n_tty_map_input(const struct ir0_termios *termios, char c);
/* Discard all pending input: the edited line, queued lines, raw bytes. */
void n_tty_flush(struct n_tty_data *ldata);
/* Replace the termios between two received bytes (Linux termios_rwsem). */
void n_tty_set_termios(struct n_tty_data *ldata, const struct ir0_termios *new);
/*
 * Copy up to @count bytes of the oldest completed line (Linux
 * canon_copy_from_read_buf()): > 0 bytes, 0 for a VEOF on an empty line,
 * -EAGAIN when no line is complete.
 */
int64_t n_tty_read_line(struct n_tty_data *ldata, char *buf, size_t count);
/* Bytes of completed lines not yet read (TIOCINQ in canonical mode). */
size_t n_tty_readable(struct n_tty_data *ldata);
/*
 * A line or a VEOF waits for read(2) (Linux input_available_p()). Takes no
 * lock, so a sleeper may test it under its own.
 */
int n_tty_input_available(const struct n_tty_data *ldata);

/* tty_driver.type */
#define TTY_DRIVER_TYPE_CONSOLE 1	/* the VT the console line discipline drives */
#define TTY_DRIVER_TYPE_SERIAL  2	/* 8250, PL011 */
#define TTY_DRIVER_TYPE_PTY     3

/* tty_driver.flags: feature flags. */
#define TTY_DRIVER_COLOR 0x1u	/* write() honours the display attribute */

struct tty_driver;

/*
 * Driver operations. Bytes reach write() already processed by the line
 * discipline: a driver sends them as given and never adds a CR. @index is
 * the device within the driver (pty pair, port); @attr is a display
 * attribute only TTY_DRIVER_COLOR drivers use. Every op but write is
 * optional.
 */
struct tty_operations
{
	int (*open)(struct tty_driver *drv, int index);
	void (*close)(struct tty_driver *drv, int index);
	/* Returns the bytes taken (all, or a prefix when room ran out). */
	int (*write)(struct tty_driver *drv, int index, const char *buf,
		     size_t len, uint8_t attr);
	unsigned int (*write_room)(struct tty_driver *drv, int index);
	void (*set_termios)(struct tty_driver *drv, int index,
			    const struct ir0_termios *old);
	int (*ioctl)(struct tty_driver *drv, int index, unsigned int cmd,
		     void *arg);
	/*
	 * The line discipline of device @index, for drivers whose devices
	 * have their own (pty). Without it the device feeds the console's.
	 */
	struct n_tty_data *(*ldisc)(struct tty_driver *drv, int index);
};

struct tty_driver
{
	const char *name;	/* "tty", "ttyS", "ttyAMA", "pts" */
	short type;		/* TTY_DRIVER_TYPE_* */
	unsigned int flags;	/* TTY_DRIVER_* */
	int num;		/* devices behind this driver */
	const struct tty_operations *ops;
	struct tty_driver *next;
};

/* Registration (one path for every driver). -EINVAL without name or write. */
int tty_register_driver(struct tty_driver *drv);
/* First registered driver of @type, or NULL. */
struct tty_driver *tty_find_driver(short type);
/* Boot: register the platform's tty driver table. */
int tty_register_drivers(void);

/* Send processed bytes to a driver; 0 when @drv is NULL. */
int tty_driver_write(struct tty_driver *drv, int index, const char *buf,
		     size_t len, uint8_t attr);

/*
 * A driver hands the bytes it received to the line discipline (Linux
 * tty_insert_flip_string + tty_flip_buffer_push); a serial port calls it
 * from its interrupt handler, the pty master from write(2). The console
 * and the serial ports share the console line discipline (the serial port
 * mirrors the console), so their input lands where /dev/console readers
 * wait, exactly like a typed key; a driver with an ldisc op feeds its
 * device's own. Returns the bytes taken: all of them, or the prefix that
 * fit before the line discipline ran out of room.
 */
size_t tty_receive_buf(struct tty_driver *drv, int index, const char *buf,
		       size_t len);
