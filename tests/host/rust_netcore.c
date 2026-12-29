// SPDX-License-Identifier: GPL-3.0-only
/*
 * The Rust inet stack (net/core.rs, net/arp.rs, net/ipv4.rs) against a fake
 * device: what reaches the C protocols, what is dropped, and the frames it
 * sends. Only IR0 headers: <ir0/netdevice.h> clashes with the host libc
 * types, so rust_drivers.c calls in here.
 */

#include <ir0/cred.h>
#include <ir0/net.h>
#include <ir0/errno.h>
#include <ir0/net_namespace.h>
#include <ir0/netdevice.h>

void net_rx_drain(void);
int net_send(struct net_device *dev, uint16_t ethertype, const uint8_t *dest,
	     const void *payload, size_t len);
int ip_send(struct net_device *dev, ip4_addr_t dest, uint8_t proto,
	    const void *payload, size_t len);
uint16_t ip_checksum(const void *data, size_t len);
uint16_t udp_checksum(const void *data, size_t len, ip4_addr_t src, ip4_addr_t dst);

#define NC_CHECK(cond)          \
	do                      \
	{                       \
		if (!(cond))    \
			fails++; \
	} while (0)
#include "../../net/net_internal.h"
#include "../../net/sock.h"

#define ADDR(a, b, c, d) htonl((uint32_t)(a) << 24 | (b) << 16 | (c) << 8 | (d))

static uint8_t seen_proto;
static size_t seen_len;
static ip4_addr_t seen_src;
static uint8_t seen_ttl;
static int delivered;
static uint8_t sent[600];
static size_t sent_len;
static int nsent;

int ip_deliver_proto(struct net_device *dev, uint8_t proto, const void *payload,
		     size_t len, ip4_addr_t src, ip4_addr_t dst, uint8_t ttl)
{
	(void)dev;
	(void)payload;
	(void)dst;
	if (proto == 99)
		return -92;	/* ENOPROTOOPT: nobody takes it */
	seen_proto = proto;
	seen_len = len;
	seen_src = src;
	seen_ttl = ttl;
	delivered++;
	return 0;
}

/*
 * The socket layer around the inet sockets (net/socket_sys.c): one kernel
 * buffer per call, no waiting, every capability.
 */
bool capable(int cap)
{
	(void)cap;
	return 1;
}

bool net_capable(const struct net *net, int cap)
{
	(void)net;
	(void)cap;
	return 1;
}

/* Root's credentials, for the group checks of ping sockets. */
const struct ir0_task_cred *ir0_current_cred(void)
{
	static const struct ir0_task_cred root;

	return &root;
}

uint64_t sock_deadline(uint64_t timeo_ms)
{
	(void)timeo_ms;
	return 0;
}

/* One namespace, which is never freed. */
struct net init_net;

struct net *current_net(void)
{
	return &init_net;
}

struct net *maybe_get_net(struct net *net)
{
	return net;
}

void get_net(struct net *net)
{
	(void)net;
}

void put_net(struct net *net)
{
	(void)net;
}

void cleanup_net(void)
{
}

/* The device of the test is static. */
void dev_hold(struct net_device *dev)
{
	(void)dev;
}

void dev_put(struct net_device *dev)
{
	(void)dev;
}

void sock_fini(struct socket *sock)
{
	(void)sock;
}

void sock_init(struct net *net, struct socket *sock, const struct proto_ops *ops, int type,
	       int protocol)
{
	sock->net = net;
	sock->ops = ops;
	sock->type = type;
	sock->protocol = protocol;
	sock->wq.head = 0;
}

int sock_wait(struct socket *sock, poll_ready_t ready, void *arg,
	      uint64_t deadline)
{
	poll_table pt = { 0 };

	(void)sock;
	(void)deadline;
	return ready(arg, &pt) ? 0 : -11;	/* EAGAIN */
}

size_t copy_from_iter(void *to, size_t len, struct iov_iter *i)
{
	if (len > i->count)
		len = i->count;
	__builtin_memcpy(to, (const char *)i->iov->iov_base + i->iov_offset, len);
	iov_iter_advance(i, len);
	return len;
}

size_t copy_to_iter(const void *from, size_t len, struct iov_iter *i)
{
	if (len > i->count)
		len = i->count;
	__builtin_memcpy((char *)i->iov->iov_base + i->iov_offset, from, len);
	iov_iter_advance(i, len);
	return len;
}

/* The host tests pass no control buffer: nothing to fill, as in the kernel. */
int put_cmsg(struct sock_msg *msg, int level, int type, size_t len,
	     const void *data)
{
	(void)level;
	(void)type;
	(void)len;
	(void)data;
	return msg->ctl ? -EFAULT : 0;
}

void iov_iter_advance(struct iov_iter *i, size_t n)
{
	i->iov_offset += n;
	i->count -= n;
}

struct net_device *dev_get_by_name(struct net *net, const char *name)
{
	(void)net;
	(void)name;
	return NULL;	/* no loopback here */
}

static struct net_device *out_dev;

struct net_device *dev_get_by_index(struct net *net, int ifindex)
{
	(void)net;
	return out_dev && out_dev->ifindex == ifindex ? out_dev : NULL;
}

/* The host has one address space: user memory is plain memory. */
int copy_from_user(void *dst, const void *src, size_t n)
{
	__builtin_memcpy(dst, src, n);
	return 0;
}

static struct socket *sock_new(int type, uint16_t port)
{
	union sock_kaddr a;
	struct socket *s = NULL;

	/* A raw socket names its protocol (protocol 0 is EPROTONOSUPPORT). */
	if (inet_family_ops.create(type, type == SOCK_RAW ? IPPROTO_ICMP : 0, &s) != 0)
		return NULL;
	if (port)
	{
		__builtin_memset(&a, 0, sizeof(a));
		a.sin.sin_family = AF_INET;
		a.sin.sin_port = htons(port);
		if (s->ops->bind(s, &a, sizeof(a.sin)) != 0)
			return NULL;
	}
	return s;
}

