# SPDX-License-Identifier: GPL-3.0-only
#
# Cross-arch IR0 userspace selftests. Built as static ET_EXEC programs and
# injected as /sbin/init under the existing bounded QEMU runners.

KERNEL_ROOT ?= $(abspath $(CURDIR)/../..)
ARCH ?= x86_64
BUILD_DIR := $(KERNEL_ROOT)/build/selftests/$(ARCH)
OPENAT_SRC := syscall/openat.c
OPENAT_BIN := $(BUILD_DIR)/openat
IDENTITY_SRC := syscall/identity.c
IDENTITY_BIN := $(BUILD_DIR)/identity
NOFILE_SRC := syscall/nofile.c
NOFILE_BIN := $(BUILD_DIR)/nofile
VMCOMMIT_SRC := syscall/vm_commit.c
VMCOMMIT_BIN := $(BUILD_DIR)/vm_commit
UCONTEXT_SRC := syscall/ucontext.c
UCONTEXT_BIN := $(BUILD_DIR)/ucontext
ACCEPT4_SRC := syscall/accept4.c
ACCEPT4_BIN := $(BUILD_DIR)/accept4
FAULT_SRC := mm/fault.c
FAULT_BIN := $(BUILD_DIR)/fault
PANIC_NESTED_SRC := kernel/panic_nested.c
PANIC_NESTED_BIN := $(BUILD_DIR)/panic_nested
FAULT_SIGNALS_SRC := kernel/fault_signals.c
FAULT_SIGNALS_BIN := $(BUILD_DIR)/fault_signals
SIGNAL_SEMANTICS_SRC := kernel/signal_semantics.c
SIGNAL_SEMANTICS_BIN := $(BUILD_DIR)/signal_semantics
UACCESS_KERNEL_ADDR_SRC := kernel/uaccess_kernel_addr.c
UACCESS_KERNEL_ADDR_BIN := $(BUILD_DIR)/uaccess_kernel_addr
UACCESS_READONLY_SRC := kernel/uaccess_readonly.c
UACCESS_READONLY_BIN := $(BUILD_DIR)/uaccess_readonly
UACCESS_KEEPS_DATA_SRC := kernel/uaccess_efault_keeps_data.c
UACCESS_KEEPS_DATA_BIN := $(BUILD_DIR)/uaccess_efault_keeps_data
SIGNAL_RETURN_SRC := kernel/signal_return.c
SIGNAL_RETURN_BIN := $(BUILD_DIR)/signal_return
SWAPON_SRC := syscall/swapon.c
SWAPON_BIN := $(BUILD_DIR)/swapon
SOCK_ZERO_LEN_SRC := syscall/sock_zero_len.c
SOCK_ZERO_LEN_BIN := $(BUILD_DIR)/sock_zero_len
PATH_TOO_LONG_SRC := syscall/path_too_long.c
PATH_TOO_LONG_BIN := $(BUILD_DIR)/path_too_long
BLOCKING_SLEEP_SRC := kernel/blocking_sleep.c
BLOCKING_SLEEP_BIN := $(BUILD_DIR)/blocking_sleep
SLEEP_YIELDS_SRC := kernel/sleep_yields.c
SLEEP_YIELDS_BIN := $(BUILD_DIR)/sleep_yields
FUTEX_SRC := kernel/futex.c
FUTEX_BIN := $(BUILD_DIR)/futex
COW_MPROTECT_SRC := mm/cow_mprotect.c
COW_MPROTECT_BIN := $(BUILD_DIR)/cow_mprotect
SETGROUPS_EFAULT_SRC := syscall/setgroups_efault.c
SETGROUPS_EFAULT_BIN := $(BUILD_DIR)/setgroups_efault
INIT_EXIT_SRC := kernel/init_exit.c
INIT_EXIT_BIN := $(BUILD_DIR)/init_exit
SIGNAL_RESTART_SRC := kernel/signal_restart.c
SIGNAL_RESTART_BIN := $(BUILD_DIR)/signal_restart
SIGRETURN_BAD_FRAME_SRC := kernel/sigreturn_bad_frame.c
SIGRETURN_BAD_FRAME_BIN := $(BUILD_DIR)/sigreturn_bad_frame
FPSIMD_SRC := kernel/fpsimd.c
FPSIMD_BIN := $(BUILD_DIR)/fpsimd
HV_KIND_SRC := kernel/hypervisor_kind.c
HV_KIND_BIN := $(BUILD_DIR)/hypervisor_kind
KSFT_INC := -I$(CURDIR)

