/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * IR0 virtual terminals (Linux drivers/tty/vt/vt.c): TTY echo,
 * kernel print() and klog: ANSI/CSI parsing, cursor, alternate screen
 * and scrollback, drawn through the console core. A backend hardware
 * cursor is used when the video ops provide one; otherwise the cell
 * under the cursor is inverted.
 */

#include <ir0/console_backend.h>
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/ktm/klog.h>
#include <ir0/printk_console.h>
#include <ir0/spinlock.h>
#include <ir0/types.h>
#include <ir0/vt.h>
#include "../tty_internal.h"
#include "video/console.h"
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define VT_COLOR_DEFAULT 0x07u /* light grey on black */

#define CSI_NONE    0
#define CSI_ESC     1
#define CSI_BRACKET 2
#define CSI_OSC     3

#define SCROLLBACK_LINES 200

#define VC_INIT								\
	{								\
		.render_color = VT_COLOR_DEFAULT,			\
		.render_cursor_under_ch = ' ',				\
		.render_cursor_under_color = VT_COLOR_DEFAULT,		\
		.render_cursor_enabled = 1,				\
		.sgr_fg = VT_COLOR_DEFAULT & 0x0F,			\
		.sgr_bg = (VT_COLOR_DEFAULT >> 4) & 0x0F,		\
		.scrollback_color = 0x0F,				\
	}

/*
 * One virtual console (Linux struct vc_data): the parser, the cursor, the
 * colours, the alternate screen buffer (xterm ctlseqs DECSET 1049, legacy
 * 47; terminfo smcup/rmcup: entering saves the screen and cursor, leaving
 * restores them, so a full-screen program never paints over the
 * scrollback) and the scrollback. The foreground one draws on the console
 * core, whose shadow holds its cells; the others draw into screen[], which
 * vt_switch() exchanges with the shadow.
 */
struct vc_data
{
	int cursor_pos;			/* linear: row * cols + col */
	uint8_t render_color;
	int render_cursor_visible;
	int render_cursor_row;
	int render_cursor_col;
	char render_cursor_under_ch;
	uint8_t render_cursor_under_color;
	int render_cursor_enabled;	/* DECTCEM: 0 = civis, 1 = cnorm */
	int csi_state;
	int csi_param;
	int csi_params[4];
	int csi_param_count;
	int csi_priv;			/* ESC[? private mode */
	int csi_osc_esc;		/* ESC seen inside an OSC string */
	/*
	 * SGR (ECMA-48 8.3.117) attributes persist until changed, across CSI
	 * sequences. Bold set before the colour (ESC[1;34m) must still
	 * brighten that colour, and reverse video (SGR 7) swaps foreground
	 * and background.
	 */
	uint8_t sgr_fg;
	uint8_t sgr_bg;
	int sgr_bold;
	int sgr_reverse;
	uint16_t alt_saved_screen[CONSOLE_MAX_HEIGHT][CONSOLE_MAX_WIDTH];
	int alt_saved_cursor_pos;
	int alt_saved_rows;
	int alt_saved_cols;
	int alt_screen_active;
	/*
	 * Scrollback: circular buffer of lines for console scroll (Page
	 * Up/Down). Width matches CONSOLE_MAX_WIDTH so FB fitted geometry
	 * (e.g. ~87 cols) does not OOB-read past a VGA-only 80-wide line.
	 */
	uint16_t scrollback[SCROLLBACK_LINES][CONSOLE_MAX_WIDTH];
	size_t total_lines_written;	/* total lines ever appended */
	size_t current_col;		/* column in the current line */
	int scroll_offset;		/* 0 = live at bottom; >0 = scrolled up */
	uint8_t scrollback_color;
	int seen_cols;			/* the geometry it last drew with */
	int seen_rows;
	uint16_t screen[CONSOLE_MAX_HEIGHT][CONSOLE_MAX_WIDTH];
};

static struct vc_data vc_boot = VC_INIT;
/* Allocated on first use (Linux vc_allocate()); never freed. */
static struct vc_data *vc_cons[VT_NR_CONSOLES] = { &vc_boot };
static unsigned int fg_console;
/*
 * Guards every console and fg_console. Taken under klog_console_lock (the
 * printk console); nothing logs while it is held. vc is the console being
 * drawn, valid while it is held.
 */
static ir0_spinlock_t vt_lock = IR0_SPINLOCK_INIT(IR0_LOCK_VT);
static struct vc_data *vc = &vc_boot;
/* A panic took the screen: whoever holds vt_lock may never run again. */
static int vt_busted;

static int printk_to_screen = 1;
static int userspace_gui_first_draw_tag;

