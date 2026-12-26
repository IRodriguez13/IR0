/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — The Rust drivers on the host
 *
 * File: rust_drivers.c
 * Description: Links libir0_kernel.a, the archive the kernel links, against a
 *              disk, a Bluetooth controller, an xHCI, a Bochs VGA and
 *              an e1000 made here, which answer well, badly or not at all.
 *              Memory is counted, so what a driver does not give back is
 *              seen.
 */

#include <ir0/drm/drm_drv.h>
#include <ir0/drm/drm_kms.h>
#include <ir0/partition.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <ir0/rtnetlink.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rust_ata.h"

/* What the archive defines. */
int ir0_usb_host_init(void);
int ir0_usb_host_controller_count(void);
int ir0_usb_device_enumerated(void);
int ir0_usb_topology_name(char *buf, size_t len);
int ir0_usb_sysfs_id_vendor(char *buf, size_t len);
int ir0_usb_device_descriptor(uint8_t *buf, size_t len);
int ir0_bt_hci_controller_open(void);
int ir0_bt_hci_inquiry_start(void);
int ir0_bt_proc_devices_read(char *buf, size_t len);
int ir0_bt_sysfs_hci0_address_read(char *buf, size_t len);
void ir0_bluetooth_poll(void);
int bt_open(void);
void bt_close(void);
int bt_devices_count(void);
void bt_devices_clear(void);
int drm_pci_probe(void);

/* The simulated e1000 (rust_e1000.c), the function 00:04.0. */
int rust_e1000_test(void);
uint32_t e1000_config(uint8_t off);
void *e1000_ioremap(uintptr_t phys, size_t size);
int e1000_irq_request(uint32_t irq, void (*fn)(uint32_t, void *), void *data);
void e1000_irq_free(void);

static int failures;

