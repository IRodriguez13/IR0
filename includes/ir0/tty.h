/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: tty.h
 * Description: tty layer: the line discipline's output processing.
 */

#pragma once

#include <stddef.h>
#include <ir0/console.h>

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
