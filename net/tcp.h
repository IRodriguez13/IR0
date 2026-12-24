/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: tcp.h
 * Description: TCP over the wire (net/tcp.rs) for net/sock_tcp.c
 */

#pragma once

#include <ir0/net.h>
#include <stdint.h>
#include <stddef.h>
#include <ir0/types.h>

/* What tcp_conn_poll() reports. */
#define TCP_CONN_ESTABLISHED 0x01U
#define TCP_CONN_READABLE    0x02U
#define TCP_CONN_WRITABLE    0x04U
#define TCP_CONN_PEER_FIN    0x08U
#define TCP_CONN_CLOSED      0x10U /* reset, timed out or ended */
#define TCP_CONN_CONNECTING  0x20U

/*
 * A connection is an id >= 0 until tcp_conn_close(); calls return it, a
 * count, 0 or -errno. Ports are in host order, addresses in network order.
 */
uint16_t tcp_pick_ephemeral(void);
int tcp_conn_connect(ip4_addr_t raddr, uint16_t rport, uint16_t lport);
int tcp_conn_listen(uint16_t port, uint32_t backlog);
void tcp_conn_unlisten(uint16_t port);
int tcp_conn_accept_pending(uint16_t port);
int tcp_conn_accept(uint16_t port, ip4_addr_t *raddr, uint16_t *rport,
		    ip4_addr_t *laddr);
ssize_t tcp_conn_send(int id, const void *data, size_t len);
/* With @buf NULL, drop @len bytes; @peek leaves them. 0: end of stream. */
ssize_t tcp_conn_recv(int id, void *buf, size_t len, int peek);
int tcp_conn_readable(int id);
unsigned int tcp_conn_poll(int id);
int tcp_conn_take_error(int id); /* positive errno, cleared; 0: none */
int tcp_conn_shutdown(int id);
void tcp_conn_close(int id);
uint8_t tcp_conn_state(int id); /* Linux TCP_* for /proc/net/tcp */