/* sendmsg (to @to:@port when @port) or recvmsg of @len bytes at @buf. */
static ssize_t sock_io(struct socket *s, int send, void *buf, size_t len,
		       int flags, ip4_addr_t to, uint16_t port)
{
	struct iovec v = { buf, len };
	struct sock_msg m;

	__builtin_memset(&m, 0, sizeof(m));
	m.iter.iov = &v;
	m.iter.nr_segs = 1;
	m.iter.count = len;
	m.iter.kernel = 1;
	m.flags = flags;
	if (send && port)
	{
		m.name.sin.sin_family = AF_INET;
		m.name.sin.sin_port = htons(port);
		m.name.sin.sin_addr = to;
		m.namelen = sizeof(m.name.sin);
	}
	return send ? s->ops->sendmsg(s, &m) : s->ops->recvmsg(s, &m);
}

/* The device core: flags and MTU as given. */
int dev_change_flags(struct net_device *dev, unsigned int flags)
{
	dev->flags = flags;
	return 0;
}

int dev_set_mtu(struct net_device *dev, int new_mtu)
{
	dev->mtu = (unsigned int)new_mtu;
	return 0;
}

/* No netlink sockets to tell. */
void netlink_broadcast(const struct net *net, int protocol, unsigned int group,
		       const uint8_t *msg, size_t len)
{
	(void)net;
	(void)protocol;
	(void)group;
	(void)msg;
	(void)len;
}

struct net_device *ip_output_dev(struct net *net)
{
	(void)net;
	return out_dev;
}

uint32_t get_random_u32(void)
{
	return 0x12345678U;
}

/* Nobody waits on a socket here: a wake only counts. */
static int sock_wakes;

void __wake_up(wait_queue_head_t *wq, unsigned int key)
{
	(void)wq;
	(void)key;
	sock_wakes++;
}

/* The fake card has no interrupt line. */
bool net_stack_needs_poll(void)
{
	return true;
}

void net_poll_owed(void)
{
}

static int rtnl_held;

void rtnl_lock(void)
{
	rtnl_held++;
}

void rtnl_unlock(void)
{
	rtnl_held--;
}

void rust_test_clock_advance(uint32_t ms);

int netif_start_xmit(struct net_device *dev, const void *frame, size_t len)
{
	(void)dev;
	sent_len = len < sizeof(sent) ? len : sizeof(sent);
	__builtin_memcpy(sent, frame, sent_len);
	nsent++;
	return 0;
}

static const uint8_t mac[6] = { 2, 0, 0, 0, 0, 1 };
static const uint8_t peer_mac[6] = { 0x52, 0x55, 10, 0, 2, 2 };

/* An Ethernet + IPv4 frame from 10.0.2.2 to @dst with 8 payload bytes. */
static size_t ip_frame(uint8_t *f, ip4_addr_t dst)
{
	ip4_addr_t src = ADDR(10, 0, 2, 2);
	uint16_t sum;

	__builtin_memset(f, 0, 42);
	__builtin_memcpy(f, mac, 6);
	__builtin_memcpy(f + 6, peer_mac, 6);
	f[12] = 0x08;
	f[14] = 0x45;
	f[17] = 28;
	f[22] = 7;	/* ttl */
	f[23] = 89;	/* OSPF: a protocol that is not in Rust */
	__builtin_memcpy(f + 26, &src, 4);
	__builtin_memcpy(f + 30, &dst, 4);
	sum = ip_checksum(f + 14, 20);
	__builtin_memcpy(f + 24, &sum, 2);
	return 42;
}

/* @f from ip_frame() as ICMP: an echo request of 8 bytes. */
static void icmp_echo(uint8_t *f)
{
	uint16_t sum;

	f[23] = 1;
	f[24] = f[25] = 0;
	sum = ip_checksum(f + 14, 20);
	__builtin_memcpy(f + 24, &sum, 2);
	__builtin_memset(f + 34, 0, 8);
	f[34] = 8;
	f[38] = 0x12;
	sum = ip_checksum(f + 34, 8);
	__builtin_memcpy(f + 36, &sum, 2);
}

/* A UDP datagram from 10.0.2.2:67 to @dport with "abcd". */
static size_t udp_frame(uint8_t *f, ip4_addr_t dst, uint16_t dport)
{
	ip4_addr_t src = ADDR(10, 0, 2, 2);
	uint16_t sum;

	ip_frame(f, dst);
	f[17] = 32;
	f[23] = 17;
	f[24] = f[25] = 0;
	sum = ip_checksum(f + 14, 20);
	__builtin_memcpy(f + 24, &sum, 2);
	__builtin_memset(f + 34, 0, 12);
	f[35] = 67;
	f[36] = dport >> 8;
	f[37] = dport & 0xff;
	f[39] = 12;
	__builtin_memcpy(f + 42, "abcd", 4);
	sum = udp_checksum(f + 34, 12, src, dst);
	__builtin_memcpy(f + 40, &sum, 2);
	return 46;
}

/* An ARP packet of @op from @spa (peer_mac) for @tpa. */
static size_t arp_frame(uint8_t *f, int op, ip4_addr_t spa, ip4_addr_t tpa)
{
	static const uint8_t head[8] = { 0, 1, 8, 0, 6, 4, 0, 0 };

	__builtin_memset(f, 0xff, 6);
	__builtin_memcpy(f + 6, peer_mac, 6);
	f[12] = 0x08;
	f[13] = 0x06;
	__builtin_memcpy(f + 14, head, 8);
	f[21] = (uint8_t)op;
	__builtin_memcpy(f + 22, peer_mac, 6);
	__builtin_memcpy(f + 28, &spa, 4);
	__builtin_memset(f + 32, 0, 6);
	__builtin_memcpy(f + 38, &tpa, 4);
	return 42;
}