static void sgr_reset_attrs(void);
static void sgr_compose(uint8_t *color);
static void csi_clear_screen(int cols, int rows, uint8_t color);
static void render_show_cursor(uint8_t color);

static int render_cols(void)
{
	if (console_use_framebuffer())
		return console_get_width();
	return CONSOLE_WIDTH;
}

static int render_rows(void)
{
	if (console_use_framebuffer())
		return console_get_height();
	return CONSOLE_HEIGHT;
}

static int vc_is_fg(void)
{
	return vc == vc_cons[fg_console];
}

static int vc_in_screen(int row, int col)
{
	return row >= 0 && row < CONSOLE_MAX_HEIGHT && col >= 0 &&
	       col < CONSOLE_MAX_WIDTH;
}

/* The cell primitives of the console core, for the console being drawn. */
static void vc_put_cell(int row, int col, char c, uint8_t color)
{
	if (vc_is_fg())
		console_put_cell(row, col, c, color);
	else if (vc_in_screen(row, col))
		vc->screen[row][col] = (uint16_t)(((uint16_t)color << 8) |
						  (uint8_t)c);
}

static uint16_t vc_get_cell(int row, int col)
{
	if (vc_is_fg())
		return console_get_cell(row, col);
	if (!vc_in_screen(row, col))
		return (uint16_t)((VT_COLOR_DEFAULT << 8) | ' ');
	return vc->screen[row][col];
}

static void vc_fill(int first_row, uint8_t color)
{
	uint16_t blank = (uint16_t)(((uint16_t)color << 8) | ' ');
	int r;
	int c;

	for (r = first_row; r < CONSOLE_MAX_HEIGHT; r++)
		for (c = 0; c < CONSOLE_MAX_WIDTH; c++)
			vc->screen[r][c] = blank;
}

static void vc_scroll_up(uint8_t clear_color)
{
	int rows = render_rows();
	int r;

	if (vc_is_fg())
	{
		console_scroll_up(clear_color);
		return;
	}
	if (rows > CONSOLE_MAX_HEIGHT)
		rows = CONSOLE_MAX_HEIGHT;
	for (r = 1; r < rows; r++)
		memcpy(vc->screen[r - 1], vc->screen[r],
				 sizeof(vc->screen[r]));
	vc_fill(rows > 0 ? rows - 1 : 0, clear_color);
}

static void vc_clear(uint8_t color)
{
	if (vc_is_fg())
		console_clear(color);
	else
		vc_fill(0, color);
}

static void alt_screen_save(int cols, int rows)
{
	int r;
	int c;

	if (cols > CONSOLE_MAX_WIDTH)
		cols = CONSOLE_MAX_WIDTH;
	if (rows > CONSOLE_MAX_HEIGHT)
		rows = CONSOLE_MAX_HEIGHT;

	for (r = 0; r < rows; r++)
	{
		for (c = 0; c < cols; c++)
			vc->alt_saved_screen[r][c] = vc_get_cell(r, c);
	}

	vc->alt_saved_cursor_pos = vc->cursor_pos;
	vc->alt_saved_rows = rows;
	vc->alt_saved_cols = cols;
}

static void alt_screen_restore(int cols, int rows)
{
	int r;
	int c;
	int sr = vc->alt_saved_rows;
	int sc = vc->alt_saved_cols;

	if (sr <= 0 || sc <= 0)
		return;
	if (sr > rows)
		sr = rows;
	if (sc > cols)
		sc = cols;

	for (r = 0; r < sr; r++)
	{
		for (c = 0; c < sc; c++)
		{
			uint16_t cell = vc->alt_saved_screen[r][c];

			vc_put_cell(r, c, (char)(cell & 0xFF),
					 (uint8_t)(cell >> 8));
		}
	}

	vc->cursor_pos = vc->alt_saved_cursor_pos;
	if (vc->cursor_pos < 0 || vc->cursor_pos >= cols * rows)
		vc->cursor_pos = (sr - 1) * cols;
}

static void alt_screen_enter(int cols, int rows, uint8_t color)
{
	if (!vc->alt_screen_active)
	{
		alt_screen_save(cols, rows);
		vc->alt_screen_active = 1;
	}
	csi_clear_screen(cols, rows, color);
	vc->cursor_pos = 0;
	sgr_reset_attrs();
	sgr_compose(&vc->render_color);
}

static void alt_screen_leave(int cols, int rows)
{
	if (!vc->alt_screen_active)
		return;

	alt_screen_restore(cols, rows);
	vc->alt_screen_active = 0;
}

