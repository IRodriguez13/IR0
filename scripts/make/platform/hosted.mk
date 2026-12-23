# SPDX-License-Identifier: GPL-3.0-only
#
# IR0 as a program of the host (User Mode Linux's idea): arch/hosted takes
# the place of the privileged half of the ISA, and what is only numbers and
# layouts (page table entries, frames, ELF) is the ISA's own. `make hosted`
# selects this platform. Objects go to build/hosted/, so the trees of the
# bare-metal kernel and of this one do not mix.

# A port is the ISA's context switch and registers under arch/hosted.
ifeq ($(wildcard $(KERNEL_ROOT)/arch/hosted/switch_$(ARCH).S),)
$(error IR0 hosted does not run on $(ARCH) yet: no arch/hosted/switch_$(ARCH).S)
endif

HOSTCC ?= gcc
OBJCOPY ?= objcopy
# HOSTED_TESTS=1: the kernel with the in-kernel test suite.
# HOSTED_SAN=undefined, or address: with that sanitizer, in the C code.
HOSTED_BUILD := build/hosted$(if $(HOSTED_TESTS),-test)$(if $(HOSTED_SAN),-$(HOSTED_SAN))
HOSTED_BIN := $(HOSTED_BUILD)/ir0

# Ahead of the ISA's headers, to replace the address space ones.
CFLAGS := -I$(KERNEL_ROOT)/arch/hosted/include $(CFLAGS) \
	$(if $(HOSTED_TESTS),-DIR0_KERNEL_TESTS=1) \
	$(if $(HOSTED_SAN),-fsanitize=$(HOSTED_SAN)) \
	$(if $(filter address,$(HOSTED_SAN)),-DIR0_KASAN=1)

PLATFORM_OBJS = \
	arch/hosted/console.o \
	drivers/acpi/acpi_pm_none.o

# The Rust archive has these two when they are configured, as on the PC.
ifneq ($(CONFIG_ENABLE_BLUETOOTH),n)
PLATFORM_OBJS += drivers/bluetooth/bluetooth_iface.o
else
PLATFORM_OBJS += drivers/bluetooth/bluetooth_iface_stub.o
endif
ifeq ($(CONFIG_ENABLE_USB_HOST),n)
PLATFORM_OBJS += drivers/usb/usb_host.o
endif

INTERRUPT_OBJS :=

ARCH_OBJS := \
	arch/hosted/disk.o \
	arch/hosted/fault.o \
	arch/hosted/fpu_$(ARCH).o \
	arch/hosted/guest.o \
	arch/hosted/guest_$(ARCH).o \
	arch/hosted/irq.o \
	arch/hosted/kasan.o \
	arch/hosted/mm.o \
	arch/hosted/pci.o \
	arch/hosted/platform.o \
	arch/hosted/switch_$(ARCH).o \
	arch/hosted/task.o \
	arch/hosted/time.o \
	arch/x86-64/sources/debug_trap.o \
	arch/x86-64/sources/cpu_flags.o \
	arch/x86-64/sources/elf_core.o \
	arch/x86-64/sources/ptrace.o \
	arch/x86-64/sources/elf_policy.o \
	arch/x86-64/sources/fault.o \
	arch/x86-64/sources/fork.o \
	arch/x86-64/sources/page_fault.o \
	arch/x86-64/sources/pf_debug.o \
	arch/x86-64/sources/pte.o \
	arch/x86-64/sources/signal.o \
	arch/x86-64/sources/syscall_decode.o \
	arch/x86-64/sources/syscall_frame.o \
	arch/x86-64/sources/task.o \
	arch/x86-64/vdso/blob.o \
	arch/x86-64/vdso/vdso_blob_embed.o
