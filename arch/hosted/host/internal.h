/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include "../host.h"

/* What the files of the libc half share. */

void host_signals_init(void);
/* The memfd of RAM, that guests map their pages from. */
int host_ram_fd(void);
/* One more disk: 0, or -errno. */
int host_disk_add(const char *path);
/* Listen on a Unix socket at @path: 0, or -errno. */
int host_link_listen(const char *path);
void host_link_close(void);
void host_console_init(void);
void host_console_restore(void);

/* registers_<isa>.c: where the context of a signal was, and on a write? */
void host_fault_registers(const void *context, struct host_fault *fault);