static void csi_reset(void)
{
	vc->csi_state = CSI_NONE;
	vc->csi_param = 0;
	vc->csi_param_count = 0;
	vc->csi_priv = 0;
	vc->csi_osc_esc = 0;
}

static void csi_clear_from_cursor(int cols, int rows, uint8_t color)
{
	int row = vc->cursor_pos / cols;
	int col = vc->cursor_pos % cols;
	int r;
	int c;

	for (r = row; r < rows; r++)
	{
		int start = (r == row) ? col : 0;

		for (c = start; c < cols; c++)
			vc_put_cell(r, c, ' ', color);
	}
}

/* CSI J mode 1 — erase from start of screen through cursor (inclusive). */
static void csi_clear_to_cursor(int cols, int rows, uint8_t color)
{
	int row = vc->cursor_pos / cols;
	int col = vc->cursor_pos % cols;
	int r;
	int c;

	(void)rows;
	for (r = 0; r <= row; r++)
	{
		int end = (r == row) ? col : (cols - 1);

		for (c = 0; c <= end; c++)
			vc_put_cell(r, c, ' ', color);
	}
}

static void csi_clear_screen(int cols, int rows, uint8_t color)
{
	int r;
	int c;

	for (r = 0; r < rows; r++)
		for (c = 0; c < cols; c++)
			vc_put_cell(r, c, ' ', color);
}

static void sgr_compose(uint8_t *color)
{
	uint8_t fg = vc->sgr_fg & 0x0F;
	uint8_t bg = vc->sgr_bg & 0x0F;

	if (vc->sgr_bold && fg < 8)
		fg = (uint8_t)(fg + 8);
	if (vc->sgr_reverse)
	{
		uint8_t tmp = fg;

		fg = bg;
		bg = tmp;
	}
	*color = (uint8_t)((bg << 4) | fg);
}

static void sgr_reset_attrs(void)
{
	vc->sgr_fg = VT_COLOR_DEFAULT & 0x0F;
	vc->sgr_bg = (VT_COLOR_DEFAULT >> 4) & 0x0F;
	vc->sgr_bold = 0;
	vc->sgr_reverse = 0;
}

static void sgr_apply(int *params, int count, uint8_t *color)
{
	int i;

	if (count == 0)
	{
		sgr_reset_attrs();
		sgr_compose(color);
		return;
	}

	for (i = 0; i < count; i++)
	{
		int p = params[i];

		if (p == 0)
			sgr_reset_attrs();
		else if (p == 1)
			vc->sgr_bold = 1;
		else if (p == 22)
			vc->sgr_bold = 0;
		else if (p == 7)
			vc->sgr_reverse = 1;
		else if (p == 27)
			vc->sgr_reverse = 0;
		else if (p >= 30 && p <= 37)
			vc->sgr_fg = (uint8_t)(p - 30);
		else if (p >= 90 && p <= 97)
			vc->sgr_fg = (uint8_t)(p - 90 + 8);
		else if (p >= 40 && p <= 47)
			vc->sgr_bg = (uint8_t)(p - 40);
		else if (p >= 100 && p <= 107)
			vc->sgr_bg = (uint8_t)(p - 100 + 8);
		else if (p == 39)
			vc->sgr_fg = VT_COLOR_DEFAULT & 0x0F;
		else if (p == 49)
			vc->sgr_bg = (VT_COLOR_DEFAULT >> 4) & 0x0F;
	}
	sgr_compose(color);
}

