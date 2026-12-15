/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: tcp_input.c
 * Description: Wire TCP receive demux — SYN-ACK for a pending
 *              connect, ACK/SACK/data for the outbound association,
 *              passive-open segments to tcp_listen.c.
 */

#include "tcp.h"
#include "ip.h"
#include <ir0/errno.h>
#include <ir0/klog.h>
#include <ir0/netdevice.h>
#include <ir0/poll.h>
#include <string.h>
#include "tcp_internal.h"

int tcp_rcv_segment(struct tcp_rcv *rcv, uint32_t seq, const uint8_t *data,
		    size_t len, int fin)
{
	uint32_t seen = rcv->nxt - seq;
	size_t room;

	if (len == 0 && !fin)
		return 0;
	/* Past a gap, or all of it received before: say what is expected. */
	if (seen > len)
		return 1;
	data += seen;
	len -= seen;
	if (rcv->off > 0)
	{
		memmove(rcv->buf, rcv->buf + rcv->off, rcv->len - rcv->off);
		rcv->len -= rcv->off;
		rcv->off = 0;
	}
	room = TCP_WIRE_RX_MAX - rcv->len;
	if (len > room)
	{
		len = room;
		fin = 0;
	}
	memcpy(rcv->buf + rcv->len, data, len);
	rcv->len += (unsigned)len;
	rcv->nxt += (uint32_t)len;
	/* FIN takes one sequence number. */
	if (fin && !rcv->fin)
	{
		rcv->fin = 1;
		rcv->nxt++;
	}
	return 1;
}

int tcp_rcv_read(struct tcp_rcv *rcv, void *buf, size_t len)
{
	size_t n = rcv->len - rcv->off;

	if (n == 0)
		return rcv->fin ? 0 : -EAGAIN;
	if (n > len)
		n = len;
	memcpy(buf, rcv->buf + rcv->off, n);
	rcv->off += (unsigned)n;
	return (int)n;
}

void tcp_receive_handler(struct net_device *dev, const void *data, size_t len,
			 void *priv)
{
	const struct ip_rx_context *rx_ctx = (const struct ip_rx_context *)priv;
	const struct tcp_header *tcp;
	ip4_addr_t src_ip;
	uint16_t src_port;
	uint16_t dest_port;
	uint8_t flags;
	size_t hdr_len;
	uint32_t seq;
	uint32_t ack;
	uint16_t window;
	uint64_t f;
	const uint8_t *payload;
	size_t payload_len;

	if (len < TCP_HDR_LEN)
		return;

	tcp = (const struct tcp_header *)data;
	src_port = ntohs(tcp->src_port);
	dest_port = ntohs(tcp->dest_port);
	flags = tcp->flags;
	hdr_len = (size_t)((tcp->data_offset >> 4) * 4);
	if (hdr_len < TCP_HDR_LEN || hdr_len > len)
		return;

	src_ip = rx_ctx ? rx_ctx->src_addr : 0;
	if (rx_ctx && tcp_checksum(data, len, src_ip, rx_ctx->dest_addr) != 0)
	{
		if (dev)
			dev->stats.rx_errors++;
		return;
	}
	seq = ntohl(tcp->seq_num);
	ack = ntohl(tcp->ack_num);
	window = ntohs(tcp->window);
	payload = (const uint8_t *)data + hdr_len;
	payload_len = len - hdr_len;

	f = ir0_spin_lock_irqsave(&tcp_lock);
	if (tcp_wire_pending.active && !tcp_wire_pending.synack_seen &&
	    tcp_wire_pending.local_port == dest_port &&
	    tcp_wire_pending.peer_port == src_port &&
	    tcp_wire_pending.peer_ip == src_ip &&
	    (flags & (TCP_FLAG_SYN | TCP_FLAG_ACK)) == (TCP_FLAG_SYN | TCP_FLAG_ACK) &&
	    ack == tcp_wire_pending.local_seq + 1)
	{
		tcp_wire_pending.synack_seen = 1;
		tcp_wire_pending.peer_ack = seq + 1;
		tcp_wire_pending.peer_window = window ? window : 8192;
		ir0_spin_unlock_irqrestore(&tcp_lock, f);
		poll_wake_check();
		return;
	}
	if (tcp_wire_out.active && tcp_wire_out.local_port == dest_port &&
	    tcp_wire_out.peer_port == src_port && tcp_wire_out.peer_ip == src_ip &&
	    (flags & TCP_FLAG_ACK))
	{
		struct tcp_header hdr;
		uint32_t snd_nxt;
		uint32_t rcv_nxt;
		int send_ack;

		if (hdr_len > TCP_HDR_LEN)
			tcp_parse_sack_options((const uint8_t *)data + TCP_HDR_LEN,
					       hdr_len - TCP_HDR_LEN);
		tcp_out_note_ack(ack, window ? window : tcp_wire_out.peer_window);
		send_ack = tcp_rcv_segment(&tcp_wire_out.rcv, seq, payload,
					   payload_len, flags & TCP_FLAG_FIN);
		snd_nxt = tcp_wire_out.snd_nxt;
		rcv_nxt = tcp_wire_out.rcv.nxt;
		{
			int print_cwnd = tcp_wire_out.cwnd_print_pending;
			int print_sack = tcp_wire_out.sack_print_pending;

			if (print_cwnd)
				tcp_wire_out.cwnd_print_pending = 0;
			if (print_sack)
				tcp_wire_out.sack_print_pending = 0;
			ir0_spin_unlock_irqrestore(&tcp_lock, f);
			if (print_cwnd)
				klog_smoke("F8_TCP_WIRE_CWND_OK");
			if (print_sack)
				klog_smoke("F8_TCP_WIRE_SACK_OK");
			if (send_ack)
			{
				tcp_build_header(&hdr, dest_port, src_port,
						 snd_nxt, rcv_nxt, TCP_FLAG_ACK);
				(void)tcp_send_raw(dev, src_ip, &hdr, NULL, 0);
				poll_wake_check();
			}
		}
		return;
	}
	ir0_spin_unlock_irqrestore(&tcp_lock, f);

	/* Inbound SYN to a registered listener (host→guest). */
	if ((flags & TCP_FLAG_SYN) && !(flags & TCP_FLAG_ACK))
	{
		tcp_handle_listen_syn(dev, src_ip, src_port, dest_port, seq);
		return;
	}

	tcp_handle_inbound(dev, src_ip, src_port, dest_port, seq, ack, flags,
			   payload, payload_len);
}