X86_CC ?= gcc
X86_MUSL_LIB ?= /usr/lib/x86_64-linux-musl
# A linked worktree has no toolchain/; worktree.mk falls back to the main
# checkout's.
include $(KERNEL_ROOT)/scripts/make/worktree.mk
ARM64_MUSL_CC := $(IR0_TOOLCHAIN_DIR)/aarch64-linux-musl/bin/aarch64-linux-musl-gcc
ARM64_MUSL_CC_ALT := $(IR0_TOOLCHAIN_DIR)/aarch64-linux-musl-cross/bin/aarch64-linux-musl-gcc
ARM64_CC ?= $(shell \
	if test -x "$(ARM64_MUSL_CC)"; then echo "$(ARM64_MUSL_CC)"; \
	elif test -x "$(ARM64_MUSL_CC_ALT)"; then echo "$(ARM64_MUSL_CC_ALT)"; \
	else command -v aarch64-linux-musl-gcc 2>/dev/null; fi)

ifeq ($(ARCH),arm64)
CC := $(ARM64_CC)
CFLAGS := -static -fno-pie -no-pie -nostdlib -fno-stack-protector \
	-fno-asynchronous-unwind-tables \
	-Os -Wl,-Ttext-segment=0x60000000 -Wl,-e,_start \
	-Wl,-z,max-page-size=4096 \
	$(KSFT_INC) -DIR0_SELFTEST_NOLIBC \
	-DOPEN_EXISTING_PATH=\"/proc/uptime\"
else
CC := $(X86_CC)
CFLAGS := -static -fno-pie -no-pie -Os \
	-nostdinc -isystem /usr/include/x86_64-linux-musl \
	$(KSFT_INC) -DOPEN_EXISTING_PATH=\"/proc/uptime\"
LDLIBS := $(X86_MUSL_LIB)/crt1.o $(X86_MUSL_LIB)/crti.o \
	-nostdlib -L$(X86_MUSL_LIB) -lc $(X86_MUSL_LIB)/crtn.o
endif

.PHONY: all openat identity nofile vm_commit ucontext accept4 swapon fault panic_nested fault_signals signal_semantics \
	uaccess_kernel_addr uaccess_readonly uaccess_efault_keeps_data signal_return \
	sock_zero_len path_too_long blocking_sleep sleep_yields futex cow_mprotect setgroups_efault init_exit signal_restart sigreturn_bad_frame \
	fpsimd hypervisor_kind usb_bt clean

all: openat identity swapon fault panic_nested fault_signals signal_semantics \
	uaccess_kernel_addr uaccess_readonly uaccess_efault_keeps_data signal_return \
	sock_zero_len path_too_long blocking_sleep sleep_yields futex cow_mprotect setgroups_efault init_exit signal_restart sigreturn_bad_frame \
	fpsimd

$(BUILD_DIR):
	@mkdir -p $@

openat: $(OPENAT_BIN)