static void csi_apply(char cmd, int cols, int rows, uint8_t *color)
{
	int n = 1;
	int row;
	int col;
	int i;

	if (vc->csi_param_count > 0)
		n = vc->csi_params[0];
	if (n <= 0)
		n = 1;

	switch (cmd)
	{
	case 'm':
		sgr_apply(vc->csi_params, vc->csi_param_count, color);
		break;
	case 'A':
		if (vc->cursor_pos >= n * cols)
			vc->cursor_pos -= n * cols;
		else
			vc->cursor_pos = (vc->cursor_pos / cols) * cols;
		break;
	case 'B':
		vc->cursor_pos += n * cols;
		if (vc->cursor_pos >= cols * rows)
			vc->cursor_pos = (rows - 1) * cols + (vc->cursor_pos % cols);
		break;
	case 'h':
	case 'l':
		/* ESC[?25h / ESC[?25l — show / hide cursor (DECTCEM). */
		if (vc->csi_priv && n == 25)
			vc->render_cursor_enabled = (cmd == 'h') ? 1 : 0;
		/* ESC[?47h/l and ESC[?1049h/l — alternate screen buffer. */
		else if (vc->csi_priv && (n == 47 || n == 1049))
		{
			if (cmd == 'h')
				alt_screen_enter(cols, rows, *color);
			else
				alt_screen_leave(cols, rows);
		}
		break;
	case 'J':
	{
		/* ECMA-48 ED: 0=from cursor, 1=to cursor, 2=entire screen. */
		int mode = vc->csi_param_count > 0 ? vc->csi_params[0] : 0;

		if (mode == 2 || mode == 3)
		{
			csi_clear_screen(cols, rows, *color);
			if (mode == 2)
				vc->cursor_pos = 0;
		}
		else if (mode == 1)
			csi_clear_to_cursor(cols, rows, *color);
		else
			csi_clear_from_cursor(cols, rows, *color);
		break;
	}
	case 'D':
		if (vc->cursor_pos >= n)
			vc->cursor_pos -= n;
		else
			vc->cursor_pos = (vc->cursor_pos / cols) * cols;
		break;
	case 'C':
		vc->cursor_pos += n;
		if (vc->cursor_pos >= cols * rows)
			vc->cursor_pos = cols * rows - 1;
		break;
	case 'K':
	{
		int mode = vc->csi_param_count > 0 ? vc->csi_params[0] : 0;

		row = vc->cursor_pos / cols;
		if (mode == 2)
		{
			for (i = 0; i < cols; i++)
				vc_put_cell(row, i, ' ', *color);
		}
		else if (mode == 1)
		{
			col = vc->cursor_pos % cols;
			for (i = 0; i <= col; i++)
				vc_put_cell(row, i, ' ', *color);
		}
		else
		{
			col = vc->cursor_pos % cols;
			for (i = col; i < cols; i++)
				vc_put_cell(row, i, ' ', *color);
		}
		break;
	}
	case 'G':
		col = (vc->csi_param_count > 0 ? vc->csi_params[0] : 1) - 1;
		if (col < 0)
			col = 0;
		if (col >= cols)
			col = cols - 1;
		vc->cursor_pos = (vc->cursor_pos / cols) * cols + col;
		break;
	case 'H':
	case 'f':
	{
		int crow = 1;
		int ccol = 1;

		if (vc->csi_param_count >= 1)
			crow = vc->csi_params[0];
		if (vc->csi_param_count >= 2)
			ccol = vc->csi_params[1];
		if (crow < 1)
			crow = 1;
		if (ccol < 1)
			ccol = 1;
		crow--;
		ccol--;
		if (crow >= rows)
			crow = rows - 1;
		if (ccol >= cols)
			ccol = cols - 1;
		vc->cursor_pos = crow * cols + ccol;
		break;
	}
	default:
		break;
	}
}

static int csi_feed(char c, int cols, int rows, uint8_t *color)
{
	if (vc->csi_state == CSI_ESC)
	{
		if (c == '[')
		{
			vc->csi_state = CSI_BRACKET;
			vc->csi_param = 0;
			vc->csi_param_count = 0;
			return 1;
		}
		if (c == ']')
		{
			vc->csi_state = CSI_OSC;
			vc->csi_osc_esc = 0;
			return 1;
		}
		csi_reset();
		return 0;
	}

	if (vc->csi_state == CSI_BRACKET)
	{
		if (c >= '0' && c <= '9')
		{
			vc->csi_param = vc->csi_param * 10 + (c - '0');
			return 1;
		}
		if (c == ';')
		{
			if (vc->csi_param_count < 4)
				vc->csi_params[vc->csi_param_count++] = vc->csi_param;
			vc->csi_param = 0;
			return 1;
		}
		if (c == '?')
		{
			vc->csi_priv = 1;
			return 1;
		}
		if (c >= 0x40 && c <= 0x7e)
		{
			if (vc->csi_param_count < 4)
				vc->csi_params[vc->csi_param_count++] = vc->csi_param;
			csi_apply(c, cols, rows, color);
			csi_reset();
			return 1;
		}
		csi_reset();
		return 0;
	}

	if (vc->csi_state == CSI_OSC)
	{
		/*
		 * OSC (xterm ctlseqs, ECMA-48 8.3.89): a string such as a window
		 * title or a hyperlink. It ends with BEL or ST (ESC \) and none of
		 * it is text: Linux's console drops it, and so does this one.
		 */
		if (vc->csi_osc_esc)
		{
			vc->csi_osc_esc = 0;
			if (c == '\\')
				csi_reset();
			return 1;
		}
		if ((unsigned char)c == 0x1b)
		{
			vc->csi_osc_esc = 1;
			return 1;
		}
		if ((unsigned char)c == 0x07)
			csi_reset();
		return 1;
	}

	if ((unsigned char)c == 0x1b)
	{
		vc->csi_state = CSI_ESC;
		return 1;
	}

	return 0;
}

