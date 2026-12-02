/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: linux_abi_tty.c
 * Description: Console and pty line discipline against Linux
 *              drivers/tty/n_tty.c: termios is stored as given, ICRNL is
 *              honoured as set, VINTR signals only the foreground process
 *              group and flushes input unless NOFLSH, completed lines queue,
 *              neither signal delivery nor execve(2) touches the terminal,
 *              and a pty master's writes go through the slave's ICANON,
 *              ECHO and ISIG. Console input comes from TIOCSTI. One case
 *              per divergence; each passes on Linux with the runner as
 *              init.
 *              Built with the conformance runner
 *              (make ir0-selftest-tty-abi-{x86,arm64}).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "conf.h"

/* asm-generic/ioctls.h and termbits.h: the same values on x86_64 and arm64. */
#define T_TCGETS   0x5401
#define T_TCSETS   0x5402
#define T_TCFLSH   0x540B
#define T_TIOCSTI  0x5412
#define T_FIONREAD 0x541B
#define T_TCIFLUSH 0

#define T_OPOST  0000001u
#define T_ONLCR  0000004u
#define T_INLCR  0000100u
#define T_IGNCR  0000200u
#define T_ICRNL  0000400u
#define T_ISIG   0000001u
#define T_ICANON 0000002u
#define T_ECHO   0000010u
#define T_NOFLSH 0000200u
#define T_VINTR  0

#define WAIT_MS 5000L

/* Kernel struct termios (TCGETS/TCSETS), NCCS = 19. */
struct kterm
{
	unsigned int c_iflag;
	unsigned int c_oflag;
	unsigned int c_cflag;
	unsigned int c_lflag;
	unsigned char c_line;
	unsigned char c_cc[19];
};

static struct kterm g_saved;
static volatile int g_hits;

static void on_signal(int sig)
{
	(void)sig;
	g_hits++;
}

static long tty_get(struct kterm *t)
{
	return S3(SYS_ioctl, 0, T_TCGETS, t);
}

static long tty_set(const struct kterm *t)
{
	return S3(SYS_ioctl, 0, T_TCSETS, t);
}

static long tty_avail(void)
{
	int n = -1;
	long r = S3(SYS_ioctl, 0, T_FIONREAD, &n);

	return r != 0 ? r : n;
}

static long tty_sti(const char *s)
{
	long r;

	for (; *s; s++)
	{
		r = S3(SYS_ioctl, 0, T_TIOCSTI, s);
		if (r != 0)
			return r;
	}
	return 0;
}

/*
 * Put the console in canonical mode with @lflag (no echo, so injected bytes
 * stay off the log) and an empty input queue; the original termios comes
 * back in tty_case_end().
 */
static long tty_case_begin(unsigned int iflag_clear, unsigned int lflag)
{
	struct kterm t;
	long r;

	r = tty_get(&g_saved);
	if (r != 0)
		return r;
	t = g_saved;
	t.c_iflag &= ~iflag_clear;
	t.c_lflag = lflag;
	t.c_cc[T_VINTR] = 3;
	r = tty_set(&t);
	if (r != 0)
		return r;
	return S3(SYS_ioctl, 0, T_TCFLSH, T_TCIFLUSH);
}

static int tty_case_end(int verdict)
{
	(void)S3(SYS_ioctl, 0, T_TCFLSH, T_TCIFLUSH);
	(void)tty_set(&g_saved);
	return verdict;
}

/* drivers/tty/tty_io.c tiocsti(): the byte enters the line discipline. */
static int tiocsti_queues_input(void)
{
	char buf[8];

	EXPECT(tty_case_begin(0, T_ICANON), 0);
	EXPECT(tty_sti("ok\n"), 0);
	EXPECT(tty_avail(), 3);
	EXPECT(S3(SYS_read, 0, buf, sizeof(buf)), 3);
	CHECK(rt_memeq(buf, "ok\n", 3));
	return CONF_PASS;
}

int tty_tiocsti_queues_input(void)
{
	return tty_case_end(tiocsti_queues_input());
}

