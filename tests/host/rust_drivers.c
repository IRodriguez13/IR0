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

#define _GNU_SOURCE
#include <ir0/drm/drm_drv.h>
#include <ir0/drm/drm_kms.h>
#include <ir0/drm/virtgpu.h>
#include <ir0/partition.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <ir0/rtnetlink.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "rust_ata.h"
#include "rust_usb.h"
#include "rust_virtio.h"

/* What the archive defines. */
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

long rust_test_blocks(void)
{
	return blocks_live;
}

static long fail_after = -1;
static bool alloc_failed;

bool rust_test_fail_alloc(long after)
{
	bool failed = alloc_failed;

	fail_after = after;
	alloc_failed = false;
	return failed;
}

bool rust_alloc_fails(void)
{
	if (fail_after < 0 || fail_after-- != 0)
		return false;
	alloc_failed = true;
	return true;
}

/*
 * The kernel's DMA buffers must sit below 4 GiB. A host calloc may not,
 * and then a re-probed ATA drive falls back to PIO. MAP_32BIT keeps every
 * block where the bus master can reach it.
 */
struct host_block
{
	size_t map;
};

void *kcalloc(size_t n, size_t size)
{
	struct host_block *block;
	size_t bytes;
	size_t map;

	if (rust_alloc_fails())
		return NULL;
	if (size && n > SIZE_MAX / size)
		return NULL;
	bytes = n * size;
	if (bytes > SIZE_MAX - sizeof(*block) - 4095)
		return NULL;
	map = (bytes + sizeof(*block) + 4095) & ~(size_t)4095;
	block = mmap(NULL, map, PROT_READ | PROT_WRITE,
		     MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
	if (block == MAP_FAILED)
		return NULL;
	memset(block, 0, map);
	block->map = map;
	blocks_live++;
	return block + 1;
}

void *kmalloc(size_t size)
{
	return kcalloc(1, size);
}

void ir0_rust_kfree(void *ptr)
{
	struct host_block *block;

	if (!ptr)
		return;
	block = (struct host_block *)ptr - 1;
	blocks_live--;
	usb_freed(ptr, block->map - sizeof(*block));
	munmap(block, block->map);
}

void ir0_rust_panic(const char *msg)
{
	printf("FAIL panic: %s\n", msg);
	exit(1);
}

/* For a test of 32-bit devices: where memory is for them. */
static uintptr_t phys_offset;

void rust_test_phys_offset(uintptr_t offset)
{
	phys_offset = offset;
}

uintptr_t ir0_rust_virt_to_phys(const void *addr)
{
	return (uintptr_t)addr + phys_offset;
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

	usb_step();
	virtio_step();
	if (++reads % 1024 == 0)
		now_ms++;
	return now_ms;
}

int clock_sleep(uint32_t ms)
{
	now_ms += ms;
	usb_step();
	virtio_step();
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

unsigned int ir0_rust_cpu_id(void)
{
	return 0;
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
 * No simulated device here sends messages. The virtio-blk disk is
 * rust_virtio.c; the other virtio calls stay unreachable.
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
	if (irq == USB_IRQ)
		return usb_irq_request(fn, data);
	if (irq == VIRTIO_IRQ)
		return virtio_irq_request(fn, data);
	return irq == ATA_IRQ ? ata_irq_request(fn, data) :
				e1000_irq_request(irq, fn, data);
}

/* An IDE probe's handler is in place before the last one's goes. */
void irq_free(uint32_t irq, void *data)
{
	(void)data;
	if (irq != ATA_IRQ && irq != USB_IRQ && irq != VIRTIO_IRQ)
		e1000_irq_free();
}

/* As on a machine without a local APIC: the cards get their INTx line. */
int msi_irq_alloc(void)
{
	return -ENODEV;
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
	return major << 20 | minor;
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

/* The battery clock: no test opens /dev/rtc0. */
int rtc_init(void)
{
	unreached("rtc_init");
	return -19;
}

int rtc_read_time(void *time)
{
	(void)time;
	unreached("rtc_read_time");
	return -19;
}

int rtc_set_time(const void *time)
{
	(void)time;
	unreached("rtc_set_time");
	return -19;
}

uint16_t rtc_civil_year(const void *time)
{
	(void)time;
	unreached("rtc_civil_year");
	return 1970;
}

long rtc_fields_to_unix(const void *time)
{
	(void)time;
	unreached("rtc_fields_to_unix");
	return 0;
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
	uint32_t edid_length;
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

int drm_edid_connector_update(struct drm_connector *connector, const uint8_t *edid,
			      uint32_t length)
{
	CHECK(card.out && connector == &card.out->connector && edid[1] == 0xff);
	card.edid_length = length;
	return 0;
}

/* The host link has no mode list: the driver only has to be able to call it. */
void drm_add_modes_noedid(struct drm_connector *connector)
{
	CHECK(card.out && connector == &card.out->connector);
}

int drm_sysfs_hotplug_event(struct drm_device *dev)
{
	CHECK(card.dev && dev == card.dev);
	return 0;
}

void virtgpu_set_virgl(int has_virgl)
{
	(void)has_virgl;
}

int virtgpu_add_capset(uint32_t id, uint32_t max_version, uint32_t max_size)
{
	(void)id;
	(void)max_version;
	(void)max_size;
	return 0;
}

/* The simulated card has dumb buffers only. */
uint32_t virtgpu_bo_resource(const struct drm_gem_object *obj)
{
	(void)obj;
	return 0;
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
	usb_step();
	virtio_step();
	if (*(unsigned int *)x)
	{
		--*(unsigned int *)x;
		return 1;
	}
	now_ms += (uint32_t)(timeout_ns / 1000000);
	return 0;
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

int bdev_read(uint32_t dev, uint64_t pos, void *buf, size_t len)
{
	(void)dev;
	if (pos >= sizeof(disk) || len > sizeof(disk) - pos)
		return -EIO;
	memcpy(buf, (const uint8_t *)disk + pos, len);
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
	if (bus == 0 && slot == USB_PCI_SLOT && func == 0)
		return usb_pci_config(off);
	if (bus == 0 && slot == VIRTIO_PCI_SLOT && func == 0)
		return virtio_pci_config(off);
	return UINT32_MAX;
}

void pci_config_write(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off,
		      uint32_t value)
{
	(void)bus;
	(void)func;
	/* Ones in the status half clear errors nobody has seen. */
	if (slot == VIRTIO_PCI_SLOT)
	{
		virtio_pci_write(off, value);
		return;
	}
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
	if (virtio_ioremap(phys, size))
		return virtio_ioremap(phys, size);
	CHECK(usb_ioremap(phys, size));
	return usb_ioremap(phys, size);
}

/* Only a framebuffer is mapped write-combining: the bochs VRAM. */
void *ioremap_wc(uintptr_t phys, size_t size)
{
	CHECK(phys == BOCHS_VRAM && size <= BOCHS_VRAM_SIZE);
	return bochs.vram;
}

static void test_usb(void)
{
	CHECK(rust_usb_test() == 0);
	CHECK(rust_devmodel_failures() == 0);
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
	/* One extension. */
	bochs.mmio[126] = 1;
	set_dispi(0x0, 0xb0c5);
	set_dispi(0xa, BOCHS_VRAM_64K);
	bochs.mmio[0x600] = 8;
	CHECK(drm_pci_probe() == 1);
	CHECK(card.dev && card.width == 640 && card.height == 480);
	CHECK(card.edid_length == 256);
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
int cgroup_node_ids(const char *rel, size_t len, unsigned int *uid,
		    unsigned int *gid);
int cgroup_node_chmod(const char *rel, size_t len, unsigned int mode);
int cgroup_node_chown(const char *rel, size_t len, unsigned int owner,
		      unsigned int group);
int cgroup_node_dir(const char *rel, size_t len);
int cgroup_node_readdir(const char *rel, size_t len, unsigned int index,
			char *name, size_t cap, int *is_dir);
int cgroup_node_show(const char *rel, size_t len, char *buf, size_t cap);
int cgroup_node_store(const char *rel, size_t len, const char *data,
		      size_t dlen);
int cgroup_node_mkdir(const char *rel, size_t len);
int cgroup_node_rmdir(const char *rel, size_t len);
unsigned int cgroup_node_ino(const char *rel, size_t len);
int64_t cgroup_node_events(const char *rel, size_t len);
void cgroup_events_notify(unsigned int dir, unsigned int file);

/* The groups whose cgroup.events changed: how many, and the last one. */
static int cg_told;
static unsigned int cg_told_dir;
static unsigned int cg_told_file;

void cgroup_events_notify(unsigned int dir, unsigned int file)
{
	cg_told++;
	cg_told_dir = dir;
	cg_told_file = file;
}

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
 * cgroup.events changes with the first task and the last one, in the group
 * and in those above that had no other; a move inside a group is no change
 * for it. A group made again is another inode.
 */
static void test_cgroup_events(void)
{
	unsigned int ino;
	unsigned int x;
	unsigned int y;

	CHECK(CG_DIR("p", cgroup_node_mkdir) == 0);
	CHECK(CG_DIR("p/x", cgroup_node_mkdir) == 0);
	CHECK(CG_DIR("p/y", cgroup_node_mkdir) == 0);
	x = (unsigned int)CG_DIR("p/x", cgroup_node_dir);
	y = (unsigned int)CG_DIR("p/y", cgroup_node_dir);
	cg_told = 0;
	CHECK(cgroup_charge(0) == 0);
	CHECK(cg_told == 0);
	CHECK(cgroup_migrate(0, x) == 0);
	CHECK(cg_told == 2);
	CHECK(cg_told_dir == CG_DIR("p", cgroup_node_ino));
	CHECK(cg_told_file == CG_DIR("p/cgroup.events", cgroup_node_ino));
	CHECK(cgroup_charge(x) == x);
	cgroup_uncharge(x);
	CHECK(cg_told == 2);
	CHECK(cgroup_migrate(x, y) == 0);
	CHECK(cg_told == 4);
	CHECK(CG_DIR("p/cgroup.events", cgroup_node_events) == 1);
	CHECK(CG_DIR("p/x/cgroup.events", cgroup_node_events) == 2);
	CHECK(CG_DIR("p/cgroup.procs", cgroup_node_events) == -1);
	cgroup_uncharge(y);
	CHECK(cg_told == 6);
	ino = CG_DIR("p/x", cgroup_node_ino);
	CHECK(CG_DIR("p/x", cgroup_node_rmdir) == 0);
	CHECK(CG_DIR("p/x", cgroup_node_ino) == 0);
	CHECK(CG_DIR("p/x", cgroup_node_mkdir) == 0);
	CHECK(CG_DIR("p/x", cgroup_node_ino) > ino);
	CHECK(CG_DIR("p/x", cgroup_node_rmdir) == 0);
	CHECK(CG_DIR("p/y", cgroup_node_rmdir) == 0);
	CHECK(CG_DIR("p", cgroup_node_rmdir) == 0);
}

/* <ir0/user_namespace.h> */
struct uid_gid_extent
{
	uint32_t first;
	uint32_t lower_first;
	uint32_t count;
};

uint32_t idmap_down(const struct uid_gid_extent *map, size_t n, uint32_t id,
		    uint32_t count);
uint32_t idmap_up(const struct uid_gid_extent *map, size_t n, uint32_t id);
int idmap_parse(const char *text, size_t len, struct uid_gid_extent *map,
		size_t cap);
int idmap_compose(struct uid_gid_extent *map, size_t n,
		  const struct uid_gid_extent *parent, size_t parent_n);

#define NO_ID UINT32_MAX
#define MAP(text) idmap_parse(text, strlen(text), m, 3)

/* The id maps of a user namespace: their text, and ids in and out. */
static void test_idmap(void)
{
	struct uid_gid_extent m[3];
	struct uid_gid_extent child[1] = { { 0, 5, 10 } };

	CHECK(MAP("0 1000 1") == 1);
	CHECK(m[0].first == 0 && m[0].lower_first == 1000 && m[0].count == 1);
	CHECK(MAP("  0\t1000   1 \n1 100000 65536\n") == 2);
	CHECK(idmap_down(m, 2, 0, 1) == 1000);
	CHECK(idmap_down(m, 2, 1, 1) == 100000);
	CHECK(idmap_down(m, 2, 65536, 1) == 165535);
	CHECK(idmap_down(m, 2, 65537, 1) == NO_ID);
	CHECK(idmap_down(m, 2, 0, 2) == NO_ID);
	CHECK(idmap_down(m, 2, 2, UINT32_MAX) == NO_ID);
	CHECK(idmap_down(m, 2, NO_ID, 1) == NO_ID);
	CHECK(idmap_up(m, 2, 1000) == 0);
	CHECK(idmap_up(m, 2, 165535) == 65536);
	CHECK(idmap_up(m, 2, 0) == NO_ID && idmap_up(m, 2, NO_ID) == NO_ID);
	CHECK(idmap_up(m, 0, 0) == NO_ID);

	CHECK(MAP("") == -EINVAL && MAP("\n") == -EINVAL && MAP("0 0") == -EINVAL);
	CHECK(MAP("0 0 0") == -EINVAL && MAP("0 0 1 1") == -EINVAL);
	CHECK(MAP("-1 0 1") == -EINVAL && MAP("0 0x5 1") == -EINVAL);
	CHECK(MAP("0 0 1\n\n") == -EINVAL && MAP("0 0 1\n\n1 1 1") == -EINVAL);
	CHECK(MAP("4294967295 0 1") == -EINVAL && MAP("0 4294967295 1") == -EINVAL);
	CHECK(MAP("4294967296 0 1") == -EINVAL && MAP("1 0 4294967295") == -EINVAL);
	CHECK(MAP("0 0 4294967295") == 1);
	/* No id twice, inside nor outside. */
	CHECK(MAP("0 100 10\n9 200 1") == -EINVAL);
	CHECK(MAP("0 100 10\n10 109 1") == -EINVAL);
	CHECK(MAP("5 100 1\n0 200 10") == -EINVAL);
	CHECK(MAP("0 1 1\n1 2 1\n2 3 1") == 3);
	CHECK(MAP("0 1 1\n1 2 1\n2 3 1\n3 4 1") == -EINVAL);

	/* A namespace in another: its outer ids are the parent's. */
	CHECK(MAP("0 1000 20") == 1);
	CHECK(idmap_compose(child, 1, m, 1) == 0 && child[0].lower_first == 1005);
	child[0].lower_first = 15;
	CHECK(idmap_compose(child, 1, m, 1) == -EPERM);
}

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
	CHECK(CG_DIR("a", cgroup_node_dir) > 0);
	CHECK(CG_DIR("a/cgroup.procs", cgroup_node_dir) == -ENOTDIR);
	CHECK(CG_DIR("a/cgroup.events", cgroup_node_stat) == (0100000 | 0444));
	CHECK(cgroup_node_chmod("a", 1, 0770) == 0);
	CHECK(CG_DIR("a", cgroup_node_stat) == (0040000 | 0770));
	CHECK(cgroup_node_chown("a", 1, 1000, 1000) == 0);
	{
		unsigned int uid = 0;
		unsigned int gid = 0;

		CHECK(cgroup_node_ids("a", 1, &uid, &gid) == 0);
		CHECK(uid == 1000 && gid == 1000);
	}
	CHECK(cgroup_node_chmod("a/cgroup.procs", 14, 0664) == 0);
	CHECK(cgroup_node_chown("a/cgroup.procs", 14, 1000, 1000) == 0);
	CHECK(cgroup_node_stat("a/cgroup.procs", 14) == (0100000 | 0664));
	CHECK(cgroup_node_chmod("a", 1, 0755) == 0);
	CHECK(cgroup_node_chown("a", 1, 0, 0) == 0);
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

static void test_virtio(void)
{
	CHECK(rust_virtio_test() == 0);
}

static const struct
{
	const char *name;
	void (*run)(void);
} tests[] = {
	{ "netcore", test_netcore },
	{ "partitions", test_partitions },
	{ "ata", test_ata },
	{ "virtio", test_virtio },
	{ "bluetooth", test_bluetooth },
	{ "usb", test_usb },
	{ "bochs", test_bochs },
	{ "e1000", test_e1000 },
	{ "cgroup", test_cgroup },
	{ "idmap", test_idmap },
	{ "cgroup_events", test_cgroup_events },
};

/* rust_drivers [seed] [test] */
int main(int argc, char **argv)
{
	srand(argc > 1 ? (unsigned int)atoi(argv[1]) : 1);
	for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++)
	{
		if (argc <= 2 || strcmp(argv[2], tests[i].name) == 0)
			tests[i].run();
	}
	CHECK(mutexes_held == 0);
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