#define CHECK(cond)                                                      \
	do                                                               \
	{                                                                \
		if (!(cond))                                             \
		{                                                        \
			printf("FAIL %s:%d: %s\n", __func__, __LINE__,   \
			       #cond);                                   \
			failures++;                                      \
		}                                                        \
	} while (0)

/* Kernel services. */

static long blocks_live;
static uint32_t now_ms;

static void xhc_step(void);

void *kcalloc(size_t n, size_t size)
{
	blocks_live++;
	return calloc(n, size);
}

void *kmalloc(size_t size)
{
	return kcalloc(1, size);
}

void ir0_rust_kfree(void *ptr)
{
	blocks_live--;
	free(ptr);
}

void ir0_rust_panic(const char *msg)
{
	printf("FAIL panic: %s\n", msg);
	exit(1);
}

uintptr_t ir0_rust_virt_to_phys(const void *addr)
{
	return (uintptr_t)addr;
}

void ir0_rust_klog_info(const char *component, const char *msg)
{
	(void)component;
	(void)msg;
}

void ir0_rust_klog_error(const char *component, const char *msg)
{
	(void)component;
	(void)msg;
}

void ir0_rust_klog_smoke(const char *tag)
{
	(void)tag;
}

/* For a test of timers: the clock jumps @ms ahead. */
void rust_test_clock_advance(uint32_t ms)
{
	now_ms += ms;
}

/* A clock that a loop without sleeping moves too, only slower. */
uint64_t clock_get_uptime_milliseconds(void)
{
	static unsigned int reads;

	xhc_step();
	if (++reads % 1024 == 0)
		now_ms++;
	return now_ms;
}

int clock_sleep(uint32_t ms)
{
	now_ms += ms;
	xhc_step();
	return 0;
}

static int mutexes_held;

void mutex_lock(void *lock)
{
	int64_t *owner = lock;

	if (*owner)
		ir0_rust_panic("mutex taken twice");
	*owner = 1;
	mutexes_held++;
}

int mutex_trylock(void *lock)
{
	if (*(int64_t *)lock)
		return 0;
	mutex_lock(lock);
	return 1;
}

void mutex_unlock(void *lock)
{
	*(int64_t *)lock = 0;
	mutexes_held--;
}

void *ir0_register_driver(const void *info, const void *ops)
{
	(void)info;
	return (void *)ops;
}

void kernel_idle_poll_register(void (*poll)(void))
{
	(void)poll;
}

unsigned long ir0_rust_spin_lock_irqsave(void *lock)
{
	(void)lock;
	return 0;
}

void ir0_rust_spin_unlock_irqrestore(void *lock, unsigned long flags)
{
	(void)lock;
	(void)flags;
}

/*
 * No simulated device here sends messages or is a virtio device: the
 * virtio drivers link in but never bind, so these must not be reached.
 */
static int unreached(const char *what)
{
	printf("FAIL unexpected call to %s\n", what);
	failures++;
	return -ENODEV;
}

int irq_request(uint32_t irq, void (*fn)(uint32_t, void *), void *data, const char *name)
{
	(void)name;
	return irq == ATA_IRQ ? ata_irq_request(fn, data) :
				e1000_irq_request(irq, fn, data);
}

/* An IDE probe's handler is in place before the last one's goes. */
void irq_free(uint32_t irq, void *data)
{
	(void)data;
	if (irq != ATA_IRQ)
		e1000_irq_free();
}

int msi_irq_alloc(void)
{
	return unreached("msi_irq_alloc");
}

void msi_irq_free(uint32_t irq)
{
	(void)irq;
	unreached("msi_irq_free");
}

int msi_irq_message(uint32_t irq, uint64_t *address, uint32_t *data)
{
	(void)irq;
	(void)address;
	(void)data;
	return unreached("msi_irq_message");
}

/* The input core: only virtio-input calls it. */
struct input_dev;
struct input_dev *input_allocate_device(void)
{
	unreached("input_allocate_device");
	return NULL;
}

void input_free_device(struct input_dev *dev)
{
	(void)dev;
	unreached("input_free_device");
}

int input_register_device(struct input_dev *dev)
{
	(void)dev;
	return unreached("input_register_device");
}

void input_set_capability(struct input_dev *dev, unsigned int type, unsigned int code)
{
	(void)dev;
	(void)type;
	(void)code;
	unreached("input_set_capability");
}

void input_set_abs_params(struct input_dev *dev, unsigned int axis, int min, int max,
			  int fuzz, int flat)
{
	(void)dev;
	(void)axis;
	(void)min;
	(void)max;
	(void)fuzz;
	(void)flat;
	unreached("input_set_abs_params");
}

void input_abs_set_res(struct input_dev *dev, unsigned int axis, int res)
{
	(void)dev;
	(void)axis;
	(void)res;
	unreached("input_abs_set_res");
}

void input_event(struct input_dev *dev, unsigned int type, unsigned int code, int value)
{
	(void)dev;
	(void)type;
	(void)code;
	(void)value;
	unreached("input_event");
}

/* Character devices and kernel threads: only virtio-console has them. */
struct file;
struct poll_table_struct;
struct wait_queue_head;

void ir0_rust_poll_wait(struct file *f, struct wait_queue_head *wq,
			struct poll_table_struct *pt)
{
	(void)f;
	(void)wq;
	(void)pt;
	unreached("poll_wait");
}

uint32_t ir0_rust_mkdev(uint32_t major, uint32_t minor)
{
	(void)major;
	(void)minor;
	unreached("mkdev");
	return 0;
}

int devfs_register_node(void *node)
{
	(void)node;
	return unreached("devfs_register_node");
}

void devfs_unregister_node(void *node)
{
	(void)node;
	unreached("devfs_unregister_node");
}

struct device *device_create(void *cls, struct device *parent, uint32_t devt,
			     void *drvdata, const char *name)
{
	(void)cls;
	(void)parent;
	(void)devt;
	(void)drvdata;
	(void)name;
	unreached("device_create");
	return NULL;
}

void device_destroy(void *cls, uint32_t devt)
{
	(void)cls;
	(void)devt;
	unreached("device_destroy");
}

int sysfs_create_file(void *kobj, const void *attr)
{
	(void)kobj;
	(void)attr;
	return unreached("sysfs_create_file");
}

int kobject_uevent(void *kobj, int action)
{
	(void)kobj;
	(void)action;
	return unreached("kobject_uevent");
}

int poll_wait_until(void *ready, void *arg, uint64_t expire)
{
	(void)ready;
	(void)arg;
	(void)expire;
	return unreached("poll_wait_until");
}

void io_async_notify_device(uint32_t device_id)
{
	(void)device_id;
	unreached("io_async_notify_device");
}

int spawn_kernel(void (*entry)(void), const char *name)
{
	(void)entry;
	(void)name;
	return unreached("spawn_kernel");
}

int virtio_9p_start(void)
{
	return unreached("virtio_9p_start");
}

/* Linux include/uapi/drm/drm.h. */
struct drm_clip_rect
{
	unsigned short x1, y1, x2, y2;
};

/* The DRM core as the Bochs VGA sees it: one card, one output. */
static struct
{
	struct drm_device *dev;
	struct drm_output *out;
	uint32_t width, height;
} card;

int drm_dev_register(struct drm_device *dev)
{
	CHECK(card.out && !card.dev);
	card.dev = dev;
	dev->index = 0;
	return 0;
}

int drm_client_setup(struct drm_device *dev)
{
	CHECK(dev == card.dev);
	return -ENODEV;
}

int drm_output_init(struct drm_device *dev, struct drm_output *out,
		    const uint32_t *formats, unsigned int format_count,
		    const uint32_t *cursor_formats, unsigned int cursor_count)
{
	(void)dev;
	(void)cursor_formats;
	/* XRGB8888 and no cursor plane. */
	CHECK(format_count == 1 && formats[0] == 0x34325258u && cursor_count == 0);
	card.out = out;
	out->crtc.index = 0;
	out->primary.possible_crtcs = 1;
	return 0;
}

void drm_connector_set_mode(struct drm_connector *connector, uint32_t width, uint32_t height)
{
	CHECK(card.out && connector == &card.out->connector);
	card.width = width;
	card.height = height;
}

/* The core's copy, with host pointers for frames. */
void drm_fb_memcpy(void *dst, uint32_t dst_pitch, const struct drm_framebuffer *fb,
		   const struct drm_clip_rect *clip)
{
	for (uint32_t y = clip->y1; y < clip->y2; y++)
	{
		for (uint32_t x = clip->x1; x < clip->x2; x++)
		{
			uint64_t at = fb->offset + (uint64_t)y * fb->pitch + x * 4;
			uint32_t pixel;

			memcpy(&pixel, (uint8_t *)fb->pages[at / 4096] + at % 4096, 4);
			memcpy((uint8_t *)dst + (y - clip->y1) * dst_pitch + (x - clip->x1) * 4,
			       &pixel, 4);
		}
	}
}

/* struct completion begins with its count of signals. */
void complete(void *x)
{
	++*(unsigned int *)x;
}

void reinit_completion(void *x)
{
	*(unsigned int *)x = 0;
}

/* A device here answers at once, or when it is asked, or not at all. */
int wait_for_completion_timeout(void *x, uint64_t timeout_ns)
{
	if (*(unsigned int *)x)
	{
		--*(unsigned int *)x;
		return 1;
	}
	now_ms += (uint32_t)(timeout_ns / 1000000);
	return 0;
}

int wait_for_completion_killable(void *x)
{
	(void)x;
	return unreached("wait_for_completion_killable");
}

/* A disk in memory. */

#define SECTOR 512
#define DISK_SECTORS 64

static uint8_t disk[DISK_SECTORS][SECTOR];

const char *ir0_block_disk_name(uint8_t id)
{
	return id == 0 ? "hda" : NULL;
}

uint32_t ir0_block_lookup_by_name(const char *name)
{
	(void)name;
	return 1;
}

bool ir0_block_is_present(uint32_t dev)
{
	return dev == 1;
}

int bdev_read(uint32_t dev, uint64_t lba, uint32_t count, void *buf)
{
	(void)dev;
	if (lba >= DISK_SECTORS || count > DISK_SECTORS - lba)
		return -EIO;
	memcpy(buf, disk[lba], count * SECTOR);
	return 0;
}

static void put(void *at, uint64_t value, size_t size)
{
	memcpy(at, &value, size);
}

static void disk_mbr(uint8_t type)
{
	memset(disk, 0, sizeof(disk));
	disk[0][446 + 4] = type;
	put(&disk[0][446 + 8], 1, 4);
	put(&disk[0][446 + 12], DISK_SECTORS - 1, 4);
	disk[0][510] = 0x55;
	disk[0][511] = 0xaa;
}

static void disk_gpt(uint64_t entries, uint32_t count, uint32_t size)
{
	disk_mbr(0xee);
	memcpy(disk[1], "EFI PART", 8);
	put(&disk[1][72], entries, 8);
	put(&disk[1][80], count, 4);
	put(&disk[1][84], size, 4);
}

static void gpt_entry(int index, uint64_t start, uint64_t end)
{
	uint8_t *e = &disk[2][0] + index * 128;

	memset(e, 0x11, 32);
	put(e + 32, start, 8);
	put(e + 40, end, 8);
}

static void test_partitions(void)
{
	partition_info_t info;

	disk_gpt(2, 128, 128);
	gpt_entry(0, 40, 49);
	gpt_entry(2, 50, 50);
	gpt_entry(3, 60, 59);
	gpt_entry(4, 0, UINT64_MAX);
	/* The table is learned again at each change of the disk. */
	for (int i = 0; i < 3; i++)
	{
		CHECK(read_partition_table(0) == 0);
		CHECK(get_partition_count(0) == 2);
	}
	CHECK(get_partition_info(0, 2, &info) == 0);
	CHECK(info.start_lba == 50 && info.total_sectors == 1);
	CHECK(partition_nth_on_disk(0, 1, &info) == 0);
	CHECK(info.partition_number == 2 && info.is_gpt == 1);
	CHECK(partition_nth_on_disk(0, 2, &info) == -1);
	CHECK(get_partition_info(0, 0, NULL) == -1);

	/* A header that does not hold: no partitions, nor that of the MBR. */
	disk_gpt(UINT64_MAX, 128, 128);
	CHECK(read_partition_table(0) == 0);
	CHECK(get_partition_count(0) == 0);
	disk_gpt(2, UINT32_MAX, 0);
	CHECK(read_partition_table(0) == 0);
	disk_gpt(2, UINT32_MAX, UINT32_MAX);
	CHECK(read_partition_table(0) == 0);

	disk_mbr(0x83);
	CHECK(read_partition_table(0) == 0);
	CHECK(get_partition_count(0) == 1);
	disk[0][510] = 0;
	CHECK(read_partition_table(0) == -1);
	CHECK(get_partition_count(0) == 0);
	CHECK(read_partition_table(1) == -1);
	CHECK(read_partition_table(200) == -1);

	for (int i = 0; i < 20000; i++)
	{
		disk_gpt(2, 128, 128);
		for (int k = 0; k < 8; k++)
			disk[rand() % 4][rand() % SECTOR] = (uint8_t)rand();
		read_partition_table(0);
		CHECK(get_partition_count(0) <= 128);
	}
}

/* A Bluetooth controller at the other end of the serial port. */

static struct
{
	uint8_t rx[4096];
	size_t head;
	size_t tail;
	uint8_t cmd[64];
	size_t cmd_len;
	bool answers;
	uint32_t delay_ms;
	uint32_t ready_at;
	const uint8_t *inquiry;
	size_t inquiry_len;
} hci;

static void hci_event(const void *event, size_t len)
{
	memcpy(hci.rx + hci.tail, event, len);
	hci.tail += len;
}

static void hci_reply(const uint8_t *cmd)
{
	uint8_t ev[] = { 4, 0x0e, 4, 1, cmd[1], cmd[2], 0,
			 1, 2, 3, 4, 5, 6 };

	if (!hci.answers)
		return;
	hci.ready_at = now_ms + hci.delay_ms;
	if (cmd[1] == 0x01 && cmd[2] == 0x04)
	{
		hci_event(hci.inquiry, hci.inquiry_len);
		return;
	}
	if (cmd[1] == 0x09 && cmd[2] == 0x10)
		ev[2] = 10;
	hci_event(ev, 3u + ev[2]);
}

void serial_putchar(char c)
{
	hci.cmd[hci.cmd_len++] = (uint8_t)c;
	if (hci.cmd_len >= 4 && hci.cmd_len == 4u + hci.cmd[3])
	{
		hci.cmd_len = 0;
		hci_reply(hci.cmd);
	}
}

int serial_try_read_char(void)
{
	if (hci.head == hci.tail || (int32_t)(now_ms - hci.ready_at) < 0)
		return -1;
	return hci.rx[hci.head++];
}

/* The old name of "is there a byte". */
int serial_rx_ready(void)
{
	return hci.head != hci.tail && (int32_t)(now_ms - hci.ready_at) >= 0;
}

static void test_bluetooth(void)
{
	static const uint8_t found[] = {
		/* One response without RSSI, one with it, the end. */
		4, 0x02, 15, 1, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16,
		1, 0, 0, 0x0c, 0x02, 0x5a, 0, 0,
		4, 0x22, 15, 1, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26,
		1, 0, 0x04, 0x01, 0x20, 0, 0, 0xc4,
		4, 0x01, 1, 0,
	};
	char text[256];

	CHECK(ir0_bt_hci_controller_open() == -ENODEV);
	hci.answers = true;
	hci.delay_ms = 40;
	hci.inquiry = found;
	hci.inquiry_len = sizeof(found);
	CHECK(bt_open() == 0);
	CHECK(ir0_bt_hci_controller_open() == 0);
	CHECK(ir0_bt_sysfs_hci0_address_read(text, sizeof(text)) == 18);
	CHECK(strcmp(text, "06:05:04:03:02:01\n") == 0);
	CHECK(ir0_bt_hci_inquiry_start() == 0);
	CHECK(ir0_bt_hci_inquiry_start() == -EBUSY);
	now_ms += 100;
	ir0_bluetooth_poll();
	CHECK(bt_devices_count() == 2);
	CHECK(ir0_bt_proc_devices_read(text, sizeof(text)) > 0);
	CHECK(strstr(text, "16:15:14:13:12:11 (Class: 5A:02:0C, RSSI: 0)"));
	CHECK(strstr(text, "26:25:24:23:22:21 (Class: 20:01:04, RSSI: -60)"));

	/* Text is cut to the buffer, whatever its size. */
	for (size_t len = 1; len < sizeof(text); len++)
	{
		memset(text, 'x', sizeof(text));
		CHECK(ir0_bt_proc_devices_read(text, len) == (int)strlen(text));
		CHECK(strlen(text) < len && text[len] == 'x');
	}

	for (int i = 0; i < 20000; i++)
	{
		hci.head = hci.tail = 0;
		for (int k = 0; k < 600; k++)
			hci.rx[hci.tail++] = rand() % 3 ? (uint8_t)rand()
							: rand() % 5;
		ir0_bluetooth_poll();
		CHECK(bt_devices_count() <= 32);
	}
	hci.head = hci.tail;
	bt_devices_clear();
	CHECK(bt_devices_count() == 0);
	bt_close();
}

/*
 * An xHCI with a device on port 2. Its registers are plain memory: it looks
 * at them whenever the driver asks for the time.
 */

#define REGS_SIZE 0x10000
#define OP 0x20
#define RT 0x1000
#define DB 0x2000

static struct
{
	uint8_t *regs;
	bool running;
	uint64_t cmd;
	uint32_t cmd_cycle;
	uint64_t event;
	int event_index;
	uint32_t event_cycle;
	uint64_t control;
	uint32_t context;
	/* What it does wrong. */
	bool deaf;
	bool never_halts;
	bool wild;
	uint32_t slot;
	uint32_t code;
	int noise;
	uint8_t desc_len;
} xhc;

static uint32_t reg(size_t off)
{
	uint32_t value;

	memcpy(&value, xhc.regs + off, 4);
	return value;
}

static uint64_t reg64(size_t off)
{
	return reg(off) | (uint64_t)reg(off + 4) << 32;
}

static void set_reg(size_t off, uint32_t value)
{
	memcpy(xhc.regs + off, &value, 4);
}

static void xhc_event(uint32_t type, uint32_t code, uint32_t slot)
{
	uint32_t *trb = (uint32_t *)(uintptr_t)xhc.event +
			xhc.event_index * 4;

	trb[2] = code << 24;
	trb[3] = slot << 24 | type << 10 | xhc.event_cycle;
	if (++xhc.event_index == 64)
	{
		xhc.event_index = 0;
		xhc.event_cycle ^= 1;
	}
}

static void xhc_command(void)
{
	uint32_t *trb = (uint32_t *)(uintptr_t)xhc.cmd;
	uint32_t type;

	if ((trb[3] & 1) != xhc.cmd_cycle)
		return;
	type = trb[3] >> 10 & 0x3f;
	xhc.cmd += 16;
	if (type == 11)
	{
		uint8_t *input = (uint8_t *)(uintptr_t)(trb[0] |
							(uint64_t)trb[1] << 32);

		memcpy(&xhc.control, input + xhc.context * 2 + 8, 8);
		xhc.control &= ~15ull;
	}
	for (int i = 0; i < xhc.noise; i++)
		xhc_event(34, 1, 0);
	xhc_event(33, xhc.code, xhc.slot);
}

static void xhc_transfer(void)
{
	uint32_t *trb = (uint32_t *)(uintptr_t)xhc.control;
	uint8_t desc[18] = { xhc.desc_len, 1, 0, 2, 0, 0, 0, 8,
			     0x27, 0x06, 0x01, 0x00 };

	CHECK((trb[3] >> 10 & 0x3f) == 2 && (trb[7] >> 10 & 0x3f) == 3 &&
	      (trb[11] >> 10 & 0x3f) == 4);
	memcpy((void *)(uintptr_t)(trb[4] | (uint64_t)trb[5] << 32), desc,
	       sizeof(desc));
	xhc_event(32, xhc.code, xhc.slot);
}

static void xhc_step(void)
{
	uint32_t cmd;
	uint32_t port;

	if (!xhc.regs || xhc.wild)
		return;
	cmd = reg(OP);
	if (cmd & 2)
	{
		xhc.running = false;
		set_reg(OP, 0);
		set_reg(OP + 4, xhc.never_halts ? 0 : 1);
		return;
	}
	if (!(cmd & 1))
	{
		xhc.running = false;
		set_reg(OP + 4, xhc.never_halts ? 0 : 1);
		return;
	}
	if (!xhc.running)
	{
		uint64_t segments = reg64(RT + 0x30);

		xhc.running = true;
		set_reg(OP + 4, 0);
		xhc.cmd = reg64(OP + 0x18) & ~63ull;
		xhc.cmd_cycle = 1;
		memcpy(&xhc.event, (void *)(uintptr_t)segments, 8);
		xhc.event_index = 0;
		xhc.event_cycle = 1;
	}
	port = reg(OP + 0x410);
	if (port & 1u << 4)
		set_reg(OP + 0x410, 1 | 1u << 1 | 3u << 10 | 1u << 21);
	if (xhc.deaf)
		return;
	xhc_command();
	if (xhc.slot < 256 && reg(DB + xhc.slot * 4) == 1)
	{
		set_reg(DB + xhc.slot * 4, 0);
		xhc_transfer();
	}
}

static void xhc_new(uint32_t context)
{
	uint8_t *regs = xhc.regs;

	memset(&xhc, 0, sizeof(xhc));
	xhc.regs = regs;
	xhc.context = context;
	xhc.slot = 1;
	xhc.code = 1;
	xhc.desc_len = 18;
	memset(regs, 0, REGS_SIZE);
	regs[0] = OP;
	set_reg(0x04, 4u << 24);
	set_reg(0x10, context == 64 ? 4 : 0);
	set_reg(0x14, DB);
	set_reg(0x18, RT);
	set_reg(OP + 4, 1);
	set_reg(OP + 0x410, 1);
}

uint32_t pci_config_read(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off);

/* The device model: the host keeps no /sys; what the bus has shares one. */
struct device *pci_get_device(uint8_t bus, uint8_t slot, uint8_t func)
{
	static uint64_t dev[128];

	return pci_config_read(bus, slot, func, 0) == UINT32_MAX ?
		       NULL : (struct device *)(void *)dev;
}

struct device *virtio_device_register(struct device *parent, uint32_t device_id,
				      uint32_t vendor_id, const char *transport)
{
	(void)parent;
	(void)device_id;
	(void)vendor_id;
	(void)transport;
	return NULL;
}

int device_bind_driver(struct device *dev, const char *driver)
{
	(void)dev;
	(void)driver;
	return 0;
}

/* Bochs VGA: MMIO BAR 2 (EDID, VGA, dispi, QEMU extensions), VRAM BAR 0. */
#define BOCHS_MMIO 0xfeb00000u
#define BOCHS_VRAM 0xfc000000u
#define BOCHS_VRAM_64K 32
#define BOCHS_VRAM_SIZE (BOCHS_VRAM_64K * 65536)

static struct
{
	uint8_t mmio[4096];
	uint8_t *vram;
} bochs;

static uint32_t bochs_config(uint8_t off)
{
	switch (off)
	{
	case 0x00:
		return 0x11111234;
	case 0x08:
		return 0x03000002;
	case 0x10:
		return BOCHS_VRAM | 0x8;
	case 0x18:
		return BOCHS_MMIO;
	default:
		return 0;
	}
}

uint32_t pci_config_read(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off)
{
	if (bus == 0 && slot == 2 && func == 0)
		return bochs_config(off);
	if (bus == 0 && slot == ATA_PCI_SLOT && func == 0)
		return ata_pci_config(off);
	if (bus == 0 && slot == 4 && func == 0)
		return e1000_config(off);
	if (bus != 0 || slot != 3 || func != 0)
		return UINT32_MAX;
	switch (off)
	{
	case 0x00:
		return 0x000d1b36;
	case 0x04:
		return 0xffff0000;
	case 0x08:
		return 0x0c033001;
	case 0x10:
		return 0xfebf0004;
	default:
		return 0;
	}
}

void pci_config_write(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off,
		      uint32_t value)
{
	(void)bus;
	(void)func;
	/* Ones in the status half clear errors nobody has seen. */
	CHECK(off == 4 && value == (slot == ATA_PCI_SLOT ? 5 : 6));
}

void *ioremap(uintptr_t phys, size_t size)
{
	if (phys == BOCHS_MMIO)
	{
		CHECK(size <= sizeof(bochs.mmio));
		return bochs.mmio;
	}
	if (e1000_ioremap(phys, size))
		return e1000_ioremap(phys, size);
	CHECK(phys == 0xfebf0000 && size <= REGS_SIZE);
	return xhc.regs;
}

/* Only a framebuffer is mapped write-combining: the bochs VRAM. */
void *ioremap_wc(uintptr_t phys, size_t size)
{
	CHECK(phys == BOCHS_VRAM && size <= BOCHS_VRAM_SIZE);
	return bochs.vram;
}

static void usb_none(void)
{
	char text[32];
	long before = blocks_live;

	CHECK(ir0_usb_host_init() == 0);
	CHECK(ir0_usb_host_controller_count() == 1);
	CHECK(ir0_usb_device_enumerated() == 0);
	CHECK(ir0_usb_topology_name(text, sizeof(text)) == -ENODEV);
	/* A controller that does not stop keeps its memory, on purpose. */
	CHECK(blocks_live == before || xhc.never_halts || xhc.wild);
}

static void test_usb(void)
{
	uint8_t desc[18];
	char text[32];

	for (uint32_t context = 32; context <= 64; context += 32)
	{
		long before = blocks_live;

		xhc_new(context);
		CHECK(ir0_usb_host_init() == 0);
		CHECK(ir0_usb_device_enumerated() == 1);
		CHECK(blocks_live == before);
		CHECK(!(reg(OP) & 1));
	}
	CHECK(ir0_usb_topology_name(text, sizeof(text)) == 3);
	CHECK(strcmp(text, "1-2") == 0);
	CHECK(ir0_usb_topology_name(text, 2) == 1 && strcmp(text, "1") == 0);
	CHECK(ir0_usb_sysfs_id_vendor(text, sizeof(text)) == 5);
	CHECK(strcmp(text, "0627\n") == 0);
	CHECK(ir0_usb_device_descriptor(desc, 4) == -EINVAL);
	CHECK(ir0_usb_device_descriptor(desc, sizeof(desc)) == 18);
	CHECK(desc[8] == 0x27);

	/* More events than the ring holds pass by before each answer. */
	xhc_new(32);
	xhc.noise = 50;
	CHECK(ir0_usb_host_init() == 0 && ir0_usb_device_enumerated() == 1);

	xhc_new(32);
	xhc.deaf = true;
	usb_none();
	xhc_new(32);
	xhc.code = 4;
	usb_none();
	xhc_new(32);
	xhc.slot = 0;
	usb_none();
	xhc_new(32);
	xhc.desc_len = 0;
	usb_none();
	xhc_new(32);
	xhc.never_halts = true;
	usb_none();
	xhc_new(32);
	xhc.regs[0] = 0xff;
	usb_none();
	xhc_new(32);
	set_reg(0x14, 0xfffffffc);
	usb_none();
	xhc_new(32);
	set_reg(0x18, 0xffe0);
	usb_none();
	for (int i = 0; i < 300; i++)
	{
		xhc_new(32);
		xhc.wild = true;
		for (int k = 0; k < REGS_SIZE; k++)
			xhc.regs[k] = (uint8_t)(rand() >> 8);
		usb_none();
	}
}

static uint16_t dispi(unsigned int index)
{
	uint16_t value;

	memcpy(&value, bochs.mmio + 0x500 + index * 2, 2);
	return value;
}

static void set_dispi(unsigned int index, uint16_t value)
{
	memcpy(bochs.mmio + 0x500 + index * 2, &value, 2);
}

static void fb_put(const struct drm_framebuffer *fb, uint32_t x, uint32_t y, uint32_t pixel)
{
	uint64_t at = (uint64_t)y * fb->pitch + x * 4;

	memcpy((uint8_t *)fb->pages[at / 4096] + at % 4096, &pixel, 4);
}

/* A framebuffer of @w x @h whose pixel (x, y) is y << 16 | x. */
static struct drm_framebuffer *bochs_fb(uint32_t w, uint32_t h, uint32_t pitch)
{
	struct drm_framebuffer *fb = calloc(1, sizeof(*fb));
	size_t pages = ((size_t)pitch * h + 4095) / 4096;
	uintptr_t *frames = calloc(pages, sizeof(*frames));

	for (size_t i = 0; i < pages; i++)
		frames[i] = (uintptr_t)aligned_alloc(4096, 4096);
	fb->width = w;
	fb->height = h;
	fb->pitch = pitch;
	fb->format = 0x34325258u;
	fb->pages = frames;
	for (uint32_t y = 0; y < h; y++)
	{
		for (uint32_t x = 0; x < w; x++)
			fb_put(fb, x, y, y << 16 | x);
	}
	return fb;
}

static uint32_t vram(uint32_t x, uint32_t y, uint32_t width)
{
	uint32_t pixel;

	memcpy(&pixel, bochs.vram + ((size_t)y * width + x) * 4, 4);
	return pixel;
}

static void test_bochs(void)
{
	static const uint8_t edid[] = { 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00 };
	const struct drm_kms_funcs *kms;
	struct drm_framebuffer *fb, *odd;
	struct drm_plane *plane;
	struct drm_clip_rect clip = { 2, 3, 5, 4 };
	uint32_t endian;

	bochs.vram = calloc(1, BOCHS_VRAM_SIZE);
	/* An EDID whose first detailed timing is 640x480. */
	memcpy(bochs.mmio, edid, sizeof(edid));
	bochs.mmio[54] = 0x01;
	bochs.mmio[56] = 640 & 0xff;
	bochs.mmio[58] = (640 >> 8) << 4;
	bochs.mmio[59] = 480 & 0xff;
	bochs.mmio[61] = (480 >> 8) << 4;
	set_dispi(0x0, 0xb0c5);
	set_dispi(0xa, BOCHS_VRAM_64K);
	bochs.mmio[0x600] = 8;
	CHECK(drm_pci_probe() == 1);
	CHECK(card.dev && card.width == 640 && card.height == 480);
	memcpy(&endian, bochs.mmio + 0x604, 4);
	CHECK(endian == 0x1e1e1e1e);
	/* A second probe finds the device taken. */
	CHECK(drm_pci_probe() == 0);
	if (!card.dev)
		return;
	kms = card.dev->driver->kms;
	CHECK(kms && kms->fb_create && kms->plane_update && kms->fb_dirty);

	/* The copy moves whole pixels: an odd pitch is refused. */
	odd = bochs_fb(16, 16, 66);
	CHECK(kms->fb_create(odd) == -EINVAL);

	/* A commit sets the mode and copies the source rectangle. */
	fb = bochs_fb(700, 500, 704 * 4);
	CHECK(kms->fb_create(fb) == 0);
	plane = &card.out->primary;
	card.out->crtc.state.active = true;
	plane->state.crtc = &card.out->crtc;
	plane->state.fb = fb;
	plane->state.src_x = 10 << 16;
	plane->state.src_y = 20 << 16;
	plane->state.src_w = 640 << 16;
	plane->state.src_h = 480 << 16;
	kms->plane_update(plane);
	CHECK(dispi(0x1) == 640 && dispi(0x2) == 480 && dispi(0x3) == 32);
	CHECK(dispi(0x6) == 640 && dispi(0x4) == 0x41);
	CHECK(bochs.mmio[0x400] == 0x20);
	CHECK(vram(0, 0, 640) == (20u << 16 | 10));
	CHECK(vram(639, 479, 640) == (499u << 16 | 649));

	/* Drawing shows where the scanout has it, nothing else moves. */
	fb_put(fb, 2, 3, 0xdeadbeef);
	kms->fb_dirty(fb, &clip, 1);
	CHECK(vram(0, 0, 640) == (20u << 16 | 10));
	clip = (struct drm_clip_rect){ 0, 0, 704, 30 };
	fb_put(fb, 12, 22, 0xdeadbeef);
	kms->fb_dirty(fb, &clip, 1);
	CHECK(vram(2, 2, 640) == 0xdeadbeef);

	/* More than VRAM holds keeps the mode it has. */
	plane->state.src_x = plane->state.src_y = 0;
	plane->state.src_w = 4096u << 16;
	plane->state.src_h = 4096u << 16;
	kms->plane_update(plane);
	CHECK(dispi(0x1) == 640);

	/* Off: the screen is blanked. */
	plane->state.crtc = NULL;
	plane->state.fb = NULL;
	kms->plane_update(plane);
	CHECK(bochs.mmio[0x400] == 0);
}

/* rust_netcore.c: the inet core, built without libc headers. */
int rust_netcore_test(void);

static void test_netcore(void)
{
	CHECK(rust_netcore_test() == 0);
}

static void test_e1000(void)
{
	CHECK(rust_e1000_test() == 0);
}

/* <ir0/cgroup.h>, whose IR0 types clash with the host's. */
unsigned int cgroup_charge(unsigned int group);
void cgroup_uncharge(unsigned int group);
int cgroup_migrate(unsigned int from, unsigned int to);
int cgroup_group_show(unsigned int group, char *buf, size_t cap);
int cgroup_node_tasks(const char *rel, size_t len, int *threads);
int cgroup_node_stat(const char *rel, size_t len);
int cgroup_node_readdir(const char *rel, size_t len, unsigned int index,
			char *name, size_t cap, int *is_dir);
int cgroup_node_show(const char *rel, size_t len, char *buf, size_t cap);
int cgroup_node_store(const char *rel, size_t len, const char *data,
		      size_t dlen);
int cgroup_node_mkdir(const char *rel, size_t len);
int cgroup_node_rmdir(const char *rel, size_t len);

static int cg_is(const char *rel, const char *want)
{
	char buf[256];
	int n = cgroup_node_show(rel, strlen(rel), buf, sizeof(buf));

	return n == (int)strlen(want) && strcmp(buf, want) == 0;
}

static int cg_store(const char *rel, const char *data)
{
	return cgroup_node_store(rel, strlen(rel), data, strlen(data));
}

#define CG_DIR(rel, op) op(rel, strlen(rel))

/*
 * The cgroup v2 core: groups, the tasks each counts, populated, the EBUSY of
 * rmdir, the task files left to the caller and the files the root lacks.
 */
static void test_cgroup(void)
{
	char name[64];
	char buf[64];
	int is_dir = -1;
	int threads = -1;
	int a;

	CHECK(cgroup_charge(0) == 0);
	CHECK(CG_DIR("a", cgroup_node_mkdir) == 0);
	CHECK(CG_DIR("a", cgroup_node_mkdir) == -EEXIST);
	CHECK(CG_DIR("a/cgroup.procs", cgroup_node_mkdir) == -EEXIST);
	CHECK(CG_DIR("nope/b", cgroup_node_mkdir) == -ENOENT);
	CHECK(CG_DIR("a/b", cgroup_node_mkdir) == 0);
	CHECK(CG_DIR("a/b", cgroup_node_stat) == (0040000 | 0755));
	CHECK(CG_DIR("a/cgroup.events", cgroup_node_stat) == (0100000 | 0444));
	CHECK(CG_DIR("cgroup.type", cgroup_node_stat) == -ENOENT);
	CHECK(CG_DIR("a/cgroup.procs/x", cgroup_node_stat) == -ENOTDIR);
	CHECK(cg_is("a/cgroup.type", "domain\n"));
	CHECK(cg_is("a/cgroup.events", "populated 0\nfrozen 0\n"));
	CHECK(cg_is("cgroup.stat", "nr_descendants 2\nnr_dying_descendants 0\n"));

	a = cgroup_node_tasks("a/cgroup.procs", 14, &threads);
	CHECK(a > 0 && threads == 0);
	CHECK(cgroup_node_tasks("a/cgroup.threads", 16, &threads) == a && threads == 1);
	CHECK(cgroup_node_tasks("a/cgroup.events", 15, &threads) == -ENOMSG);
	CHECK(cgroup_node_tasks("a", 1, &threads) == -EISDIR);
	CHECK(cg_store("a/cgroup.procs", "1") == -EINVAL);

	/* A task moves from the root into a, and a child of it is born there. */
	CHECK(cgroup_migrate(0, (unsigned int)a) == 0);
	CHECK(cgroup_migrate(0, 250) == -ENOENT);
	CHECK(cgroup_charge((unsigned int)a) == (unsigned int)a);
	CHECK(cg_is("a/cgroup.events", "populated 1\nfrozen 0\n"));
	CHECK(cg_is("a/b/cgroup.events", "populated 0\nfrozen 0\n"));
	CHECK(cgroup_group_show((unsigned int)a, buf, sizeof(buf)) == 6 &&
	      strcmp(buf, "0::/a\n") == 0);
	CHECK(cgroup_group_show(0, buf, sizeof(buf)) == 5 && strcmp(buf, "0::/\n") == 0);
	CHECK(CG_DIR("a", cgroup_node_rmdir) == -EBUSY);
	CHECK(CG_DIR("a/b", cgroup_node_rmdir) == 0);
	CHECK(CG_DIR("a", cgroup_node_rmdir) == -EBUSY);

	CHECK(cg_store("cgroup.subtree_control", "+memory") == -ENOENT);
	CHECK(cg_store("cgroup.subtree_control", "+nosuch") == -EINVAL);
	CHECK(cg_store("cgroup.subtree_control", " -pids ") == 0);
	CHECK(cg_store("a/cgroup.max.depth", "0") == 0);
	CHECK(cg_is("a/cgroup.max.depth", "0\n"));
	CHECK(CG_DIR("a/c", cgroup_node_mkdir) == -EAGAIN);
	CHECK(cg_store("a/cgroup.max.depth", "max") == 0);
	CHECK(cg_store("a/cgroup.type", "threaded") == -EOPNOTSUPP);

	CHECK(cgroup_node_readdir("a", 1, 0, name, sizeof(name), &is_dir) == 11);
	CHECK(strcmp(name, "cgroup.type") == 0 && is_dir == 0);
	CHECK(cgroup_node_readdir("", 0, 0, name, sizeof(name), &is_dir) == 12);
	CHECK(strcmp(name, "cgroup.procs") == 0);
	CHECK(cgroup_node_readdir("", 0, 5, name, sizeof(name), &is_dir) == 1);
	CHECK(strcmp(name, "a") == 0 && is_dir == 1);
	CHECK(cgroup_node_readdir("", 0, 6, name, sizeof(name), &is_dir) == 0);

	cgroup_uncharge((unsigned int)a);
	CHECK(cg_is("a/cgroup.events", "populated 1\nfrozen 0\n"));
	cgroup_uncharge((unsigned int)a);
	CHECK(cg_is("a/cgroup.events", "populated 0\nfrozen 0\n"));
	CHECK(CG_DIR("a", cgroup_node_rmdir) == 0);
	/* A task of a group that is gone counts in the root. */
	CHECK(cgroup_charge((unsigned int)a) == 0);
	cgroup_uncharge(0);
	CHECK(CG_DIR("", cgroup_node_rmdir) == -EBUSY);
	cgroup_uncharge(0);
}

static void test_ata(void)
{
	CHECK(rust_ata_test() == 0);
}

static const struct
{
	const char *name;
	void (*run)(void);
} tests[] = {
	{ "netcore", test_netcore },
	{ "partitions", test_partitions },
	{ "ata", test_ata },
	{ "bluetooth", test_bluetooth },
	{ "usb", test_usb },
	{ "bochs", test_bochs },
	{ "e1000", test_e1000 },
	{ "cgroup", test_cgroup },
};

/* rust_drivers [seed] [test] */
int main(int argc, char **argv)
{
	uint8_t *regs = aligned_alloc(4096, REGS_SIZE + 4096);

	srand(argc > 1 ? (unsigned int)atoi(argv[1]) : 1);
	/* What is after the registers must stay as it is. */
	memset(regs + REGS_SIZE, 0x5a, 4096);
	xhc.regs = regs;
	for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++)
	{
		if (argc <= 2 || strcmp(argv[2], tests[i].name) == 0)
			tests[i].run();
	}
	CHECK(mutexes_held == 0);
	for (int i = 0; i < 4096; i++)
		CHECK(regs[REGS_SIZE + i] == 0x5a);
	printf("rust_drivers: %s\n", failures ? "FAILED" : "ok");
	return failures ? 1 : 0;
}

