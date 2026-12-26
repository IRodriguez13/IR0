/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * A compiled arm64 program for the kernel with the real emulator
 * (make smoke-wasm-kwemu): glibc's start-up, floating point and vectors,
 * fork and copy-on-write, a handler of SIGSEGV, threads and files. The same
 * source is /sbin/init, linked statically, and /bin/dynamic, that init runs
 * and that the dynamic linker loads.
 */

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

#define THREADS 4
#define TURNS 20000

static int failed;
static int number;
static const char *who;

static void check(int ok, const char *what)
{
	printf("%s %d %s: %s\n", ok ? "ok" : "not ok", ++number, who, what);
	fflush(stdout);
	failed += !ok;
}

static void test_uname(void)
{
	struct utsname u;

	check(uname(&u) == 0 && strcmp(u.machine, "aarch64") == 0,
	      "an aarch64 machine");
}

static void test_float(void)
{
	double sum = 0.0;
	char text[64];

	for (int i = 1; i <= 100000; i++)
		sum += 1.0 / ((double)i * i);
	snprintf(text, sizeof(text), "%.9f %.3e %a", sqrt(6 * sum), 1.0 / 3, 0.1);
	check(strcmp(text, "3.141583104 3.333e-01 0x1.999999999999ap-4") == 0, text);
}

/* Long enough for the compiler's vector loop, and for libc's memcpy(). */
static void test_vectors(void)
{
	static uint32_t from[4096], to[4096];
	uint32_t sum = 0;

	for (uint32_t i = 0; i < 4096; i++)
		from[i] = i * 2654435761u;
	memcpy(to, from, sizeof(to));
	for (int i = 0; i < 4096; i++)
		sum += to[i] ^ (to[i] >> 7);
	check(sum == 0x1c1a8800u && memcmp(from, to, sizeof(to)) == 0,
	      "vector loops and memcpy");
}

static void test_fork(void)
{
	size_t len = 1 << 20;
	unsigned char *m = malloc(len);
	int status = -1;
	pid_t pid;

	memset(m, 1, len);
	pid = fork();
	if (pid == 0)
	{
		memset(m, 7, len);
		_exit(m[12345]);
	}
	waitpid(pid, &status, 0);
	check(pid > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 7 &&
		      m[12345] == 1,
	      "fork, copy-on-write and wait");
	free(m);
}

static sigjmp_buf back;
static void *volatile fault_at;

static void on_segv(int sig, siginfo_t *info, void *context)
{
	(void)sig;
	(void)context;
	fault_at = info->si_addr;
	siglongjmp(back, 1);
}

static void test_segv(void)
{
	struct sigaction sa = { .sa_sigaction = on_segv, .sa_flags = SA_SIGINFO };
	long page = sysconf(_SC_PAGESIZE);
	char *p = mmap(NULL, page, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	sigaction(SIGSEGV, &sa, NULL);
	if (sigsetjmp(back, 1) == 0)
		*(volatile char *)(p + 5) = 1;
	signal(SIGSEGV, SIG_DFL);
	check(fault_at == p + 5, "SIGSEGV at the address of a write");
	munmap(p, page);
}

static atomic_int shared;
static int guarded;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static void *turns(void *arg)
{
	for (int i = 0; i < TURNS; i++)
	{
		atomic_fetch_add(&shared, 1);
		pthread_mutex_lock(&lock);
		guarded++;
		pthread_mutex_unlock(&lock);
	}
	return arg;
}

static void test_threads(void)
{
	pthread_t t[THREADS];
	int started = 0;

	while (started < THREADS &&
	       pthread_create(&t[started], NULL, turns, NULL) == 0)
		started++;
	for (int i = 0; i < started; i++)
		pthread_join(t[i], NULL);
	check(started == THREADS && atomic_load(&shared) == THREADS * TURNS &&
		      guarded == THREADS * TURNS,
	      "four threads, an atomic and a mutex");
}

static void test_file(void)
{
	static const char path[] = "/tmp/wasm-guest";
	char text[32] = "";
	FILE *f = fopen(path, "w");

	if (f)
	{
		fputs("written\n", f);
		fclose(f);
	}
	f = fopen(path, "r");
	if (f)
	{
		if (!fgets(text, sizeof(text), f))
			text[0] = '\0';
		fclose(f);
	}
	check(strcmp(text, "written\n") == 0 && unlink(path) == 0,
	      "a file of the disk");
}

static int run_dynamic(void)
{
	int status = -1;
	pid_t pid = fork();

	if (pid == 0)
	{
		execl("/bin/dynamic", "dynamic", (char *)NULL);
		printf("# execl: %s\n", strerror(errno));
		fflush(stdout);
		_exit(127);
	}
	waitpid(pid, &status, 0);
	return pid > 0 && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

int main(void)
{
	int init = getpid() == 1;

	who = init ? "static" : "dynamic";
	test_uname();
	test_float();
	test_vectors();
	test_fork();
	test_segv();
	test_threads();
	test_file();
	if (!init)
		return failed;
	check(run_dynamic() == 0, "the dynamic program ended well");
	printf("wasm guest: %s\n", failed ? "FAILED" : "all done");
	fflush(stdout);
	sync();
	reboot(RB_POWER_OFF);
	return 1;
}
