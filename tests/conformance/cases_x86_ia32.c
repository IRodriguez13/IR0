/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Programs with a start code of their own (x86/): what a new image finds in
 * its registers. x86-64 only: the other ISAs report TCONF.
 */

#include "conf.h"

#ifdef __x86_64__

#define WAIT_MS 10000L

/* A program of x86/, linked in as bytes: conf_<name> up to conf_<name>_end. */
#define EMBED(name, path)                                                    \
	__asm__(".pushsection .rodata\n"                                     \
		".globl conf_" #name ", conf_" #name "_end\n"                \
		"conf_" #name ":\n"                                          \
		"	.incbin \"" path "\"\n"                              \
		"conf_" #name "_end:\n"                                      \
		".popsection\n");                                            \
	extern const unsigned char conf_##name[], conf_##name##_end[]

EMBED(regs64, X86_REGS64);

/* Write @len bytes of a program to @path. */
static long program_file(const char *path, const void *image, long len)
{
	const char *p = image;
	long fd;
	long n;

	S1(SYS_unlink, path);
	fd = S3(SYS_open, path, O_WRONLY | O_CREAT | O_TRUNC, 0755);
	if (fd < 0)
		return fd;
	while (len > 0)
	{
		n = S3(SYS_write, fd, p, len);
		if (n <= 0)
			break;
		p += n;
		len -= n;
	}
	S1(SYS_close, fd);
	return len == 0 ? 0 : -EIO;
}

/* Run it: its wait status, or -errno; 126 is the exit of a failed exec. */
static long program_status(const char *path, char *const argv[],
			   char *const envp[])
{
	int status;
	long pid = rt_fork();
	long r;

	if (pid < 0)
		return pid;
	if (pid == 0)
	{
		S3(SYS_execve, path, argv, envp);
		rt_exit(126);
	}
	r = conf_child_status(pid, &status, WAIT_MS);
	return r < 0 ? r : status;
}

/* A new program sees nothing of what the kernel had in the registers. */
int x86_exec_registers(void)
{
	char *argv[] = { "regs64", 0 };

	EXPECT(program_file("regs64", conf_regs64,
			    conf_regs64_end - conf_regs64), 0);
	EXPECT(program_status("regs64", argv, 0), 0);
	S1(SYS_unlink, "regs64");
	return CONF_PASS;
}

#else

#define X86_ONLY(name)                                                       \
	int name(void)                                                       \
	{                                                                    \
		return CONF_TCONF;                                           \
	}

X86_ONLY(x86_exec_registers)

#endif