/*
 * A DHCP server at 10.0.3.2 behind net_stack_poll(): it answers the last
 * DISCOVER with an OFFER of 10.0.3.15 and the last REQUEST with an ACK.
 */
static int dhcp_answered = -1;

void net_stack_poll(void)
{
	static const uint8_t opts[] = { 99, 130, 83, 99, 53, 1, 0, 54, 4, 10, 0, 3, 2,
					1, 4, 255, 255, 255, 0, 3, 4, 10, 0, 3, 2,
					6, 4, 10, 0, 3, 3, 51, 4, 0, 0, 14, 16, 255 };
	static uint8_t r[14 + 20 + 8 + 236 + sizeof(opts)];
	ip4_addr_t from = ADDR(10, 0, 3, 2);
	ip4_addr_t yi = ADDR(10, 0, 3, 15);
	uint8_t *u = r + 34;
	uint8_t *m = r + 42;
	uint16_t sum;
	int kind;

	if (!out_dev || nsent == dhcp_answered || sent[23] != 17 || sent[37] != 67 ||
	    sent[42 + 240] != 53)
		return;
	dhcp_answered = nsent;
	kind = sent[42 + 242] == 1 ? 2 : sent[42 + 242] == 3 ? 5 : 0;
	if (!kind)
		return;
	__builtin_memset(r, 0, sizeof(r));
	__builtin_memset(r, 0xff, 6);
	__builtin_memcpy(r + 6, peer_mac, 6);
	r[12] = 0x08;
	r[14] = 0x45;
	r[16] = (sizeof(r) - 14) >> 8;
	r[17] = (sizeof(r) - 14) & 0xff;
	r[22] = 64;
	r[23] = 17;
	__builtin_memcpy(r + 26, &from, 4);
	__builtin_memset(r + 30, 0xff, 4);
	sum = ip_checksum(r + 14, 20);
	__builtin_memcpy(r + 24, &sum, 2);
	u[1] = 67;
	u[3] = 68;
	u[4] = (sizeof(r) - 34) >> 8;
	u[5] = (sizeof(r) - 34) & 0xff;
	m[0] = 2;
	m[1] = 1;
	m[2] = 6;
	__builtin_memcpy(m + 4, sent + 42 + 4, 4);	/* xid */
	__builtin_memcpy(m + 16, &yi, 4);
	__builtin_memcpy(m + 236, opts, sizeof(opts));	/* cookie, options */
	m[236 + 6] = (uint8_t)kind;
	netif_rx(out_dev, r, sizeof(r));
	net_rx_drain();
}

static uint16_t get16(const uint8_t *p)
{
	return (uint16_t)(p[0] << 8 | p[1]);
}

static uint32_t get32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static void put32(uint8_t *p, uint32_t v)
{
	p[0] = v >> 24;
	p[1] = v >> 16;
	p[2] = v >> 8;
	p[3] = v;
}

/* RFC 9293 3.1: over the pseudo-header, in host order. */
static uint16_t tcp_sum(const uint8_t *seg, size_t len, ip4_addr_t src,
			ip4_addr_t dst)
{
	const uint8_t *a = (const uint8_t *)&src;
	const uint8_t *b = (const uint8_t *)&dst;
	uint32_t sum = (a[0] << 8 | a[1]) + (a[2] << 8 | a[3]) +
		       (b[0] << 8 | b[1]) + (b[2] << 8 | b[3]) + 6 + len;
	size_t i;

	for (i = 0; i + 1 < len; i += 2)
		sum += seg[i] << 8 | seg[i + 1];
	if (len & 1)
		sum += seg[len - 1] << 8;
	while (sum >> 16)
		sum = (sum & 0xffff) + (sum >> 16);
	return (uint16_t)~sum;
}

/* The window that the peer's segments announce. */
static uint16_t peer_wnd = 0xffff;

/* A TCP segment from 10.0.2.2:@sport to @dst:@dport. */
static size_t tcp_frame(uint8_t *f, ip4_addr_t dst, uint16_t sport,
			uint16_t dport, uint32_t seq, uint32_t ack, uint8_t flags,
			const char *data, size_t dlen)
{
	size_t tl = 40 + dlen;
	uint8_t *t = f + 34;
	uint16_t sum;

	ip_frame(f, dst);
	f[23] = 6;
	f[16] = tl >> 8;
	f[17] = tl & 0xff;
	f[24] = f[25] = 0;
	sum = ip_checksum(f + 14, 20);
	__builtin_memcpy(f + 24, &sum, 2);
	__builtin_memset(t, 0, 20);
	t[0] = sport >> 8;
	t[1] = sport & 0xff;
	t[2] = dport >> 8;
	t[3] = dport & 0xff;
	put32(t + 4, seq);
	put32(t + 8, ack);
	t[12] = 5 << 4;
	t[13] = flags;
	t[14] = peer_wnd >> 8;
	t[15] = peer_wnd & 0xff;
	__builtin_memcpy(t + 20, data, dlen);
	sum = tcp_sum(t, 20 + dlen, ADDR(10, 0, 2, 2), dst);
	t[16] = sum >> 8;
	t[17] = sum & 0xff;
	return 14 + tl;
}

#define TCP_IN(...)                                  \
	do                                           \
	{                                            \
		n = tcp_frame(f, me, __VA_ARGS__);   \
		netif_rx(dev, f, n);                 \
		net_rx_drain();                      \
	} while (0)

