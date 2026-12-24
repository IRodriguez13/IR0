// SPDX-License-Identifier: GPL-3.0-only
/*
 * net/core.rs against a fake device: what reaches the protocols, what is
 * dropped, and the frames it sends. Only IR0 headers: <ir0/netdevice.h>
 * clashes with the host libc types, so rust_drivers.c calls in here.
 */

#include <ir0/netdevice.h>

void net_rx_drain(void);
int net_send(struct net_device *dev, uint16_t ethertype, const uint8_t *dest,
	     const void *payload, size_t len);

#define NC_CHECK(cond)          \
	do                      \
	{                       \
		if (!(cond))    \
			fails++; \
	} while (0)

static uint16_t seen_type;
static size_t seen_len;
static uint8_t seen_first;
static int delivered;
static uint8_t sent[64];
static size_t sent_len;

int net_deliver(struct net_device *dev, uint16_t ethertype, const void *payload,
		size_t len)
{
	(void)dev;
	seen_type = ethertype;
	seen_len = len;
	seen_first = *(const uint8_t *)payload;
	delivered++;
	return 0;
}

int netif_start_xmit(struct net_device *dev, const void *frame, size_t len)
{
	(void)dev;
	sent_len = len < sizeof(sent) ? len : sizeof(sent);
	__builtin_memcpy(sent, frame, sent_len);
	return 0;
}

int rust_netcore_test(void)
{
	static struct net_device dev;
	static const uint8_t mac[6] = { 2, 0, 0, 0, 0, 1 };
	static const uint8_t bcast[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
	static const uint8_t want[17] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
					  2, 0, 0, 0, 0, 1, 0x08, 0x06,
					  'a', 'b', 'c' };
	uint8_t frame[60] = { 0 };
	int fails = 0;

	__builtin_memcpy(dev.dev_addr, mac, 6);
	dev.mtu = 1500;
	/* An IPv4 frame for us reaches its protocol, without the header,
	 * once the backlog is drained. */
	__builtin_memcpy(frame, mac, 6);
	frame[12] = 0x08;
	frame[14] = 0x45;
	netif_rx(&dev, frame, sizeof(frame));
	NC_CHECK(delivered == 0);
	net_rx_drain();
	NC_CHECK(delivered == 1);
	NC_CHECK(seen_type == 0x0800);
	NC_CHECK(seen_len == sizeof(frame) - 14);
	NC_CHECK(seen_first == 0x45);
	/* Multicast that is not ARP, and a runt, are dropped. */
	frame[0] = 0x01;
	netif_rx(&dev, frame, sizeof(frame));
	netif_rx(&dev, frame, 10);
	net_rx_drain();
	NC_CHECK(delivered == 1);
	NC_CHECK(dev.stats.rx_dropped == 2);
	NC_CHECK(dev.stats.multicast == 1);
	/* Multicast ARP still goes up. */
	frame[13] = 0x06;
	netif_rx(&dev, frame, sizeof(frame));
	net_rx_drain();
	NC_CHECK(delivered == 2 && seen_type == 0x0806);
	/* Out: destination, our address, the EtherType, the payload. */
	NC_CHECK(net_send(&dev, 0x0806, bcast, "abc", 3) == 0);
	NC_CHECK(sent_len == sizeof(want));
	NC_CHECK(__builtin_memcmp(sent, want, sizeof(want)) == 0);
	/* Larger than the MTU: refused. */
	NC_CHECK(net_send(&dev, 0x0800, bcast, frame, 1501) < 0);
	return fails;
}
