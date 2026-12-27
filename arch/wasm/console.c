/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - WebAssembly: console
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: console.c
 * Description: The serial port is the host's terminal.
 */

#include "host.h"

#include <ir0/cpu.h>
#include <ir0/serial_io.h>
#include <ir0/tty.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* A byte that serial_rx_ready() saw and nobody took yet. */
static int console_byte = -1;

static struct tty_driver wasm_tty_driver = {
	.name = "ttyS",
	.major = 4,
	.minor_start = 64,
	.write = host_console_write,
};

struct tty_driver *const tty_drivers[] = {
	&wasm_tty_driver,
	NULL,
};

void serial_init(void)
{
}

/*
 * Drain what the host has typed and hand it to the tty class, as the 8250
 * and PL011 do on their receive interrupts. Called when this CPU takes
 * interrupts: nothing else reads the port into a terminal.
 */
void wasm_console_poll(void)
{
	char buf[64];
	size_t n = 0;
	int c;

	while (n < sizeof(buf) && (c = serial_try_read_char()) >= 0)
		buf[n++] = (char)c;
	if (n)
		tty_serial_receive(buf, n);
}

void serial_putchar(char c)
{
	host_console_write(&c, 1);
}

void serial_print(const char *str)
{
	if (str)
		host_console_write(str, strlen(str));
}

static void write_hex(uint64_t num, int digits)
{
	char text[16];
	int i;

	for (i = 0; i < digits; i++)
		text[i] = "0123456789ABCDEF"[(num >> (4 * (digits - 1 - i))) & 0xF];
	host_console_write(text, (size_t)digits);
}

void serial_print_hex32(uint32_t num)
{
	write_hex(num, 8);
}

void serial_print_hex64(uint64_t num)
{
	write_hex(num, 16);
}

int serial_rx_ready(void)
{
	if (console_byte < 0)
		console_byte = host_console_read();
	return console_byte >= 0;
}

int serial_try_read_char(void)
{
	int c;

	if (!serial_rx_ready())
		return -1;
	c = console_byte;
	console_byte = -1;
	return c;
}

char serial_read_char(void)
{
	while (!serial_rx_ready())
		cpu_sleep();
	return (char)serial_try_read_char();
}