/* net/tcp.rs against a peer at 10.0.2.2, whose MAC is known. */
static int tcp_test(struct net_device *dev, ip4_addr_t me)
{
	ip4_addr_t gw = ADDR(10, 0, 2, 2);
	union sock_kaddr a;
	struct socket *c, *l, *child;
	uint8_t f[128];
	char buf[32];
	uint32_t iss;
	int fails = 0;
	int k, w;
	size_t n;

	out_dev = dev;
	/* Active open: SYN with MSS and window scale, then SYN-ACK. */
	nsent = 0;
	c = sock_new(SOCK_STREAM, 40000);
	NC_CHECK(c != NULL);
	if (!c)
		return fails;
	__builtin_memset(&a, 0, sizeof(a));
	a.sin.sin_family = AF_INET;
	a.sin.sin_port = htons(80);
	a.sin.sin_addr = gw;
	NC_CHECK(c->ops->connect(c, &a, sizeof(a.sin), 1) == -115);	/* EINPROGRESS */
	NC_CHECK(nsent == 1 && sent[47] == 0x02);
	NC_CHECK(sent[54] == 2 && sent[59] == 3);
	NC_CHECK(tcp_sum(sent + 34, 28, me, gw) == 0);
	NC_CHECK(!(c->ops->poll(c) & POLLOUT));
	NC_CHECK(sock_io(c, 1, "x", 1, 0, 0, 0) == -11);
	iss = get32(sent + 38);
	/* Each change wakes the socket: connected, then data in. */
	w = sock_wakes;
	TCP_IN(80, 40000, 1000, iss + 1, 0x12, "", 0);
	NC_CHECK(sock_wakes > w);
	NC_CHECK(c->ops->poll(c) & POLLOUT);
	NC_CHECK(c->ops->getname(c, &a, 1) > 0 && a.sin.sin_port == htons(80));
	NC_CHECK(nsent == 2 && sent[47] == 0x10 && get32(sent + 42) == 1001);
	NC_CHECK(sock_io(c, 1, "hello", 5, 0, 0, 0) == 5);
	NC_CHECK(nsent == 3 && sent[47] == 0x18 && get32(sent + 38) == iss + 1);
	NC_CHECK(__builtin_memcmp(sent + 54, "hello", 5) == 0);
	/* Out of order: a duplicate ACK, then both in order. */
	TCP_IN(80, 40000, 1006, iss + 6, 0x18, "WORLD", 5);
	NC_CHECK(nsent == 4 && get32(sent + 42) == 1001);
	NC_CHECK(c->ops->readable(c) == 0);
	w = sock_wakes;
	TCP_IN(80, 40000, 1001, iss + 6, 0x18, "hello", 5);
	NC_CHECK(sock_wakes > w);
	NC_CHECK(c->ops->readable(c) == 10 && get32(sent + 42) == 1011);
	NC_CHECK(sock_io(c, 0, buf, sizeof(buf), MSG_PEEK, 0, 0) == 10);
	NC_CHECK(sock_io(c, 0, buf, sizeof(buf), 0, 0, 0) == 10);
	NC_CHECK(__builtin_memcmp(buf, "helloWORLD", 10) == 0);
	NC_CHECK(sock_io(c, 0, buf, sizeof(buf), 0, 0, 0) == -11);
	/* Out of order and over one another, on either side and around. */
	TCP_IN(80, 40000, 1017, iss + 6, 0x18, "ghi", 3);
	TCP_IN(80, 40000, 1013, iss + 6, 0x18, "cdefgh", 6);
	TCP_IN(80, 40000, 1018, iss + 6, 0x18, "hij", 3);
	TCP_IN(80, 40000, 1021, iss + 6, 0x18, "kl", 2);
	TCP_IN(80, 40000, 1016, iss + 6, 0x18, "fghijk", 6);
	NC_CHECK(c->ops->readable(c) == 0 && get32(sent + 42) == 1011);
	TCP_IN(80, 40000, 1011, iss + 6, 0x18, "abc", 3);
	NC_CHECK(c->ops->readable(c) == 12 && get32(sent + 42) == 1023);
	NC_CHECK(sock_io(c, 0, buf, 5, 0, 0, 0) == 5);
	NC_CHECK(sock_io(c, 0, buf + 5, sizeof(buf) - 5, 0, 0, 0) == 7);
	NC_CHECK(__builtin_memcmp(buf, "abcdefghijkl", 12) == 0);
	/* The socket reads all there is while a segment waits out of order. */
	TCP_IN(80, 40000, 1023, iss + 6, 0x18, "ab", 2);
	NC_CHECK(sock_io(c, 0, buf, 1, 0, 0, 0) == 1);
	TCP_IN(80, 40000, 1027, iss + 6, 0x18, "ef", 2);
	NC_CHECK(sock_io(c, 0, buf, 1, 0, 0, 0) == 1 && buf[0] == 'b');
	TCP_IN(80, 40000, 1025, iss + 6, 0x18, "cd", 2);
	NC_CHECK(sock_io(c, 0, buf, sizeof(buf), 0, 0, 0) == 4);
	NC_CHECK(__builtin_memcmp(buf, "cdef", 4) == 0);
	/* Not acknowledged: sent again when the timer runs out. */
	NC_CHECK(sock_io(c, 1, "again", 5, 0, 0, 0) == 5);
	k = nsent;
	net_rx_drain();
	NC_CHECK(nsent == k);
	rust_test_clock_advance(1500);
	net_rx_drain();
	NC_CHECK(nsent == k + 1 && get32(sent + 38) == iss + 6);
	NC_CHECK(__builtin_memcmp(sent + 54, "again", 5) == 0);
	/* The peer's FIN: end of stream; ours after close, acknowledged. */
	TCP_IN(80, 40000, 1029, iss + 11, 0x11, "", 0);
	NC_CHECK(c->ops->poll(c) & POLLRDHUP);
	NC_CHECK(sock_io(c, 0, buf, sizeof(buf), 0, 0, 0) == 0);
	NC_CHECK(get32(sent + 42) == 1030);
	c->ops->release(c);
	NC_CHECK(sent[47] == 0x11 && get32(sent + 38) == iss + 11);
	TCP_IN(80, 40000, 1030, iss + 12, 0x10, "", 0);
	/* Passive open: SYN, SYN-ACK, ACK, accept; then a reset. */
	l = sock_new(SOCK_STREAM, 8080);
	NC_CHECK(l && l->ops->listen(l, 4) == 0);
	if (!l)
		return fails;
	TCP_IN(5555, 8080, 7000, 0, 0x02, "", 0);
	NC_CHECK(sent[47] == 0x12 && get32(sent + 42) == 7001);
	iss = get32(sent + 38);
	NC_CHECK(!(l->ops->poll(l) & POLLIN));
	/* The listener is woken when a connection can be accepted. */
	w = sock_wakes;
	TCP_IN(5555, 8080, 7001, iss + 1, 0x10, "", 0);
	NC_CHECK(sock_wakes > w);
	NC_CHECK(l->ops->poll(l) & POLLIN);
	child = NULL;
	NC_CHECK(l->ops->accept(l, &child) == 0 && child);
	if (!child)
		return fails;
	NC_CHECK(child->ops->getname(child, &a, 1) > 0 &&
		 a.sin.sin_port == htons(5555) && a.sin.sin_addr == gw);
	NC_CHECK(child->ops->getname(child, &a, 0) > 0 &&
		 a.sin.sin_port == htons(8080) && a.sin.sin_addr == me);
	TCP_IN(5555, 8080, 7001, 0, 0x04, "", 0);
	NC_CHECK(child->ops->poll(child) & POLLHUP);
	NC_CHECK(child->ops->take_error(child) == 104);
	child->ops->release(child);
	l->ops->release(l);
	/* Nobody on the port: RST, acknowledging the SYN. */
	k = nsent;
	TCP_IN(5556, 9999, 500, 0, 0x02, "", 0);
	NC_CHECK(nsent == k + 1 && sent[47] == 0x14 && get32(sent + 42) == 501);
	return fails;
}

