# SPDX-License-Identifier: GPL-3.0-only
# The uniprocessor kernel (CONFIG_SMP=n, the tiny preset): SMP is the default
# and the suite runs on several CPUs; SMP=n only has to build and boot, so its
# gates are a boot smoke per ISA (scripts/config_check.sh). Its build is also
# in build-matrix-min (tiny preset).

.PHONY: up-smoke-x86 up-smoke-arm64

up-smoke-x86:
	@sh $(KERNEL_ROOT)/scripts/config_check.sh SMP=n smoke-x86-nvme-root

up-smoke-arm64:
	@sh $(KERNEL_ROOT)/scripts/config_check.sh SMP=n smoke-arm64-product-log
