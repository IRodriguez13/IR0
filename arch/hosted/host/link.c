/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - Hosted: the socket of KTM
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: link.c
 * Description: One client of a Unix socket, waited for when first needed.
 */

#define _GNU_SOURCE

#include "../host.h"
#include "internal.h"

#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static int listen_fd = -1;
static int client_fd = -1;
static struct sockaddr_un addr = { .sun_family = AF_UNIX };

int host_link_listen(const char *path)
{
	int err;

	if (listen_fd >= 0)
		return -EBUSY;
	if (strlen(path) >= sizeof(addr.sun_path))
		return -ENAMETOOLONG;
	strcpy(addr.sun_path, path);
	listen_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (listen_fd < 0)
		return -errno;
	/* What is there may be a file of somebody: bind() refuses it. */
	if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0 &&
	    listen(listen_fd, 1) == 0)
		return 0;
	err = -errno;
	close(listen_fd);
	listen_fd = -1;
	return err;
}

void host_link_close(void)
{
	if (listen_fd >= 0)
		unlink(addr.sun_path);
}

int host_link_present(void)
{
	return listen_fd >= 0;
}

static int link_client(void)
{
	while (client_fd < 0)
	{
		client_fd = accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC);
		if (client_fd < 0 && errno != EINTR)
			return -errno;
	}
	return 0;
}

int host_link_receive(void *buf, size_t len)
{
	char *p = buf;
	int ret = link_client();

	while (ret == 0 && len > 0)
	{
		ssize_t n = recv(client_fd, p, len, 0);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return n < 0 ? -errno : -EPIPE;
		p += n;
		len -= (size_t)n;
	}
	return ret;
}

int host_link_send(const void *buf, size_t len)
{
	const char *p = buf;
	int ret = link_client();

	while (ret == 0 && len > 0)
	{
		ssize_t n = send(client_fd, p, len, MSG_NOSIGNAL);

		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0)
			return -errno;
		p += n;
		len -= (size_t)n;
	}
	return ret;
}
