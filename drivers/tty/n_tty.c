/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: n_tty.c
 * Description: Line discipline: output processing (OPOST/ONLCR) and the
 *              queue of completed canonical lines.
 */

#include <ir0/tty.h>
#include <ir0/errno.h>
#include <string.h>

size_t n_tty_output(const struct ir0_termios *termios, const char *buf,
		    size_t len, tty_emit_fn emit, void *ctx)
{
	static const char crlf[2] = { '\r', '\n' };
	const unsigned int onlcr = IR0_OFLAG_OPOST | IR0_OFLAG_ONLCR;
	size_t done;

	if (!termios || !buf || !emit)
		return 0;
	/* One byte (or the CR NL pair) at a time: a full sink stops cleanly. */
	for (done = 0; done < len; done++)
	{
		int rc;

		if (buf[done] == '\n' && (termios->c_oflag & onlcr) == onlcr)
			rc = emit(ctx, crlf, sizeof(crlf));
		else
			rc = emit(ctx, buf + done, 1);
		if (rc != 0)
			break;
	}
	return done;
}

int n_tty_queue_line(struct n_tty_data *ldata, const char *buf, size_t len)
{
	unsigned int i;

	if (!ldata || (len && !buf))
		return -EINVAL;
	if (ldata->lines >= N_TTY_MAX_LINES)
		return -ENOSPC;
	/* Slide the unread bytes to the front before giving up on room. */
	if (ldata->read_head + len > N_TTY_BUF_SIZE && ldata->read_tail > 0)
	{
		memmove(ldata->read_buf, ldata->read_buf + ldata->read_tail,
			ldata->read_head - ldata->read_tail);
		for (i = 0; i < ldata->lines; i++)
			ldata->line_end[i] -= ldata->read_tail;
		ldata->read_head -= ldata->read_tail;
		ldata->read_tail = 0;
	}
	if (ldata->read_head + len > N_TTY_BUF_SIZE)
		return -ENOSPC;
	if (len)
		memcpy(ldata->read_buf + ldata->read_head, buf, len);
	ldata->read_head += len;
	ldata->line_end[ldata->lines++] = ldata->read_head;
	return 0;
}

static void n_tty_pop_line(struct n_tty_data *ldata)
{
	unsigned int i;

	for (i = 1; i < ldata->lines; i++)
		ldata->line_end[i - 1] = ldata->line_end[i];
	ldata->lines--;
	if (ldata->lines == 0)
		ldata->read_head = ldata->read_tail = 0;
}

int64_t n_tty_read_line(struct n_tty_data *ldata, char *buf, size_t count)
{
	size_t end;
	size_t n;

	if (!ldata || !buf)
		return -EFAULT;
	if (ldata->lines == 0)
		return -EAGAIN;
	end = ldata->line_end[0];
	n = end - ldata->read_tail;
	if (n > count)
		n = count;
	memcpy(buf, ldata->read_buf + ldata->read_tail, n);
	ldata->read_tail += n;
	if (ldata->read_tail == end)
		n_tty_pop_line(ldata);
	return (int64_t)n;
}

size_t n_tty_readable(const struct n_tty_data *ldata)
{
	return ldata ? ldata->read_head - ldata->read_tail : 0;
}

void n_tty_flush_lines(struct n_tty_data *ldata)
{
	if (!ldata)
		return;
	ldata->read_head = 0;
	ldata->read_tail = 0;
	ldata->lines = 0;
}
