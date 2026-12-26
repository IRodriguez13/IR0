/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — The e1000 driver on the host
 *
 * File: rust_e1000.c
 * Description: drivers/net/e1000.rs against an 82540EM whose registers and
 *              rings are memory: this test plays the card. It shows what an
 *              emulator hides, which sends each frame at once: a full
 *              transmit ring, descriptors with errors, long frames. Only IR0
 *              headers, as rust_netcore.c.
 */

#include <ir0/errno.h>
#include <ir0/irq.h>
#include <ir0/netdevice.h>
#include <drivers/net/net_drivers.h>

#define E1000_REGS_SIZE	0x20000
#define E1000_IRQ	11

#define REG_STATUS	0x0008
#define REG_ICR		0x00c0
#define REG_ICS		0x00c8
#define REG_IMS		0x00d0
#define REG_IMC		0x00d8
#define REG_RCTL	0x0100
#define REG_TCTL	0x0400
#define REG_RX		0x2800
#define REG_TX		0x3800
#define RING_LEN	0x08
#define RING_TAIL	0x18
#define REG_MPC		0x4010
#define REG_RAL		0x5400
#define REG_RAH		0x5404
#define ICR_LSC		0x04u
#define ICR_RXO		0x40u
#define ICR_RXT0	0x80u
#define RXD_DD		0x01u
#define RXD_EOP		0x02u

struct desc
{
	uint64_t addr;
	uint16_t len;
	uint8_t cso;
	uint8_t cmd;
	uint8_t status;
	uint8_t errors;
	uint16_t special;
};

int rust_e1000_test(void);
uint32_t e1000_config(uint8_t off);
void *e1000_ioremap(uintptr_t phys, size_t size);
int e1000_irq_request(uint32_t irq, ir0_irq_fn fn, void *data);
void e1000_irq_free(void);
void net_rx_drain(void);

static uint8_t regs[E1000_REGS_SIZE] __attribute__((aligned(4096)));
static _Alignas(64) uint8_t dev_room[1024];
static struct net_device *const dev = (void *)dev_room;
static void *dev_priv[1];
static ir0_irq_fn irq_fn;
static void *irq_data;
static int registered;
static int carrier;
static unsigned int rx_at;

