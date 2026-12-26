/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 — kselftest of the Linux USB and Bluetooth interfaces.
 *
 * The same binary runs on the host and as IR0 init. Each case checks a
 * contract that Linux already defines, and prints what it observed so the
 * two runs can be compared.
 */

#include "ir0/ksft.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef AF_BLUETOOTH
#define AF_BLUETOOTH 31
#endif
#define BTPROTO_HCI 1
#define HCIGETDEVINFO 0x800448d3u

struct sockaddr_hci
{
	uint16_t hci_family;
	uint16_t hci_dev;
	uint16_t hci_channel;
};

struct hci_dev_info
{
	uint16_t dev_id;
	char name[8];
	uint8_t bdaddr[6];
	uint8_t rest[64];
};

static int g_hci_fd = -1;
static int g_hci_bound;

static void ksft_skip(const char *name, const char *why)
{
	char nbuf[12];
	unsigned int nlen;

	g_ksft.current++;
	g_ksft.skipped++;
	nlen = ksft_u32_to_dec(g_ksft.current, nbuf);
	ksft_write_lit("ok ");
	(void)write(1, nbuf, nlen);
	ksft_write_lit(" ");
	ksft_write_lit(name);
	ksft_write_lit(" # SKIP ");
	ksft_write_lit(why);
	ksft_write_lit("\n");
}

static int read_text(const char *path, char *buf, size_t len)
{
	int fd = open(path, O_RDONLY);
	ssize_t n;

	if (fd < 0)
		return -1;
	n = read(fd, buf, len - 1);
	close(fd);
	if (n < 0)
		return -1;
	buf[n] = '\0';
	return (int)n;
}

/*
 * read(2) with a known value in every SSE register: the ABI says that a
 * system call keeps them, so the driver behind @path must not use them.
 * Returns the number of registers that changed, or -1 without the file.
 */
static int sse_changed_by_read(const char *path)
{
	static uint8_t want[16][16] __attribute__((aligned(16)));
	static uint8_t got[16][16] __attribute__((aligned(16)));
	char buf[256];
	int fd = open(path, O_RDONLY);
	int changed = 0;
	long ret = 0;

	if (fd < 0)
		return -1;
	for (int i = 0; i < 16; i++)
		memset(want[i], 0xa0 + i, sizeof(want[i]));
#define REGS(op) \
	op(0) op(1) op(2) op(3) op(4) op(5) op(6) op(7) \
	op(8) op(9) op(10) op(11) op(12) op(13) op(14) op(15)
#define LOAD(n) "movaps " #n "*16(%[want]), %%xmm" #n "\n\t"
#define STORE(n) "movaps %%xmm" #n ", " #n "*16(%[got])\n\t"
	__asm__ volatile(REGS(LOAD) "syscall\n\t" REGS(STORE)
			 : "+a"(ret)
			 : "D"((long)fd), "S"(buf), "d"(sizeof(buf)),
			   [want] "r"(want), [got] "r"(got)
			 : "rcx", "r11", "memory", "xmm0", "xmm1", "xmm2",
			   "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8",
			   "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14",
			   "xmm15");
	close(fd);
	for (int i = 0; i < 16; i++)
		changed += memcmp(want[i], got[i], sizeof(want[i])) != 0;
	return changed;
}

static void test_sse_registers_kept(void)
{
	static const char *const paths[] = {
		"/proc/self/stat",
		"/proc/bluetooth/scan",
		"/proc/bluetooth/devices",
		"/sys/class/bluetooth/hci0/address",
	};
	int changed = 0;

	for (unsigned int i = 0; i < sizeof(paths) / sizeof(paths[0]); i++)
	{
		int n = sse_changed_by_read(paths[i]);

		if (n > 0)
			changed += n;
	}
	ksft_print_num("sse_registers_changed", changed);
	ksft_test_result(changed == 0, "sse_registers_kept");
}