static void render_erase_cursor(int cols, int rows, uint8_t color)
{
	(void)color;
	if (!vc->render_cursor_visible)
		return;
	if (vc->render_cursor_row < 0 || vc->render_cursor_row >= rows)
		return;
	if (vc->render_cursor_col < 0 || vc->render_cursor_col >= cols)
		return;
	/* Restore glyph wiped by the block cursor (ONLCR: CR paints col 0). */
	vc_put_cell(vc->render_cursor_row, vc->render_cursor_col,
			 vc->render_cursor_under_ch, vc->render_cursor_under_color);
	vc->render_cursor_visible = 0;
}

static void render_reset(uint8_t color)
{
	csi_reset();
	sgr_reset_attrs();
	/* Caller may pass an explicit clear color; keep SGR defaults unless
	 * it matches the composed default (typical product path). */
	vc->render_color = color;
	if (color == VT_COLOR_DEFAULT)
		sgr_compose(&vc->render_color);
	vc->render_cursor_visible = 0;
	vc->render_cursor_row = 0;
	vc->render_cursor_col = 0;
	vc->cursor_pos = 0;
	vc->alt_screen_active = 0;
	vc->alt_saved_rows = 0;
	vc->alt_saved_cols = 0;
	vc->alt_saved_cursor_pos = 0;
	vc_clear(color);
	if (vc_is_fg())
		(void)console_set_cursor(0, 0, 0);
}

static void render_putchar(char c, uint8_t color)
{
	int cols = render_cols();
	int rows = render_rows();
	int row;
	int col;
	uint8_t draw;

	(void)color;
	draw = vc->render_color;

	/* Guard against soft geometry / early boot (never divide by zero). */
	if (cols <= 0)
		cols = CONSOLE_WIDTH;
	if (rows <= 0)
		rows = CONSOLE_HEIGHT;

	if (csi_feed(c, cols, rows, &vc->render_color))
	{
		draw = vc->render_color;
		/*
		 * Only refresh the hardware cursor when a full CSI sequence
		 * completes (or civis). Intermediate ESC/[ / digits must not
		 * paint: output may wrap every glyph in DECTCEM hide/show.
		 */
		if (vc->csi_state == CSI_NONE)
		{
			if (vc->render_cursor_enabled)
				render_show_cursor(draw);
			else
				render_erase_cursor(cols, rows, draw);
		}
		return;
	}

	render_erase_cursor(cols, rows, draw);

	if (c == '\n')
	{
		csi_reset();
		vc->cursor_pos = (vc->cursor_pos / cols + 1) * cols;
		if (vc->cursor_pos >= cols * rows)
		{
			vc_scroll_up(draw);
			vc->cursor_pos = (rows - 1) * cols;
		}
	}
	else if (c == '\r')
	{
		csi_reset();
		vc->cursor_pos = (vc->cursor_pos / cols) * cols;
	}
	else if (c == '\b' || c == 127)
	{
		if (vc->cursor_pos > 0)
		{
			vc->cursor_pos--;
			row = vc->cursor_pos / cols;
			col = vc->cursor_pos % cols;
			vc_put_cell(row, col, ' ', draw);
		}
	}
	else if (c == '\t')
	{
		col = vc->cursor_pos % cols;
		{
			int next = (col + 8) & ~7;

			if (next >= cols)
			{
				vc->cursor_pos = (vc->cursor_pos / cols + 1) * cols;
				if (vc->cursor_pos >= cols * rows)
				{
					vc_scroll_up(draw);
					vc->cursor_pos = (rows - 1) * cols;
				}
			}
			else
			{
				vc->cursor_pos = (vc->cursor_pos / cols) * cols + next;
			}
		}
	}
	else if ((unsigned char)c >= ' ')
	{
		row = vc->cursor_pos / cols;
		col = vc->cursor_pos % cols;
		vc_put_cell(row, col, c, draw);
		vc->cursor_pos++;
		if (vc->cursor_pos >= cols * rows)
		{
			vc_scroll_up(draw);
			vc->cursor_pos = (rows - 1) * cols;
		}
	}

	if (vc->render_cursor_enabled)
		render_show_cursor(draw);
	else
		render_erase_cursor(cols, rows, draw);
}

/* Kernel text: draw with @attr; the SGR colour of the output stream is kept. */
static void render_putchar_attr(char c, uint8_t attr)
{
	uint8_t sgr_color = vc->render_color;

	vc->render_color = attr;
	render_putchar(c, attr);
	vc->render_color = sgr_color;
}

