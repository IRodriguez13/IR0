/** IR0 ARM64 private interrupt-controller facade. */
/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once

#include <arm64_board.h>
#include <stdint.h>

#define ARM64_IRQ_PHYS_TIMER 30U

int arm64_irq_backend_select(enum arm64_irq_controller_model model,
			     const struct ir0_phys_range *ranges,
			     uint32_t range_count);
int arm64_irq_backend_init(void);
int arm64_irq_backend_enable(uint32_t irq);
uint32_t arm64_irq_backend_ack(void);
void arm64_irq_backend_eoi(uint32_t token);
int arm64_irq_backend_cpu_init(void);

/* Linux enum ipi_msg_type; on the GIC these are the SGI numbers. */
enum arm64_ipi
{
	ARM64_IPI_RESCHEDULE,
	ARM64_IPI_CALL_FUNC,
	ARM64_NR_IPI,
};

int arm64_irq_backend_ipi_init(void);
void arm64_irq_backend_send_ipi(uint64_t cpus, uint32_t ipi);
/* Linux do_handle_IPI(): @irq was acknowledged; 0 if it is not an IPI. */
int arm64_handle_ipi(uint32_t irq);