/*
 * A peer whose window takes less than a segment, with more and a FIN to
 * send: a fast retransmit sends what was sent, and nothing that was not.
 */
static int tcp_small_window_test(struct net_device *dev, ip4_addr_t me)
{
	union sock_kaddr a;
	struct socket *c;
	uint8_t f[128];
	uint32_t iss;
	int fails = 0;
	int k;
	size_t n;

	c = sock_new(SOCK_STREAM, 40001);
	NC_CHECK(c != NULL);
	if (!c)
		return fails;
	__builtin_memset(&a, 0, sizeof(a));
	a.sin.sin_family = AF_INET;
	a.sin.sin_port = htons(80);
	a.sin.sin_addr = ADDR(10, 0, 2, 2);
	NC_CHECK(c->ops->connect(c, &a, sizeof(a.sin), 1) == -115);
	iss = get32(sent + 38);
	peer_wnd = 10;
	TCP_IN(80, 40001, 1000, iss + 1, 0x12, "", 0);
	NC_CHECK(sock_io(c, 1, "0123456789abcdefghijklmnopqrst", 30, 0, 0, 0) == 30);
	NC_CHECK(get16(sent + 16) == 40 + 10);
	c->ops->release(c);
	/* 4 taken: room for less than a segment is not filled in crumbs. */
	k = nsent;
	TCP_IN(80, 40001, 1001, iss + 5, 0x10, "", 0);
	NC_CHECK(nsent == k);
	/* 6 in flight, 20 and the FIN wait: the 6 again. */
	for (int i = 0; i < 3; i++)
		TCP_IN(80, 40001, 1001, iss + 5, 0x10, "", 0);
	NC_CHECK(nsent == k + 1 && get32(sent + 38) == iss + 5);
	NC_CHECK(get16(sent + 16) == 40 + 6 && !(sent[47] & 1));
	/* The window opens: the rest, then the FIN. */
	peer_wnd = 0xffff;
	TCP_IN(80, 40001, 1001, iss + 11, 0x10, "", 0);
	NC_CHECK(nsent == k + 3 && get32(sent + 38) == iss + 31 && sent[47] == 0x11);
	/* Only the FIN in flight: it goes again too. */
	for (int i = 0; i < 4; i++)
		TCP_IN(80, 40001, 1001, iss + 31, 0x10, "", 0);
	NC_CHECK(nsent == k + 4 && get32(sent + 38) == iss + 31 && sent[47] == 0x11);
	TCP_IN(80, 40001, 1001, iss + 32, 0x04, "", 0);
	return fails;
}

/*
 * A window of zero is probed until it opens, however often the peer says
 * that it is still closed: the segment that opens it can be lost.
 */
static int tcp_zero_window_test(struct net_device *dev, ip4_addr_t me)
{
	union sock_kaddr a;
	struct socket *c;
	uint8_t f[128];
	uint32_t iss;
	int fails = 0;
	int k;
	size_t n;

	c = sock_new(SOCK_STREAM, 40002);
	NC_CHECK(c != NULL);
	if (!c)
		return fails;
	__builtin_memset(&a, 0, sizeof(a));
	a.sin.sin_family = AF_INET;
	a.sin.sin_port = htons(80);
	a.sin.sin_addr = ADDR(10, 0, 2, 2);
	NC_CHECK(c->ops->connect(c, &a, sizeof(a.sin), 1) == -115);
	iss = get32(sent + 38);
	peer_wnd = 0;
	TCP_IN(80, 40002, 1000, iss + 1, 0x12, "", 0);
	k = nsent;
	NC_CHECK(sock_io(c, 1, "hello", 5, 0, 0, 0) == 5);
	NC_CHECK(nsent == k);
	for (int i = 0; i < 4; i++)
	{
		k = nsent;
		rust_test_clock_advance(20000);
		net_rx_drain();
		NC_CHECK(nsent == k + 1);
		TCP_IN(80, 40002, 1001, iss + 1, 0x10, "", 0);
		NC_CHECK(nsent == k + 1);
	}
	/* Open: all of it, from the first byte. */
	peer_wnd = 0xffff;
	TCP_IN(80, 40002, 1001, iss + 1, 0x10, "", 0);
	NC_CHECK(nsent == k + 2 && get32(sent + 38) == iss + 1);
	NC_CHECK(get16(sent + 16) == 45 && __builtin_memcmp(sent + 54, "hello", 5) == 0);
	/* Closed again with the FIN in flight: that takes no window. */
	TCP_IN(80, 40002, 1001, iss + 6, 0x10, "", 0);
	c->ops->release(c);
	peer_wnd = 0;
	TCP_IN(80, 40002, 1001, iss + 6, 0x10, "", 0);
	k = nsent;
	rust_test_clock_advance(130000);
	net_rx_drain();
	NC_CHECK(nsent == k + 1 && get32(sent + 38) == iss + 6 && sent[47] == 0x11);
	TCP_IN(80, 40002, 1001, iss + 7, 0x04, "", 0);
	peer_wnd = 0xffff;
	return fails;
}