static void render_show_cursor(uint8_t color)
{
	int cols = render_cols();
	int rows = render_rows();
	int row = vc->cursor_pos / cols;
	int col = vc->cursor_pos % cols;
	uint8_t cur_color;
	uint16_t cell;

	(void)color;
	/* Only the foreground console has a cursor on the screen. */
	if (!vc_is_fg())
		return;
	if (!vc->render_cursor_enabled)
	{
		render_erase_cursor(cols, rows, color);
		if (row >= 0 && row < rows && col >= 0 && col < cols)
			(void)console_set_cursor(row, col, 0);
		return;
	}
	render_erase_cursor(cols, rows, color);

	if (row < 0 || row >= rows || col < 0 || col >= cols)
		return;

	if (console_set_cursor(row, col, 1))
		return;

	cell = vc_get_cell(row, col);
	vc->render_cursor_under_ch = (char)(cell & 0xFF);
	vc->render_cursor_under_color = (uint8_t)(cell >> 8);
	/* Invert fg/bg; draw without clobbering the shadow under-glyph. */
	cur_color = (uint8_t)(((vc->render_cursor_under_color & 0xF0) >> 4) |
			      ((vc->render_cursor_under_color & 0x0F) << 4));
	console_draw_cell(row, col, vc->render_cursor_under_ch, cur_color);
	vc->render_cursor_visible = 1;
	vc->render_cursor_row = row;
	vc->render_cursor_col = col;
}

static int render_cursor_x(void)
{
	int cols = render_cols();

	if (cols <= 0)
		return 0;
	return vc->cursor_pos % cols;
}

static int scrollback_cols(void)
{
	int cols = render_cols();

	if (cols > CONSOLE_MAX_WIDTH)
		cols = CONSOLE_MAX_WIDTH;
	if (cols < 1)
		cols = 1;
	return cols;
}

/*
 * Redraw the visible rows from the scrollback. first_line is the logical line
 * index of the top row (can be negative; then top rows are blank). The
 * bottom row shows line total_lines_written.
 */
static void redraw_from_scrollback(void)
{
	int cols = render_cols();
	int rows = render_rows();
	int first_line = (int)((long)vc->total_lines_written - (rows - 1) -
			       vc->scroll_offset);
	int row;
	int col;

	for (row = 0; row < rows; row++)
	{
		int line_idx = first_line + row;

		if (line_idx < 0)
		{
			for (col = 0; col < cols; col++)
				vc_put_cell(row, col, ' ', vc->scrollback_color);
		}
		else
		{
			size_t buf_idx = (size_t)line_idx % SCROLLBACK_LINES;
			int maxc = cols < CONSOLE_MAX_WIDTH ? cols : CONSOLE_MAX_WIDTH;

			for (col = 0; col < maxc; col++)
			{
				uint16_t cell = vc->scrollback[buf_idx][col];

				vc_put_cell(row, col, (char)(cell & 0xFF),
						 (uint8_t)(cell >> 8));
			}
			for (col = maxc; col < cols; col++)
				vc_put_cell(row, col, ' ', vc->scrollback_color);
		}
	}
	if (vc->scroll_offset == 0)
		vc->current_col = (size_t)(vc->cursor_pos % cols);
	else
		vc->cursor_pos = (rows - 1) * cols + (int)vc->current_col;
}

static void vc_scroll_view(int delta)
{
	int rows = render_rows();
	int max_scroll = (int)(vc->total_lines_written + 1) - rows;

	if (max_scroll < 0)
		max_scroll = 0;
	vc->scroll_offset += delta;
	if (vc->scroll_offset < 0)
		vc->scroll_offset = 0;
	if (vc->scroll_offset > max_scroll)
		vc->scroll_offset = max_scroll;
	redraw_from_scrollback();
}

/* A blank screen and scrollback, the cursor home, default attributes. */
static void vc_reset(uint8_t color)
{
	uint16_t blank = ((uint16_t)color << 8) | ' ';
	int i;
	int c;

	render_reset(color);
	vc->scrollback_color = color;
	vc->scroll_offset = 0;
	vc->total_lines_written = 0;
	vc->current_col = 0;

	for (i = 0; i < SCROLLBACK_LINES; i++)
	{
		for (c = 0; c < CONSOLE_MAX_WIDTH; c++)
			vc->scrollback[i][c] = blank;
	}
}

/*
 * The console was rebound to a screen of another size: the cursor keeps
 * its row and column, clipped (Linux vc_resize()).
 */
