# SPDX-License-Identifier: GPL-3.0-only
#
# IR0 syscall conformance runner and bounded syscall fuzzer. Both are static
# ET_EXEC programs injected as /sbin/init under the bounded QEMU runner
# (tests/tools/ir0_conformance.py). Both ISAs link musl statically.
#
#   make -C tests/conformance ARCH=x86_64|arm64 conformance
#   make -C tests/conformance ARCH=x86_64|arm64 fuzz SEED=1 COUNT=2000
#   make -C tests/conformance ARCH=x86_64|arm64 workload PROFILE=aaa SEED=1 SEC=30

KERNEL_ROOT ?= $(abspath $(CURDIR)/../..)
ARCH ?= x86_64
BUILD_DIR := $(KERNEL_ROOT)/build/conformance/$(ARCH)
SEED ?= 1
COUNT ?= 2000
BATCH ?= 0
TRACE ?= 0
FUZZ_MAX_SEC ?= 120

RT_SRCS := rt.c
RT_HDRS := rt.h
CONF_SRCS := conformance.c cases_fs.c cases_pseudo.c cases_proc.c cases_mm.c cases_map.c cases_sock.c cases_procfs.c cases_poll.c cases_smp.c cases_timers.c cases_notify.c cases_copy.c cases_ipc.c cases_ptrace.c cases_seccomp.c cases_numa.c cases_drm.c cases_sound.c cases_pci.c cases_proc_abi.c cases_cgroup.c cases_xattr.c cases_inet6.c cases_ns.c cases_pidfd.c cases_mqueue.c cases_virtio.c cases_cap.c cases_netns.c cases_x86_seg.c cases_x86_ia32.c cases_x86_debug.c cases_sched.c cases_userns.c cases_restart.c cases_openat2.c cases_vfat.c
RED_DIR := $(KERNEL_ROOT)/tests/selftests/kernel
# The green ABI groups of suite.h, in the same runner.
ABI_GROUPS := $(shell sed -n 's/^\#include "linux_abi_\([a-z0-9_]*\)\.h"/\1/p' suite.h)
CONF_SRCS += $(ABI_GROUPS:%=$(RED_DIR)/linux_abi_%.c)
CONF_HDRS := conf.h suite.h cases.h $(ABI_GROUPS:%=$(RED_DIR)/linux_abi_%.h) $(RT_HDRS)
CONF_BIN := $(BUILD_DIR)/conformance
FUZZ_BIN := $(BUILD_DIR)/fuzz-s$(SEED)-n$(COUNT)-b$(BATCH)-t$(TRACE)
SEC ?= 30
# A workload profile is a file: wl_<profile>.c (workload.h).
PROFILE ?= aaa
WL_BIN := $(BUILD_DIR)/workload-$(PROFILE)-s$(SEED)-t$(SEC)

X86_CC ?= gcc
X86_MUSL_LIB ?= /usr/lib/x86_64-linux-musl
include $(KERNEL_ROOT)/scripts/make/worktree.mk
ARM64_MUSL_CC := $(IR0_TOOLCHAIN_DIR)/aarch64-linux-musl/bin/aarch64-linux-musl-gcc
ARM64_MUSL_CC_ALT := $(IR0_TOOLCHAIN_DIR)/aarch64-linux-musl-cross/bin/aarch64-linux-musl-gcc
ARM64_CC ?= $(shell \
	if test -x "$(ARM64_MUSL_CC)"; then echo "$(ARM64_MUSL_CC)"; \
	elif test -x "$(ARM64_MUSL_CC_ALT)"; then echo "$(ARM64_MUSL_CC_ALT)"; \
	else command -v aarch64-linux-musl-gcc 2>/dev/null; fi)

# The runner is linked above the low window the mm_low_* cases map
# (0x600000-0x800000, see cases_mm.c): however much it grows, it never
# lands on the addresses those cases expect to be free.
CONF_LINK := -Wl,-Ttext-segment=0x1000000

# <sound/asound.h>, which musl has not, and the headers that it includes.
UAPI_ARCH := $(KERNEL_ROOT)/arch/$(if $(filter arm64,$(ARCH)),arm64,x86-64)/include/uapi
COMMON_CFLAGS := -std=gnu11 -Wall -Wextra -Werror -Wno-unused-parameter \
	-Wno-unused-but-set-variable \
	-fno-stack-protector -fno-builtin -fno-asynchronous-unwind-tables \
	-D_GNU_SOURCE -I$(CURDIR) \
	-idirafter $(KERNEL_ROOT)/includes/uapi -idirafter $(UAPI_ARCH)

ifeq ($(ARCH),arm64)
CC := $(ARM64_CC)
# The toolchain's musl, linked statically, as x86 links its musl.
CFLAGS := $(COMMON_CFLAGS) -static -fno-pie -no-pie -Os
LDLIBS := -lgcc
else
CC := $(X86_CC)
CFLAGS := $(COMMON_CFLAGS) -static -fno-pie -no-pie -Os \
	-nostdinc -isystem /usr/include/x86_64-linux-musl
