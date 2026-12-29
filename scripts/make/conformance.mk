# SPDX-License-Identifier: GPL-3.0-only
#
# Linux ABI conformance harness, bounded syscall fuzzer and the red selftests
# they produced. See Documentation/conformance.md.
#
#   make ir0-conformance-x86 | ir0-conformance-arm64      [LTP_SRC=<ltp tree>]
#        [CONF_ONLY=<case pattern,...>]   (development only, never a gate)
#   make ir0-fuzz-x86 | ir0-fuzz-arm64 SEED=<n> COUNT=<n> [BATCH=<b> TRACE=1]
#   make ir0-selftest-red-<group>-{x86,arm64}
#
# Every guest boots through tests/tools/ir0_conformance.py -> smoke_qemu_run.sh
# (256 MiB guest, hard timeout, stale-output window, process-group kill).
# None of these targets is part of test-fast or ctr: the red selftests fail
# on purpose until their kernel bugs are fixed.

CONFORMANCE_RUN := python3 $(KERNEL_ROOT)/tests/tools/ir0_conformance.py
CONFORMANCE_DIR := $(KERNEL_ROOT)/tests/conformance
CONFORMANCE_SRCS := $(wildcard $(CONFORMANCE_DIR)/*.c $(CONFORMANCE_DIR)/*.h \
	$(CONFORMANCE_DIR)/x86/*) \
	$(CONFORMANCE_DIR)/Makefile
SEED ?= 1
COUNT ?= 2000
BATCH ?= 0
TRACE ?= 0

LTP_SRC ?=
# Development runs of a few cases: CONF_ONLY=<pattern>[,<pattern>...] (shell
# patterns of case names). The judge then answers for those only and says
# the run is no gate result; gate_check.sh always runs the whole suite.
CONF_ONLY ?=
# The full suite runs on this many guests at once (a filtered run on one).
# arm64 guests are emulated (TCG): two of them starve each other's timed
# cases on a shared host, so arm64 stays on one.
CONF_SHARDS ?= 2
CONF_SHARDS_ARM64 ?= 1
# CONF_TIMING=skip|only: without the cases of tests/conformance/timing-cases.txt,
# or only those. The gate does both, the second when nothing else runs.
CONF_ONLY_ARG := $(if $(strip $(CONF_ONLY)),--only "$(CONF_ONLY)")$(if $(strip $(CONF_TIMING)), --timing $(CONF_TIMING))
# What the tty cases left on the serial line, in a run that has them.
CONF_ONLCR_CHECK = $(if $(strip $(CONF_ONLY))$(filter only,$(CONF_TIMING)),true,python3 $(KERNEL_ROOT)/scripts/tty_serial_onlcr.py)
CONF_DONE_NOTE = $(if $(strip $(CONF_ONLY)),FILTERED to $(CONF_ONLY): not a gate result,no regressions against the baseline$(if $(strip $(CONF_TIMING)),; timing cases: $(CONF_TIMING)))
LTP_CC_X86 ?= x86_64-linux-musl-gcc

.PHONY: ir0-conformance-x86 ir0-conformance-hosted ir0-conformance-x86-minix-root \
	ir0-conformance-arm64 ir0-conformance \
	ir0-fuzz-x86 ir0-fuzz-arm64 ir0-conformance-host-check \
	ir0-workload-x86 ir0-workload-hosted \
	smoke-x86-ata-slow-device smoke-x86-nvme-root \
	smoke-x86-usb-hid smoke-x86-usb-hid-boot smoke-x86-power smoke-x86-sound

ir0-conformance-host-check:
	@python3 $(KERNEL_ROOT)/tests/host/test_conformance_judge.py

$(KERNEL_ROOT)/build/conformance/x86_64/conformance: $(CONFORMANCE_SRCS)
	@$(MAKE) -C tests/conformance ARCH=x86_64 conformance

$(KERNEL_ROOT)/build/conformance/arm64/conformance: $(CONFORMANCE_SRCS)
	@$(MAKE) -C tests/conformance ARCH=arm64 conformance

# The x86 suite binary alone: the gate builds it with the ISO, before the
# guests that boot it start side by side (scripts/integrate/gates.tsv).
.PHONY: conformance-bin-x86
conformance-bin-x86: $(KERNEL_ROOT)/build/conformance/x86_64/conformance

# The kselftests the conformance boot runs after its cases (suite.txt).
IR0_KSFT_SUITE := $(shell sed 's/\#.*//' $(KERNEL_ROOT)/tests/selftests/suite.txt)

.PHONY: ksft-suite-x86 ksft-suite-arm64
ksft-suite-x86:
	@$(MAKE) -s -C tests/selftests ARCH=x86_64 $(IR0_KSFT_SUITE)

ksft-suite-arm64:
	@$(MAKE) -s -C tests/selftests ARCH=arm64 $(IR0_KSFT_SUITE)

# LTP is optional and never downloaded: LTP_SRC names an existing checkout.
ir0-conformance-x86: kernel-x64-conformance.iso ksft-suite-x86 \
		$(KERNEL_ROOT)/build/conformance/x86_64/conformance ir0-conformance-host-check
	@ltp=""; \
	if [ -n "$(LTP_SRC)" ]; then \
		ltp="$(HOST_TMP)/ir0-ltp-x86"; \
		$(CONFORMANCE_RUN) ltp-build --ltp-src "$(LTP_SRC)" \
			--cases $(CONFORMANCE_DIR)/ltp-cases.txt \
			--out "$$ltp" --cc $(LTP_CC_X86) || exit 1; \
	fi; \
	$(CONFORMANCE_RUN) run $(CONF_ONLY_ARG) --arch x86_64 --mode conformance \
		--binary $(KERNEL_ROOT)/build/conformance/x86_64/conformance \
		--baseline $(CONFORMANCE_DIR)/baseline-x86_64.txt \
		--log $(HOST_TMP)/ir0-conformance-x86.log \
		--summary $(HOST_TMP)/ir0-conformance-x86.json --smp $(QEMU_SMP) \
		--shards $(CONF_SHARDS) \
		--cpu "$(QEMU_CPU)" $${ltp:+--ltp-dir "$$ltp"} \
		--ksft-dir $(KERNEL_ROOT)/build/selftests/x86_64
	@$(CONF_ONLCR_CHECK) $(HOST_TMP)/ir0-conformance-x86.log
	@echo "✓ ir0-conformance-x86 ($(CONF_DONE_NOTE))"

# virtio-vga-gl with a headless EGL display: GETPARAM 3D_FEATURES is 1.
# The default suite keeps virtio-gpu-pci (2D). Not a gate.
.PHONY: ir0-conformance-x86-virgl
ir0-conformance-x86-virgl: kernel-x64-conformance.iso \
		$(KERNEL_ROOT)/build/conformance/x86_64/conformance
	@$(CONFORMANCE_RUN) run --only "drm_virtgpu_virgl,drm_virtgpu_capset,drm_virtgpu_resource3d,drm_virtgpu_exec3d,drm_virtgpu_xfer3d,drm_virtgpu_prime3d,drm_virtgpu_sync_merge,drm_virtgpu_capset_race" --arch x86_64 --mode conformance \
		--binary $(KERNEL_ROOT)/build/conformance/x86_64/conformance \
		--log $(HOST_TMP)/ir0-conformance-x86-virgl.log \
		--summary $(HOST_TMP)/ir0-conformance-x86-virgl.json --smp $(QEMU_SMP) \
		--gpu-3d \
		--cpu "$(QEMU_CPU)"
	@echo "✓ ir0-conformance-x86-virgl ($(CONF_DONE_NOTE))"

# The same suite in IR0 hosted (hosted-design.md), as init of an x86-64
# host's build/hosted/ir0 (HOSTED_SAN=address: the ASan build): no QEMU,
# QEMU_SMP CPUs (threads of the host), no NIC and no 9p.
ir0-conformance-hosted: $(KERNEL_ROOT)/build/conformance/x86_64/conformance
	@$(MAKE) -s -C $(KERNEL_ROOT) hosted
	@$(CONFORMANCE_RUN) run $(CONF_ONLY_ARG) --arch x86_64 --platform hosted --mode conformance \
		--hosted-ir0 $(KERNEL_ROOT)/build/hosted$(if $(HOSTED_SAN),-$(HOSTED_SAN))/ir0 \
		--binary $(KERNEL_ROOT)/build/conformance/x86_64/conformance \
		--baseline $(CONFORMANCE_DIR)/baseline-hosted-x86_64.txt \
		--log $(HOST_TMP)/ir0-conformance-hosted.log \
		--summary $(HOST_TMP)/ir0-conformance-hosted.json --smp $(QEMU_SMP)
	@echo "✓ ir0-conformance-hosted ($(CONF_DONE_NOTE))"

# A MINIX disk still boots, with the kernel that looks for ext2 first: the
# file-system cases, which are what a different root changes.
ir0-conformance-x86-minix-root: kernel-x64-conformance.iso
	@$(MAKE) -s -C tests/conformance ARCH=x86_64 conformance-fs
	@$(CONFORMANCE_RUN) run $(CONF_ONLY_ARG) --arch x86_64 --mode conformance \
		--root-fs minix \
		--binary $(KERNEL_ROOT)/build/conformance/x86_64/conformance-fs \
		--cases $(KERNEL_ROOT)/build/conformance/x86_64/fs_cases.h \
		--baseline $(CONFORMANCE_DIR)/baseline-x86_64.txt \
		--log $(HOST_TMP)/ir0-conformance-x86-minix-root.log \
		--summary $(HOST_TMP)/ir0-conformance-x86-minix-root.json --smp $(QEMU_SMP)
	@echo "✓ ir0-conformance-x86-minix-root (the file-system cases on a MINIX root)"

ir0-conformance-arm64: kernel-arm64-product.bin ksft-suite-arm64 \
		$(KERNEL_ROOT)/build/conformance/arm64/conformance ir0-conformance-host-check
	@$(CONFORMANCE_RUN) run $(CONF_ONLY_ARG) --arch arm64 --mode conformance \
		--binary $(KERNEL_ROOT)/build/conformance/arm64/conformance \
		--baseline $(CONFORMANCE_DIR)/baseline-arm64.txt \
		--log $(HOST_TMP)/ir0-conformance-arm64.log \
		--summary $(HOST_TMP)/ir0-conformance-arm64.json --smp $(QEMU_SMP) \
		--shards $(CONF_SHARDS_ARM64) \
		--ksft-dir $(KERNEL_ROOT)/build/selftests/arm64
	@$(CONF_ONLCR_CHECK) $(HOST_TMP)/ir0-conformance-arm64.log
	@echo "✓ ir0-conformance-arm64 ($(CONF_DONE_NOTE))"

ir0-conformance: ir0-conformance-x86 ir0-conformance-arm64

# A slow disk must not fail a command: the ATA wait is bounded by time,
# so a host under load (or this throttled drive, about 50 ms per request)
# still execs init and runs the first file-system cases.
.PHONY: smoke-x86-ata-slow-device
smoke-x86-ata-slow-device: kernel-x64-conformance.iso \
		$(KERNEL_ROOT)/build/conformance/x86_64/conformance
	@$(CONFORMANCE_RUN) run $(CONF_ONLY_ARG) --arch x86_64 --mode conformance \
		--binary $(KERNEL_ROOT)/build/conformance/x86_64/conformance \
		--log $(HOST_TMP)/smoke-x86-ata-slow-device.log \
		--drive-opts ,throttling.iops-total=20 \
		--done "ok 5 fs_pread_pwrite" --timeout 600 --stale-sec 120
	@echo "✓ smoke-x86-ata-slow-device (init and file I/O on a throttled IDE root)"

# An NVMe root disk: the driver polls completion entries the controller
# writes behind the CPU's back. Every file-system case runs on it, judged:
# what fsync(2) sends to the disk is in the driver of the root's bus.
.PHONY: smoke-x86-nvme-root
smoke-x86-nvme-root: kernel-x64-nvme.iso
	@$(MAKE) -s -C tests/conformance ARCH=x86_64 conformance-fs
	@$(CONFORMANCE_RUN) run $(CONF_ONLY_ARG) --arch x86_64 --mode conformance \
		--binary $(KERNEL_ROOT)/build/conformance/x86_64/conformance-fs \
		--cases $(KERNEL_ROOT)/build/conformance/x86_64/fs_cases.h \
		--baseline $(CONFORMANCE_DIR)/baseline-x86_64.txt \
		--log $(HOST_TMP)/smoke-x86-nvme-root.log --root-bus nvme \
		--timeout 300 --stale-sec 60
	@echo "✓ smoke-x86-nvme-root (the file-system cases on an NVMe root)"

# A SATA disk behind an AHCI adapter: init and the first file-system cases.
.PHONY: smoke-x86-sata-root
smoke-x86-sata-root: kernel-x64-sata.iso \
		$(KERNEL_ROOT)/build/conformance/x86_64/conformance
	@$(CONFORMANCE_RUN) run $(CONF_ONLY_ARG) --arch x86_64 --mode conformance \
		--binary $(KERNEL_ROOT)/build/conformance/x86_64/conformance \
		--log $(HOST_TMP)/smoke-x86-sata-root.log --root-bus sata \
		--done "ok 5 fs_pread_pwrite" --timeout 300 --stale-sec 60
	@echo "✓ smoke-x86-sata-root (init and file I/O on a SATA root)"

# Power off and restart after mount -o remount,ro /, each by the way its
# machine has: the disk is left clean for e2fsck.
smoke-x86-power: kernel-x64-userspace.iso
	@$(MAKE) -s -C tests/conformance ARCH=x86_64 power
	@python3 $(KERNEL_ROOT)/tests/smoke/smoke_power.py --iso $< \
		--init $(KERNEL_ROOT)/build/conformance/x86_64/power \
		--log $(HOST_TMP)/smoke-x86-power.log --smp $(QEMU_SMP) \
		$(if $(QEMU_ACCEL),--accel $(QEMU_ACCEL))
	@echo "✓ smoke-x86-power (power off, ACPI reset, last-resort reset; clean disk)"

# A tone that a program plays comes out of the Intel HDA card as it went in.
smoke-x86-sound: kernel-x64-userspace.iso
	@$(MAKE) -s -C tests/conformance ARCH=x86_64 sound-tone
	@python3 $(KERNEL_ROOT)/tests/smoke/smoke_sound.py --iso $< \
		--init $(KERNEL_ROOT)/build/conformance/x86_64/sound_tone \
		--log $(HOST_TMP)/smoke-x86-sound.log --smp $(QEMU_SMP) \
		$(if $(QEMU_ACCEL),--accel $(QEMU_ACCEL))
	@echo "✓ smoke-x86-sound (both channels, whole, on Intel HDA)"

# A USB keyboard, mouse and tablet behind an xHCI controller, by MSI-X, MSI
# and a shared line, with no PS/2 controller. The USB host is off by default
# (setup/Kconfig), so the smoke builds a kernel with it.
smoke-x86-usb-hid:
	@sh $(KERNEL_ROOT)/scripts/config_check.sh ENABLE_USB_HOST=y,INIT_USB_HOST=y \
		smoke-x86-usb-hid-boot HOST_TMP="$(HOST_TMP)"

smoke-x86-usb-hid-boot: kernel-x64-userspace.iso
	@$(MAKE) -s -C tests/conformance ARCH=x86_64 usb-input
	@python3 $(KERNEL_ROOT)/tests/smoke/smoke_usb_hid.py --iso $< \
		--init $(KERNEL_ROOT)/build/conformance/x86_64/usb_input \
		--log $(HOST_TMP)/smoke-x86-usb-hid.log --smp $(QEMU_SMP) \
		$(if $(QEMU_ACCEL),--accel $(QEMU_ACCEL))
	@python3 $(KERNEL_ROOT)/tests/smoke/smoke_usb_hid.py --ps2 --iso $< \
		--init $(KERNEL_ROOT)/build/conformance/x86_64/usb_input \
		--log $(HOST_TMP)/smoke-x86-ps2.log --smp $(QEMU_SMP) \
		$(if $(QEMU_ACCEL),--accel $(QEMU_ACCEL))
	@$(MAKE) -s -C tests/conformance ARCH=x86_64 usb-hotplug
	@python3 $(KERNEL_ROOT)/tests/smoke/smoke_usb_hid.py --hotplug --iso $< \
		--init $(KERNEL_ROOT)/build/conformance/x86_64/usb_hotplug \
		--log $(HOST_TMP)/smoke-x86-usb-hotplug.log --smp $(QEMU_SMP) \
		$(if $(QEMU_ACCEL),--accel $(QEMU_ACCEL))
	@echo "✓ smoke-x86-usb-hid (keyboard, mouse, tablet, a PS/2 keyboard and one plugged in later)"

# GRUB hands the kernel the screen of its Multiboot header and of grub.cfg:
# 1280x800, also on a card without an EDID for GRUB to choose by (virtio-vga).
.PHONY: smoke-x86-boot-screen
smoke-x86-boot-screen: kernel-x64-userspace.iso
	@$(SMOKE_QEMU_RUN) --log $(HOST_TMP)/smoke-x86-boot-screen.log --timeout 60 \
		--done "Console: framebuffer 1280x800x32" \
		--fail-regex "Console: framebuffer (?!1280x800x32)" -- \
		qemu-system-x86_64 -cdrom kernel-x64-userspace.iso -vga virtio \
		-serial stdio -display none -no-reboot
	@echo "✓ smoke-x86-boot-screen (GRUB's 1280x800 on virtio-vga)"


# The fuzz binary bakes SEED/COUNT/BATCH/TRACE in, so a rerun with the same
# values replays the same syscall sequence.
# The integration workload (tests/conformance/workload.c) as init: the
# pressure of a demanding game, scaled to the guest's memory and CPUs.
# PROFILE (tests/conformance/wl_<profile>.c), SEED, SEC (its length),
# QEMU_SMP, QEMU_ACCEL=kvm for real timing; HOSTED_SAN for the hosted one.
SEC ?= 30
PROFILE ?= aaa
WL_RUN = $(CONFORMANCE_RUN) run $(CONF_ONLY_ARG) --arch x86_64 --mode workload \
	--binary $(KERNEL_ROOT)/build/conformance/x86_64/workload-$(PROFILE)-s$(SEED)-t$(SEC) \
	--timeout $(shell echo $$(($(SEC) * 6 + 120))) --smp $(QEMU_SMP) \
	$(if $(QEMU_ACCEL),--accel $(QEMU_ACCEL))

# Its root is on NVMe, as a desktop's.
ir0-workload-x86: kernel-x64-nvme.iso
	@$(MAKE) -C tests/conformance ARCH=x86_64 workload PROFILE=$(PROFILE) SEED=$(SEED) SEC=$(SEC)
	@$(WL_RUN) --root-bus nvme --log $(HOST_TMP)/ir0-workload-x86-$(PROFILE)-s$(SEED).log \
		--summary $(HOST_TMP)/ir0-workload-x86-$(PROFILE)-s$(SEED).json
	@echo "✓ ir0-workload-x86 seed=$(SEED)"

ir0-workload-hosted:
	@$(MAKE) -s -C $(KERNEL_ROOT) hosted
	@$(MAKE) -C tests/conformance ARCH=x86_64 workload PROFILE=$(PROFILE) SEED=$(SEED) SEC=$(SEC)
	@$(WL_RUN) --platform hosted \
		--hosted-ir0 $(KERNEL_ROOT)/build/hosted$(if $(HOSTED_SAN),-$(HOSTED_SAN))/ir0 \
		--log $(HOST_TMP)/ir0-workload-hosted-$(PROFILE)-s$(SEED).log \
		--summary $(HOST_TMP)/ir0-workload-hosted-$(PROFILE)-s$(SEED).json
	@echo "✓ ir0-workload-hosted seed=$(SEED)"

ir0-fuzz-x86: kernel-x64-userspace.iso
	@$(MAKE) -C tests/conformance ARCH=x86_64 fuzz \
		SEED=$(SEED) COUNT=$(COUNT) BATCH=$(BATCH) TRACE=$(TRACE)
	@$(CONFORMANCE_RUN) run $(CONF_ONLY_ARG) --arch x86_64 --mode fuzz \
		--binary $(KERNEL_ROOT)/build/conformance/x86_64/fuzz-s$(SEED)-n$(COUNT)-b$(BATCH)-t$(TRACE) \
		--timeout 600 \
		--log $(HOST_TMP)/ir0-fuzz-x86-s$(SEED).log \
		--summary $(HOST_TMP)/ir0-fuzz-x86-s$(SEED).json
	@echo "✓ ir0-fuzz-x86 seed=$(SEED) count=$(COUNT)"

ir0-fuzz-arm64: kernel-arm64-product.bin
	@$(MAKE) -C tests/conformance ARCH=arm64 fuzz \
		SEED=$(SEED) COUNT=$(COUNT) BATCH=$(BATCH) TRACE=$(TRACE)
	@$(CONFORMANCE_RUN) run $(CONF_ONLY_ARG) --arch arm64 --mode fuzz \
		--binary $(KERNEL_ROOT)/build/conformance/arm64/fuzz-s$(SEED)-n$(COUNT)-b$(BATCH)-t$(TRACE) \
		--timeout 600 \
		--log $(HOST_TMP)/ir0-fuzz-arm64-s$(SEED).log \
		--summary $(HOST_TMP)/ir0-fuzz-arm64-s$(SEED).json
	@echo "✓ ir0-fuzz-arm64 seed=$(SEED) count=$(COUNT)"

# Red selftests: one target per area and ISA. A fixed group moves to
# IR0_ABI_SELFTESTS (scripts/make/selftest.mk): futex (timeouts, bitset,
# requeue, keys, waiter cap, robust list).
IR0_RED_SELFTESTS := futex

define ir0_red_selftest
.PHONY: ir0-selftest-red-$(1)-x86 ir0-selftest-red-$(1)-arm64
ir0-selftest-red-$(1)-x86: kernel-x64-userspace.iso
	@$$(MAKE) -C tests/conformance ARCH=x86_64 red RED=linux_abi_$(1)
	@$$(CONFORMANCE_RUN) run $(CONF_ONLY_ARG) --arch x86_64 --mode conformance --timeout 300 \
		--binary $$(KERNEL_ROOT)/build/selftests/x86_64/linux_abi_$(1) \
		--cases $$(KERNEL_ROOT)/tests/selftests/kernel/linux_abi_$(1).h \
		--log $$(HOST_TMP)/ir0-selftest-red-$(1)-x86.log
	@echo "✓ ir0-selftest-red-$(1)-x86"

ir0-selftest-red-$(1)-arm64: kernel-arm64-product.bin
	@$$(MAKE) -C tests/conformance ARCH=arm64 red RED=linux_abi_$(1)
	@$$(CONFORMANCE_RUN) run $(CONF_ONLY_ARG) --arch arm64 --mode conformance --timeout 300 \
		--binary $$(KERNEL_ROOT)/build/selftests/arm64/linux_abi_$(1) \
		--cases $$(KERNEL_ROOT)/tests/selftests/kernel/linux_abi_$(1).h \
		--log $$(HOST_TMP)/ir0-selftest-red-$(1)-arm64.log
	@echo "✓ ir0-selftest-red-$(1)-arm64"
endef

$(foreach t,$(IR0_RED_SELFTESTS),$(eval $(call ir0_red_selftest,$(t))))