static void vt_follow_geometry(void)
{
	int cols = render_cols();
	int rows = render_rows();
	int row;
	int col;

	if (vc->seen_cols && (cols != vc->seen_cols || rows != vc->seen_rows))
	{
		row = vc->cursor_pos / vc->seen_cols;
		col = vc->cursor_pos % vc->seen_cols;
		if (row >= rows)
			row = rows - 1;
		if (col >= cols)
			col = cols - 1;
		vc->cursor_pos = row * cols + col;
	}
	vc->seen_cols = cols;
	vc->seen_rows = rows;
}

/*
 * One glyph into the renderer and the scrollback. @attr draws with @color
 * (kernel text) instead of the SGR colour of the output stream.
 */
static void vt_put(char c, uint8_t color, int attr)
{
	int cols;
	int pos;
	size_t line_idx;

	vt_follow_geometry();
	vc->scrollback_color = color;

	if (vc->scroll_offset > 0)
	{
		vc->scroll_offset = 0;
		redraw_from_scrollback();
	}

	if (attr)
		render_putchar_attr(c, color);
	else
		render_putchar(c, color);

	line_idx = vc->total_lines_written % SCROLLBACK_LINES;
	cols = scrollback_cols();
	if (c == '\n')
	{
		size_t j;

		for (j = vc->current_col; j < (size_t)cols; j++)
			vc->scrollback[line_idx][j] = (color << 8) | ' ';
		vc->total_lines_written++;
		vc->current_col = 0;
	}
	else if (c == '\b' || c == 127)
	{
		vc->current_col = (size_t)(vc->cursor_pos % cols);
		if (vc->current_col < (size_t)cols)
			vc->scrollback[line_idx][vc->current_col] = (color << 8) | ' ';
	}
	else if ((unsigned char)c >= ' ')
	{
		pos = vc->cursor_pos - 1;
		if (pos >= 0)
		{
			int sc = pos % cols;

			if (sc >= 0 && sc < cols)
				vc->scrollback[line_idx][sc] = (color << 8) | (uint8_t)c;
		}
		vc->current_col = (size_t)(vc->cursor_pos % cols);
	}
	else
	{
		vc->current_col = (size_t)(vc->cursor_pos % cols);
	}
}

/* Take vt_lock and draw on @console; NULL vc when it was not allocated. */
static unsigned long vt_begin(unsigned int console)
{
	unsigned long flags = 0;

	if (!vt_busted)
		flags = ir0_spin_lock_irqsave(&vt_lock);
	vc = console < VT_NR_CONSOLES ? vc_cons[console] : NULL;
	return flags;
}

static void vt_end(unsigned long flags)
{
	vc = vc_cons[fg_console];
	if (!vt_busted)
		ir0_spin_unlock_irqrestore(&vt_lock, flags);
}

void vt_scroll(int delta)
{
	unsigned long flags = vt_begin(fg_console);

	vc_scroll_view(delta);
	vt_end(flags);
}

void vt_clear(uint8_t color)
{
	unsigned long flags = vt_begin(fg_console);

	vc_reset(color);
	vt_end(flags);
}

void vt_init(void)
{
	unsigned long flags = vt_begin(0);
	int i;
	int c;

	vc->total_lines_written = 0;
	vc->current_col = 0;
	vc->scroll_offset = 0;
	for (i = 0; i < SCROLLBACK_LINES; i++)
		for (c = 0; c < CONSOLE_MAX_WIDTH; c++)
			vc->scrollback[i][c] = (vc->scrollback_color << 8) | ' ';
	vt_end(flags);
}

int vt_allocate(unsigned int console)
{
	struct vc_data *new;
	unsigned long flags;
	int raced;

	if (console >= VT_NR_CONSOLES)
		return -ENXIO;
	if (vt_allocated(console))
		return 0;
	new = kmalloc(sizeof(*new));
	if (!new)
		return -ENOMEM;
	flags = vt_begin(console);
	raced = vc != NULL;
	if (!raced)
	{
		/* Not the foreground one: the reset draws into its screen. */
		vc = new;
		vc->render_cursor_enabled = 1;
		vc_reset(VT_COLOR_DEFAULT);
		vc_cons[console] = new;
	}
	vt_end(flags);
	if (raced)
		kfree(new);
	return 0;
}

int vt_allocated(unsigned int console)
{
	/* Only an answer: whoever draws on it looks again under vt_lock. */
	return console < VT_NR_CONSOLES && vc_cons[console] != NULL;
}

unsigned int vt_foreground(void)
{
	return fg_console;
}

/*
 * Linux redraw_screen(): the shadow of the screen goes back to the console
 * that leaves, and the cells of @console come out.
 */
