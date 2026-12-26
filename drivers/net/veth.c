/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: veth.c
 * Description: Pairs of virtual Ethernet devices, after Linux
 * drivers/net/veth.c: what one end sends the other receives, whatever
 * namespace each is in. The link is up while both ends are.
 */

#include <ir0/errno.h>
#include <ir0/if_link.h>
#include <ir0/net_namespace.h>
#include <ir0/netdevice.h>
#include <ir0/rtnetlink.h>
#include <net/net_internal.h>

/* The other end, referenced; NULL once the pair is taken down. By tx_lock. */
struct veth_priv
{
	struct net_device *peer;
};

static int veth_xmit(struct net_device *dev, const void *frame, size_t len)
{
	struct net_device *peer = ((struct veth_priv *)netdev_priv(dev))->peer;

	if (!peer || !netif_carrier_ok(dev))
	{
		dev->stats.tx_dropped++;
		return 0;
	}
	dev->stats.tx_packets++;
	dev->stats.tx_bytes += len;
	peer->stats.rx_packets++;
	peer->stats.rx_bytes += len;
	netif_rx(peer, frame, len);
	return 0;
}

static struct net_device *veth_get_peer(struct net_device *dev)
{
	unsigned long flags = netif_tx_lock(dev);
	struct net_device *peer = ((struct veth_priv *)netdev_priv(dev))->peer;

	if (peer)
		dev_hold(peer);
	netif_tx_unlock(dev, flags);
	return peer;
}

/* The link of @peer follows @dev's: tell who listens. rtnl held. */
static void veth_carrier(struct net_device *dev, struct net_device *peer, bool on)
{
	if (on)
	{
		netif_carrier_on(dev);
		netif_carrier_on(peer);
	}
	else
	{
		netif_carrier_off(dev);
		netif_carrier_off(peer);
	}
	if (peer->net)
		rtmsg_ifinfo(RTM_NEWLINK, peer);
}

static int veth_open(struct net_device *dev)
{
	struct net_device *peer __free(dev_put) = veth_get_peer(dev);

	if (!peer)
		return -ENOTCONN;
	if (peer->flags & IFF_UP)
		veth_carrier(dev, peer, true);
	return 0;
}

static int veth_stop(struct net_device *dev)
{
	struct net_device *peer __free(dev_put) = veth_get_peer(dev);

	if (peer)
		veth_carrier(dev, peer, false);
	return 0;
}

static const struct net_device_ops veth_ops = {
	.ndo_open = veth_open,
	.ndo_stop = veth_stop,
	.ndo_start_xmit = veth_xmit,
	.ndo_set_mac_address = eth_mac_addr,
	.ndo_get_peer_dev = veth_get_peer,
};

static struct rtnl_link_ops veth_link_ops;

static struct net_device *veth_alloc(void)
{
	struct net_device *dev = alloc_etherdev(sizeof(struct veth_priv));

	if (!dev)
		return NULL;
	eth_random_addr(dev->dev_addr);
	dev->netdev_ops = &veth_ops;
	dev->rtnl_link_ops = &veth_link_ops;
	netif_carrier_off(dev);
	return dev;
}

/* @dev lets its peer go: nothing more is sent to it. */
static void veth_unlink(struct net_device *dev)
{
	struct veth_priv *priv = netdev_priv(dev);
	unsigned long flags = netif_tx_lock(dev);
	struct net_device *peer = priv->peer;

	priv->peer = NULL;
	netif_tx_unlock(dev, flags);
	dev_put(peer);
}

static void veth_free(struct net_device *dev)
{
	unregister_netdevice(dev);
	veth_unlink(dev);
	free_netdev(dev);
}

static void veth_dellink(struct net_device *dev)
{
	struct net_device *peer = veth_get_peer(dev);

	veth_free(dev);
	if (!peer)
		return;
	veth_free(peer);
	dev_put(peer);
}

/* The peer comes first, as on Linux: it takes the lower index. */
static int veth_newlink(const struct rtnl_link_conf *conf, const struct rtnl_link_conf *peer_conf)
{
	struct net_device *dev = veth_alloc();
	struct net_device *peer = veth_alloc();
	int ret = -ENOMEM;

	if (!dev || !peer)
		goto free;
	dev_hold(peer);
	((struct veth_priv *)netdev_priv(dev))->peer = peer;
	dev_hold(dev);
	((struct veth_priv *)netdev_priv(peer))->peer = dev;
	ret = rtnl_register_link(peer, peer_conf, "veth%d");
	if (ret)
		goto unlink;
	ret = rtnl_register_link(dev, conf, "veth%d");
	if (ret)
		goto unregister;
	ret = rtnl_configure_link(peer, peer_conf);
	if (!ret)
		ret = rtnl_configure_link(dev, conf);
	if (ret)
		veth_dellink(dev);
	return ret;

unregister:
	unregister_netdevice(peer);
unlink:
	veth_unlink(dev);
	veth_unlink(peer);
free:
	free_netdev(peer);
	free_netdev(dev);
	return ret;
}

static struct rtnl_link_ops veth_link_ops = {
	.kind = "veth",
	.newlink = veth_newlink,
	.dellink = veth_dellink,
};

void veth_init(void)
{
	rtnl_link_register(&veth_link_ops);
}