/*
 * drivers/tty/tty_ioctl.c set_termios() stores the caller's termios as
 * given: canonical mode does not bring ICRNL back.
 */
static int tcsets_keeps_icrnl_clear(void)
{
	struct kterm got;

	EXPECT(tty_case_begin(T_ICRNL, T_ICANON), 0);
	EXPECT(tty_get(&got), 0);
	EXPECT(got.c_iflag & T_ICRNL, 0);
	return CONF_PASS;
}

int tty_tcsets_keeps_icrnl_clear(void)
{
	return tty_case_end(tcsets_keeps_icrnl_clear());
}

/*
 * n_tty_receive_char_special(): CR becomes NL only under ICRNL. Without
 * it a canonical line keeps CR as data and ends at NL.
 */
static int canon_cr_is_data_without_icrnl(void)
{
	char buf[16];

	EXPECT(tty_case_begin(T_ICRNL | T_IGNCR | T_INLCR, T_ICANON), 0);
	EXPECT(tty_sti("a\rb\n"), 0);
	EXPECT(tty_avail(), 4);
	EXPECT(S3(SYS_read, 0, buf, sizeof(buf)), 4);
	CHECK(rt_memeq(buf, "a\rb\n", 4));
	return CONF_PASS;
}

int tty_canon_cr_is_data_without_icrnl(void)
{
	return tty_case_end(canon_cr_is_data_without_icrnl());
}

/*
 * n_tty.c: a completed line waits in read_buf behind the lines not read
 * yet, and canon_copy_from_read_buf() returns one line per read(2).
 */
static int canon_lines_queue(void)
{
	char buf[16];

	EXPECT(tty_case_begin(0, T_ICANON), 0);
	EXPECT(tty_sti("ab\ncd\n"), 0);
	EXPECT(tty_avail(), 6);
	EXPECT(S3(SYS_read, 0, buf, sizeof(buf)), 3);
	CHECK(rt_memeq(buf, "ab\n", 3));
	EXPECT(S3(SYS_read, 0, buf, sizeof(buf)), 3);
	CHECK(rt_memeq(buf, "cd\n", 3));
	return CONF_PASS;
}

int tty_canon_lines_queue(void)
{
	return tty_case_end(canon_lines_queue());
}

/*
 * n_tty.c __isig(): VINTR signals the terminal's foreground process
 * group. A terminal nobody made a controlling terminal has none, so the
 * character signals nobody, the process that typed it included.
 */
static int vintr_without_foreground_signals_nobody(void)
{
	int i;

	EXPECT(rt_sigaction(SIGINT, on_signal, 0, 0), 0);
	EXPECT(tty_case_begin(0, T_ISIG | T_ICANON), 0);
	EXPECT(tty_sti("\003"), 0);
	for (i = 0; i < 8; i++)
		(void)S0(SYS_getpid);
	EXPECT(g_hits, 0);
	return CONF_PASS;
}

int tty_vintr_without_foreground_signals_nobody(void)
{
	return tty_case_end(vintr_without_foreground_signals_nobody());
}

/* n_tty.c isig(): without NOFLSH, VINTR also discards queued input. */
static int vintr_flushes_input(void)
{
	EXPECT(rt_sigaction(SIGINT, SIG_IGN, 0, 0), 0);
	EXPECT(tty_case_begin(0, T_ISIG | T_ICANON), 0);
	EXPECT(tty_sti("abc\n"), 0);
	EXPECT(tty_avail(), 4);
	EXPECT(tty_sti("\003"), 0);
	EXPECT(tty_avail(), 0);
	return CONF_PASS;
}

int tty_vintr_flushes_input(void)
{
	return tty_case_end(vintr_flushes_input());
}

/* n_tty.c isig(): with NOFLSH, VINTR only signals; the input stays. */
static int vintr_noflsh_keeps_input(void)
{
	EXPECT(rt_sigaction(SIGINT, SIG_IGN, 0, 0), 0);
	EXPECT(tty_case_begin(0, T_ISIG | T_ICANON | T_NOFLSH), 0);
	EXPECT(tty_sti("abc\n"), 0);
	EXPECT(tty_sti("\003"), 0);
	EXPECT(tty_avail(), 4);
	return CONF_PASS;
}

