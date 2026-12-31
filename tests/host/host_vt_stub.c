/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: host_vt_stub.c
 * Description: Host stand-in for the console core behind drivers/tty/vt/vt.c:
 *              a text screen shadow, no hardware.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/console_backend.h>
#include <ir0/printk_console.h>
#include <ir0/video_console.h>
#include <stdint.h>

#include "../../drivers/video/console.h"

static uint16_t host_shadow[CONSOLE_MAX_HEIGHT][CONSOLE_MAX_WIDTH];
static int host_rows = CONSOLE_HEIGHT;
static int host_cols = CONSOLE_WIDTH;

static uint16_t host_blank(uint8_t color)
{
	return (uint16_t)(((uint16_t)color << 8) | ' ');
}

int console_use_framebuffer(void)
{
	return 0;
}

int console_get_width(void)
{
	return host_cols;
}

int console_get_height(void)
{
	return host_rows;
}

void console_put_cell(int row, int col, char c, uint8_t color)
{
	if (row < 0 || row >= host_rows || col < 0 || col >= host_cols)
		return;
	host_shadow[row][col] = (uint16_t)(((uint16_t)color << 8) |
					   (uint8_t)c);
}

/* The software cursor paints no shadow cell; the vt restores it itself. */
void console_draw_cell(int row, int col, char c, uint8_t color)
{
	(void)row;
	(void)col;
	(void)c;
	(void)color;
}

uint16_t console_get_cell(int row, int col)
{
	if (row < 0 || row >= host_rows || col < 0 || col >= host_cols)
		return host_blank(IR0_CONSOLE_COLOR_DEFAULT);
	return host_shadow[row][col];
}

void console_clear(uint8_t color)
{
	int r;
	int c;

	for (r = 0; r < CONSOLE_MAX_HEIGHT; r++)
		for (c = 0; c < CONSOLE_MAX_WIDTH; c++)
			host_shadow[r][c] = host_blank(color);
}

void console_scroll_up(uint8_t clear_color)
{
	int r;
	int c;

	for (r = 1; r < host_rows; r++)
		for (c = 0; c < host_cols; c++)
			host_shadow[r - 1][c] = host_shadow[r][c];
	for (c = 0; c < host_cols; c++)
		host_shadow[host_rows - 1][c] = host_blank(clear_color);
}

int console_set_cursor(int row, int col, int on)
{
	(void)row;
	(void)col;
	(void)on;
	return 0;
}

void cons_active_notify(void)
{
}

void register_console(struct console *con)
{
	(void)con;
}
