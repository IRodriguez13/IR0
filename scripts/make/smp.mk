# SPDX-License-Identifier: GPL-3.0-only
# SMP build checks (smp-scheduler-design.md stages S1..S6). Each target
# rebuilds the tree with CONFIG_SMP=y, runs the listed targets on one CPU,
# then restores the configuration (scripts/smp_config_check.sh).

.PHONY: smp-config-x86 smp-config-arm64

smp-config-x86:
	@sh $(KERNEL_ROOT)/scripts/smp_config_check.sh \
		kernel-tests IR0_INCLUDE_QA=1 ir0-conformance-x86

smp-config-arm64:
	@sh $(KERNEL_ROOT)/scripts/smp_config_check.sh ir0-conformance-arm64