int tty_vintr_noflsh_keeps_input(void)
{
	return tty_case_end(vintr_noflsh_keeps_input());
}

/*
 * kernel/signal.c delivers and returns from a handler without touching any
 * terminal: a SIGINT sent with kill(2) leaves the queued line in place.
 */
static int caught_signal_keeps_input(void)
{
	EXPECT(rt_sigaction(SIGINT, on_signal, 0, 0), 0);
	EXPECT(tty_case_begin(0, T_ICANON), 0);
	EXPECT(tty_sti("abc\n"), 0);
	EXPECT(S2(SYS_kill, S0(SYS_getpid), SIGINT), 0);
	EXPECT(g_hits, 1);
	EXPECT(tty_avail(), 4);
	return CONF_PASS;
}

int tty_caught_signal_keeps_input(void)
{
	return tty_case_end(caught_signal_keeps_input());
}

/* fs/exec.c: execve(2) leaves the terminal's termios as the caller set it. */
static int exec_keeps_termios(void)
{
	char num[24];
	char *argv[5];
	int status = 0;
	long pid;

	EXPECT(tty_case_begin(0, T_ICANON), 0);
	num[0] = '\0';
	rt_catn(num, sizeof(num), (long)T_ECHO);
	argv[0] = (char *)conf_self;
	argv[1] = (char *)"--probe";
	argv[2] = (char *)"lflag_clear";
	argv[3] = num;
	argv[4] = 0;
	pid = rt_fork();
	CHECK(pid >= 0);
	if (pid == 0)
	{
		(void)S3(SYS_execve, conf_self, argv, 0);
		rt_exit(121);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(RT_EXITED(status));
	EXPECT(RT_EXITCODE(status), 0);
	return CONF_PASS;
}

int tty_exec_keeps_termios(void)
{
	return tty_case_end(exec_keeps_termios());
}

static long tty_puts(long fd, const char *s)
{
	long n = (long)rt_strlen(s);

	return S3(SYS_write, fd, s, n) == n ? 0 : -1;
}

/*
 * drivers/tty/n_tty.c do_output_char(): with OPOST|ONLCR a NL leaves the
 * tty as CR NL, once; without ONLCR it leaves as NL. The bytes are checked
 * on the serial log by scripts/tty_serial_onlcr.py (the guest cannot see
 * them): the *_SET lines must end in CR NL, the *_CLEAR lines in a bare NL,
 * both on stdout and on an fd that opened /dev/console.
 */
static int console_onlcr_once(void)
{
	struct kterm t;
	long fd;

	EXPECT(tty_case_begin(0, T_ICANON | T_ISIG), 0);
	EXPECT(tty_get(&t), 0);
	CHECK((t.c_oflag & (T_OPOST | T_ONLCR)) == (T_OPOST | T_ONLCR));
	fd = S4(SYS_openat, AT_FDCWD, "/dev/console", O_WRONLY, 0);
	CHECK(fd >= 0);
	EXPECT(tty_puts(1, "IR0_ONLCR_SET\n"), 0);
	EXPECT(tty_puts(fd, "IR0_ONLCR_TTY_SET\n"), 0);
	t.c_oflag &= ~T_ONLCR;
	EXPECT(tty_set(&t), 0);
	EXPECT(tty_puts(1, "IR0_ONLCR_CLEAR\n"), 0);
	EXPECT(tty_puts(fd, "IR0_ONLCR_TTY_CLEAR\n"), 0);
	(void)S1(SYS_close, fd);
	return CONF_PASS;
}

int tty_console_onlcr_once(void)
{
	return tty_case_end(console_onlcr_once());
}

/*
 * Pseudo-terminals. A master write is the slave's input and runs through
 * the slave's line discipline (drivers/tty/pty.c pty_write() into n_tty):
 * ICANON holds bytes until a line completes, ECHO sends them back to the
 * master through the slave's output processing, and ISIG signals the
 * slave's foreground process group. Each pair starts from the default
 * termios (ICANON, ECHO, ISIG, ICRNL, OPOST|ONLCR).
 */
#define T_TIOCSCTTY  0x540E
#define T_TIOCGPTN   0x80045430UL
#define T_TIOCSPTLCK 0x40045431UL
#define PTY_WAIT_MS  1000L

static long g_pty_master = -1;
static long g_pty_slave = -1;

static long pty_open_master(void)
{
	long fd = S4(SYS_openat, AT_FDCWD, "/dev/ptmx",
		     O_RDWR | O_NOCTTY | O_NONBLOCK, 0);

	/* The Linux runner boots with no devpts; IR0 always has /dev/ptmx. */
	if (fd == -ENOENT)
	{
		(void)S3(SYS_mkdirat, AT_FDCWD, "/dev/pts", 0755);
		(void)S5(SYS_mount, "devpts", "/dev/pts", "devpts", 0,
			 "ptmxmode=666");
		fd = S4(SYS_openat, AT_FDCWD, "/dev/pts/ptmx",
			O_RDWR | O_NOCTTY | O_NONBLOCK, 0);
	}
	return fd;
}

/* Name of the slave of g_pty_master, "/dev/pts/<n>". */
static long pty_slave_path(char *path, size_t cap)
{
	unsigned int n = 0;
	int unlock = 0;
	long r;

	r = S3(SYS_ioctl, g_pty_master, T_TIOCSPTLCK, &unlock);
	if (r != 0)
		return r;
	r = S3(SYS_ioctl, g_pty_master, T_TIOCGPTN, &n);
	if (r != 0)
		return r;
	rt_copy(path, "/dev/pts/", 10);
	rt_catn(path, cap, (long)n);
	return 0;
}

static long pty_case_begin(void)
{
	char path[24];
	long r;

	g_pty_master = pty_open_master();
	if (g_pty_master < 0)
		return g_pty_master;
	r = pty_slave_path(path, sizeof(path));
	if (r != 0)
		return r;
	g_pty_slave = S4(SYS_openat, AT_FDCWD, path,
			 O_RDWR | O_NOCTTY | O_NONBLOCK, 0);
	return g_pty_slave < 0 ? g_pty_slave : 0;
}

static int pty_case_end(int verdict)
{
	if (g_pty_slave >= 0)
		(void)S1(SYS_close, g_pty_slave);
	if (g_pty_master >= 0)
		(void)S1(SYS_close, g_pty_master);
	g_pty_slave = -1;
	g_pty_master = -1;
	return verdict;
}

/* Non-blocking reads of @fd until @want bytes came or PTY_WAIT_MS passed. */
static long pty_read_wait(long fd, char *buf, size_t want)
{
	long deadline = rt_now_ms() + PTY_WAIT_MS;
	size_t got = 0;

	while (got < want)
	{
		long r = S3(SYS_read, fd, buf + got, want - got);

		if (r > 0)
		{
			got += (size_t)r;
			continue;
		}
		if (rt_now_ms() >= deadline)
			break;
		rt_sleep_ms(10);
	}
	return (long)got;
}

/* n_tty_read(): in canonical mode a partial line is not readable yet. */
static int pty_canon_waits_for_line(void)
{
	char buf[8];

	EXPECT(pty_case_begin(), 0);
	EXPECT(tty_puts(g_pty_master, "ab"), 0);
	rt_sleep_ms(100);
	EXPECT_ERR(S3(SYS_read, g_pty_slave, buf, sizeof(buf)), EAGAIN);
	EXPECT(tty_puts(g_pty_master, "\n"), 0);
	EXPECT(pty_read_wait(g_pty_slave, buf, 3), 3);
	CHECK(rt_memeq(buf, "ab\n", 3));
	return CONF_PASS;
}

int tty_pty_canon_waits_for_line(void)
{
	return pty_case_end(pty_canon_waits_for_line());
}

/* n_tty echo: the typed line comes back to the master, NL as CR NL. */
static int pty_echo_to_master(void)
{
	char buf[8];

	EXPECT(pty_case_begin(), 0);
	EXPECT(tty_puts(g_pty_master, "hi\n"), 0);
	EXPECT(pty_read_wait(g_pty_master, buf, 4), 4);
	CHECK(rt_memeq(buf, "hi\r\n", 4));
	EXPECT(pty_read_wait(g_pty_slave, buf, 3), 3);
	CHECK(rt_memeq(buf, "hi\n", 3));
	return CONF_PASS;
}

int tty_pty_echo_to_master(void)
{
	return pty_case_end(pty_echo_to_master());
}

/* Without ECHO the master reads nothing back; the slave gets the line. */
static int pty_echo_off(void)
{
	struct kterm t;
	char buf[8];

	EXPECT(pty_case_begin(), 0);
	EXPECT(S3(SYS_ioctl, g_pty_slave, T_TCGETS, &t), 0);
	t.c_lflag &= ~T_ECHO;
	EXPECT(S3(SYS_ioctl, g_pty_slave, T_TCSETS, &t), 0);
	EXPECT(tty_puts(g_pty_master, "x\n"), 0);
	EXPECT(pty_read_wait(g_pty_slave, buf, 2), 2);
	CHECK(rt_memeq(buf, "x\n", 2));
	EXPECT(pty_read_wait(g_pty_master, buf, 1), 0);
	return CONF_PASS;
}

int tty_pty_echo_off(void)
{
	return pty_case_end(pty_echo_off());
}

/* Without ICANON every byte is readable at once, no line needed. */
static int pty_raw_bytes_readable(void)
{
	struct kterm t;
	char buf[8];

	EXPECT(pty_case_begin(), 0);
	EXPECT(S3(SYS_ioctl, g_pty_slave, T_TCGETS, &t), 0);
	t.c_lflag &= ~(T_ICANON | T_ECHO);
	EXPECT(S3(SYS_ioctl, g_pty_slave, T_TCSETS, &t), 0);
	EXPECT(tty_puts(g_pty_master, "ab"), 0);
	EXPECT(pty_read_wait(g_pty_slave, buf, 2), 2);
	CHECK(rt_memeq(buf, "ab", 2));
	return CONF_PASS;
}

int tty_pty_raw_bytes_readable(void)
{
	return pty_case_end(pty_raw_bytes_readable());
}

/*
 * n_tty isig(): VINTR on the master signals the slave's foreground process
 * group (a child that made the slave its controlling terminal) and drops
 * the partial line.
 */
static int pty_vintr_signals_foreground(void)
{
	char path[24];
	char buf[8];
	int status = 0;
	long pid;

	EXPECT(pty_case_begin(), 0);
	EXPECT(pty_slave_path(path, sizeof(path)), 0);
	pid = rt_fork();
	CHECK(pid >= 0);
	if (pid == 0)
	{
		long fd;

		if (S0(SYS_setsid) < 0)
			rt_exit(120);
		fd = S4(SYS_openat, AT_FDCWD, path, O_RDWR | O_NOCTTY, 0);
		if (fd < 0 || S3(SYS_ioctl, fd, T_TIOCSCTTY, 0) != 0)
			rt_exit(121);
		rt_sleep_ms(WAIT_MS);
		rt_exit(0);
	}
	rt_sleep_ms(300);
	EXPECT(tty_puts(g_pty_master, "abc"), 0);
	EXPECT(tty_puts(g_pty_master, "\003"), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(RT_SIGNALED(status));
	EXPECT(RT_TERMSIG(status), SIGINT);
	EXPECT(tty_puts(g_pty_master, "d\n"), 0);
	EXPECT(pty_read_wait(g_pty_slave, buf, 2), 2);
	CHECK(rt_memeq(buf, "d\n", 2));
	return CONF_PASS;
}

int tty_pty_vintr_signals_foreground(void)
{
	return pty_case_end(pty_vintr_signals_foreground());
}
