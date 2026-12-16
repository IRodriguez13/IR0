/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: n_tty.c
 * Description: The line discipline (Linux drivers/tty/n_tty.c): input
 *              mapping, signals, line editing, echo and output processing.
 *              Everything here runs with tty->lock held.
 */

#include <ir0/tty.h>
#include <ir0/errno.h>
#include <ir0/signals.h>
#include <ir0/tty_smoke.h>
#include <string.h>

#define BUF_MASK(i) ((i) & (N_TTY_BUF_SIZE - 1U))

static int flag_test(const struct n_tty_data *ldata, size_t i)
{
	return ldata->read_flags[BUF_MASK(i) / 8] >> (BUF_MASK(i) % 8) & 1;
}

static void flag_put(struct n_tty_data *ldata, size_t i, int on)
{
	uint8_t bit = (uint8_t)(1U << (BUF_MASK(i) % 8));

	if (on)
		ldata->read_flags[BUF_MASK(i) / 8] |= bit;
	else
		ldata->read_flags[BUF_MASK(i) / 8] &= (uint8_t)~bit;
}

static int lflag(const struct tty_struct *tty, unsigned int flag)
{
	return (tty->termios.c_lflag & flag) != 0;
}

/* @c is the character termios assigns to @index; 0 there is none. */
static int is_cc(const struct tty_struct *tty, char c, int index)
{
	return c != 0 && (unsigned char)c == tty->termios.c_cc[index];
}

size_t n_tty_output(struct tty_struct *tty, const char *buf, size_t len)
{
	const unsigned int onlcr = IR0_OFLAG_OPOST | IR0_OFLAG_ONLCR;
	int crlf = (tty->termios.c_oflag & onlcr) == onlcr;
	size_t run = 0;
	size_t done;

	if (len > TTY_OUTPUT_CHUNK)
		len = TTY_OUTPUT_CHUNK;
	while (run < len && !(crlf && buf[run] == '\n'))
		run++;
	done = run ? tty->ops->write(tty, buf, run) : 0;
	if (done < run || run == len)
		return done;
	/* The pair goes whole or not at all. */
	if (tty->ops->write_room && tty->ops->write_room(tty) < 2)
		return done;
	(void)tty->ops->write(tty, "\r\n", 2);
	return done + 1;
}

/* An echo leaves like a write; what has no room is lost. */
static void n_tty_echo(struct tty_struct *tty, const char *buf, size_t len)
{
	size_t n;

	while (len && (n = n_tty_output(tty, buf, len)) != 0)
	{
		buf += n;
		len -= n;
	}
}

static void n_tty_echo_char(struct tty_struct *tty, char c)
{
	if (!lflag(tty, IR0_LFLAG_ECHO))
		return;
	if (c == '\b' || c == 127)
		n_tty_echo(tty, "\b \b", 3);
	else if (c == '\n' || c == '\r' || c == '\t' || (unsigned char)c >= ' ')
		n_tty_echo(tty, &c, 1);
}

/* IGNCR drops CR, ICRNL turns CR into NL, INLCR turns NL into CR. */
static int n_tty_map_input(const struct tty_struct *tty, char *c)
{
	unsigned int iflag = tty->termios.c_iflag;

	if (*c == '\r')
	{
		if (iflag & IR0_IFLAG_IGNCR)
			return 0;
		if (iflag & IR0_IFLAG_ICRNL)
			*c = '\n';
	}
	else if (*c == '\n' && (iflag & IR0_IFLAG_INLCR))
	{
		*c = '\r';
	}
	return 1;
}

/*
 * Full: a line that can be read makes room later. A line longer than the
 * buffer loses what does not fit, and the last byte is its end's.
 */
int n_tty_has_room(const struct tty_struct *tty)
{
	const struct n_tty_data *ldata = &tty->ldata;
	size_t used = ldata->read_head - ldata->read_tail;

	if (!lflag(tty, IR0_LFLAG_ICANON))
		return used < N_TTY_BUF_SIZE;
	return used < N_TTY_BUF_SIZE - 1U ||
	       ldata->canon_head == ldata->read_tail;
}

static void n_tty_put(struct n_tty_data *ldata, char c, int line_end)
{
	flag_put(ldata, ldata->read_head, line_end);
	ldata->read_buf[BUF_MASK(ldata->read_head)] = c;
	ldata->read_head++;
	if (line_end)
		ldata->canon_head = ldata->read_head;
}