$(OPENAT_BIN): $(OPENAT_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest openat"
	@$(CC) $(CFLAGS) -o $@ $(OPENAT_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

identity: $(IDENTITY_BIN)
nofile: $(NOFILE_BIN)
vm_commit: $(VMCOMMIT_BIN)
ucontext: $(UCONTEXT_BIN)
accept4: $(ACCEPT4_BIN)

$(NOFILE_BIN): $(NOFILE_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest nofile"
	@$(CC) $(CFLAGS) -o $@ $(NOFILE_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

$(VMCOMMIT_BIN): $(VMCOMMIT_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest vm_commit"
	@$(CC) $(CFLAGS) -o $@ $(VMCOMMIT_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

$(UCONTEXT_BIN): $(UCONTEXT_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest ucontext"
	@$(CC) $(CFLAGS) -o $@ $(UCONTEXT_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

$(ACCEPT4_BIN): $(ACCEPT4_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest accept4"
	@$(CC) $(CFLAGS) -o $@ $(ACCEPT4_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

$(IDENTITY_BIN): $(IDENTITY_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest identity"
	@$(CC) $(CFLAGS) -o $@ $(IDENTITY_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

swapon: $(SWAPON_BIN)

$(SWAPON_BIN): $(SWAPON_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest swapon"
	@$(CC) $(CFLAGS) -o $@ $(SWAPON_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

signal_semantics: $(SIGNAL_SEMANTICS_BIN)

$(SIGNAL_SEMANTICS_BIN): $(SIGNAL_SEMANTICS_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest signal_semantics"
	@$(CC) $(CFLAGS) -o $@ $(SIGNAL_SEMANTICS_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

uaccess_kernel_addr: $(UACCESS_KERNEL_ADDR_BIN)

$(UACCESS_KERNEL_ADDR_BIN): $(UACCESS_KERNEL_ADDR_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest uaccess_kernel_addr"
	@$(CC) $(CFLAGS) -o $@ $(UACCESS_KERNEL_ADDR_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

uaccess_readonly: $(UACCESS_READONLY_BIN)

$(UACCESS_READONLY_BIN): $(UACCESS_READONLY_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest uaccess_readonly"
	@$(CC) $(CFLAGS) -o $@ $(UACCESS_READONLY_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

uaccess_efault_keeps_data: $(UACCESS_KEEPS_DATA_BIN)

$(UACCESS_KEEPS_DATA_BIN): $(UACCESS_KEEPS_DATA_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest uaccess_efault_keeps_data"
	@$(CC) $(CFLAGS) -o $@ $(UACCESS_KEEPS_DATA_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

signal_return: $(SIGNAL_RETURN_BIN)

$(SIGNAL_RETURN_BIN): $(SIGNAL_RETURN_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest signal_return"
	@$(CC) $(CFLAGS) -o $@ $(SIGNAL_RETURN_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

fault_signals: $(FAULT_SIGNALS_BIN)

$(FAULT_SIGNALS_BIN): $(FAULT_SIGNALS_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest fault_signals"
	@$(CC) $(CFLAGS) -o $@ $(FAULT_SIGNALS_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

init_exit: $(INIT_EXIT_BIN)

$(INIT_EXIT_BIN): $(INIT_EXIT_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest init_exit"
	@$(CC) $(CFLAGS) -o $@ $(INIT_EXIT_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

panic_nested: $(PANIC_NESTED_BIN)

$(PANIC_NESTED_BIN): $(PANIC_NESTED_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest panic_nested"
	@$(CC) $(CFLAGS) -o $@ $(PANIC_NESTED_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

fault: $(FAULT_BIN)

$(FAULT_BIN): $(FAULT_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest fault"
	@$(CC) $(CFLAGS) -o $@ $(FAULT_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

sock_zero_len: $(SOCK_ZERO_LEN_BIN)

$(SOCK_ZERO_LEN_BIN): $(SOCK_ZERO_LEN_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest sock_zero_len"
	@$(CC) $(CFLAGS) -o $@ $(SOCK_ZERO_LEN_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

path_too_long: $(PATH_TOO_LONG_BIN)

$(PATH_TOO_LONG_BIN): $(PATH_TOO_LONG_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest path_too_long"
	@$(CC) $(CFLAGS) -o $@ $(PATH_TOO_LONG_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

blocking_sleep: $(BLOCKING_SLEEP_BIN)

$(BLOCKING_SLEEP_BIN): $(BLOCKING_SLEEP_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest blocking_sleep"
	@$(CC) $(CFLAGS) -o $@ $(BLOCKING_SLEEP_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

sleep_yields: $(SLEEP_YIELDS_BIN)

$(SLEEP_YIELDS_BIN): $(SLEEP_YIELDS_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest sleep_yields"
	@$(CC) $(CFLAGS) -o $@ $(SLEEP_YIELDS_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

futex: $(FUTEX_BIN)

$(FUTEX_BIN): $(FUTEX_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest futex"
	@$(CC) $(CFLAGS) -o $@ $(FUTEX_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

cow_mprotect: $(COW_MPROTECT_BIN)

$(COW_MPROTECT_BIN): $(COW_MPROTECT_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest cow_mprotect"
	@$(CC) $(CFLAGS) -o $@ $(COW_MPROTECT_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

setgroups_efault: $(SETGROUPS_EFAULT_BIN)

$(SETGROUPS_EFAULT_BIN): $(SETGROUPS_EFAULT_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest setgroups_efault"
	@$(CC) $(CFLAGS) -o $@ $(SETGROUPS_EFAULT_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

signal_restart: $(SIGNAL_RESTART_BIN)

$(SIGNAL_RESTART_BIN): $(SIGNAL_RESTART_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest signal_restart"
	@$(CC) $(CFLAGS) -o $@ $(SIGNAL_RESTART_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

sigreturn_bad_frame: $(SIGRETURN_BAD_FRAME_BIN)

$(SIGRETURN_BAD_FRAME_BIN): $(SIGRETURN_BAD_FRAME_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest sigreturn_bad_frame"
	@$(CC) $(CFLAGS) -o $@ $(SIGRETURN_BAD_FRAME_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

fpsimd: $(FPSIMD_BIN)

$(FPSIMD_BIN): $(FPSIMD_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest fpsimd"
	@$(CC) $(CFLAGS) -o $@ $(FPSIMD_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

hypervisor_kind: $(HV_KIND_BIN)

$(HV_KIND_BIN): $(HV_KIND_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest hypervisor_kind"
	@$(CC) $(CFLAGS) -o $@ $(HV_KIND_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

clean:
	@rm -rf $(BUILD_DIR)

# SIGHAND-SELFTEST
SIGHAND_SRC := syscall/sighand.c
SIGHAND_BIN := $(BUILD_DIR)/sighand

.PHONY: sighand

sighand: $(SIGHAND_BIN)

$(SIGHAND_BIN): $(SIGHAND_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest sighand"
	@$(CC) $(CFLAGS) -o $@ $(SIGHAND_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

# RT-SIG-SELFTEST
RT_SIG_SRC := syscall/rt_sig.c
RT_SIG_BIN := $(BUILD_DIR)/rt_sig

.PHONY: rt_sig

rt_sig: $(RT_SIG_BIN)

$(RT_SIG_BIN): $(RT_SIG_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest rt_sig"
	@$(CC) $(CFLAGS) -o $@ $(RT_SIG_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

# SYSFS-CPU-SELFTEST
SYSFS_CPU_SRC := syscall/sysfs_cpu.c
SYSFS_CPU_BIN := $(BUILD_DIR)/sysfs_cpu

.PHONY: sysfs_cpu

sysfs_cpu: $(SYSFS_CPU_BIN)

$(SYSFS_CPU_BIN): $(SYSFS_CPU_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest sysfs_cpu"
	@$(CC) $(CFLAGS) -o $@ $(SYSFS_CPU_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

# SIGALTSTACK-SELFTEST
SIGALTSTACK_SRC := syscall/sigaltstack.c
SIGALTSTACK_BIN := $(BUILD_DIR)/sigaltstack

.PHONY: sigaltstack

sigaltstack: $(SIGALTSTACK_BIN)

$(SIGALTSTACK_BIN): $(SIGALTSTACK_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest sigaltstack"
	@$(CC) $(CFLAGS) -o $@ $(SIGALTSTACK_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

# SHM-EXIT-SELFTEST
SHM_EXIT_SRC := syscall/shm_exit.c
SHM_EXIT_BIN := $(BUILD_DIR)/shm_exit

.PHONY: shm_exit

shm_exit: $(SHM_EXIT_BIN)

$(SHM_EXIT_BIN): $(SHM_EXIT_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest shm_exit"
	@$(CC) $(CFLAGS) -o $@ $(SHM_EXIT_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

# SHM-FORK-SELFTEST
SHM_FORK_SRC := syscall/shm_fork.c
SHM_FORK_BIN := $(BUILD_DIR)/shm_fork

.PHONY: shm_fork

shm_fork: $(SHM_FORK_BIN)

$(SHM_FORK_BIN): $(SHM_FORK_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest shm_fork"
	@$(CC) $(CFLAGS) -o $@ $(SHM_FORK_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

# PRCTL-TASK-SELFTEST
PRCTL_TASK_SRC := syscall/prctl_task.c
PRCTL_TASK_BIN := $(BUILD_DIR)/prctl_task

.PHONY: prctl_task

prctl_task: $(PRCTL_TASK_BIN)

$(PRCTL_TASK_BIN): $(PRCTL_TASK_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest prctl_task"
	@$(CC) $(CFLAGS) -o $@ $(PRCTL_TASK_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

# USER-VA-LOW-HALF-SELFTEST
USER_VA_LOW_HALF_SRC := syscall/user_va_low_half.c
USER_VA_LOW_HALF_BIN := $(BUILD_DIR)/user_va_low_half

.PHONY: user_va_low_half

user_va_low_half: $(USER_VA_LOW_HALF_BIN)

$(USER_VA_LOW_HALF_BIN): $(USER_VA_LOW_HALF_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest user_va_low_half"
	@$(CC) $(CFLAGS) -o $@ $(USER_VA_LOW_HALF_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

# SEGV-ACCERR-SELFTEST
SEGV_ACCERR_SRC := syscall/segv_accerr.c
SEGV_ACCERR_BIN := $(BUILD_DIR)/segv_accerr

.PHONY: segv_accerr

segv_accerr: $(SEGV_ACCERR_BIN)

$(SEGV_ACCERR_BIN): $(SEGV_ACCERR_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest segv_accerr"
	@$(CC) $(CFLAGS) -o $@ $(SEGV_ACCERR_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

# COREDUMP-SELFTEST
COREDUMP_SRC := syscall/coredump.c
COREDUMP_BIN := $(BUILD_DIR)/coredump

.PHONY: coredump

coredump: $(COREDUMP_BIN)

$(COREDUMP_BIN): $(COREDUMP_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest coredump"
	@$(CC) $(CFLAGS) -o $@ $(COREDUMP_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

# THREAD-REAP-SELFTEST
THREAD_REAP_SRC := syscall/thread_reap.c
THREAD_REAP_BIN := $(BUILD_DIR)/thread_reap

.PHONY: thread_reap

thread_reap: $(THREAD_REAP_BIN)

$(THREAD_REAP_BIN): $(THREAD_REAP_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest thread_reap"
	@$(CC) $(CFLAGS) -o $@ $(THREAD_REAP_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

# THREAD-WAIT-SELFTEST
THREAD_WAIT_SRC := syscall/thread_wait.c
THREAD_WAIT_BIN := $(BUILD_DIR)/thread_wait

.PHONY: thread_wait

thread_wait: $(THREAD_WAIT_BIN)

$(THREAD_WAIT_BIN): $(THREAD_WAIT_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest thread_wait"
	@$(CC) $(CFLAGS) -o $@ $(THREAD_WAIT_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

# PROC-STATUS-SELFTEST
PROC_STATUS_SRC := syscall/proc_status.c
PROC_STATUS_BIN := $(BUILD_DIR)/proc_status

.PHONY: proc_status

proc_status: $(PROC_STATUS_BIN)

$(PROC_STATUS_BIN): $(PROC_STATUS_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest proc_status"
	@$(CC) $(CFLAGS) -o $@ $(PROC_STATUS_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

# SHM-CPID-SELFTEST
SHM_CPID_SRC := syscall/shm_cpid.c
SHM_CPID_BIN := $(BUILD_DIR)/shm_cpid

.PHONY: shm_cpid

shm_cpid: $(SHM_CPID_BIN)

$(SHM_CPID_BIN): $(SHM_CPID_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest shm_cpid"
	@$(CC) $(CFLAGS) -o $@ $(SHM_CPID_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

# PRCTL-DUMPABLE-SELFTEST
PRCTL_DUMPABLE_SRC := syscall/prctl_dumpable.c
PRCTL_DUMPABLE_BIN := $(BUILD_DIR)/prctl_dumpable

.PHONY: prctl_dumpable

prctl_dumpable: $(PRCTL_DUMPABLE_BIN)

$(PRCTL_DUMPABLE_BIN): $(PRCTL_DUMPABLE_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest prctl_dumpable"
	@$(CC) $(CFLAGS) -o $@ $(PRCTL_DUMPABLE_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@


# SHM-LPID-SELFTEST
SHM_LPID_SRC := syscall/shm_lpid.c
SHM_LPID_BIN := $(BUILD_DIR)/shm_lpid

.PHONY: shm_lpid

shm_lpid: $(SHM_LPID_BIN)

$(SHM_LPID_BIN): $(SHM_LPID_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest shm_lpid"
	@$(CC) $(CFLAGS) -o $@ $(SHM_LPID_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

# PRCTL-KEEPCAPS-SELFTEST
PRCTL_KEEPCAPS_SRC := syscall/prctl_keepcaps.c
PRCTL_KEEPCAPS_BIN := $(BUILD_DIR)/prctl_keepcaps

.PHONY: prctl_keepcaps

prctl_keepcaps: $(PRCTL_KEEPCAPS_BIN)

$(PRCTL_KEEPCAPS_BIN): $(PRCTL_KEEPCAPS_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest prctl_keepcaps"
	@$(CC) $(CFLAGS) -o $@ $(PRCTL_KEEPCAPS_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

# SHM-TIMES-SELFTEST
SHM_TIMES_SRC := syscall/shm_times.c
SHM_TIMES_BIN := $(BUILD_DIR)/shm_times

.PHONY: shm_times

shm_times: $(SHM_TIMES_BIN)

$(SHM_TIMES_BIN): $(SHM_TIMES_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest shm_times"
	@$(CC) $(CFLAGS) -o $@ $(SHM_TIMES_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

# SHM-OWNER-SELFTEST
SHM_OWNER_SRC := syscall/shm_owner.c
SHM_OWNER_BIN := $(BUILD_DIR)/shm_owner

.PHONY: shm_owner

shm_owner: $(SHM_OWNER_BIN)

$(SHM_OWNER_BIN): $(SHM_OWNER_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest shm_owner"
	@$(CC) $(CFLAGS) -o $@ $(SHM_OWNER_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

# PROC-UMASK-SELFTEST
PROC_UMASK_SRC := syscall/proc_umask.c
PROC_UMASK_BIN := $(BUILD_DIR)/proc_umask

.PHONY: proc_umask

proc_umask: $(PROC_UMASK_BIN)

$(PROC_UMASK_BIN): $(PROC_UMASK_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest proc_umask"
	@$(CC) $(CFLAGS) -o $@ $(PROC_UMASK_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

# SHM-MODE-SELFTEST
SHM_MODE_SRC := syscall/shm_mode.c
SHM_MODE_BIN := $(BUILD_DIR)/shm_mode

.PHONY: shm_mode

shm_mode: $(SHM_MODE_BIN)

$(SHM_MODE_BIN): $(SHM_MODE_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest shm_mode"
	@$(CC) $(CFLAGS) -o $@ $(SHM_MODE_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

# PROC-SIGSET-SELFTEST
PROC_SIGSET_SRC := syscall/proc_sigset.c
PROC_SIGSET_BIN := $(BUILD_DIR)/proc_sigset

.PHONY: proc_sigset

proc_sigset: $(PROC_SIGSET_BIN)

$(PROC_SIGSET_BIN): $(PROC_SIGSET_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest proc_sigset"
	@$(CC) $(CFLAGS) -o $@ $(PROC_SIGSET_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

# ILL-CODE-SELFTEST
ILL_CODE_SRC := syscall/ill_code.c
ILL_CODE_BIN := $(BUILD_DIR)/ill_code

.PHONY: ill_code

ill_code: $(ILL_CODE_BIN)

$(ILL_CODE_BIN): $(ILL_CODE_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest ill_code"
	@$(CC) $(CFLAGS) -o $@ $(ILL_CODE_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

# PROC-SIGACT-SELFTEST
PROC_SIGACT_SRC := syscall/proc_sigact.c
PROC_SIGACT_BIN := $(BUILD_DIR)/proc_sigact

.PHONY: proc_sigact

proc_sigact: $(PROC_SIGACT_BIN)

$(PROC_SIGACT_BIN): $(PROC_SIGACT_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest proc_sigact"
	@$(CC) $(CFLAGS) -o $@ $(PROC_SIGACT_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

# PROC-GROUPS-SELFTEST
PROC_GROUPS_SRC := syscall/proc_groups.c
PROC_GROUPS_BIN := $(BUILD_DIR)/proc_groups

.PHONY: proc_groups

proc_groups: $(PROC_GROUPS_BIN)

$(PROC_GROUPS_BIN): $(PROC_GROUPS_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest proc_groups"
	@$(CC) $(CFLAGS) -o $@ $(PROC_GROUPS_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

# PIPE-SZ-SELFTEST
PIPE_SZ_SRC := syscall/pipe_sz.c
PIPE_SZ_BIN := $(BUILD_DIR)/pipe_sz

.PHONY: pipe_sz

pipe_sz: $(PIPE_SZ_BIN)

$(PIPE_SZ_BIN): $(PIPE_SZ_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest pipe_sz"
	@$(CC) $(CFLAGS) -o $@ $(PIPE_SZ_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

# WAITID-SELFTEST
WAITID_SRC := syscall/waitid.c
WAITID_BIN := $(BUILD_DIR)/waitid

.PHONY: waitid

waitid: $(WAITID_BIN)

$(WAITID_BIN): $(WAITID_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest waitid"
	@$(CC) $(CFLAGS) -o $@ $(WAITID_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

# KD-KEYMAP-SELFTEST
KD_KEYMAP_SRC := syscall/kd_keymap.c
KD_KEYMAP_BIN := $(BUILD_DIR)/kd_keymap

.PHONY: kd_keymap

kd_keymap: $(KD_KEYMAP_BIN)

$(KD_KEYMAP_BIN): $(KD_KEYMAP_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest kd_keymap"
	@$(CC) $(CFLAGS) -o $@ $(KD_KEYMAP_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

# PROC-COMM-SELFTEST
PROC_COMM_SRC := syscall/proc_comm.c
PROC_COMM_BIN := $(BUILD_DIR)/proc_comm

.PHONY: proc_comm

proc_comm: $(PROC_COMM_BIN)

$(PROC_COMM_BIN): $(PROC_COMM_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest proc_comm"
	@$(CC) $(CFLAGS) -o $@ $(PROC_COMM_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

# SHM-RDONLY-SELFTEST
SHM_RDONLY_SRC := syscall/shm_rdonly.c
SHM_RDONLY_BIN := $(BUILD_DIR)/shm_rdonly

.PHONY: shm_rdonly

shm_rdonly: $(SHM_RDONLY_BIN)

$(SHM_RDONLY_BIN): $(SHM_RDONLY_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest shm_rdonly"
	@$(CC) $(CFLAGS) -o $@ $(SHM_RDONLY_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

# ELF-INTERP-SELFTEST
# DYN-HELLO-SELFTEST
# The first dynamically linked program: musl ld.so, libc.so and a small
# libdynhello.so, which the static dyn_hello_stage (PID 1) copies into a
# tmpfs /lib before it execs the program.
DYN_HELLO_STAGE_SRC := syscall/dyn_hello_stage.c
DYN_HELLO_STAGE_BIN := $(BUILD_DIR)/dyn_hello_stage
DYN_HELLO_SRC := syscall/dyn_hello.c
DYN_HELLO_LIB_SRC := syscall/dyn_hello_lib.c
DYN_HELLO_BIN := $(BUILD_DIR)/dyn_hello
DYN_HELLO_LIB := $(BUILD_DIR)/libdynhello.so
ifeq ($(ARCH),arm64)
DYN_CC := $(ARM64_CC)
DYN_LDSO_NAME := ld-musl-aarch64.so.1
DYN_LDSO_SRC := $(dir $(ARM64_CC))../aarch64-linux-musl/lib/libc.so
else
DYN_CC ?= musl-gcc
DYN_LDSO_NAME := ld-musl-x86_64.so.1
DYN_LDSO_SRC := $(X86_MUSL_LIB)/libc.so
endif
DYN_LDSO := $(BUILD_DIR)/$(DYN_LDSO_NAME)

.PHONY: dyn_hello

dyn_hello: $(DYN_HELLO_STAGE_BIN) $(DYN_HELLO_BIN) $(DYN_HELLO_LIB) $(DYN_LDSO)

$(DYN_HELLO_STAGE_BIN): $(DYN_HELLO_STAGE_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest dyn_hello_stage"
	@$(CC) $(CFLAGS) -o $@ $(DYN_HELLO_STAGE_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'

$(DYN_HELLO_LIB): $(DYN_HELLO_LIB_SRC) | $(BUILD_DIR)
	@echo "  CC      $(ARCH) selftest libdynhello.so"
	@$(DYN_CC) -shared -fPIC -Os -o $@ $(DYN_HELLO_LIB_SRC)

$(DYN_HELLO_BIN): $(DYN_HELLO_SRC) $(DYN_HELLO_LIB) ir0/ksft.h | $(BUILD_DIR)
	@echo "  CC      $(ARCH) selftest dyn_hello"
	@$(DYN_CC) -Os $(KSFT_INC) -o $@ $(DYN_HELLO_SRC) -L$(BUILD_DIR) -ldynhello
	@file -L $@ | grep -q 'interpreter /lib/$(DYN_LDSO_NAME)'

$(DYN_LDSO): $(DYN_LDSO_SRC) | $(BUILD_DIR)
	@cp -L $(DYN_LDSO_SRC) $@

ELF_INTERP_SRC := syscall/elf_interp.c
ELF_INTERP_BIN := $(BUILD_DIR)/elf_interp

.PHONY: elf_interp

elf_interp: $(ELF_INTERP_BIN)

$(ELF_INTERP_BIN): $(ELF_INTERP_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest elf_interp"
	@$(CC) $(CFLAGS) -o $@ $(ELF_INTERP_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

# EXEC-SIGMASK-SELFTEST
EXEC_SIGMASK_SRC := syscall/exec_sigmask.c
EXEC_SIGMASK_BIN := $(BUILD_DIR)/exec_sigmask

.PHONY: exec_sigmask

exec_sigmask: $(EXEC_SIGMASK_BIN)

$(EXEC_SIGMASK_BIN): $(EXEC_SIGMASK_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest exec_sigmask"
	@$(CC) $(CFLAGS) -o $@ $(EXEC_SIGMASK_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

# GETDENTS-LAYOUT-SELFTEST
GETDENTS_LAYOUT_SRC := syscall/getdents_layout.c
GETDENTS_LAYOUT_BIN := $(BUILD_DIR)/getdents_layout

.PHONY: getdents_layout

getdents_layout: $(GETDENTS_LAYOUT_BIN)

$(GETDENTS_LAYOUT_BIN): $(GETDENTS_LAYOUT_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest getdents_layout"
	@$(CC) $(CFLAGS) -o $@ $(GETDENTS_LAYOUT_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

# NAMEI-SEARCH-SELFTEST
NAMEI_SEARCH_SRC := syscall/namei_search.c
NAMEI_SEARCH_BIN := $(BUILD_DIR)/namei_search

.PHONY: namei_search

namei_search: $(NAMEI_SEARCH_BIN)

$(NAMEI_SEARCH_BIN): $(NAMEI_SEARCH_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest namei_search"
	@$(CC) $(CFLAGS) -o $@ $(NAMEI_SEARCH_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

# BIGMEM-SELFTEST
BIGMEM_SRC := mm/bigmem.c
BIGMEM_BIN := $(BUILD_DIR)/bigmem

.PHONY: bigmem

bigmem: $(BIGMEM_BIN)

$(BIGMEM_BIN): $(BIGMEM_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest bigmem"
	@$(CC) $(CFLAGS) -o $@ $(BIGMEM_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

# SCHED-NICE-SELFTEST
SCHED_NICE_SRC := syscall/sched_nice.c
SCHED_NICE_BIN := $(BUILD_DIR)/sched_nice

.PHONY: sched_nice

sched_nice: $(SCHED_NICE_BIN)

$(SCHED_NICE_BIN): $(SCHED_NICE_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest sched_nice"
	@$(CC) $(CFLAGS) -o $@ $(SCHED_NICE_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

# SCHED-IDLE-NAME-SELFTEST
SCHED_IDLE_NAME_SRC := syscall/sched_idle_name.c
SCHED_IDLE_NAME_BIN := $(BUILD_DIR)/sched_idle_name

.PHONY: sched_idle_name

sched_idle_name: $(SCHED_IDLE_NAME_BIN)

$(SCHED_IDLE_NAME_BIN): $(SCHED_IDLE_NAME_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest sched_idle_name"
	@$(CC) $(CFLAGS) -o $@ $(SCHED_IDLE_NAME_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

# SCHED-LAT-SELFTEST
SCHED_LAT_SRC := syscall/sched_lat.c
SCHED_LAT_BIN := $(BUILD_DIR)/sched_lat

.PHONY: sched_lat

sched_lat: $(SCHED_LAT_BIN)

USB_BT_SRC := syscall/usb_bt.c
USB_BT_BIN := $(BUILD_DIR)/usb_bt

.PHONY: usb_bt

usb_bt: $(USB_BT_BIN)

$(USB_BT_BIN): $(USB_BT_SRC) ir0/ksft.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest usb_bt"
	@$(CC) $(CFLAGS) -o $@ $(USB_BT_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

$(SCHED_LAT_BIN): $(SCHED_LAT_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest sched_lat"
	@$(CC) $(CFLAGS) -o $@ $(SCHED_LAT_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@

# FORK-KILL-STORM-SELFTEST
FORK_KILL_STORM_SRC := kernel/fork_kill_storm.c
FORK_KILL_STORM_BIN := $(BUILD_DIR)/fork_kill_storm

.PHONY: fork_kill_storm

fork_kill_storm: $(FORK_KILL_STORM_BIN)

$(FORK_KILL_STORM_BIN): $(FORK_KILL_STORM_SRC) ir0/ksft.h ir0/nolibc.h | $(BUILD_DIR)
	@if [ -z "$(CC)" ]; then \
		echo "tests/selftests: missing compiler for ARCH=$(ARCH)" >&2; \
		exit 1; \
	fi
	@echo "  CC      $(ARCH) selftest fork_kill_storm"
	@$(CC) $(CFLAGS) -o $@ $(FORK_KILL_STORM_SRC) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'
	@test -x $@
