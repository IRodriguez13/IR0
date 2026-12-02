/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: n_tty.c
 * Description: The line discipline every tty shares (Linux n_tty): output
 *              processing (OPOST/ONLCR), the receive path (input mapping,
 *              ISIG, canonical editing, echo) and the queue of completed
 *              canonical lines.
 */

#include <ir0/tty.h>
#include <ir0/errno.h>
#include <ir0/signals.h>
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

void n_tty_init(struct n_tty_data *ldata, struct ir0_termios *termios,
		const struct n_tty_ops *ops)
{
	if (!ldata)
		return;
	memset(ldata, 0, sizeof(*ldata));
	ldata->termios = termios;
	ldata->ops = ops;
}

/* Every echo leaves through the n_tty output policy, like a write. */
static void n_tty_echo(struct n_tty_data *ldata, const char *buf, size_t len)
{
	(void)n_tty_output(ldata->termios, buf, len, ldata->ops->echo, ldata);
}

static int n_tty_echo_on(const struct n_tty_data *ldata)
{
	return (ldata->termios->c_lflag & IR0_LFLAG_ECHO) ? 1 : 0;
}

static void n_tty_echo_char(struct n_tty_data *ldata, char c)
{
	char echo_buf[4];
	size_t echo_len = 0;

	if (!n_tty_echo_on(ldata))
		return;

	if (c == '\b' || c == 127)
	{
		echo_buf[echo_len++] = '\b';
		echo_buf[echo_len++] = ' ';
		echo_buf[echo_len++] = '\b';
	}
	else if (c == '\r')
	{
		if (ldata->termios->c_iflag & IR0_IFLAG_ICRNL)
			echo_buf[echo_len++] = '\n';
		else
			echo_buf[echo_len++] = '\r';
	}
	else if (c == '\n' || c == '\t' || (unsigned char)c >= ' ')
	{
		echo_buf[echo_len++] = c;
	}

	if (echo_len > 0)
		n_tty_echo(ldata, echo_buf, echo_len);
}

/*
 * Input mapping of Linux n_tty_receive_char_special(), the same in
 * canonical and raw mode: IGNCR drops CR, ICRNL turns CR into NL, INLCR
 * turns NL into CR. Returns 0 for a dropped byte.
 */
char n_tty_map_input(const struct ir0_termios *termios, char c)
{
	if (c == '\r')
	{
		if (termios->c_iflag & IR0_IFLAG_IGNCR)
			return 0;
		if (termios->c_iflag & IR0_IFLAG_ICRNL)
			return '\n';
	}
	else if (c == '\n' && (termios->c_iflag & IR0_IFLAG_INLCR))
	{
		return '\r';
	}
	return c;
}

void n_tty_flush(struct n_tty_data *ldata)
{
	if (!ldata)
		return;
	if (ldata->ops && ldata->ops->flush_raw)
		ldata->ops->flush_raw(ldata);
	ldata->line_len = 0;
	n_tty_flush_lines(ldata);
}

/*
 * Linux isig(): signal the foreground group and, unless NOFLSH, discard
 * all pending input, partial and completed lines. Never schedule() here:
 * the console receives under its keyboard interrupt.
 */
static void n_tty_isig(struct n_tty_data *ldata, int sig)
{
	if (!(ldata->termios->c_lflag & IR0_LFLAG_NOFLSH))
		n_tty_flush(ldata);
	if (ldata->ops->signal)
		ldata->ops->signal(ldata, sig);
}

/* Feed one mapped byte to the canonical line being edited. */
static int n_tty_receive_canon(struct n_tty_data *ldata, char c)
{
	const struct ir0_termios *termios = ldata->termios;
	unsigned char erase = termios->c_cc[IR0_CC_VERASE];
	size_t len;

	if (erase == 0)
		erase = 127;

	if (c == '\b' || c == 127 || (unsigned char)c == erase)
	{
		if (ldata->line_len > 0)
		{
			ldata->line_len--;
			if (n_tty_echo_on(ldata) &&
			    (termios->c_lflag & IR0_LFLAG_ECHOE))
				n_tty_echo_char(ldata, '\b');
		}
		return 0;
	}

	if (c == '\n')
	{
		/*
		 * The line queues behind the ones not read yet (Linux n_tty
		 * read_buf); a full tty keeps it in the edit buffer.
		 */
		len = ldata->line_len;
		ldata->line[len] = '\n';
		if (n_tty_queue_line(ldata, ldata->line, len + 1) != 0)
			return -ENOSPC;
		/*
		 * Linux ECHONL: echo NL even when ECHO is clear (password
		 * prompts). Without it "Password:" keeps the cursor on its line.
		 */
		if (n_tty_echo_on(ldata) || (termios->c_lflag & IR0_LFLAG_ECHONL))
		{
			char nl = '\n';

			n_tty_echo(ldata, &nl, 1);
		}
		ldata->line_len = 0;
		if (ldata->ops->line_done)
			ldata->ops->line_done(ldata, ldata->line, len + 1);
		return 0;
	}

	/*
	 * VEOF (Ctrl+D): the partial line is read without a NL; on an empty
	 * line it is a zero-length line, which read(2) returns as EOF.
	 */
	if ((unsigned char)c == termios->c_cc[IR0_CC_VEOF] ||
	    (unsigned char)c == 4)
	{
		len = ldata->line_len;
		if (n_tty_queue_line(ldata, ldata->line, len) != 0)
			return -ENOSPC;
		ldata->line_len = 0;
		if (ldata->ops->line_done)
			ldata->ops->line_done(ldata, ldata->line, len);
		return 0;
	}

	if (ldata->line_len + 1 >= N_TTY_LINE_MAX)
		return 0;

	ldata->line[ldata->line_len++] = c;
	n_tty_echo_char(ldata, c);
	return 0;
}

int n_tty_receive_char(struct n_tty_data *ldata, char c)
{
	const struct ir0_termios *termios;
	char nc;

	if (!ldata || !ldata->termios || !ldata->ops)
		return -EINVAL;
	termios = ldata->termios;
	nc = n_tty_map_input(termios, c);
	if (nc == 0)
		return 0;

	/*
	 * ISIG: VINTR / VQUIT generate signals and are not queued as input.
	 * Without this, Ctrl+C inserted a literal byte into blocked readers.
	 */
	if (termios->c_lflag & IR0_LFLAG_ISIG)
	{
		unsigned char vintr = termios->c_cc[IR0_CC_VINTR];
		unsigned char vquit = termios->c_cc[IR0_CC_VQUIT];

		if (vintr == 0)
			vintr = 3;
		if (vquit == 0)
			vquit = 28;
		if ((unsigned char)nc == vintr)
		{
			n_tty_isig(ldata, SIGINT);
			return 0;
		}
		if ((unsigned char)nc == vquit)
		{
			n_tty_isig(ldata, SIGQUIT);
			return 0;
		}
	}

	if (termios->c_lflag & IR0_LFLAG_ICANON)
		return n_tty_receive_canon(ldata, nc);

	/* Raw (!ICANON): queue the byte, then the optional echo. */
	if (ldata->ops->receive_raw && ldata->ops->receive_raw(ldata, nc) != 0)
		return -ENOSPC;
	n_tty_echo_char(ldata, nc);
	return 0;
}
