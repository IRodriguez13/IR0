# SPDX-License-Identifier: GPL-3.0-only
#
# IR0 in a WebAssembly engine: arch/wasm is the ISA of the kernel, and its
# programs are arm64 ones, that an emulator runs. What is only numbers and
# layouts of the user ABI (system calls, signal frames, ELF) is arm64's own.
# `make wasm` selects this platform. Objects go to build/wasm/.

# KWEMU=/path/of/libkwemu.a links the emulator (arch/wasm/kwemu/kw_emu.h is
# its interface). Without it the kernel boots and cannot run programs.
KWEMU ?=
# WASM_TESTS=1: the kernel with the in-kernel test suite.
# WASM_DEBUG=1: the visitor kernel with the boot KTM suite, for the page.
# WASM_MINI=1: with tests/wasm/mini_a64.c, that runs the instructions of
# tests/wasm/init.S and no others, to test guest.c without the emulator.
WASM_BUILD := build/wasm$(if $(WASM_TESTS),-test)$(if $(WASM_DEBUG),-debug)$(if $(WASM_MINI),-mini)
WASM_BIN := $(WASM_BUILD)/ir0.wasm

# Where the functions with an address begin in the module's table. Below, as on
# a machine, is the address of none: kfree_rcu() and NULL count on it.
WASM_TABLE_BASE := 4096

CC := clang
# The linker makes the code (-flto): a pointer to a function is an index of
# the module's table, of 64 bits for the LLVM of Rust and of 32 for clang 18,
# and the engine refuses a module with both.
# Ahead of arm64's headers, to replace what is of the machine.
# WebAssembly keeps its return addresses to itself: nobody is the caller.
CFLAGS := --target=wasm64-unknown-unknown -matomics -mbulk-memory -flto=thin \
	-I$(KERNEL_ROOT)/arch/wasm/include -I$(KERNEL_ROOT)/arch/wasm/kwemu \
	$(filter-out -mgeneral-regs-only -mno-outline-atomics -DIR0_ARM64_BOARD_%,$(CFLAGS)) \
	-D__linux__ -DWASM_TABLE_BASE=$(WASM_TABLE_BASE)UL '-D__builtin_return_address(n)=((void *)0)' $(if $(WASM_TESTS),-DIR0_KERNEL_TESTS=1) \
	$(if $(WASM_TESTS)$(WASM_DEBUG),,-DIR0_WASM_PRODUCT=1)

PLATFORM_OBJS = drivers/bluetooth/bluetooth_iface_stub.o \
	drivers/usb/usb_host.o \
	drivers/acpi/acpi_pm_none.o

INTERRUPT_OBJS :=

ARCH_OBJS := \
	$(patsubst %.c,%.o,$(filter-out arch/wasm/noemu.c arch/wasm/build_number.c,$(wildcard arch/wasm/*.c))) \
	$(if $(WASM_MINI),tests/wasm/mini_a64.o,$(if $(KWEMU),,arch/wasm/noemu.o)) \
	$(if $(WASM_TESTS),tests/wasm/ktest_wrap.o) \
	arch/hosted/pci.o \
	arch/arm64/sources/debug.o \
	arch/arm64/sources/el0.o \
	arch/arm64/sources/regset.o \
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