# Programs without a C library that cases_x86_ia32.c holds as bytes.
CONF_PROGS := $(addprefix $(BUILD_DIR)/x86-,regs64 ia32 ia32sig ia32thr ia32time ia32net ia32ipc ia32misc ia32dbg ia32dyn ia32interp)
CONF_PROG_DEFS := -DX86_PROG_DIR='"$(BUILD_DIR)/x86-"'
# i386 without its C library: only the compiler's and the kernel's headers.
IA32_CFLAGS := -m32 -march=i686 -std=gnu11 -Wall -Wextra -Os -ffreestanding \
	-nostdinc -isystem $(shell $(CC) -print-file-name=include) \
	-I$(KERNEL_ROOT)/arch/x86-64/include/uapi -I$(KERNEL_ROOT)/includes/uapi \
	-fno-stack-protector -fcf-protection=none \
	-fno-asynchronous-unwind-tables -nostdlib -Wl,--build-id=none \
	-Wl,-z,noexecstack
LDLIBS := $(X86_MUSL_LIB)/crt1.o $(X86_MUSL_LIB)/crti.o \
	-nostdlib -L$(X86_MUSL_LIB) -lc -lgcc $(X86_MUSL_LIB)/crtn.o
endif

FUZZ_DEFS := -DFUZZ_SEED=$(SEED)UL -DFUZZ_COUNT=$(COUNT)L \
	-DFUZZ_BATCH=$(BATCH)L -DFUZZ_TRACE=$(TRACE) -DFUZZ_MAX_SEC=$(FUZZ_MAX_SEC)L

# Red selftests (tests/selftests/kernel/linux_abi_*.c) reuse this runner with
# their own case list: make ARCH=... red RED=linux_abi_fs
RED ?= linux_abi_fs
RED_BIN := $(KERNEL_ROOT)/build/selftests/$(ARCH)/$(RED)

# /sbin/init of the USB HID smoke (tests/smoke/smoke_usb_hid.py).
USB_BIN := $(BUILD_DIR)/usb_input
USB_HOTPLUG_BIN := $(BUILD_DIR)/usb_hotplug
# /sbin/init of the power smoke (tests/smoke/smoke_power.py).
POWER_BIN := $(BUILD_DIR)/power
# /sbin/init of the sound smoke (tests/smoke/smoke_sound.py).
SOUND_TONE_BIN := $(BUILD_DIR)/sound_tone

.PHONY: all conformance fuzz workload usb-input usb-hotplug power sound-tone red print-fuzz-bin clean

all: conformance fuzz

$(BUILD_DIR):
	@mkdir -p $@

define need_cc
	@if [ -z "$(CC)" ]; then \
		echo "tests/conformance: missing compiler for ARCH=$(ARCH)" \
			"(run scripts/setup_musl_aarch64.sh for arm64)" >&2; \
		exit 1; \
	fi
endef

conformance: $(CONF_BIN)

# The file-system cases alone (fs_* of suite.h): what a different root file
# system changes (ir0-conformance-x86-minix-root).
CONF_FS_LIST := $(BUILD_DIR)/fs_cases.h
# Two gates that run at once may both build a binary, and one copies it to its
# disk while the other links: each links its own ($$PPID, its make) and puts it
# in place whole.
install_static = @file $(1).$$PPID | grep -qi 'statically linked' && mv -f $(1).$$PPID $(1)

CONF_FS_BIN := $(BUILD_DIR)/conformance-fs

conformance-fs: $(CONF_FS_BIN)

$(CONF_FS_LIST): suite.h cases.h $(RED_DIR)/linux_abi_fs.h Makefile | $(BUILD_DIR)
	@cat cases.h $(ABI_GROUPS:%=$(RED_DIR)/linux_abi_%.h) | grep '^CONF_CASE(fs_' > $@.$$PPID
	@mv -f $@.$$PPID $@

$(BUILD_DIR)/x86-regs64: x86/regs64.S Makefile | $(BUILD_DIR)
	@$(CC) -nostdlib -static -no-pie -o $@.$$PPID $<
	$(call install_static,$@)

$(addprefix $(BUILD_DIR)/x86-,ia32 ia32sig ia32thr ia32time ia32net ia32ipc ia32misc ia32dbg): $(BUILD_DIR)/x86-%: x86/%.c x86/ia32.h Makefile | $(BUILD_DIR)
	@$(CC) $(IA32_CFLAGS) -fno-pic -no-pie -static -o $@.$$PPID $<
	$(call install_static,$@)

$(BUILD_DIR)/x86-ia32dyn: x86/ia32dyn.c Makefile | $(BUILD_DIR)
	@$(CC) $(IA32_CFLAGS) -fpie -pie -Wl,-dynamic-linker,ia32interp \
		-o $@.$$PPID $<
	@mv -f $@.$$PPID $@

