/* SPDX-License-Identifier: GPL-3.0-only */
/* What rust_drivers.c and its simulated IDE controller share. */

#pragma once

#include <stdint.h>

/* Where the controller sits on bus 0. */
#define ATA_PCI_SLOT 1

uint32_t ata_pci_config(uint8_t off);
int rust_ata_test(void);