/* One mapped byte for the line being edited. */
static int n_tty_receive_canon(struct tty_struct *tty, char c)
{
	struct n_tty_data *ldata = &tty->ldata;
	size_t used = ldata->read_head - ldata->read_tail;
	int eof = is_cc(tty, c, IR0_CC_VEOF);

	if (c == '\b' || c == 127 || is_cc(tty, c, IR0_CC_VERASE))
	{
		if (ldata->read_head == ldata->canon_head)
			return 0;
		ldata->read_head--;
		if (lflag(tty, IR0_LFLAG_ECHOE))
			n_tty_echo_char(tty, '\b');
		return 0;
	}
	if (!n_tty_has_room(tty))
		return -ENOSPC;
	if (c == '\n' || eof)
	{
		n_tty_put(ldata, eof ? '\0' : c, 1);
		/* ECHONL shows the NL of a password prompt, ECHO off. */
		if (!eof && (lflag(tty, IR0_LFLAG_ECHO) ||
			     lflag(tty, IR0_LFLAG_ECHONL)))
			n_tty_echo(tty, &c, 1);
		ir0_tty_smoke_line_ready();
		return 0;
	}
	if (used >= N_TTY_BUF_SIZE - 1U)
		return 0;
	n_tty_put(ldata, c, 0);
	n_tty_echo_char(tty, c);
	return 0;
}

int n_tty_receive_char(struct tty_struct *tty, char c, int *sig)
{
	struct n_tty_data *ldata = &tty->ldata;

	*sig = 0;
	if (!n_tty_map_input(tty, &c))
		return 0;
	if (lflag(tty, IR0_LFLAG_ISIG))
	{
		if (is_cc(tty, c, IR0_CC_VINTR))
			*sig = SIGINT;
		else if (is_cc(tty, c, IR0_CC_VQUIT))
			*sig = SIGQUIT;
	}
	if (*sig)
	{
		/* Linux isig(): unless NOFLSH, pending input is dropped. */
		if (!lflag(tty, IR0_LFLAG_NOFLSH))
			n_tty_flush_input(tty);
		return 0;
	}
	if (lflag(tty, IR0_LFLAG_ICANON))
		return n_tty_receive_canon(tty, c);
	if (!n_tty_has_room(tty))
		return -ENOSPC;
	n_tty_put(ldata, c, 0);
	n_tty_echo_char(tty, c);
	return 0;
}

int64_t n_tty_copy_input(struct tty_struct *tty, char *buf, size_t count,
			 int *end)
{
	struct n_tty_data *ldata = &tty->ldata;
	int canon = lflag(tty, IR0_LFLAG_ICANON);
	size_t limit = canon ? ldata->canon_head : ldata->read_head;
	size_t n = 0;

	*end = 0;
	if (ldata->read_tail == limit)
		return -EAGAIN;
	while (n < count && ldata->read_tail != limit)
	{
		size_t i = ldata->read_tail++;
		char c = ldata->read_buf[BUF_MASK(i)];

		*end = canon && flag_test(ldata, i);
		if (*end && c == '\0')
			break;
		buf[n++] = c;
		if (*end)
			break;
	}
	/* A VEOF right after the last byte asked for ends this read too. */
	if (canon && !*end && ldata->read_tail != limit &&
	    flag_test(ldata, ldata->read_tail) &&
	    ldata->read_buf[BUF_MASK(ldata->read_tail)] == '\0')
	{
		ldata->read_tail++;
		*end = 1;
	}
	return (int64_t)n;
}

size_t n_tty_readable(const struct tty_struct *tty)
{
	const struct n_tty_data *ldata = &tty->ldata;
	size_t n = 0;
	size_t i;

	if (!lflag(tty, IR0_LFLAG_ICANON))
		return ldata->read_head - ldata->read_tail;
	for (i = ldata->read_tail; i != ldata->canon_head; i++)
	{
		if (!flag_test(ldata, i) || ldata->read_buf[BUF_MASK(i)])
			n++;
	}
	return n;
}

int n_tty_input_available(const struct tty_struct *tty, size_t min)
{
	const struct n_tty_data *ldata = &tty->ldata;

	if (lflag(tty, IR0_LFLAG_ICANON))
		return ldata->canon_head != ldata->read_tail;
	return ldata->read_head - ldata->read_tail >= min;
}

void n_tty_flush_input(struct tty_struct *tty)
{
	tty->ldata.read_tail = tty->ldata.read_head;
	tty->ldata.canon_head = tty->ldata.read_head;
}

/*
 * Linux n_tty_set_termios(): when ICANON changes, what was typed stays; on
 * the way to lines all of it is one finished line.
 */
void n_tty_set_termios(struct tty_struct *tty, const struct ir0_termios *new)
{
	struct n_tty_data *ldata = &tty->ldata;
	unsigned int changed = tty->termios.c_lflag ^ new->c_lflag;
	size_t i;

	tty->termios = *new;
	if (!(changed & IR0_LFLAG_ICANON))
		return;
	for (i = ldata->read_tail; i != ldata->read_head; i++)
		flag_put(ldata, i, 0);
	ldata->canon_head = ldata->read_tail;
	if (lflag(tty, IR0_LFLAG_ICANON) && ldata->read_head != ldata->read_tail)
	{
		flag_put(ldata, ldata->read_head - 1, 1);
		ldata->canon_head = ldata->read_head;
	}
}