$(BUILD_DIR)/x86-ia32interp: x86/ia32dyn.c Makefile | $(BUILD_DIR)
	@$(CC) $(IA32_CFLAGS) -fpic -shared -Wl,-e,_start -o $@.$$PPID $<
	@mv -f $@.$$PPID $@

$(CONF_FS_BIN): $(CONF_PROGS) $(CONF_FS_LIST) $(CONF_SRCS) $(RT_SRCS) $(CONF_HDRS) Makefile | $(BUILD_DIR)
	$(need_cc)
	@echo "  CC      $(ARCH) conformance (fs cases)"
	@$(CC) $(CFLAGS) $(CONF_LINK) -I$(RED_DIR) -I$(BUILD_DIR) $(CONF_PROG_DEFS) -DCONF_CASE_LIST='"fs_cases.h"' -o $@.$$PPID \
		$(CONF_SRCS) $(RT_SRCS) $(LDLIBS)
	$(call install_static,$@)

$(CONF_BIN): $(CONF_PROGS) $(CONF_SRCS) $(RT_SRCS) $(CONF_HDRS) Makefile | $(BUILD_DIR)
	$(need_cc)
	@echo "  CC      $(ARCH) conformance"
	@$(CC) $(CFLAGS) $(CONF_LINK) -I$(RED_DIR) $(CONF_PROG_DEFS) -o $@.$$PPID $(CONF_SRCS) $(RT_SRCS) $(LDLIBS)
	$(call install_static,$@)

fuzz: $(FUZZ_BIN)

print-fuzz-bin:
	@echo $(FUZZ_BIN)

$(FUZZ_BIN): fuzz.c $(RT_SRCS) $(RT_HDRS) Makefile | $(BUILD_DIR)
	$(need_cc)
	@echo "  CC      $(ARCH) fuzz seed=$(SEED) count=$(COUNT)"
	@$(CC) $(CFLAGS) $(FUZZ_DEFS) -o $@ fuzz.c $(RT_SRCS) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'

workload: $(WL_BIN)

$(WL_BIN): workload.c wl_$(PROFILE).c workload.h $(RT_SRCS) $(RT_HDRS) \
		Makefile | $(BUILD_DIR)
	$(need_cc)
	@echo "  CC      $(ARCH) workload $(PROFILE) seed=$(SEED) sec=$(SEC)"
	@$(CC) $(CFLAGS) -DWL_SEED=$(SEED)UL -DWL_SEC=$(SEC)L -o $@ workload.c \
		wl_$(PROFILE).c $(RT_SRCS) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'

usb-input: $(USB_BIN)

$(USB_BIN): usb_input.c $(RT_SRCS) $(RT_HDRS) Makefile | $(BUILD_DIR)
	$(need_cc)
	@echo "  CC      $(ARCH) usb_input"
	@$(CC) $(CFLAGS) -o $@ usb_input.c $(RT_SRCS) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'

power: $(POWER_BIN)

$(POWER_BIN): power.c $(RT_SRCS) $(RT_HDRS) Makefile | $(BUILD_DIR)
	$(need_cc)
	@echo "  CC      $(ARCH) power"
	@$(CC) $(CFLAGS) -o $@ power.c $(RT_SRCS) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'

sound-tone: $(SOUND_TONE_BIN)

$(SOUND_TONE_BIN): sound_tone.c $(RT_SRCS) $(RT_HDRS) Makefile | $(BUILD_DIR)
	$(need_cc)
	@echo "  CC      $(ARCH) sound_tone"
	@$(CC) $(CFLAGS) -o $@ sound_tone.c $(RT_SRCS) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'

usb-hotplug: $(USB_HOTPLUG_BIN)

$(USB_HOTPLUG_BIN): usb_hotplug.c $(RT_SRCS) $(RT_HDRS) Makefile | $(BUILD_DIR)
	$(need_cc)
	@echo "  CC      $(ARCH) usb_hotplug"
	@$(CC) $(CFLAGS) -o $@ usb_hotplug.c $(RT_SRCS) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'

red: $(RED_BIN)

$(RED_BIN): $(RED_DIR)/$(RED).c $(RED_DIR)/$(RED).h conformance.c $(RT_SRCS) \
		conf.h $(RT_HDRS) Makefile
	$(need_cc)
	@mkdir -p $(dir $@)
	@echo "  CC      $(ARCH) red selftest $(RED)"
	@$(CC) $(CFLAGS) -I$(RED_DIR) -DCONF_CASE_LIST='"$(RED).h"' -o $@ \
		conformance.c $(RED_DIR)/$(RED).c $(RT_SRCS) $(LDLIBS)
	@file $@ | grep -qi 'statically linked'

clean:
	@rm -rf $(BUILD_DIR)
