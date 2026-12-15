/** IR0 ARM64 firmware-selected interrupt-controller facade. */
/* SPDX-License-Identifier: GPL-3.0-only */

#include <stddef.h>
#include "irq_backend.h"
#include <drivers/irq/gic_v2.h>
#include <drivers/irq/bcm2836_irq.h>

struct arm64_irq_ops
{
	int (*init)(void);
	int (*enable)(uint32_t irq);
	uint32_t (*ack)(void);
	void (*eoi)(uint32_t token);
	int (*cpu_init)(void);
	void (*send_ipi)(uint64_t cpus, uint32_t ipi);
};

static const struct arm64_irq_ops g_gic_v2_ops = {
	arm64_gic_v2_init,
	arm64_gic_v2_enable,
	arm64_gic_v2_ack,
	arm64_gic_v2_eoi,
	arm64_gic_v2_cpu_init,
	arm64_gic_v2_send_sgi,
};
static const struct arm64_irq_ops g_bcm2836_ops = {
	arm64_bcm2836_irq_init,
	arm64_bcm2836_irq_enable,
	arm64_bcm2836_irq_ack,
	arm64_bcm2836_irq_eoi,
	NULL,
	NULL,
};
static const struct arm64_irq_ops *g_ops;

int arm64_irq_backend_select(enum arm64_irq_controller_model model,
			     const struct ir0_phys_range *ranges,
			     uint32_t range_count)
{
	if (!ranges)
		return -1;

	if (model == ARM64_IRQ_CONTROLLER_GIC_V2 && range_count >= 2U)
	{
		if (arm64_gic_v2_configure(ranges[0].base, ranges[0].size,
					   ranges[1].base, ranges[1].size) != 0)
			return -1;
		g_ops = &g_gic_v2_ops;
		return 0;
	}
	if (model == ARM64_IRQ_CONTROLLER_BCM2836_LOCAL && range_count >= 1U)
	{
		if (arm64_bcm2836_irq_configure(ranges[0].base,
						ranges[0].size) != 0)
			return -1;
		g_ops = &g_bcm2836_ops;
		return 0;
	}
	return -1;
}

int arm64_irq_backend_init(void)
{
	return g_ops ? g_ops->init() : -1;
}

int arm64_irq_backend_enable(uint32_t irq)
{
	return g_ops ? g_ops->enable(irq) : -1;
}

uint32_t arm64_irq_backend_ack(void)
{
	return g_ops ? g_ops->ack() : 1023U;
}

void arm64_irq_backend_eoi(uint32_t token)
{
	if (g_ops)
		g_ops->eoi(token);
}

/* This CPU (an AP): its interrupt controller interface, as the boot CPU's. */
int arm64_irq_backend_cpu_init(void)
{
	return (g_ops && g_ops->cpu_init) ? g_ops->cpu_init() : -1;
}

/* Open the IPIs on the boot CPU; -1 when the controller cannot send any. */
int arm64_irq_backend_ipi_init(void)
{
	uint32_t ipi;

	if (!g_ops || !g_ops->send_ipi)
		return -1;
	for (ipi = 0; ipi < ARM64_NR_IPI; ipi++)
	{
		if (g_ops->enable(ipi) != 0)
			return -1;
	}
	return 0;
}

void arm64_irq_backend_send_ipi(uint64_t cpus, uint32_t ipi)
{
	g_ops->send_ipi(cpus, ipi);
}
