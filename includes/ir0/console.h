/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Terminal ioctls, struct termios and struct winsize, and the console as the
 * kernel sees it. Terminals themselves are in <ir0/tty.h>.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

#define IR0_CONSOLE_TCGETS  0x5401u
#define IR0_CONSOLE_TCSETS  0x5402u
#define IR0_CONSOLE_TCSETSW 0x5403u
#define IR0_CONSOLE_TCSETSF 0x5404u
#define IR0_CONSOLE_TCFLSH  0x540Bu
#define IR0_TCIFLUSH        0u
#define IR0_TCOFLUSH        1u
#define IR0_TCIOFLUSH       2u
#define IR0_CONSOLE_TIOCGWINSZ 0x5413u
#define IR0_CONSOLE_TIOCSWINSZ 0x5414u
/* Linux FIONREAD / TIOCINQ — bytes available to read */
#define IR0_CONSOLE_FIONREAD 0x541Bu
/* Linux TIOCGPTN — get pty number (_IOR('T', 0x30, unsigned int)) */
#define IR0_TIOCGPTN 0x80045430u
/* Linux TIOCSPTLCK — lock/unlock pty (_IOW('T', 0x31, int)); no-op OK */
#define IR0_TIOCSPTLCK 0x40045431u
/* Linux TIOCPKT / TIOCGPKT — packet mode of a pty master */
#define IR0_TIOCPKT 0x5420u
#define IR0_TIOCGPKT 0x80045438u
/* Linux TIOCGPTPEER — open the slave of this master (_IO('T', 0x41)) */
#define IR0_TIOCGPTPEER 0x5441u
/* Linux TIOCSCTTY — make this the controlling terminal */
#define IR0_TIOCSCTTY 0x540Eu
/* Linux TIOCGPGRP / TIOCSPGRP — foreground process group */
#define IR0_TIOCGPGRP 0x540Fu
#define IR0_TIOCSPGRP 0x5410u
/* Linux TIOCGSID — the session a terminal belongs to */
#define IR0_TIOCGSID 0x5429u
/* Linux TIOCSTI — insert one byte into the input queue */
#define IR0_TIOCSTI 0x5412u

typedef unsigned int ir0_tcflag_t;
typedef unsigned char ir0_cc_t;

/*
 * Linux kernel uapi termios for TCGETS/TCSETS (asm-generic/termbits.h).
 * NCCS=19 → sizeof 36. A libc may expose a larger struct, but tcgetattr()
 * passes it directly to ioctl and Linux reads/writes this 36-byte prefix.
 */
#define IR0_NCCS 19

struct ir0_winsize
{
	uint16_t ws_row;
	uint16_t ws_col;
	uint16_t ws_xpixel;
	uint16_t ws_ypixel;
};

struct ir0_termios
{
	ir0_tcflag_t c_iflag;
	ir0_tcflag_t c_oflag;
	ir0_tcflag_t c_cflag;
	ir0_tcflag_t c_lflag;
	ir0_cc_t c_line;
	ir0_cc_t c_cc[IR0_NCCS];
};

/* c_iflag bits: Linux asm-generic/termbits.h (octal → hex). */
#define IR0_IFLAG_INLCR           (0x00000040u) /* 0000100 */
#define IR0_IFLAG_IGNCR           (0x00000080u) /* 0000200 */
#define IR0_IFLAG_ICRNL           (0x00000100u) /* 0000400 — was wrongly 0x400 (IXON) */
#define IR0_IFLAG_IXON            (0x00000400u) /* 0002000 */
#define IR0_CONSOLE_IFLAG_DEFAULT (IR0_IFLAG_ICRNL)
#define IR0_CONSOLE_OFLAG_DEFAULT (0x00000005u) /* ONLCR|OPOST */
#define IR0_CONSOLE_CFLAG_DEFAULT (0x00004B00u) /* CS8|CREAD|HUPCL */
/* ISIG|ICANON|ECHO|ECHOE|ECHOK|ECHONL — ECHONL keeps Enter visible with ECHO off. */
#define IR0_CONSOLE_LFLAG_DEFAULT (0x0000007Bu)
#define IR0_LFLAG_ISIG             (0x00000001u)
#define IR0_LFLAG_ICANON           (0x00000002u)
#define IR0_LFLAG_ECHO             (0x00000008u)
#define IR0_LFLAG_ECHOE            (0x00000010u)
#define IR0_LFLAG_ECHOK            (0x00000020u)
#define IR0_LFLAG_ECHONL           (0x00000040u)
#define IR0_LFLAG_NOFLSH           (0x00000080u)
#define IR0_OFLAG_ONLCR           (0x00000004u)
#define IR0_OFLAG_OPOST           (0x00000001u)
/* Linux asm-generic/termbits.h c_cc indices */
#define IR0_CC_VINTR              0
#define IR0_CC_VQUIT              1
#define IR0_CC_VERASE             2
#define IR0_CC_VEOF               4
#define IR0_CC_VTIME              5
#define IR0_CC_VMIN               6

/* The first program starts: the kernel's text leaves the screen to it. */
void ir0_console_on_userspace_attach(void);
int ir0_console_in_userspace(void);

/* Copy TTY output to the serial port, translating LF to CR LF. */
void tty_serial_mirror_set(int on);
void tty_serial_mirror_handoff(void);
void tty_serial_mirror_bytes(const char *str, size_t len);
