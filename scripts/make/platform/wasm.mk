# SPDX-License-Identifier: GPL-3.0-only
#
# IR0 in a WebAssembly engine: arch/wasm is the ISA of the kernel, and its
# programs are arm64 ones, that an emulator runs. What is only numbers and
# layouts of the user ABI (system calls, signal frames, ELF) is arm64's own.
# `make wasm` selects this platform. Objects go to build/wasm/.

WASM_BUILD := build/wasm
WASM_BIN := $(WASM_BUILD)/ir0.wasm

CC := clang
# Ahead of arm64's headers, to replace what is of the machine.
CFLAGS := --target=wasm64-unknown-unknown -matomics -mbulk-memory \
	-I$(KERNEL_ROOT)/arch/wasm/include -I$(KERNEL_ROOT)/arch/wasm/kwemu \
	$(filter-out -mgeneral-regs-only -mno-outline-atomics -DIR0_ARM64_BOARD_%,$(CFLAGS)) \
	-D__linux__

PLATFORM_OBJS = drivers/bluetooth/bluetooth_iface_stub.o \
	drivers/usb/usb_host.o \
	drivers/acpi/acpi_pm_none.o

INTERRUPT_OBJS :=

ARCH_OBJS := \
	$(patsubst %.c,%.o,$(wildcard arch/wasm/*.c)) \
	arch/arm64/sources/debug.o \
	arch/arm64/sources/el0.o \
	arch/arm64/sources/elf_core.o \
	arch/arm64/sources/elf_policy.o \
	arch/arm64/sources/fork.o \
	arch/arm64/sources/fpu.o \
	arch/arm64/sources/oops_port.o \
	arch/arm64/sources/page_fault.o \
	arch/arm64/sources/pf_debug.o \
	arch/arm64/sources/ptrace.o \
	arch/arm64/sources/signal.o \
	arch/arm64/sources/syscall_frame.o \
	arch/arm64/sources/task.o \
	arch/arm64/sources/task_stack.o \
	arch/arm64/sources/tls.o
