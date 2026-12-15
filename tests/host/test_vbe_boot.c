/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * vbe_setup() must keep the firmware framebuffer address and size
 * exact: a truncated base or a wrapped end maps (and lets /dev/fb0 expose)
 * the wrong physical memory.
 */

#include "test_harness.h"

#include <stddef.h>
#include <stdint.h>
#include <ir0/boot_memory.h>
#include <ir0/fb.h>
#include <ir0/video_console.h>

/* tests/host/host_vbe_seam.c */
int host_vbe_setup(const struct ir0_boot_framebuffer *bfb);
struct fb_info *host_vbe_info(void);

/* ioremap() maps the screen into the kernel half of the kernel root. */
#define HOST_IOREMAP_START 0xffffc90000000000ULL

static uint64_t g_map_first;
static uint64_t g_map_last;
static unsigned long g_map_calls;

int map_page(uint64_t virt_addr, uint64_t phys_addr, uint64_t flags)
{
	(void)virt_addr;
	(void)phys_addr;
	(void)flags;
	return -1;
}

int map_page_in_directory(address_space_root_t root, uint64_t virt_addr,
			  uint64_t phys_addr, uint64_t flags)
{
	(void)flags;
	if (!root || virt_addr < HOST_IOREMAP_START)
		return -1;
	if (g_map_calls == 0)
		g_map_first = phys_addr;
	g_map_last = phys_addr;
	g_map_calls++;
	return 0;
}

uintptr_t paging_current_address_space(void)
{
	return 0x1000;
}

uintptr_t paging_kernel_address_space(void)
{
	return 0x1000;
}

void paging_sync_kernel_mappings(address_space_root_t root)
{
	(void)root;
}

const struct console_text_screen *console_text_screen(void)
{
	return NULL;
}

static uint64_t g_mmio_start;
static uint64_t g_mmio_end;

void resource_register_mmio(uint64_t start, uint64_t end, const char *name)
{
	(void)name;
	g_mmio_start = start;
	g_mmio_end = end;
}

static void map_reset(void)
{
	g_map_first = 0;
	g_map_last = 0;
	g_map_calls = 0;
}

static struct ir0_boot_framebuffer fb32(uint64_t base, uint32_t width,
					uint32_t height, uint32_t pitch)
{
	struct ir0_boot_framebuffer fb = {
		.base = base,
		.size = (uint64_t)pitch * height,
		.width = width,
		.height = height,
		.pitch = pitch,
		.bpp = 32,
		.type = IR0_BOOT_FB_TYPE_RGB,
		.red_pos = 16, .red_size = 8,
		.green_pos = 8, .green_size = 8,
		.blue_pos = 0, .blue_size = 8,
	};

	return fb;
}

void test_vbe_boot_framebuffer_bounds(void)
{
	struct ir0_boot_framebuffer fb;

	TEST_BEGIN("vbe_boot_framebuffer_bounds");

	/* A 64-bit BAR / GOP framebuffer above 4 GiB keeps its address. */
	map_reset();
	fb = fb32(0x100000000ULL, 1024, 768, 4096);
	ASSERT_EQ(host_vbe_setup(&fb), 0);
	ASSERT_EQ(host_vbe_info()->screen_phys, 0x100000000ULL);
	ASSERT_EQ(g_map_first, 0x100000000ULL);
	ASSERT_EQ(g_map_last, 0x100000000ULL + 3U * 1024U * 1024U - 4096U);
	ASSERT_EQ(g_mmio_start, 0x100000000ULL);
	ASSERT_EQ(g_mmio_end, 0x100000000ULL + 3U * 1024U * 1024U - 1U);

	/* Running past 4 GiB: the end must not wrap; every page is mapped. */
	map_reset();
	fb = fb32(0xFD000000ULL, 4096, 12288, 16384);
	ASSERT_EQ(host_vbe_setup(&fb), 0);
	ASSERT_EQ(host_vbe_info()->screen_size, 16384U * 12288U);
	ASSERT_EQ(g_map_first, 0xFD000000ULL);
	ASSERT_EQ(g_map_last, 0xFD000000ULL + 16384ULL * 12288ULL - 4096ULL);

	/* A pitch shorter than one row of pixels is a broken descriptor. */
	map_reset();
	fb = fb32(0xE0000000ULL, 1024, 768, 1024);
	ASSERT_EQ(host_vbe_setup(&fb), -1);
	ASSERT_EQ(g_map_calls, 0UL);

	TEST_END();
}

/*
 * Every process root must map the whole framebuffer: a 2560x1600x32 mode is
 * 16000 KiB, and clipping the supervisor mapping to 4 MiB left the bottom
 * three quarters of the screen unmapped once a user root was active.
 */
/*
 * The screen lands in the shared ioremap window, every page of it is
 * mapped, and a second screen never overlaps the first.
 */
void test_vbe_screen_in_shared_ioremap_window(void)
{
	struct ir0_boot_framebuffer fb;
	const uint64_t base = 0xE0000000ULL;
	const uint64_t size = 2560ULL * 4ULL * 1600ULL;
	uintptr_t first;

	TEST_BEGIN("vbe_screen_in_shared_ioremap_window");

	map_reset();
	fb = fb32(base, 2560, 1600, 2560 * 4);
	ASSERT_EQ(host_vbe_setup(&fb), 0);
	first = (uintptr_t)host_vbe_info()->screen_base;
	ASSERT(first >= HOST_IOREMAP_START);
	ASSERT_EQ(host_vbe_info()->screen_phys, base);
	ASSERT_EQ(g_map_calls, (unsigned long)(size / 4096ULL));
	ASSERT_EQ(g_map_first, base);
	ASSERT_EQ(g_map_last, base + size - 4096ULL);

	/* Even a screen in the low 32 MiB is mapped through the window. */
	map_reset();
	fb = fb32(0x01000000ULL, 640, 480, 640 * 4);
	ASSERT_EQ(host_vbe_setup(&fb), 0);
	ASSERT((uintptr_t)host_vbe_info()->screen_base >= first + size);
	ASSERT_EQ(g_map_calls, (unsigned long)(640U * 4U * 480U / 4096U));

	TEST_END();
}
