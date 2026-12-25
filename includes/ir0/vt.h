/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: vt.h
 * Description: Virtual consoles (Linux drivers/tty/vt): VT_NR_CONSOLES
 *              text screens, one of them, the foreground one, on the
 *              screen. Consoles are numbered from 0 (/dev/tty1).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <linux/vt.h>
#include <stddef.h>
#include <stdint.h>

/* The consoles there are, of the MAX_NR_CONSOLES Linux numbers: one per F-key. */
#define VT_NR_CONSOLES 12U

/*
 * Console 0 is always there; the others come with vt_allocate() (Linux
 * vc_allocate()): 0, -ENXIO past VT_NR_CONSOLES, -ENOMEM.
 */
int vt_allocate(unsigned int console);
int vt_allocated(unsigned int console);
unsigned int vt_foreground(void);
/* Put allocated @console on the screen (Linux redraw_screen()). */
void vt_switch(unsigned int console);
/* Output of @console's terminal: colour comes from SGR sequences. */
void vt_write(unsigned int console, const char *buf, size_t len,
	      uint8_t color);

/* The rest act on the foreground console. */
void vt_init(void);
/* Clear the screen and the scrollback; reset cursor and SGR state. */
void vt_clear(uint8_t color);
/* Move the view @delta lines into the scrollback (positive = older). */
void vt_scroll(int delta);
/* Kernel text (print()): drawn with @color, recorded in the scrollback. */
void vt_putchar_attr(char c, uint8_t color);
void vt_show_cursor(uint8_t color);
int vt_cursor_x(void);

/* printk screen gate and the userspace-handoff tags. */
void vt_register_printk_console(void);
int vt_printk_to_screen(void);
void vt_printk_screen_off(void);
void vt_printk_screen_on(void);
void vt_note_userspace_draw(size_t len);
void vt_userspace_handoff(void);