void vt_switch(unsigned int console)
{
	unsigned long flags = vt_begin(fg_console);
	struct vc_data *next;
	int rows = render_rows();
	int cols = render_cols();
	int r;
	int c;
	int switched = 0;

	next = console < VT_NR_CONSOLES ? vc_cons[console] : NULL;
	if (next && console != fg_console)
	{
		switched = 1;
		if (rows > CONSOLE_MAX_HEIGHT)
			rows = CONSOLE_MAX_HEIGHT;
		if (cols > CONSOLE_MAX_WIDTH)
			cols = CONSOLE_MAX_WIDTH;
		render_erase_cursor(cols, rows, vc->render_color);
		for (r = 0; r < rows; r++)
			for (c = 0; c < cols; c++)
				vc->screen[r][c] = console_get_cell(r, c);
		fg_console = console;
		vc = next;
		for (r = 0; r < rows; r++)
		{
			for (c = 0; c < cols; c++)
			{
				uint16_t cell = vc->screen[r][c];

				console_put_cell(r, c, (char)(cell & 0xFF),
						 (uint8_t)(cell >> 8));
			}
		}
		render_show_cursor(vc->render_color);
	}
	vt_end(flags);
	/* Linux complete_change_console(): after the screen, notify tty0/active. */
	if (switched)
		cons_active_notify();
}

void vt_write(unsigned int console, const char *buf, size_t len,
	      uint8_t color)
{
	unsigned long flags = vt_begin(console);
	size_t i;

	for (i = 0; vc && i < len; i++)
		vt_put(buf[i], color, 0);
	vt_end(flags);
}

void vt_putchar_attr(char c, uint8_t color)
{
	unsigned long flags = vt_begin(fg_console);

	vt_put(c, color, 1);
	vt_end(flags);
}

void vt_show_cursor(uint8_t color)
{
	unsigned long flags = vt_begin(fg_console);

	render_show_cursor(color);
	vt_end(flags);
}

int vt_cursor_x(void)
{
	unsigned long flags = vt_begin(fg_console);
	int x = render_cursor_x();

	vt_end(flags);
	return x;
}

/* Linux vt_console_print(): kernel messages go to the foreground console. */
static void vt_console_write(const char *str)
{
	unsigned long flags;

	if (!printk_to_screen || !str)
		return;
	flags = vt_begin(fg_console);
	for (; *str; str++)
		vt_put(*str, 0x07, 0);
	vt_end(flags);
}

/*
 * Linux vt_console_device(): "tty0", the foreground console's number (the
 * kernel writes to whichever it is).
 */
static const char *vt_console_device(uint32_t *devt)
{
	*devt = IR0_MKDEV(4, fg_console + 1U);
	return "tty0";
}

static struct console vt_console = {
	.name = "vt",
	.write = vt_console_write,
	.flags = CON_MIRROR | CON_CONSDEV,
	.device = vt_console_device,
};

void vt_register_printk_console(void)
{
	register_console(&vt_console);
}

int vt_printk_to_screen(void)
{
	return printk_to_screen;
}

void vt_printk_screen_off(void)
{
	printk_to_screen = 0;
}

void vt_printk_screen_on(void)
{
	/*
	 * Re-enable kernel text output to the active console. After the userspace
	 * handoff printk_to_screen is 0, so a panic drew nothing on the FB/GTK
	 * screen (print()/clear_screen() were gated). Turn it back on so the panic
	 * banner and the mirrored dump reach the screen, not just serial.
	 */
	printk_to_screen = 1;
	vt_busted = 1;
}

void vt_note_userspace_draw(size_t len)
{
	if (!printk_to_screen && console_use_framebuffer() &&
	    len > 0 && !userspace_gui_first_draw_tag)
	{
		userspace_gui_first_draw_tag = 1;
		klog_smoke("USERSPACE_FB_TEXT_FIRST_DRAW_OK");
	}
}

void vt_userspace_handoff(void)
{
	static const char ready[] = "IR0 console ready\n";

	vt_clear(IR0_CONSOLE_COLOR_DEFAULT);

	if (console_use_framebuffer())
		klog_smoke("CONSOLE_BACKEND_FB_OK");
	else
		klog_smoke("CONSOLE_BACKEND_VGA_OK");

	klog_smoke("PRINTK_SERIAL_CONSOLE_FB_HANDOFF_OK");
	console_backend_write(ready, sizeof(ready) - 1,
			      IR0_CONSOLE_COLOR_DEFAULT);
	klog_smoke("CONSOLE_GUI_VISIBLE_OK");
}