#define E1000_CHECK(cond)                                                    \
	do                                                                   \
	{                                                                    \
		if (!(cond))                                                 \
		{                                                            \
			fails++;                                             \
			printf("FAIL e1000:%d: %s\n", __LINE__, #cond);      \
		}                                                            \
	} while (0)
int printf(const char *fmt, ...);

static volatile uint32_t *reg(unsigned int off)
{
	return (volatile uint32_t *)(void *)(regs + off);
}

uint32_t e1000_config(uint8_t off)
{
	switch (off)
	{
	case 0x00:
		return 0x100e8086;
	case 0x08:
		return 0x02000003;
	case 0x10:
		return 0xfeb80000;
	case 0x3c:
		return 0x100 | E1000_IRQ;
	default:
		return 0;
	}
}

void *e1000_ioremap(uintptr_t phys, size_t size)
{
	return phys == 0xfeb80000 && size <= sizeof(regs) ? regs : NULL;
}

int e1000_irq_request(uint32_t irq, ir0_irq_fn fn, void *data)
{
	if (irq != E1000_IRQ || !data)
		return -EINVAL;
	irq_fn = fn;
	irq_data = data;
	return 0;
}

void e1000_irq_free(void)
{
	irq_fn = NULL;
}

struct net_device *alloc_etherdev(size_t sizeof_priv)
{
	return sizeof(*dev) <= sizeof(dev_room) && sizeof_priv <= sizeof(dev_priv) ? dev : NULL;
}

void free_netdev(struct net_device *d)
{
	(void)d;
}

void *netdev_priv(const struct net_device *d)
{
	(void)d;
	return dev_priv;
}

int register_netdev(struct net_device *d)
{
	registered++;
	d->name = "eth0";
	return 0;
}

void netif_carrier_on(struct net_device *d)
{
	(void)d;
	carrier = 1;
}

void netif_carrier_off(struct net_device *d)
{
	(void)d;
	carrier = 0;
}

/* The ring whose registers start at @ring. */
static struct desc *ring_of(unsigned int ring)
{
	return (struct desc *)(uintptr_t)(*reg(ring) | (uint64_t)*reg(ring + 4) << 32);
}

static unsigned int ring_size(unsigned int ring)
{
	return *reg(ring + RING_LEN) / sizeof(struct desc);
}

/* The card received @len bytes; 0: it has no descriptor for them. */
static int card_receive(uint16_t len, uint8_t status, uint8_t errors)
{
	struct desc *d = ring_of(REG_RX) + rx_at;

	if (rx_at == *reg(REG_RX + RING_TAIL))
		return 0;
	__builtin_memset((void *)(uintptr_t)d->addr, 0, 14);
	d->len = len;
	d->errors = errors;
	d->status = status;
	rx_at = (rx_at + 1) % ring_size(REG_RX);
	return 1;
}

static void card_interrupt(uint32_t causes)
{
	*reg(REG_ICR) = causes;
	irq_fn(E1000_IRQ, irq_data);
	*reg(REG_ICR) = 0;
}

int rust_e1000_test(void)
{
	static const uint8_t mac[6] = { 0x52, 0x54, 0, 1, 2, 3 };
	static const uint8_t other[6] = { 0x52, 0x54, 0, 4, 5, 6 };
	static const uint8_t group[6] = { 1, 0, 0x5e, 0, 0, 1 };
	static uint8_t frame[1519];
	const struct net_device_ops *ops;
	struct desc *tx;
	unsigned int n, i;
	int fails = 0;

	*reg(REG_RAL) = 0x01005452;
	*reg(REG_RAH) = 0x80000302;
	E1000_CHECK(e1000_driver.probe() == 0);
	E1000_CHECK(registered == 1 && dev->irq == E1000_IRQ);
	E1000_CHECK(__builtin_memcmp(dev->dev_addr, mac, 6) == 0);
	if (!registered)
		return fails;
	ops = dev->netdev_ops;

	/* Down: masked, no carrier, nothing to send with. */
	E1000_CHECK(*reg(REG_IMC) == ~0u && *reg(REG_IMS) == 0 && !carrier);
	E1000_CHECK(ops->ndo_start_xmit(dev, frame, 60) == -ENETDOWN);

	/* Up, and the link comes later. */
	E1000_CHECK(ops->ndo_open(dev) == 0);
	E1000_CHECK(!carrier && (*reg(REG_RCTL) & 2) && (*reg(REG_TCTL) & 2));
	E1000_CHECK(*reg(REG_IMS) & ICR_LSC);
	*reg(REG_STATUS) = 0x83;
	card_interrupt(ICR_LSC);
	E1000_CHECK(carrier);

	/* More frames than the ring has, twice: it wraps and is given back. */
	n = ring_size(REG_RX);
	E1000_CHECK(*reg(REG_RX + RING_TAIL) == n - 1);
	dev->stats.rx_packets = 0;
	for (i = 0; i < 2 * n + 5; i++)
	{
		E1000_CHECK(card_receive(60, RXD_DD | RXD_EOP, 0));
		if (i % 7 == 6)
			card_interrupt(ICR_RXT0);
		if (i % 64 == 63)
			net_rx_drain();
	}
	card_interrupt(ICR_RXT0);
	net_rx_drain();
	E1000_CHECK(dev->stats.rx_packets == 2 * n + 5);
	E1000_CHECK(dev->stats.rx_errors == 0);
	E1000_CHECK((*reg(REG_RX + RING_TAIL) + 1) % n == rx_at);

	/* An interrupt of another card on the line changes nothing. */
	E1000_CHECK(card_receive(60, RXD_DD | RXD_EOP, 0));
	card_interrupt(0);
	E1000_CHECK(dev->stats.rx_packets == 2 * n + 5);

	/* A bad frame, a runt and one over two buffers: an error each. */
	E1000_CHECK(card_receive(60, RXD_DD | RXD_EOP, 0x01));
	E1000_CHECK(card_receive(5, RXD_DD | RXD_EOP, 0));
	E1000_CHECK(card_receive(2048, RXD_DD, 0));
	E1000_CHECK(card_receive(60, RXD_DD | RXD_EOP, 0));
	E1000_CHECK(card_receive(1518, RXD_DD | RXD_EOP, 0));
	card_interrupt(ICR_RXT0);
	net_rx_drain();
	E1000_CHECK(dev->stats.rx_packets == 2 * n + 7 && dev->stats.rx_errors == 3);

	/* A full ring is served whole, asks for more, and counts the loss. */
	for (i = 0; card_receive(60, RXD_DD | RXD_EOP, 0); i++)
		;
	E1000_CHECK(i == n - 1);
	*reg(REG_MPC) = 9;
	card_interrupt(ICR_RXT0 | ICR_RXO);
	net_rx_drain();
	E1000_CHECK(dev->stats.rx_fifo_errors == 9);
	E1000_CHECK((*reg(REG_RX + RING_TAIL) + 1) % n == rx_at);

	/* The card sends nothing: one descriptor stays free, then no room. */
	tx = ring_of(REG_TX);
	n = ring_size(REG_TX);
	for (i = 0; i < sizeof(frame); i++)
		frame[i] = (uint8_t)i;
	E1000_CHECK(ops->ndo_start_xmit(dev, frame, 13) == -EINVAL);
	E1000_CHECK(ops->ndo_start_xmit(dev, frame, 1519) == -EMSGSIZE);
	for (i = 0; ops->ndo_start_xmit(dev, frame, 1518) == 0 && i < n; i++)
		;
	E1000_CHECK(i == n - 1 && *reg(REG_TX + RING_TAIL) == n - 1);
	E1000_CHECK(ops->ndo_start_xmit(dev, frame, 60) == -ENOBUFS);
	E1000_CHECK(tx[0].len == 1518 && tx[0].cmd == 0x0b);
	E1000_CHECK(__builtin_memcmp((void *)(uintptr_t)tx[n - 2].addr, frame, 1518) == 0);
	/* Two sent, one of them badly: room for two, past the ring's end. */
	dev->stats.tx_errors = 0;
	tx[0].status = 1;
	tx[1].status = 1 | 2;
	E1000_CHECK(ops->ndo_start_xmit(dev, frame, 60) == 0);
	E1000_CHECK(ops->ndo_start_xmit(dev, frame, 61) == 0);
	E1000_CHECK(ops->ndo_start_xmit(dev, frame, 62) == -ENOBUFS);
	E1000_CHECK(dev->stats.tx_errors == 2);
	E1000_CHECK(*reg(REG_TX + RING_TAIL) == 1 && tx[0].len == 61 && tx[0].status == 0);

	/* The link goes with a full ring: what waited is dropped. */
	*reg(REG_STATUS) = 0x81;
	card_interrupt(ICR_LSC);
	E1000_CHECK(!carrier && *reg(REG_TX + RING_TAIL) == 0);
	E1000_CHECK(ops->ndo_start_xmit(dev, frame, 60) == 0);
	*reg(REG_STATUS) = 0x83;
	card_interrupt(ICR_LSC);
	E1000_CHECK(carrier);

	/* A station address is unicast, and the card filters by it. */
	E1000_CHECK(ops->ndo_set_mac_address(dev, group) == -EADDRNOTAVAIL);
	E1000_CHECK(ops->ndo_set_mac_address(dev, other) == 0);
	E1000_CHECK(*reg(REG_RAH) == 0x80000605 && dev->dev_addr[5] == 6);

	/* Down and up: masked and stopped, then both rings from the start. */
	*reg(REG_IMS) = 0;
	E1000_CHECK(ops->ndo_stop(dev) == 0);
	E1000_CHECK(!carrier && !(*reg(REG_RCTL) & 2) && !(*reg(REG_TCTL) & 2));
	E1000_CHECK(ops->ndo_start_xmit(dev, frame, 60) == -ENETDOWN);
	card_interrupt(ICR_RXT0);
	E1000_CHECK(ops->ndo_open(dev) == 0);
	E1000_CHECK(carrier && *reg(REG_IMS) != 0 && *reg(REG_RAH) == 0x80000605);
	rx_at = 0;
	dev->stats.rx_packets = 0;
	E1000_CHECK(card_receive(60, RXD_DD | RXD_EOP, 0));
	card_interrupt(ICR_RXT0);
	net_rx_drain();
	E1000_CHECK(dev->stats.rx_packets == 1);
	E1000_CHECK(ops->ndo_stop(dev) == 0);
	return fails;
}