/* A connection to port 80 of the peer, established; NULL if it failed. */
static struct socket *tcp_open(struct net_device *dev, ip4_addr_t me, uint16_t port, uint32_t *iss)
{
	union sock_kaddr a;
	struct socket *c = sock_new(SOCK_STREAM, port);
	uint8_t f[128];
	size_t n;

	if (!c)
		return NULL;
	__builtin_memset(&a, 0, sizeof(a));
	a.sin.sin_family = AF_INET;
	a.sin.sin_port = htons(80);
	a.sin.sin_addr = ADDR(10, 0, 2, 2);
	if (c->ops->connect(c, &a, sizeof(a.sin), 1) != -115)
		return NULL;
	*iss = get32(sent + 38);
	TCP_IN(80, port, 1000, *iss + 1, 0x12, "", 0);
	return c;
}

/* Later, with the peer's MAC still known: what is sent is TCP alone. */
static void tcp_later(struct net_device *dev, ip4_addr_t me, uint32_t ms)
{
	uint8_t f[64];

	netif_rx(dev, f, arp_frame(f, 2, ADDR(10, 0, 2, 2), me));
	rust_test_clock_advance(ms);
	net_rx_drain();
}

/* A peer that is gone: what is tried, for how long, and what is told. */
static int tcp_gone_test(struct net_device *dev, ip4_addr_t me)
{
	const int on = 1, idle = 10, interval = 5, count = 3;
	struct socket *c;
	uint8_t f[128];
	uint32_t iss = 0;
	int fails = 0;
	int k;
	size_t n;

	/* No answer to the probes of a zero window: 15, then ETIMEDOUT. */
	peer_wnd = 0;
	c = tcp_open(dev, me, 40003, &iss);
	NC_CHECK(c != NULL);
	if (!c)
		return fails;
	NC_CHECK(sock_io(c, 1, "hello", 5, 0, 0, 0) == 5);
	/* A peer that answers is alive, for as long as it takes. */
	for (int i = 0; i < 20; i++)
	{
		tcp_later(dev, me, 130000);
		TCP_IN(80, 40003, 1001, iss + 1, 0x10, "", 0);
	}
	NC_CHECK(!(c->ops->poll(c) & POLLHUP));
	k = nsent;
	for (int i = 0; i < 15; i++)
		tcp_later(dev, me, 130000);
	NC_CHECK(nsent == k + 15 && !(c->ops->poll(c) & POLLHUP));
	tcp_later(dev, me, 130000);
	NC_CHECK(nsent == k + 15 && c->ops->take_error(c) == 110);
	c->ops->release(c);
	peer_wnd = 0xffff;

	/* SO_KEEPALIVE: probes after 10 s, 5 s apart; the third is the last. */
	c = tcp_open(dev, me, 40004, &iss);
	NC_CHECK(c != NULL);
	if (!c)
		return fails;
	k = nsent;
	tcp_later(dev, me, 20000);
	NC_CHECK(nsent == k);
	NC_CHECK(c->ops->setsockopt(c, 6, 4, &idle, sizeof(idle)) == 0);
	NC_CHECK(c->ops->setsockopt(c, 6, 5, &interval, sizeof(interval)) == 0);
	NC_CHECK(c->ops->setsockopt(c, 6, 6, &count, sizeof(count)) == 0);
	c->ops->keepalive(c, on);
	tcp_later(dev, me, 9000);
	NC_CHECK(nsent == k);
	tcp_later(dev, me, 1500);
	NC_CHECK(nsent == k + 1 && sent[47] == 0x10 && get32(sent + 38) == iss);
	NC_CHECK(get16(sent + 16) == 40);
	/* Answered: idle again. */
	TCP_IN(80, 40004, 1001, iss + 1, 0x10, "", 0);
	tcp_later(dev, me, 6000);
	NC_CHECK(nsent == k + 1);
	tcp_later(dev, me, 5000);
	NC_CHECK(nsent == k + 2);
	tcp_later(dev, me, 5500);
	tcp_later(dev, me, 5500);
	NC_CHECK(nsent == k + 4 && !(c->ops->poll(c) & POLLHUP));
	/* The third had no answer either: a reset, and ETIMEDOUT. */
	tcp_later(dev, me, 5500);
	NC_CHECK(nsent == k + 5 && sent[47] == 0x14);
	NC_CHECK(c->ops->take_error(c) == 110);
	c->ops->release(c);
	return fails;
}

/* The gateway of the default route, 0 without one. */
static int default_gw_cb(const struct ip_route_info *r, void *ctx)
{
	if (r->mask == 0)
		*(ip4_addr_t *)ctx = r->gateway;
	return 0;
}

/* The target of the ARP request @dst sends out first: its next hop. */
static ip4_addr_t hop_of(struct net_device *dev, ip4_addr_t dst)
{
	nsent = 0;
	if (ip_send(dev, dst, 17, "x", 1) != 0 || nsent == 0 || get16(sent + 12) != 0x0806)
		return 0;
	__builtin_memcpy(&dst, sent + 38, sizeof(dst));
	return dst;
}

