/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: test_tty_canon_read.c
 * Description: D1.16 canonical TTY read block/wake ktests
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <tests/ktest/ktest_harness.h>
#include <ir0/process.h>
#include <ir0/errno.h>
#include <ir0/fcntl.h>
#include <ir0/file.h>
#include <ir0/poll.h>
#include <ir0/sched.h>
#include <ir0/tty.h>
#include <string.h>

static volatile int tty_ktest_done;
static volatile int64_t tty_ktest_result;
static char tty_ktest_buf[32];

/* One read of @count bytes from a console opened with @flags. */
static int64_t tty_ktest_read(char *buf, size_t count, int flags)
{
	struct file *f = console_file_open();
	int64_t n;

	if (!f)
		return -ENOMEM;
	f->flags |= flags;
	n = f->op->read(f, buf, count);
	fput(f);
	return n;
}

static void tty_ktest_type(const char *line)
{
	(void)tty_receive_buf(&console_tty, line, strlen(line));
}

static int64_t tty_ktest_ioctl(uint32_t request, void *arg)
{
	return tty_ioctl_common(&console_tty, request, arg);
}

static unsigned int tty_ktest_poll(void)
{
	struct file *f = console_file_open();
	unsigned int mask;

	if (!f)
		return 0;
	mask = f->op->poll(f, NULL);
	fput(f);
	return mask;
}

static void ktest_tty_read_child(void)
{
	char kbuf[32];
	int64_t n;

	n = tty_ktest_read(kbuf, sizeof(kbuf), 0);
	tty_ktest_result = n;
	if (n > 0 && (size_t)n <= sizeof(tty_ktest_buf))
		memcpy(tty_ktest_buf, kbuf, (size_t)n);
	tty_ktest_done = 1;
	process_exit(0);
}

void ktest_tty_canon_read_immediate(void)
{
	char kbuf[32];
	int64_t n;

	KTEST_BEGIN("tty_canon_read_immediate");

	tty_flush_input(&console_tty);
	tty_ktest_type("echo hi\n");

	n = tty_ktest_read(kbuf, sizeof(kbuf), 0);
	KASSERT_EQ(n, 8);
	KASSERT(memcmp(kbuf, "echo hi\n", 8) == 0);

	KTEST_END();
}

void ktest_tty_canon_block_wake(void)
{
	process_t *reader;
	pid_t pid;
	int i;

	KTEST_BEGIN("tty_canon_block_wake");

	tty_flush_input(&console_tty);
	tty_ktest_done = 0;
	tty_ktest_result = -1;
	memset(tty_ktest_buf, 0, sizeof(tty_ktest_buf));

	pid = spawn_kernel(ktest_tty_read_child, "tty_read");
	KASSERT_GT(pid, 0);

	reader = find_get_task_by_vpid(pid);
	KASSERT(reader != NULL);
	for (i = 0; reader && i < 50000 && reader->state != PROCESS_BLOCKED; i++)
		schedule();
	KASSERT(reader && reader->state == PROCESS_BLOCKED);
	if (reader)
		put_task_struct(reader);

	tty_ktest_type("echo hi\n");

	/* The typed line wakes the reader; scheduling lets it run. */
	for (i = 0; i < 200000 && !tty_ktest_done; i++)
		schedule();

	KASSERT(tty_ktest_done);
	KASSERT_EQ(tty_ktest_result, 8);
	KASSERT(memcmp(tty_ktest_buf, "echo hi\n", 8) == 0);

	KTEST_END();
}

/*
 * Linux n_tty_receive_char_special(): ICRNL maps CR to NL in raw mode as
 * well as in canonical mode.
 */
void ktest_tty_raw_icrnl_maps_cr(void)
{
	struct ir0_termios saved;
	struct ir0_termios raw;
	char c = 0;
	int64_t n;

	KTEST_BEGIN("tty_raw_icrnl_maps_cr");

	KASSERT_EQ(tty_ktest_ioctl(IR0_CONSOLE_TCGETS, &saved), 0);
	raw = saved;
	raw.c_lflag &= ~(IR0_LFLAG_ICANON | IR0_LFLAG_ECHO | IR0_LFLAG_ISIG);
	raw.c_iflag |= IR0_IFLAG_ICRNL;
	raw.c_cc[IR0_CC_VMIN] = 1;
	raw.c_cc[IR0_CC_VTIME] = 0;
	KASSERT_EQ(tty_ktest_ioctl(IR0_CONSOLE_TCSETSF, &raw), 0);
	tty_ktest_type("\r");
	n = tty_ktest_read(&c, 1, O_NONBLOCK);
	(void)tty_ktest_ioctl(IR0_CONSOLE_TCSETSF, &saved);

	KASSERT_EQ(n, 1);
	KASSERT_EQ(c, '\n');

	KTEST_END();
}

/*
 * Linux input_available_p(): VEOF on an empty line is input. poll(2) reports
 * the terminal readable, and the read(2) that follows returns 0.
 */
void ktest_tty_eof_is_input(void)
{
	char c;

	KTEST_BEGIN("tty_eof_is_input");

	tty_flush_input(&console_tty);
	KASSERT(!(tty_ktest_poll() & POLLIN));
	tty_ktest_type("\4");
	KASSERT(tty_ktest_poll() & POLLIN);
	KASSERT_EQ(tty_ktest_read(&c, 1, O_NONBLOCK), 0);
	KASSERT(!(tty_ktest_poll() & POLLIN));

	KTEST_END();
}
