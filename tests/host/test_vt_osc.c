/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: test_vt_osc.c
 * Description: Host tests for OSC escape sequences in the virtual console
 *              parser (drivers/tty/vt/vt.c).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "test_harness.h"
#include <stdint.h>
#include <string.h>

extern void vt_init(void);
extern void vt_clear(uint8_t color);
extern void vt_write(unsigned int console, const char *buf, size_t len,
		     uint8_t color);
extern int vt_cursor_x(void);
extern uint16_t console_get_cell(int row, int col);

static void feed(const char *s)
{
	vt_write(0, s, strlen(s), 0x07);
}

static void row_text(int row, char *out, size_t out_size)
{
	size_t len = 0;
	int col;

	for (col = 0; col < 80 && len + 1 < out_size; col++)
		out[len++] = (char)(console_get_cell(row, col) & 0xFF);
	while (len > 0 && out[len - 1] == ' ')
		len--;
	out[len] = '\0';
}

void test_vt_osc_hyperlink_text_is_dropped(void)
{
	char row[81];

	TEST_BEGIN("vt drops OSC 8 hyperlink sequences and prints the link text");
	vt_init();
	vt_clear(0x07);
	feed("\x1b]8;;http://example.org\x1b\\link\x1b]8;;\x1b\\");
	row_text(0, row, sizeof(row));
	ASSERT_STR_EQ(row, "link");
	ASSERT_EQ(vt_cursor_x(), 4);
	TEST_END();
}

void test_vt_osc_bel_terminated_title_is_dropped(void)
{
	char row[81];

	TEST_BEGIN("vt drops a BEL-terminated OSC title and prints the text after it");
	vt_init();
	vt_clear(0x07);
	feed("\x1b]0;window title\x07ok");
	row_text(0, row, sizeof(row));
	ASSERT_STR_EQ(row, "ok");
	ASSERT_EQ(vt_cursor_x(), 2);
	TEST_END();
}

void test_vt_csi_still_parsed_after_osc(void)
{
	char row[81];

	TEST_BEGIN("vt still applies CSI sequences that follow an OSC");
	vt_init();
	vt_clear(0x07);
	feed("\x1b]8;;http://example.org\x07" "AB\x1b[1D");
	row_text(0, row, sizeof(row));
	ASSERT_STR_EQ(row, "AB");
	ASSERT_EQ(vt_cursor_x(), 1);
	TEST_END();
}