int main(void)
{
	struct sockaddr_hci addr;
	int pass;

	ksft_set_plan(5);

	g_hci_fd = socket(AF_BLUETOOTH, SOCK_RAW, BTPROTO_HCI);
	pass = g_hci_fd >= 0 || errno == EAFNOSUPPORT;
	ksft_print_num("hci_socket_errno", g_hci_fd >= 0 ? 0 : errno);
	ksft_test_result(pass, "hci_socket");
	if (!pass)
		return ksft_exit();

	if (g_hci_fd < 0)
	{
		ksft_skip("hci_bind", "no AF_BLUETOOTH");
		ksft_skip("hci_address", "no AF_BLUETOOTH");
	}
	else
	{
		memset(&addr, 0, sizeof(addr));
		addr.hci_family = AF_BLUETOOTH;
		if (bind(g_hci_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0)
		{
			g_hci_bound = 1;
			pass = 1;
		}
		else
			pass = errno == ENODEV || errno == EPERM || errno == EBUSY;
		ksft_print_num("hci_bind_errno", g_hci_bound ? 0 : errno);
		ksft_test_result(pass, "hci_bind");

		if (!g_hci_bound)
			ksft_skip("hci_address", "controller not bound");
		else
		{
			struct hci_dev_info info;
			char sysfs[32];
			char want[32];

			memset(&info, 0, sizeof(info));
			pass = ioctl(g_hci_fd, HCIGETDEVINFO, &info) == 0;
			if (pass && read_text("/sys/class/bluetooth/hci0/address",
					      sysfs, sizeof(sysfs)) > 0)
			{
				snprintf(want, sizeof(want),
					 "%02X:%02X:%02X:%02X:%02X:%02X",
					 info.bdaddr[5], info.bdaddr[4],
					 info.bdaddr[3], info.bdaddr[2],
					 info.bdaddr[1], info.bdaddr[0]);
				pass = strncmp(sysfs, want, 17) == 0;
				ksft_test_result(pass, "hci_address");
			}
			else
				ksft_skip("hci_address", "no sysfs address");
		}
		close(g_hci_fd);
	}

	{
		int fd = open("/dev/bus/usb/001/001", O_RDONLY);
		char vendor[16];
		char busnum[16];
		char devnum[16];
		uint8_t desc[18];
		char cached[32];
		int found = 0;

		if (fd < 0)
		{
			pass = errno == ENOENT &&
			       access("/sys/bus/usb/devices/usb1/idVendor", R_OK) != 0;
			ksft_print_num("usb_open_errno", errno);
		}
		else
		{
			pass = read(fd, desc, sizeof(desc)) == 18 &&
			       desc[0] == 18 && desc[1] == 1;
			close(fd);
			/* The root hub is device 1; lsusb reads these of it. */
			found = read_text("/sys/bus/usb/devices/usb1/descriptors",
					  cached, sizeof(cached)) >= 18 &&
				(unsigned char)cached[0] == 18 &&
				(unsigned char)cached[1] == 1 &&
				read_text("/sys/bus/usb/devices/usb1/idVendor",
					  vendor, sizeof(vendor)) > 0 &&
				(unsigned int)strtoul(vendor, 0, 16) ==
					((unsigned int)desc[8] |
					 ((unsigned int)desc[9] << 8)) &&
				read_text("/sys/bus/usb/devices/usb1/busnum",
					  busnum, sizeof(busnum)) > 0 &&
				atoi(busnum) == 1 &&
				read_text("/sys/bus/usb/devices/usb1/devnum",
					  devnum, sizeof(devnum)) > 0 &&
				atoi(devnum) == 1;
			if (!found)
				pass = 0;
			ksft_print_num("usb_id_vendor",
				       (long)desc[8] | ((long)desc[9] << 8));
		}
		ksft_test_result(pass, "usb_node_matches_sysfs");
	}

	test_sse_registers_kept();
	return ksft_exit();
}
