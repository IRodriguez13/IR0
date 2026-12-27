/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - WebAssembly: Ethernet
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: net.c
 * Description: The host's NIC as eth0. Frames go through the host, as disk
 *              sectors do: this machine has no PCI card to probe.
 */

#include "wasm.h"

#include <drivers/net/net_drivers.h>
#include <ir0/errno.h>
#include <ir0/netdevice.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define WASM_FRAME_MAX 1518

static struct net_device *wasm_net_dev;

static int wasm_net_xmit(struct net_device *dev, const void *frame, size_t len)
{
	int ret;

	if (!frame || len == 0 || len > WASM_FRAME_MAX)
		return -EMSGSIZE;
	ret = host_net_send(frame, len);
	if (ret < 0)
	{
		dev->stats.tx_errors++;
		return ret;
	}
	dev->stats.tx_packets++;
	dev->stats.tx_bytes += len;
	return 0;
}

static void wasm_net_poll(struct net_device *dev)
{
	uint8_t frame[WASM_FRAME_MAX];
	int n;

	for (;;)
	{
		n = host_net_recv(frame, sizeof(frame));
		if (n <= 0)
			break;
		dev->stats.rx_packets++;
		dev->stats.rx_bytes += (uint64_t)n;
		netif_rx(dev, frame, (size_t)n);
	}
}

static const struct net_device_ops wasm_net_ops = {
	.ndo_start_xmit = wasm_net_xmit,
	.ndo_poll_controller = wasm_net_poll,
	.ndo_set_mac_address = eth_mac_addr,
};

static int wasm_net_probe(void)
{
	struct net_device *dev;
	uint8_t mac[ETH_ALEN];
	int ret;

	if (!host_net_present())
		return -ENODEV;
	dev = alloc_etherdev(0);
	if (!dev)
		return -ENOMEM;
	host_net_mac(mac);
	memcpy(dev->dev_addr, mac, ETH_ALEN);
	dev->netdev_ops = &wasm_net_ops;
	dev->irq = -1;
	ret = register_netdev(dev);
	if (ret)
	{
		free_netdev(dev);
		return ret;
	}
	netif_carrier_on(dev);
	wasm_net_dev = dev;
	return 0;
}

const struct net_driver wasm_net_driver = {
	.name = "wasm_net",
	.probe = wasm_net_probe,
};
