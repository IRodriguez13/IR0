# SPDX-License-Identifier: GPL-3.0-only
# SMP build checks (smp-scheduler-design.md stages S1..S6). Each target
# rebuilds the tree with CONFIG_SMP=y, runs the listed targets on
# SMP_GATE_CPUS QEMU CPUs, then restores the configuration
# (scripts/smp_config_check.sh). The conformance runner fails unless every
# CPU came online and the APs' local timers ticked (S2).

SMP_GATE_CPUS ?= 4

.PHONY: smp-config-x86 smp-config-arm64 smp-config-hosted

smp-config-x86:
	@sh $(KERNEL_ROOT)/scripts/smp_config_check.sh \
		kernel-tests IR0_INCLUDE_QA=1 ir0-conformance-x86 \
		QEMU_SMP=$(SMP_GATE_CPUS)

smp-config-arm64:
	@sh $(KERNEL_ROOT)/scripts/smp_config_check.sh \
		ir0-conformance-arm64 QEMU_SMP=$(SMP_GATE_CPUS)

# IR0 hosted: SMP_GATE_CPUS threads of the host (hosted-design.md, H5).
smp-config-hosted:
	@sh $(KERNEL_ROOT)/scripts/smp_config_check.sh \
		ir0-conformance-hosted QEMU_SMP=$(SMP_GATE_CPUS)
