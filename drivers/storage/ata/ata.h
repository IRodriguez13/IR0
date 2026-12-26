/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — ATA controllers, for the platform that probes them.
 */

#pragma once

/* IDE (ata_piix.rs). Returns how many disks it found. */
int ata_piix_probe(void);
