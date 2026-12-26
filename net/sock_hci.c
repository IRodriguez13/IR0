/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — AF_BLUETOOTH HCI sockets.
 *
 * Linux userspace talks to a controller with socket(AF_BLUETOOTH, SOCK_RAW,
 * BTPROTO_HCI). This covers bind to hci0, HCIGETDEVINFO, and HCIINQUIRY.
 */

#include "sock.h"
#include <ir0/net_namespace.h>
#include <ir0/bluetooth.h>
#include <ir0/copy_user.h>
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/socket.h>
#include <string.h>

#define BTPROTO_HCI 1
#define HCIGETDEVINFO 0x800448d3u
#define HCIINQUIRY 0x800448f0u

struct hci_sock
{
	struct socket sock;
	int bound;
	uint16_t dev;
};

struct hci_dev_info_k
{
	uint16_t dev_id;
	char name[8];
	uint8_t bdaddr[6];
	uint32_t flags;
	uint8_t type;
	uint8_t features[8];
	uint32_t pkt_type;
	uint32_t link_policy;
	uint32_t link_mode;
	uint16_t acl_mtu;
	uint16_t acl_pkts;
	uint16_t sco_mtu;
	uint16_t sco_pkts;
	uint32_t stat[10];
};

static void hci_release(struct socket *sock)
{
	sock_fini(sock);
	kfree(sock);
}

static int hci_bind(struct socket *sock, const union sock_kaddr *addr,
		    socklen_t len)
{
	struct hci_sock *h = (struct hci_sock *)sock;
	const uint8_t *raw = (const uint8_t *)addr;
	uint16_t family;
	uint16_t dev;
	int ret;

	if (len < 6)
		return -EINVAL;
	memcpy(&family, raw, 2);
	memcpy(&dev, raw + 2, 2);
	if (family != AF_BLUETOOTH)
		return -EINVAL;
	if (dev != 0)
		return -ENODEV;
	ret = ir0_bt_hci_controller_open();
	if (ret != 0)
		return ret < 0 ? ret : -ENODEV;
	h->bound = 1;
	h->dev = dev;
	return 0;
}

static unsigned int hci_poll(struct socket *sock)
{
	(void)sock;
	return 0;
}

static int64_t hci_sock_ioctl(struct socket *sock, uint32_t request, void *arg);

static const struct proto_ops hci_ops = {
	.family = AF_BLUETOOTH,
	.release = hci_release,
	.bind = hci_bind,
	.poll = hci_poll,
	.ioctl = hci_sock_ioctl,
};

static int hci_sock_create(int type, int protocol, struct socket **res)
{
	struct hci_sock *h;

	if (protocol != BTPROTO_HCI)
		return -EPROTONOSUPPORT;
	if (type != SOCK_RAW)
		return -ESOCKTNOSUPPORT;
	h = kmalloc(sizeof(*h));
	if (!h)
		return -ENOMEM;
	memset(h, 0, sizeof(*h));
	sock_init(current_net(), &h->sock, &hci_ops, type, protocol);
	*res = &h->sock;
	return 0;
}

static int64_t hci_sock_ioctl(struct socket *sock, uint32_t request, void *arg)
{
	struct hci_sock *h = (struct hci_sock *)sock;
	struct hci_dev_info_k info;
	char text[32];
	int n;

	if (!h->bound)
		return -EBADFD;
	if (request == HCIGETDEVINFO)
	{
		memset(&info, 0, sizeof(info));
		info.dev_id = h->dev;
		memcpy(info.name, "hci0", 5);
		n = ir0_bt_sysfs_hci0_address_read(text, sizeof(text));
		if (n < 0)
			return n;
		/* Sysfs prints the address MSB first; HCI stores LSB first. */
		for (int i = 0; i < 6; i++)
		{
			unsigned int byte = 0;
			const char *p = text + i * 3;

			for (int k = 0; k < 2; k++)
			{
				char c = p[k];

				byte <<= 4;
				if (c >= '0' && c <= '9')
					byte |= (unsigned int)(c - '0');
				else if (c >= 'A' && c <= 'F')
					byte |= (unsigned int)(c - 'A' + 10);
				else if (c >= 'a' && c <= 'f')
					byte |= (unsigned int)(c - 'a' + 10);
			}
			info.bdaddr[5 - i] = (uint8_t)byte;
		}
		return copy_to_user(arg, &info, sizeof(info)) != 0 ? -EFAULT : 0;
	}
	if (request == HCIINQUIRY)
	{
		int ret = ir0_bt_hci_inquiry_start();

		return ret < 0 ? ret : 0;
	}
	return -EINVAL;
}

const struct net_proto_family hci_family_ops = {
	.family = AF_BLUETOOTH,
	.create = hci_sock_create,
};