int rust_netcore_test(void)
{
	static struct net_device dev;
	static uint8_t big[3000];
	static const uint8_t bcast[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
	static const uint8_t want[17] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
					  2, 0, 0, 0, 0, 1, 0x08, 0x06,
					  'a', 'b', 'c' };
	struct inet_ifa_conf cfg = { ADDR(10, 0, 2, 15), ADDR(255, 255, 255, 0), 0 };
	struct ip_route_info def = { .gateway = ADDR(10, 0, 2, 2) };
	ip4_addr_t gw = ADDR(10, 0, 2, 2);
	ip4_addr_t far = ADDR(8, 8, 8, 8);
	uint8_t f[64];
	struct socket *raw, *udp, *src;
	char buf[64];
	size_t n;
	int fails = 0;

	__builtin_memcpy(dev.dev_addr, mac, 6);
	dev.mtu = 1500;
	dev.name = "eth0";
	dev.ifindex = 2;
	dev.flags = IFF_UP | IFF_BROADCAST;
	dev.net = &init_net;
	out_dev = &dev;
	NC_CHECK(inet_net_init(&init_net) == 0);
	NC_CHECK(inet_ifa_set(&dev, &cfg) == 0);
	NC_CHECK(ip_route_add(&init_net, &def) == 0);
	NC_CHECK(ip_route_add(&init_net, &def) == -EEXIST);
	{
		char pnp[32];

		NC_CHECK(ip_pnp_show(pnp, sizeof(pnp)) == 8 &&
			 __builtin_memcmp(pnp, "#MANUAL\n", 9) == 0);
	}
	raw = sock_new(SOCK_RAW, 0);
	udp = sock_new(SOCK_DGRAM, 5353);
	src = sock_new(SOCK_DGRAM, 1000);
	NC_CHECK(raw && udp && src);

	/* A packet for us reaches its protocol once the backlog drains. */
	n = ip_frame(f, cfg.local);
	netif_rx(&dev, f, n);
	NC_CHECK(delivered == 0);
	net_rx_drain();
	NC_CHECK(delivered == 1);
	NC_CHECK(seen_proto == 89 && seen_len == 8 && seen_ttl == 7);
	NC_CHECK(seen_src == gw);
	/* A bad checksum, another host, a group nobody joined and a runt: dropped. */
	f[24] ^= 1;
	netif_rx(&dev, f, n);
	n = ip_frame(f, ADDR(10, 0, 2, 99));
	netif_rx(&dev, f, n);
	n = ip_frame(f, ADDR(224, 0, 0, 251));
	f[0] = 0x01;
	netif_rx(&dev, f, n);
	netif_rx(&dev, f, 10);
	net_rx_drain();
	NC_CHECK(delivered == 1);
	NC_CHECK(dev.stats.multicast == 1);
	/* The subnet broadcast is heard. */
	n = ip_frame(f, ADDR(10, 0, 2, 255));
	netif_rx(&dev, f, n);
	net_rx_drain();
	NC_CHECK(delivered == 2);

	/* An ARP request for us is answered, to the asker. */
	nsent = 0;
	n = arp_frame(f, 1, gw, cfg.local);
	netif_rx(&dev, f, n);
	net_rx_drain();
	NC_CHECK(nsent == 1);
	NC_CHECK(__builtin_memcmp(sent, peer_mac, 6) == 0);
	NC_CHECK(sent[12] == 0x08 && sent[13] == 0x06 && sent[21] == 2);
	NC_CHECK(__builtin_memcmp(sent + 28, &cfg.local, 4) == 0);

	/* Off the subnet a packet goes by the gateway, learnt above. */
	nsent = 0;
	NC_CHECK(ip_send(&dev, far, 17, "12345678", 8) == 0);
	NC_CHECK(nsent == 1);
	NC_CHECK(__builtin_memcmp(sent, peer_mac, 6) == 0);
	NC_CHECK(sent[12] == 0x08 && sent[13] == 0x00);
	NC_CHECK(__builtin_memcmp(sent + 30, &far, 4) == 0);
	NC_CHECK(ip_checksum(sent + 14, 20) == 0);

	/* An unknown neighbour: the packet waits for the ARP reply. */
	nsent = 0;
	NC_CHECK(ip_send(&dev, ADDR(10, 0, 2, 3), 17, "12345678", 8) == 0);
	NC_CHECK(nsent == 1 && sent[13] == 0x06 && sent[21] == 1);
	NC_CHECK(__builtin_memcmp(sent, bcast, 6) == 0);
	n = arp_frame(f, 2, ADDR(10, 0, 2, 3), cfg.local);
	netif_rx(&dev, f, n);
	net_rx_drain();
	NC_CHECK(nsent == 2 && sent[13] == 0x00);

	/* An echo request is answered with the same identifier. */
	nsent = 0;
	n = ip_frame(f, cfg.local);
	icmp_echo(f);
	netif_rx(&dev, f, n);
	net_rx_drain();
	NC_CHECK(nsent == 1 && sent[23] == 1);
	NC_CHECK(raw && sock_io(raw, 0, buf, sizeof(buf), 0, 0, 0) == 20 + 8);
	NC_CHECK(raw && sock_io(raw, 0, buf, sizeof(buf), 0, 0, 0) == -11);
	NC_CHECK(sent[34] == 0 && sent[38] == 0x12);
	NC_CHECK(ip_checksum(sent + 34, 8) == 0);
	NC_CHECK(__builtin_memcmp(sent + 30, f + 26, 4) == 0);
	/* A protocol nobody takes: protocol unreachable, quoting it. */
	nsent = 0;
	n = ip_frame(f, cfg.local);
	f[23] = 99;
	f[24] = f[25] = 0;
	{
		uint16_t sum = ip_checksum(f + 14, 20);

		__builtin_memcpy(f + 24, &sum, 2);
	}
	netif_rx(&dev, f, n);
	net_rx_drain();
	NC_CHECK(nsent == 1 && sent[23] == 1);
	NC_CHECK(sent[34] == 3 && sent[35] == 2);
	NC_CHECK(sent[42 + 9] == 99);
	NC_CHECK(ip_checksum(sent + 34, 8 + 28) == 0);

	/* UDP: to a socket, and nobody (port unreachable). */
	nsent = 0;
	n = udp_frame(f, cfg.local, 5353);
	netif_rx(&dev, f, n);
	net_rx_drain();
	NC_CHECK(nsent == 0);
	NC_CHECK(udp && sock_io(udp, 0, buf, sizeof(buf), 0, 0, 0) == 4);
	NC_CHECK(__builtin_memcmp(buf, "abcd", 4) == 0);
	n = udp_frame(f, cfg.local, 5353);
	f[44] ^= 1;	/* the payload, against the checksum */
	netif_rx(&dev, f, n);
	n = udp_frame(f, cfg.local, 5353);
	f[40] = f[41] = 0;	/* no checksum: taken */
	netif_rx(&dev, f, n);
	net_rx_drain();
	NC_CHECK(udp && sock_io(udp, 0, buf, sizeof(buf), 0, 0, 0) == 4);
	NC_CHECK(udp && sock_io(udp, 0, buf, sizeof(buf), 0, 0, 0) == -11);
	n = udp_frame(f, cfg.local, 9);
	netif_rx(&dev, f, n);
	net_rx_drain();
	NC_CHECK(nsent == 1 && sent[34] == 3 && sent[35] == 3);
	NC_CHECK(sent[42 + 9] == 17 && sent[42 + 20 + 3] == 9);
	/* sendto: header, and a checksum that checks. */
	nsent = 0;
	NC_CHECK(src && sock_io(src, 1, "query", 5, 0, gw, 53) == 5);
	NC_CHECK(nsent == 1 && sent[23] == 17);
	NC_CHECK(sent[34] == 1000 >> 8 && sent[35] == (1000 & 0xff) && sent[37] == 53);
	NC_CHECK(sent[39] == 13);
	NC_CHECK(udp_checksum(sent + 34, 13, cfg.local, gw) == 0);

	/* A large datagram leaves in fragments of the MTU. */
	nsent = 0;
	NC_CHECK(ip_send(&dev, far, 17, big, sizeof(big)) == 0);
	NC_CHECK(nsent == 3);

	/* The longest prefix wins. */
	{
		struct ip_route_info link = { ADDR(198, 18, 5, 0), ADDR(255, 255, 255, 0), 0, 2, 0 };
		struct ip_route_info via = { ADDR(198, 18, 0, 0), ADDR(255, 254, 0, 0),
					     ADDR(10, 0, 2, 1), 0, 0 };
		struct ip_route_info nowhere = { ADDR(198, 19, 0, 0), ADDR(255, 255, 0, 0), 0, 0, 0 };

		NC_CHECK(ip_route_add(&init_net, &link) == 0);
		NC_CHECK(ip_route_add(&init_net, &via) == 0);
		NC_CHECK(ip_route_add(&init_net, &nowhere) == -ENODEV);
		NC_CHECK(hop_of(&dev, ADDR(198, 18, 5, 7)) == ADDR(198, 18, 5, 7));
		NC_CHECK(hop_of(&dev, ADDR(198, 18, 6, 7)) == ADDR(10, 0, 2, 1));
		NC_CHECK(ip_route_del(&init_net, &link) == 0);
		NC_CHECK(ip_route_del(&init_net, &link) == -ESRCH);
		NC_CHECK(ip_route_del(&init_net, &via) == 0);
		/* No one answers: the held packets go when ARP gives up. */
		for (int i = 0; i < 8; i++)
		{
			rust_test_clock_advance(1000);
			net_rx_drain();
		}
	}

	/* The Ethernet layer as it is. */
	NC_CHECK(net_send(&dev, 0x0806, bcast, "abc", 3) == 0);
	NC_CHECK(sent_len == sizeof(want));
	NC_CHECK(__builtin_memcmp(sent, want, sizeof(want)) == 0);
	NC_CHECK(net_send(&dev, 0x0800, bcast, big, 1501) < 0);
	fails += tcp_test(&dev, cfg.local);
	fails += tcp_small_window_test(&dev, cfg.local);
	fails += tcp_zero_window_test(&dev, cfg.local);
	fails += tcp_gone_test(&dev, cfg.local);
	/* ip=dhcp: DISCOVER from 0.0.0.0:68, then the lease is the address. */
	{
		struct inet_ifa_conf got;
		ip4_addr_t gw_now = 0;

		NC_CHECK(dhcp_auto_config() == 0);
		NC_CHECK(inet_ifa_get(&dev, &got) == 0);
		NC_CHECK(got.local == ADDR(10, 0, 3, 15));
		NC_CHECK(got.netmask == ADDR(255, 255, 255, 0));
		NC_CHECK(got.broadcast == ADDR(10, 0, 3, 255));
		(void)ip_route_walk(&init_net, default_gw_cb, &gw_now);
		NC_CHECK(gw_now == ADDR(10, 0, 3, 2));
		NC_CHECK(sent[23] == 17 && get32(sent + 26) == 0 && sent[35] == 68);
		NC_CHECK(sent[42 + 242] == 3);	/* the REQUEST went last */
		NC_CHECK(rtnl_held == 0);
	}
	/* /proc/net/pnp: the lease's name and boot servers. */
	{
		static const char want_pnp[] =
			"#PROTO: DHCP\nnameserver 10.0.3.3\nbootserver 10.0.3.2\n";
		char pnp[128];
		int k = ip_pnp_show(pnp, sizeof(pnp));

		NC_CHECK(k == (int)sizeof(want_pnp) - 1 &&
			 __builtin_memcmp(pnp, want_pnp, sizeof(want_pnp)) == 0);
	}
	if (raw && udp && src)
	{
		raw->ops->release(raw);
		udp->ops->release(udp);
		src->ops->release(src);
	}
	return fails;
}
