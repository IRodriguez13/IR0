/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: n_tty.c
 * Description: Line discipline output processing (OPOST/ONLCR).
 */

#include <ir0/tty.h>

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