/* rtnetlink: no interfaces, nowhere to deliver. */
int rtnl_link_at(const struct net *net, unsigned int index, struct rtnl_link_info *out)
{
	(void)net;
	(void)index;
	(void)out;
	return -1;
}

void rtnl_link_fill(struct net_device *dev, struct rtnl_link_info *out)
{
	(void)dev;
	(void)out;
}

/* No link kinds and no other namespace on the host. */
int rtnl_newlink(const char *kind, const struct rtnl_link_conf *conf,
		 const struct rtnl_link_conf *peer)
{
	(void)kind;
	(void)conf;
	(void)peer;
	return -EOPNOTSUPP;
}

int rtnl_dellink(struct net_device *dev)
{
	(void)dev;
	return -EOPNOTSUPP;
}

int get_net_ns_by_pid(int pid, struct net **out)
{
	(void)pid;
	(void)out;
	return -ESRCH;
}

int get_net_ns_by_fd(int fd, struct net **out)
{
	(void)fd;
	(void)out;
	return -EBADF;
}

int dev_change_net_namespace(struct net_device *dev, struct net *net, const char *pat)
{
	(void)dev;
	(void)net;
	(void)pat;
	return -EINVAL;
}

int dev_change_name(struct net_device *dev, const char *name)
{
	(void)dev;
	(void)name;
	return -EINVAL;
}

int dev_set_mac_address(struct net_device *dev, const uint8_t *addr)
{
	(void)dev;
	(void)addr;
	return -EOPNOTSUPP;
}

int netlink_deliver(void *sink, const uint8_t *msg, size_t len)
{
	(void)sink;
	(void)msg;
	(void)len;
	return 0;
}


/* Any name gets a dynamic major, as Linux register_blkdev(0, name). */
int register_blkdev(unsigned int major, const char *name)
{
	(void)name;
	return major ? 0 : 254;
}
