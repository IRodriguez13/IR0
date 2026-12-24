/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — The Rust drivers on the host
 *
 * File: rust_drivers.c
 * Description: Links libir0_kernel.a, the archive the kernel links, against a
 *              disk, a Bluetooth controller and an xHCI made here, which
 *              answer well, badly or not at all. Memory is counted, so what
 *              a driver does not give back is seen.
 */

#include <ir0/partition.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <ir0/rtnetlink.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
 * No simulated device here raises an interrupt or is a virtio device: the
 * virtio drivers link in but never bind, so these must not be reached.
 */
static int unreached(const char *what)
{
	printf("FAIL unexpected call to %s\n", what);
	failures++;
	return -ENODEV;
}

int irq_request(uint32_t irq, void *fn, void *data, const char *name)
{
	(void)irq;
	(void)fn;
	(void)data;
	(void)name;
	return unreached("irq_request");
}

void irq_free(uint32_t irq)
{
	(void)irq;
	unreached("irq_free");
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

int ir0_block_register(void *dev)
{
	(void)dev;
	return unreached("ir0_block_register");
}

int virtio_9p_start(void)
{
	return unreached("virtio_9p_start");
}

int drm_dev_register(void *dev)
{
	(void)dev;
	return unreached("drm_dev_register");
}

int drm_client_setup(void *dev)
{
	(void)dev;
	return unreached("drm_client_setup");
}

int drm_output_init(void *dev, void *out, const uint32_t *formats,
		    unsigned int format_count)
{
	(void)dev;
	(void)out;
	(void)formats;
	(void)format_count;
	return unreached("drm_output_init");
}

void drm_connector_set_mode(void *connector, uint32_t width, uint32_t height)
{
	(void)connector;
	(void)width;
	(void)height;
	unreached("drm_connector_set_mode");
}

/* The inet core wakes its thread on every frame: nobody waits here. */
void complete(void *x)
{
	(void)x;
}

void reinit_completion(void *x)
{
	(void)x;
	unreached("reinit_completion");
}

int wait_for_completion_killable(void *x)
{
	(void)x;
	return unreached("wait_for_completion_killable");
}

int wait_for_completion_timeout(void *x, uint64_t timeout_ns)
{
	(void)x;
	(void)timeout_ns;
	unreached("wait_for_completion_timeout");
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

/* The device model: the host keeps no /sys; nothing has a device. */
struct device *pci_get_device(uint8_t bus, uint8_t slot, uint8_t func)
{
	(void)bus;
	(void)slot;
	(void)func;
	return NULL;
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

uint32_t pci_config_read(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off)
{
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
	(void)slot;
	(void)func;
	/* Ones in the status half clear errors nobody has seen. */
	CHECK(off == 4 && value == 6);
}

void *ioremap(uintptr_t phys, size_t size)
{
	CHECK(phys == 0xfebf0000 && size <= REGS_SIZE);
	return xhc.regs;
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

/* rust_netcore.c: the inet core, built without libc headers. */
int rust_netcore_test(void);

static void test_netcore(void)
{
	CHECK(rust_netcore_test() == 0);
}

static const struct
{
	const char *name;
	void (*run)(void);
} tests[] = {
	{ "netcore", test_netcore },
	{ "partitions", test_partitions },
	{ "bluetooth", test_bluetooth },
	{ "usb", test_usb },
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
int rtnl_link_at(unsigned int index, struct rtnl_link_info *out)
{
	(void)index;
	(void)out;
	return -1;
}

int rtnl_addr_at(unsigned int index, struct rtnl_addr_info *out)
{
	(void)index;
	(void)out;
	return -1;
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
