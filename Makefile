# IR0 KERNEL MAKEFILE — MULTI-ARCH SCAFFOLD (x86-64 + ARM64)
#
# Sacred entry point for all developers (including the maintainer).
# Keep this file as an index: aliases, help, wiring, and explicit includes.
# Product/profile recipes and one-shot agent dumps do NOT belong here —
# put them under scripts/make/<domain>.mk and wire with an explicit -include.
#

KERNEL_ROOT := $(CURDIR)

# The default IR0 session uses the reproducible graphical ISD userspace.  Keep
# the profile overridable for serial/minimal bring-up, but do not silently
# fall back to an unrelated stale disk when `make run` is used from this tree.
IR0_ISD_ROOT ?= $(KERNEL_ROOT)/../ISD
IR0_ISD_PROFILE ?= custom
IR0_ISD_CONFIG ?= $(IR0_ISD_ROOT)/.isdconfig.d/development-openrc

# `make help` is the default goal; the build entry point is `make ir0`.
# Every rule this tree uses is explicit. Clearing the built-in suffix list stops
# make from searching it for the thousands of prerequisites recorded in the
# generated .d files, which costs more than parsing this Makefile. The setting
# is local to this process: recursive makes re-initialise their own list.
.SUFFIXES:
.DEFAULT_GOAL := help

# Default architecture (resolved after .config load)
ARCH ?=

# Positional modifiers: `make ir0 arm64`, `make run rpi4 console`, ...
# They are parsed here and are also declared as no-op goals at the bottom so
# make accepts them without turning them into build prerequisites.
IR0_ARCH_GOALS := x86-64 x86_64 amd64 arm64 aarch64
IR0_BOARD_GOALS := qemu-virt rpi3 rpi4 rpi5
IR0_RUN_MODES := gui console debug fullscreen gdb
# `make ir0 x86-64` builds an SMP kernel; `make ir0 x86-64 up` a UP one.
IR0_CPU_GOALS := smp up

IR0_GOAL_ARCH := $(firstword $(filter $(IR0_ARCH_GOALS),$(MAKECMDGOALS)))
IR0_GOAL_BOARD := $(firstword $(filter $(IR0_BOARD_GOALS),$(MAKECMDGOALS)))
IR0_RUN_MODE := $(firstword $(filter $(IR0_RUN_MODES),$(MAKECMDGOALS)))
IR0_GOAL_CPU := $(firstword $(filter $(IR0_CPU_GOALS),$(MAKECMDGOALS)))
# `make ir0 hosted` builds IR0 as a program of this machine; `make run`
# (or `make run hosted`) then runs it instead of booting QEMU.
IR0_GOAL_HOSTED := $(and $(filter hosted,$(MAKECMDGOALS)),$(filter ir0 run,$(MAKECMDGOALS)))
# Building any ARM64 goal needs scripts/make/arm64.mk (.config may still default
# CONFIG_ARCH_X86_64=y — without forcing ARCH=arm64, arm64-* prerequisites are
# undefined and fail opaquely).
IR0_GOAL_ARM64_PRODUCT := $(firstword $(filter \
	kernel-arm64% smoke-arm64% arm64-% ir0-selftest%-arm64 \
	ir0-conformance-arm64 ir0-fuzz-arm64,$(MAKECMDGOALS)))

IR0_ARM64_PRODUCT ?= n

# Product-only ARM64 smokes force ARCH=arm64 (IR0_ARM64_PRODUCT is implied for all arm64 builds).
ifneq ($(filter kernel-arm64-product.bin kernel-arm64-product smoke-arm64-product%,$(MAKECMDGOALS)),)
override ARCH := arm64
endif

ifneq ($(IR0_GOAL_ARCH),)
override ARCH := $(IR0_GOAL_ARCH)
endif
ifneq ($(IR0_GOAL_BOARD),)
override BOARD := $(IR0_GOAL_BOARD)
endif
ifneq ($(IR0_GOAL_ARM64_PRODUCT),)
override ARCH := arm64
endif

CFLAGS_TARGET := -DIR0_DESKTOP


IR0_VERSION_MAJOR := 0
IR0_VERSION_MINOR := 0
IR0_VERSION_PATCH := 1
IR0_VERSION_SUFFIX :=
IR0_VERSION_STRING := $(IR0_VERSION_MAJOR).$(IR0_VERSION_MINOR).$(IR0_VERSION_PATCH)$(IR0_VERSION_SUFFIX)

# Build information is lazy and memoized: help, graph queries and unrelated
# tooling must not fork date/whoami/hostname or mutate the build stamp.
# The first consumer replaces this recursive variable with the computed value.
IR0_BUILD_META = $(eval IR0_BUILD_META := $(shell \
	stamp='$(IR0_VERSION_STRING)'; \
	old=$$(cat .build_number_version 2>/dev/null || true); \
	if [ "$$old" != "$$stamp" ]; then \
		echo 1 > .build_number; \
		printf '%s\n' "$$stamp" > .build_number_version; \
	fi; \
	printf '%s %s %s %s\n' \
		"$$(LC_TIME=C date +'%b %d %Y %H:%M:%S')" \
		"$$(whoami 2>/dev/null || echo unknown)" \
		"$$(hostname 2>/dev/null || echo localhost)" \
		"$$(cat .build_number 2>/dev/null || echo 1)"))$(IR0_BUILD_META)
IR0_BUILD_DATE = $(wordlist 1,3,$(IR0_BUILD_META))
IR0_BUILD_TIME = $(word 4,$(IR0_BUILD_META))
IR0_BUILD_USER = $(word 5,$(IR0_BUILD_META))
IR0_BUILD_HOST = $(word 6,$(IR0_BUILD_META))
# Build number - auto-increment on each kernel link (local to this workspace).
IR0_BUILD_NUMBER = $(word 7,$(IR0_BUILD_META))
# Compiler banner follows the same lazy memoization rule.
IR0_BUILD_CC = $(eval IR0_BUILD_CC := $(shell { $(CC) --version 2>/dev/null || echo "gcc unknown"; } | \
	{ read -r name ver patch rest || true; \
		printf '%s %s%s\n' "$$name" "$$ver" "$${patch:+ $$patch}"; }))$(IR0_BUILD_CC)
# Increment build number for next build (only if building kernel target)
-include .build_number_inc

# Kbuild model: .config is the only source of CONFIG_* defaults. A tree
# without one builds setup/defconfig, the way Linux syncconfig falls back to
# the arch defconfig. C code sees CONFIG_* only through the force-included
# config.h (autoconf.h); the Makefile reads .config solely to pick objects.
# Config and clean goals do not need a .config.
IR0_NO_DOTCONFIG_GOALS := clean menuconfig defconfig sync-menuconfig \
	sync-menuconfig-defconfig sync-menuconfig-check help
ifeq ($(wildcard $(KERNEL_ROOT)/.config),)
ifeq ($(MAKECMDGOALS),)
IR0_NEED_DOTCONFIG := 1
else ifneq ($(filter-out $(IR0_NO_DOTCONFIG_GOALS),$(MAKECMDGOALS)),)
IR0_NEED_DOTCONFIG := 1
endif
ifeq ($(IR0_NEED_DOTCONFIG),1)
$(info   CONFIG  no .config: using setup/defconfig)
$(shell cp $(KERNEL_ROOT)/setup/defconfig $(KERNEL_ROOT)/.config && \
	python3 $(KERNEL_ROOT)/scripts/kconfig/menuconfig.py --sync >/dev/null)
endif
endif

-include .config

# `make ir0` writes the CPU mode of its word (smp unless `up`) into .config,
# the only source of CONFIG_*, before anything is compiled.
ifneq ($(filter ir0,$(MAKECMDGOALS)),)
IR0_WANT_SMP := $(if $(filter up,$(IR0_GOAL_CPU)),n,y)
ifneq ($(CONFIG_SMP),$(IR0_WANT_SMP))
$(info   CONFIG  SMP=$(IR0_WANT_SMP))
$(shell python3 $(KERNEL_ROOT)/scripts/kconfig/menuconfig.py --set SMP=$(IR0_WANT_SMP) >/dev/null)
-include .config
endif
endif

# Goals that compile or link need a complete .config. One written before an
# option existed is merged with the Kconfig defaults (Linux olddefconfig), the
# way a missing .config falls back to setup/defconfig above.
IR0_BUILD_GOALS := $(if $(MAKECMDGOALS),$(filter-out $(IR0_NO_DOTCONFIG_GOALS),$(MAKECMDGOALS)),all)
ifneq ($(wildcard $(KERNEL_ROOT)/.config),)
ifneq ($(IR0_BUILD_GOALS),)
IR0_CONFIG_MISSING := $(shell awk -f $(KERNEL_ROOT)/scripts/kconfig/missing.awk \
	$(KERNEL_ROOT)/setup/Kconfig $(KERNEL_ROOT)/.config)
ifneq ($(IR0_CONFIG_MISSING),)
$(info   CONFIG  .config lacks $(IR0_CONFIG_MISSING): merging Kconfig defaults)
$(shell python3 $(KERNEL_ROOT)/scripts/kconfig/menuconfig.py --sync >/dev/null)
-include .config
endif
endif
endif

CONFIG_ENABLE_USB_HOST ?= n

# Tooling defaults from menuconfig (.config)
CONFIG_TOOL_AUTO_RUN_DEPTEST ?= n
CONFIG_TOOL_DEFAULT_DISK_FS ?= 0
CONFIG_TOOL_DEFAULT_DISK_SIZE_MB ?= 200
CONFIG_TOOL_UNIBUILD_DEFAULT_FILES ?=
CONFIG_TOOL_UNIBUILD_EXCLUDE_FILE ?=
CONFIG_ARCH_X86_64 ?= y
CONFIG_ARCH_ARM64 ?= n

ifeq ($(ARCH),)
ifeq ($(CONFIG_ARCH_ARM64),y)
ARCH := arm64
else
ARCH := x86-64
endif
endif

ifdef arch
ARCH := $(arch)
endif

# Accept userspace-style triples so a sibling `ARCH=x86_64` env/MAKEFLAGS
# does not break make (command-line ARCH requires override).
ifeq ($(ARCH),x86_64)
override ARCH := x86-64
endif
ifeq ($(ARCH),amd64)
override ARCH := x86-64
endif
ifeq ($(ARCH),aarch64)
override ARCH := arm64
endif

# BOARD only exists for ARM64. Keep qemu-virt as the default so
# `make ir0 arm64` and `make run arm64` agree without extra flags.
ifeq ($(ARCH),arm64)
BOARD ?= qemu-virt
else
BOARD :=
endif

# ARM64: always use the portable product kernel link (same as kernel-arm64-product.bin).
# The legacy freestanding early image path is retired.
ifeq ($(ARCH),arm64)
override IR0_ARM64_PRODUCT := y
endif

# Hardware backend object selection. Test-only KTM mocks replace the
# production facade implementation at link time; product defconfigs keep every
# KTM_*_MOCK option disabled. `scripts/architecture_guard.py` rejects a mock
# enabled without CONFIG_KTM.
CONSOLE_BACKEND_OBJ := drivers/tty/console_backend.o
MM_PORT_OBJ := mm/alloc/mm_port.o
FB_DRIVERS_OBJ := drivers/video/fb_drivers.o
AUDIO_BACKEND_OBJ := drivers/sound/audio.o

ifeq ($(CONFIG_KTM),y)
ifeq ($(CONFIG_KTM_CONSOLE_MOCK),y)
CONSOLE_BACKEND_OBJ := ktm/mocks/console/ktm_console_mock.o
endif
ifeq ($(CONFIG_KTM_MM_PORT_MOCK),y)
MM_PORT_OBJ := ktm/mocks/mm/ktm_mm_port_mock.o
endif
ifeq ($(CONFIG_KTM_VIDEO_MOCK),y)
FB_DRIVERS_OBJ := ktm/mocks/video/ktm_video_mock.o
endif
ifeq ($(CONFIG_KTM_AUDIO_MOCK),y)
AUDIO_BACKEND_OBJ := ktm/mocks/audio/ktm_audio_mock.o
endif
endif

ifeq ($(CONFIG_TOOL_DEFAULT_DISK_FS),1)
TOOL_DEFAULT_DISK_FS_NAME := fat32
else ifeq ($(CONFIG_TOOL_DEFAULT_DISK_FS),2)
TOOL_DEFAULT_DISK_FS_NAME := ext4
else ifeq ($(CONFIG_TOOL_DEFAULT_DISK_FS),3)
TOOL_DEFAULT_DISK_FS_NAME := minix
else
TOOL_DEFAULT_DISK_FS_NAME := ext2
endif

# COMPILER CONFIGURATION (x86-64)

# Build tools
CC = gcc
LD = ld
ASM = nasm
NASM = nasm
QEMU = qemu-system-x86_64
PYTHON = python3
CROSS_COMPILE_ARM64 ?= aarch64-linux-gnu-

ifeq ($(ARCH),arm64)
CC = $(CROSS_COMPILE_ARM64)gcc
LD = $(CROSS_COMPILE_ARM64)ld
endif

# Flags
CFLAGS = -ffreestanding -nostdlib -g -Wall -Wextra -fno-stack-protector -fno-builtin
# Optimization. Without an explicit -O, GCC builds the kernel at -O0.
# The -fno-strict-* flags are required, not cosmetic: kernel code casts
# between unrelated struct types (fd payloads, VMA/file backends) and relies
# on unsigned wrap-around in size/bounds arithmetic, both of which -O2 is
# otherwise allowed to exploit. Keep frame pointers so panic dumps stay useful.
KERNEL_OPT ?= -O2
CFLAGS += $(KERNEL_OPT) -fno-strict-aliasing -fno-strict-overflow -fno-omit-frame-pointer
# Never build the kernel as PIE/PIC. With PIE, GCC keeps a PC base in %rbx and
# emits call*(%rbx+rel). A clobbered %rbx (context switch / interrupt) jumps into
# .bss — observed as #UD/#GP at current_process / fork_restore_audit (desk X).
CFLAGS += -fno-pie -fno-pic
ifeq ($(ARCH),arm64)
CFLAGS += -mgeneral-regs-only
else
CFLAGS += -m64 -mcmodel=kernel -mno-red-zone -mno-mmx -mno-sse -mno-sse2
# IR0 does not turn CET on: no ENDBR64, and no NOTRACK jumps. That prefix is
# the DS override too, and QEMU's TCG adds to them the base of the DS a
# program loaded, which a CPU ignores in 64-bit code.
CFLAGS += -fcf-protection=none
endif
NASMFLAGS = -f elf64 -I$(CURDIR)/

# Directories
BUILD_DIR = build
ISO_DIR = iso

# Targets
ifeq ($(ARCH),arm64)
DEFAULT_BUILD_TARGET := kernel-arm64.bin
else
DEFAULT_BUILD_TARGET := kernel-x64.iso
endif

# Portable host helpers (HOST_TMP) must load before any recipe fragment that
# expands them.
-include scripts/make/host-portable.mk

# ARM64: board selection, QEMU smokes and hello blob helpers. Parse only for
# ARCH=arm64 so x86 builds never pay for it.
ifeq ($(ARCH),arm64)
ARM64_BOARD := $(BOARD)
-include scripts/make/arm64.mk
# Board macros (qemu-virt vs rpi*) — required by portable sources such as
# arch/arm64/sources/boot_info.c for DTB fallbacks.
CFLAGS += $(ARM64_BOARD_CFLAGS)
endif

all: $(DEFAULT_BUILD_TARGET)

# Public userspace ABI export (Linux `make headers_install` equivalent).
# Only the uapi trees leave the kernel: includes/uapi (ISA-neutral) and
# arch/$(ARCH)/include/uapi (asm/ of the selected ISA, e.g.
# `make headers_install arm64`).  A userspace package that needs a private
# kernel header is a broken boundary, not a missing include path.
UAPI_DIRS = $(KERNEL_ROOT)/includes/uapi $(KERNEL_ROOT)/arch/$(ARCH)/include/uapi
# Default: staged under build/ (ignored) so the repo root is not littered with
# usr/include. Override with DESTDIR=/ for a FHS-style system install.
DESTDIR ?= $(KERNEL_ROOT)/build/uapi-install

headers_install:
	@mkdir -p $(DESTDIR)/usr/include
	@for d in $(UAPI_DIRS); do cp -a $$d/. $(DESTDIR)/usr/include/ || exit 1; done
	@echo "✓ headers_install ARCH=$(ARCH) → $(DESTDIR)/usr/include ($$(find $(UAPI_DIRS) -name '*.h' | wc -l) headers)"

# Compile every exported header for every ISA against the installed tree
# only, and check asm/unistd.h against the syscall decoder (part of test-fast).
uapi-check:
	@python3 $(KERNEL_ROOT)/scripts/uapi_check.py

# Stable IR0↔ISD bridge.  ISD resolves these paths instead of guessing layout
# inside this tree; keep the names synchronized with IR0_ISD_INTERFACE.
ir0-minix-inject-path:
	@printf '%s\n' "$(KERNEL_ROOT)/scripts/inject_init_minix.py"

ir0-verify-minix-path:
	@printf '%s\n' "$(KERNEL_ROOT)/scripts/verify_minix_rootfs.py"

# Standalone filesystem-verification entry points for automation. The image
# says what it is; IR0_ROOTFS_FORMAT asks that it be that one.
IR0_ROOTFS_DISK ?=
IR0_ROOTFS_PATHS ?= sbin/init bin/busybox etc/passwd var/lib/ir0
IR0_ROOTFS_FORMAT ?=

verify-ext2-rootfs:
	@test -n "$(IR0_ROOTFS_DISK)" || { echo "usage: make verify-ext2-rootfs IR0_ROOTFS_DISK=IMAGE.ext2 [IR0_ROOTFS_PATHS='…']" >&2; exit 2; }
	@$(KERNEL_ROOT)/scripts/verify_ext2_rootfs.sh "$(IR0_ROOTFS_DISK)" $(IR0_ROOTFS_PATHS)

verify-rootfs:
	@test -n "$(IR0_ROOTFS_DISK)" || { echo "usage: make verify-rootfs IR0_ROOTFS_DISK=IMAGE [IR0_ROOTFS_FORMAT=ext2|minix] [IR0_ROOTFS_PATHS='…']" >&2; exit 2; }
	@python3 "$(KERNEL_ROOT)/scripts/rootfs/image.py" --verify $(if $(IR0_ROOTFS_FORMAT),--fs "$(IR0_ROOTFS_FORMAT)") "$(IR0_ROOTFS_DISK)" $(IR0_ROOTFS_PATHS)

menuconfig:
	@python3 $(KERNEL_ROOT)/scripts/kconfig/menuconfig.py $(if $(MENUCONFIG_LANG),--lang $(MENUCONFIG_LANG),)

defconfig:
	@cp $(KERNEL_ROOT)/setup/defconfig $(KERNEL_ROOT)/.config
	@python3 $(KERNEL_ROOT)/scripts/kconfig/menuconfig.py --sync
	@echo "✓ Default configuration written to .config"
	@echo "  Run 'make menuconfig' to customize, or 'make ir0' to build."

# Merge new Kconfig symbols into .config; keeps your explicit choices.
sync-menuconfig:
	@python3 $(KERNEL_ROOT)/scripts/kconfig/menuconfig.py --sync-capabilities
	@echo "✓ sync-menuconfig OK"

# Maintainer: refresh setup/defconfig after adding options to setup/Kconfig.
sync-menuconfig-defconfig:
	@python3 $(KERNEL_ROOT)/scripts/kconfig/menuconfig.py --sync-capabilities --defconfig-only
	@echo "✓ sync-menuconfig-defconfig OK"

# Preview what sync would change (exit 1 if drift detected).
sync-menuconfig-check:
	@python3 $(KERNEL_ROOT)/scripts/kconfig/menuconfig.py --sync-capabilities --dry-run

# Fail when setup/defconfig or setup/configs/*.defconfig drifted from
# setup/Kconfig (part of test-fast). Fix: make sync-menuconfig-defconfig.
sync-menuconfig-defconfig-check:
	@python3 $(KERNEL_ROOT)/scripts/kconfig/menuconfig.py --sync-capabilities --defconfig-only --dry-run || \
		{ echo "✗ defconfig drift: run 'make sync-menuconfig-defconfig' and commit setup/" >&2; exit 1; }

CFLAGS += $(CFLAGS_TARGET)

# Include paths. The kernel asm headers come before the exported UAPI asm
# tree so a Linux sigcontext.h does not hide IR0's.
CFLAGS += -I$(KERNEL_ROOT)
CFLAGS += -I$(KERNEL_ROOT)/includes
ifeq ($(ARCH),x86-64)
CFLAGS += -I$(KERNEL_ROOT)/arch/x86-64/include
else ifeq ($(ARCH),arm64)
CFLAGS += -I$(KERNEL_ROOT)/arch/arm64/include
CFLAGS += -I$(KERNEL_ROOT)/arch/arm64/sources
endif
# Public userspace ABI (exported by `make headers_install`).
CFLAGS += -I$(KERNEL_ROOT)/includes/uapi
CFLAGS += -I$(KERNEL_ROOT)/arch/$(ARCH)/include/uapi
CFLAGS += -I$(KERNEL_ROOT)/ktm/include
CFLAGS += -I$(KERNEL_ROOT)/includes/ir0
CFLAGS += -I$(KERNEL_ROOT)/mm
CFLAGS += -I$(KERNEL_ROOT)/arch/common
CFLAGS += -I$(KERNEL_ROOT)/arch/arm64
CFLAGS += -I$(KERNEL_ROOT)/kernel
CFLAGS += -I$(KERNEL_ROOT)/sched
CFLAGS += -I$(KERNEL_ROOT)/drivers
CFLAGS += -I$(KERNEL_ROOT)/fs
CFLAGS += -I$(KERNEL_ROOT)/net
CFLAGS += -MMD -MP

IR0_DEBUG_PMM ?= 0
IR0_DEBUG_WAIT ?= 0
IR0_DEBUG_PROC ?= 0
CFLAGS += -DIR0_DEBUG_PMM=$(IR0_DEBUG_PMM) -DIR0_DEBUG_WAIT=$(IR0_DEBUG_WAIT) -DIR0_DEBUG_PROC=$(IR0_DEBUG_PROC)

# C++ compile flags (freestanding kernel); matches %.o: %.cpp rule
ifeq ($(ARCH),arm64)
CXX_KERNEL_FLAGS = -ffreestanding -fno-exceptions -fno-rtti -fno-threadsafe-statics \
	-nostdlib -g -Wall -Wextra -fno-stack-protector -fno-builtin
else
CXX_KERNEL_FLAGS = -m64 -ffreestanding -fno-exceptions -fno-rtti -fno-threadsafe-statics \
	-mcmodel=kernel -mno-red-zone -mno-mmx -mno-sse -mno-sse2 \
	-nostdlib -g -Wall -Wextra -fno-stack-protector -fno-builtin
endif
CXXFLAGS_COMPILE = $(CXX_KERNEL_FLAGS) $(CFLAGS)

# Assembler and linker flags (-I for asm_offsets.inc)
ASMFLAGS = -f elf64 -I$(CURDIR)/
LDFLAGS = -m elf_x86_64 -T arch/x86-64/linker.ld -Map=kernel-x64.map

ifeq ($(ARCH),arm64)
ASMFLAGS = -f elf64 -I$(CURDIR)/
LDFLAGS = -m aarch64elf -T arch/arm64/linker.ld -Map=kernel-arm64.map
endif

# kernel-arm64-product links via the compiler driver so libgcc resolves __sync_* on AArch64.
KERNEL_ARM64_PRODUCT_LINK_CMD := $(CC)
KERNEL_ARM64_PRODUCT_LINK_FLAGS := -nostdlib -static \
	-Wl,-T,$(KERNEL_ROOT)/arch/arm64/linker.ld \
	-Wl,-Map,$(KERNEL_ROOT)/kernel-arm64.map


# QEMU / runtime
#
# `make run` delegates every flag to scripts/run_qemu.sh so the launcher can be
# used from any shell and never builds or touches ISD. Only the test runner
# needs the raw binary name here.
QEMU_64_CMD ?= qemu-system-x86_64
# QEMU CPUs for the kernel-tests and conformance guests (-smp): the suite
# runs on several CPUs (CONFIG_SMP=y is the default).
QEMU_SMP ?= 4
# QEMU -cpu model of the x86 conformance guest; empty: QEMU's default.
# QEMU_CPU=max puts the newest CPU features in front of the kernel.
QEMU_CPU ?=

SMOKE_QEMU_RUN ?= bash tests/tools/smoke_qemu_run.sh
IR0_DISK ?= disk.img

# KERNEL OBJECTS 

KERNEL_OBJS = \
	kernel/main.o \
	kernel/boot/boot_init.o \
	kernel/boot/boot_firmware_sysfs.o \
	kernel/boot/boot_params.o \
	kernel/boot/init_handoff.o \
    kernel/boot/cmdline.o \
    kernel/boot/rootfs_base.o \
    kernel/locking/spinlock.o \
    kernel/locking/mutex.o \
    kernel/locking/rwsem.o \
    kernel/locking/completion.o \
    kernel/rcu/update.o \
    kernel/process/registry.o \
    kernel/process/pid_namespace.o \
    kernel/process/pidfd.o \
	kernel/process/registry_lock.o \
    kernel/process/limits.o \
    kernel/process/core.o \
    ktm/sched_trace.o \
    kernel/process/create.o \
    kernel/process/domains.o \
    mm/mm_struct.o \
    mm/brk.o \
    mm/mmap.o \
    mm/map_sys.o \
    mm/madvise.o \
    mm/mempolicy.o \
    mm/mincore.o \
    mm/vmstat.o \
    mm/vmalloc.o \
    mm/mlock.o \
    mm/filemap/filemap.o \
    mm/va_search.o \
    fs/files_struct.o \
    fs/fs_struct.o \
    kernel/process/fork.o \
    fs/exec.o \
    kernel/process/lifecycle.o \
    kernel/process/parent.o \
    kernel/process/resources.o \
    kernel/process/exit_bind.o \
    fs/file_table.o \
    fs/pipe_file.o \
    fs/nsfs.o \
    fs/vfs_fops.o \
    kernel/process/exit.o \
    kernel/process/lifetime.o \
    kernel/process/wait.o \
    kernel/process/ptrace.o \
    kernel/process/regset.o \
    kernel/process/seccomp.o \
    kernel/process/seccomp_notify.o \
    kernel/process/usage.o \
    kernel/process/wait_audit.o \
    kernel/process/wait_state.o \
    fs/exec_environ.o \
    fs/fdtable.o \
    mm/process_mm.o \
    kernel/signals/default_action.o \
    fs/exec_vdso.o \
    fs/coredump.o \
    kernel/signals/sigtramp.o \
	kernel/time/clock_wait.o \
	kernel/time/clock_accounting.o \
	kernel/time/clock.o \
	kernel/time/timekeeping.o \
	kernel/time/timer.o \
	kernel/time/time_sys.o \
	kernel/time/time_user.o \
	kernel/time/posix_timers.o \
	smp/cpu_topology.o \
	smp/percpu.o \
	smp/smpboot.o \
	smp/call_function.o \
    kernel/process/credentials.o \
    kernel/process/capability.o \
    kernel/power/power_manag.o \
    kernel/kexec/kexec.o \
    fs/open_sys.o \
    fs/rw_sys.o \
    fs/meta_sys.o \
    fs/dirent_sys.o \
    fs/path_sys.o \
    fs/compat.o \
    mm/mm_sys.o \
    mm/brk_sys.o \
    mm/swap/swap_sys.o \
    kernel/process/syscalls.o \
    fs/io_sys.o \
    fs/epoll_sys.o \
    kernel/entry/syscall_dispatch.o \
    kernel/entry/compat.o \
    kernel/entry/syscall_decode.o \
    ipc/util.o \
    ipc/compat.o \
    ipc/sysv_shm.o \
    ipc/sem.o \
    ipc/msg.o \
    ipc/namespace.o \
    ipc/mqueue.o \
    mm/shmem/pages.o \
    mm/shmem/shmem.o \
    mm/shmem/memfd.o \
    mm/page_tree.o \
    fs/eventfd.o \
    fs/sync_file.o \
    fs/splice.o \
    fs/timerfd.o \
    fs/signalfd.o \
    fs/notify.o \
    drivers/input/evdev.o \
    drivers/input/uinput.o \
    drivers/input/mousedev.o \
    drivers/tty/vt/keyboard.o \
    drivers/tty/vt/kbd_translate.o \
    fs/binfmt_elf.o \
    drivers/core/driver_registry.o \
    drivers/core/resource_registry.o \
    kernel/futex/futex.o \
    kernel/futex/syscalls.o \
    kernel/printk/klog.o \
    kernel/printk/syslog.o \
    kernel/printk/kmsg.o \
    kernel/printk/console.o \
	sched/core.o \
    sched/rt.o \
    sched/idle.o \
    sched/loadavg.o \
    sched/syscalls.o \
    sched/wait.o \
    sched/switch/context_switch.o \
    $(CONSOLE_BACKEND_OBJ)

ifeq ($(CONFIG_KTM),y)
KERNEL_OBJS += \
    ktm/event_ring.o \
    ktm/deferred.o \
    ktm/user_canary.o \
    ktm/stack_watch.o \
    ktm/transport_serial.o \
    ktm/ktm_klog.o \
    ktm/registry.o \
    ktm/snapshot.o \
    ktm/assert.o \
    ktm/checkpoint.o \
    ktm/fault.o \
    ktm/invariant_global.o \
    ktm/scenario.o \
    tests/ktm/scenarios/process_lifecycle.o \
    tests/ktm/scenarios/pipe_lifecycle.o \
    tests/ktm/scenarios/mm_cow_fork.o \
    tests/ktm/scenarios/mm_vma.o \
    tests/ktm/scenarios/mm_page_tables.o \
    tests/ktm/scenarios/mm_steady_state.o \
    tests/ktm/scenarios/vfs_devfs.o \
    tests/ktm/scenarios/shell_redir.o \
    tests/ktm/scenarios/mm_oom_class.o \
    tests/ktm/scenarios/process_wait_drain.o \
    tests/ktm/scenarios/graphics_fb.o \
    tests/ktm/scenarios/input_events0.o \
    tests/ktm/scenarios/vfs_open_flags.o \
    tests/ktm/scenarios/process_reclaim_exit.o \
    tests/ktm/scenarios/process_exec.o \
    tests/ktm/scenarios/process_fork_rollback.o \
    tests/ktm/scenarios/sched_boot_blocks.o \
    tests/ktm/scenarios/ktest_bridge.o \
    ktm/control.o \
    ktm/userdev.o \
    ktm/ktm_flight.o \
    ktm/ktm_panic_class.o \
    ktm/ktm_ctx_snapshot.o
ifeq ($(CONFIG_KTM_PLATFORM_MOCK),y)
KERNEL_OBJS += ktm/mocks/platform/ktm_platform_mock.o
endif
ifeq ($(CONFIG_KTM_BLOCK_FAKE),y)
KERNEL_OBJS += \
    ktm/mocks/block/ktm_block_fake.o \
    tests/ktm/scenarios/block_read_eio.o
endif
endif

# In-kernel test suite: linked only in kernel-x64-test.bin (make tests)
KERNEL_TEST_OBJS = \
	lib/strerror.o \
	tests/ktest/test_runner.o \
	tests/ktest/test_syscall.o \
	tests/ktest/test_procfs.o \
	tests/ktest/test_debug_contracts.o \
	tests/ktest/test_buffer.o \
	tests/ktest/test_vmalloc.o \
	tests/ktest/test_pmm_buddy.o \
	tests/ktest/test_fat16_contracts.o \
	tests/ktest/test_process.o \
	tests/ktest/test_sched.o \
	tests/ktest/test_lifetime.o \
	tests/ktest/test_cred_access.o \
	tests/ktest/test_resource_registry.o \
	tests/ktest/test_allocator.o \
	tests/ktest/test_path.o \
	tests/ktest/test_string.o \
	tests/ktest/test_logging.o \
	tests/ktest/test_mmap_null_placement.o \
	tests/ktest/test_mm_contracts.o \
	tests/ktest/test_signal_segv_deliver.o \
	tests/ktest/test_brk_post_exec.o \
	tests/ktest/test_tty_canon_read.o \
	tests/ktest/test_oom_hook.o \
	tests/ktest/test_reclaim_kstack.o \
	tests/ktest/test_fix_contracts.o \
	tests/ktest/test_swap.o \
	tests/ktest/test_fork_rollback.o \
	tests/ktest/test_lock_order.o \
	tests/ktest/test_smp.o \
	tests/ktest/test_msi.o \
	tests/ktest/test_completion.o \
	tests/ktest/test_rcu.o \
	ktm/ktm_invariant.o \
	ktm/ktm_sched_gate.o


# Scheduler policy: link exactly one policy file (sched/core.h). A new
# policy is one sched-policy-<name> line here plus sched/<name>.c.
# The name comes from one place at build time: an uncommented
# `#define IR0_SCHEDULER "<name>"` in config.h, else CONFIG_SCHEDULER from
# .config (menuconfig; Kconfig holds the default). config.h rewrites the C
# macro CONFIG_SCHEDULER the same way, and every policy file asserts that
# macro names itself (SCHED_POLICY_LINKED), so a mismatch fails the build.
sched-policy-rr := sched/rr.o
sched-policy-prio := sched/prio.o
sched-policy-cfs := sched/cfs.o
SCHED_POLICIES := $(patsubst sched-policy-%,%,$(filter sched-policy-%,$(.VARIABLES)))
SCHED_CONFIG_H := $(shell sed -n 's/^\#define[[:space:]]\{1,\}IR0_SCHEDULER[[:space:]]\{1,\}"\([^"]*\)".*/\1/p' $(KERNEL_ROOT)/config.h)
SCHED_POLICY := $(or $(SCHED_CONFIG_H),$(patsubst "%",%,$(CONFIG_SCHEDULER)))
ifneq ($(IR0_BUILD_GOALS),)
SCHED_POLICY_OBJ := $(sched-policy-$(SCHED_POLICY))
ifeq ($(SCHED_POLICY_OBJ),)
$(error scheduler policy '$(SCHED_POLICY)' names no sched/ policy; available: $(sort $(SCHED_POLICIES)))
endif
KERNEL_OBJS += $(SCHED_POLICY_OBJ)
endif

ifeq ($(ARCH),arm64)
KERNEL_OBJS += arch/arm64/sources/boot_arch.o
endif

MEMORY_OBJS = \
	mm/alloc/allocator.o \
	mm/alloc/slab.o \
	mm/alloc/alloc_policy.o \
	mm/boot/boot_memory.o \
	mm/nommu/no_mmu.o \
	mm/reclaim/oom.o \
	mm/reclaim/oom_kill.o \
	mm/paging/page_table_pool.o \
	mm/reclaim/reclaim.o \
	mm/reclaim/vmscan.o \
	mm/reclaim/kswapd.o \
	mm/paging/paging.o \
	mm/uaccess/paging_uaccess.o \
	mm/paging/paging_fork.o \
	mm/paging/paging_identity.o \
	mm/paging/direct_map.o \
	mm/paging/paging_audit.o \
	mm/paging/tlb_sync.o \
	mm/alloc/pmm.o \
	mm/alloc/kmem.o \
	mm/fault/page_fault.o \
	mm/fault/page_fault_user.o \
	mm/fault/page_fault_kernel.o \
	mm/diag.o \
	mm/swap/swap_header.o \
	mm/swap/swap_extents.o \
	mm/swap/swap.o \
	mm/swap/swap_io.o \
	mm/swap/swap_reclaim.o

LIB_OBJS = \
    drivers/char/vga.o \
    drivers/char/mem.o \
    drivers/char/random.o \
    crypto/blake2s.o \
    crypto/chacha20.o \
    kernel/boot/boot_log_hostshare.o \
    kernel/panic/oops.o \
    kernel/panic/problems.o \
    kernel/panic/fault.o \
    kernel/irq/irq_dispatch.o \
    kernel/signals/signals.o \
    kernel/signals/signal_diag.o \
    kernel/signals/syscalls.o \
    kernel/irq/entry.o \
    fs/pipe.o \
    mm/uaccess/copy_user.o \
    fs/open_flags.o \
    kernel/entry/syscall_table.o \
    fs/stat_user.o \
    fs/path_user.o \
    kernel/sys/utsname.o \
    kernel/sys/sys.o \
    kernel/nsproxy/nsproxy.o \
    kernel/nsproxy/user_namespace.o \
    kernel/boot/version_stamp.o \
    drivers/tty/console.o \
    drivers/tty/tty_mirror.o \
    drivers/tty/n_tty.o \
    drivers/tty/tty_io.o \
    drivers/tty/serial_core.o \
    drivers/tty/tty_jobctrl.o \
    drivers/tty/pty.o \
    drivers/tty/vt/vt_ioctl.o \
    drivers/tty/tty_smoke.o \
    drivers/gpu/drm/drm_drv.o \
    drivers/gpu/drm/drm_sysfs.o \
    drivers/gpu/drm/drm_ioctl.o \
    drivers/gpu/drm/drm_kms.o \
    drivers/gpu/drm/drm_gem.o \
    drivers/gpu/drm/drm_fb.o \
    drivers/gpu/drm/drm_atomic.o \
    drivers/gpu/drm/drm_vblank.o \
    drivers/gpu/drm/drm_prime.o \
    drivers/dma-buf/dma-buf.o \
    drivers/gpu/drm/drm_fbdev.o \
    drivers/gpu/drm/virtio/virtgpu_drv.o \
    drivers/gpu/drm/virtio/virtgpu_ioctl.o \
    drivers/video/fbmem.o \
    drivers/video/fb_defio.o \
    drivers/base/core.o \
    drivers/base/cpu.o \
    drivers/base/topology.o \
    drivers/base/cacheinfo.o \
    drivers/pci/probe.o \
    drivers/pci/vgaarb.o \
    drivers/virtio/virtio.o \
    drivers/firmware/dmi_scan.o \
    drivers/of/fdt.o \
    drivers/video/fb_chrdev.o \
    drivers/input/input.o \
    drivers/input/keymap.o \
    drivers/block/blockdev.o \
    drivers/block/genhd.o \
    drivers/block/buffer.o \
    drivers/block/bdev_file.o \
    $(MM_PORT_OBJ) \
    ktm/process_introspect.o \
    drivers/rtc/rtc_calendar.o \
    $(AUDIO_BACKEND_OBJ) \
    lib/iov_iter.o \
    lib/rbtree.o \
    lib/percpu_counter.o \
    lib/errseq.o \
    lib/sort.o \
    lib/string.o

INTERRUPT_OBJS_X86_64 = \
    arch/x86-64/sources/interrupt/idt.o \
    arch/x86-64/sources/interrupt/early_idt.o \
    arch/x86-64/sources/interrupt/isr_handlers.o \
    arch/x86-64/asm/interrupt/isr_stubs_64.o \
    arch/x86-64/asm/interrupt/early_idt_stubs.o

# ARM64: do not pull lidt / isr_stubs_64 — GIC and friends live in ARCH_OBJS.
ifeq ($(ARCH),arm64)
INTERRUPT_OBJS :=
else
INTERRUPT_OBJS := $(INTERRUPT_OBJS_X86_64)
endif

DRIVER_OBJS = \
    drivers/driver_bootstrap.o \
    drivers/storage/fs_types.o \
	drivers/video/console.o \
	drivers/video/console_font.o \
	drivers/video/font_terminus_14x28.o \
	drivers/video/textcon.o \
	drivers/tty/vt/vt.o \
	drivers/init_drv.o \
	drivers/virtio/virtio_9p.o \
	$(MULTILANG_DRIVER_SUPPORT_OBJ)

HEART_SRC_BLOB := $(KERNEL_ROOT)/includes/generated/heart_src_blob.h

$(HEART_SRC_BLOB): \
		$(KERNEL_ROOT)/scripts/gen_heart_src_blob.py \
		$(KERNEL_ROOT)/includes/ir0/heart_src_probe.h \
		$(KERNEL_ROOT)/includes/ir0/pseudo_fs.h \
		$(KERNEL_ROOT)/fs/heartfs/heartfs.c \
		$(KERNEL_ROOT)/includes/ir0/version.h \
		$(KERNEL_ROOT)/includes/ir0/sock_proc.h \
		$(KERNEL_ROOT)/kernel/entry/syscall_dispatch.c
	@python3 $(KERNEL_ROOT)/scripts/gen_heart_src_blob.py \
		--root $(KERNEL_ROOT) --out $(HEART_SRC_BLOB)

fs/heartfs/heartfs.o: $(HEART_SRC_BLOB)

# The decoder's cases, one per identity of <ir0/syscall_id.h>, for every ISA.
SYSCALL_DECODE_HDR := $(KERNEL_ROOT)/includes/generated/syscall_decode.h

$(SYSCALL_DECODE_HDR): $(KERNEL_ROOT)/scripts/gen_syscall_decode.py \
		$(KERNEL_ROOT)/includes/ir0/syscall_id.h
	@python3 $(KERNEL_ROOT)/scripts/gen_syscall_decode.py \
		--id-header $(KERNEL_ROOT)/includes/ir0/syscall_id.h --out $@

kernel/entry/syscall_decode.o build/test/kernel/entry/syscall_decode.o: \
		$(SYSCALL_DECODE_HDR)

FS_OBJS = \
    fs/vfs_mount.o \
    fs/pnode.o \
    fs/mnt_userns.o \
    fs/vfs_file.o \
    fs/inode.o \
    fs/libfs.o \
    fs/dcache.o \
    fs/vfs_namei.o \
    fs/path.o \
    fs/permissions.o \
    fs/posix_acl.o \
    fs/xattr.o \
    fs/locks/locks.o \
    fs/pseudo_fs_registry.o \
    fs/pseudo_fs_nodes.o \
    fs/procfs.o \
    fs/procfs_process.o \
    fs/procfs_userns.o \
    fs/procfs_net.o \
    fs/procfs_system.o \
    fs/devfs.o \
    fs/devfs_char.o \
    fs/devfs_audio.o \
    drivers/sound/audio_chrdev.o \
    fs/devfs_fb.o \
    fs/devfs_bluetooth.o \
    fs/devfs_block.o \
    fs/sysfs.o \
    fs/filesystems.o

# Filesystems: one fragment per filesystem, selected by .config.
include scripts/make/fs.mk
FS_OBJS += $(fs-obj-y)

# Partition parsing is Rust. The archive is built once per ARCH and linked
# like any other object list. Helpers are C because kfree and panic are macros.
# The kernel of a platform that is an ISA of its own, whatever its programs'.
RUST_ARCH_wasm := wasm
RUST_ARCH := $(or $(RUST_ARCH_$(PLATFORM)),$(ARCH))

DISK_OBJS = \
    rust/helpers/kfree.o \
    rust/helpers/panic.o \
    rust/helpers/klog.o \
    rust/helpers/page.o \
    rust/helpers/spinlock.o \
    rust/helpers/chrdev.o \
    build/rust/$(RUST_ARCH)/libir0_kernel.a

# The bindings hold the layout of C types: a header that changes rebuilds them.
# Every C header bindgen may read, at any depth: a struct that grows in
# includes/ir0/drm/ or net/ changes the layout Rust allocates (stale bindings
# corrupt memory silently).
RUST_C_HEADERS = $(shell find includes net drivers arch/$(ARCH)/include arch/$(RUST_ARCH)/include -name '*.h' 2>/dev/null)
# Every Rust source of the tree, wherever a subsystem keeps it (the crate
# pulls them in with #[path]): a hand list missed net/rtnetlink.rs.
RUST_TREE_SRC = $(shell find . -path ./build -prune -o -path ./target -prune -o \
	-name '*.rs' -print 2>/dev/null)
RUST_KERNEL_SRC = $(RUST_TREE_SRC) $(wildcard rust/kernel/Cargo.toml \
	rust/bindings/*.h rust/*.json) $(RUST_C_HEADERS) scripts/rust_kernel_build.sh

build/rust/$(RUST_ARCH)/libir0_kernel.a: .config $(RUST_KERNEL_SRC) | $(AUTOCONF_HDR)
	@ARCH=$(RUST_ARCH) CONFIG_ENABLE_USB_HOST=$(CONFIG_ENABLE_USB_HOST) CONFIG_ENABLE_BLUETOOTH=$(CONFIG_ENABLE_BLUETOOTH) CONFIG_ENABLE_STORAGE_ATA_BLOCK=$(CONFIG_ENABLE_STORAGE_ATA_BLOCK) CONFIG_ENABLE_NETWORKING=$(CONFIG_ENABLE_NETWORKING) CONFIG_ENABLE_SOUND=$(CONFIG_ENABLE_SOUND) CONFIG_ENABLE_FS_VFAT=$(CONFIG_ENABLE_FS_VFAT) CONFIG_DRV_NIC_VIRTIO_NET=$(CONFIG_DRV_NIC_VIRTIO_NET) CONFIG_DRV_NIC_E1000=$(CONFIG_DRV_NIC_E1000) $(KERNEL_ROOT)/scripts/rust_kernel_build.sh

# ============================================
# CONDITIONAL SUBSYSTEM OBJECTS
# ============================================
# Controlled by .config (generated by menuconfig). Pattern: ifneq(…,n)
# compiles the subsystem unless .config sets the symbol to n.

# Networking (IPv4 stack; NIC drivers are the platform's and Rust's)
ifneq ($(CONFIG_ENABLE_NETWORKING),n)
NET_OBJS = \
    net/net.o \
    net/dev.o \
    net/net_namespace.o \
    net/net-sysfs.o \
    net/socket_sys.o \
    net/scm.o \
    net/compat.o \
    net/stream_buf.o \
    net/sock_unix.o \
    net/sock_hci.o \
    net/sock_inet_ioctl.o \
    net/af_netlink.o \
    net/rtnl_info.o \
    net/rtnl_link.o
NET_DRIVER_OBJS = \
    drivers/net/net_drivers.o \
    drivers/net/loopback.o \
    drivers/net/veth.o
else
NET_OBJS = net/net_compat.o
NET_DRIVER_OBJS =
endif

# VBE framebuffer (VGA text console is always compiled)
ifneq ($(CONFIG_ENABLE_VBE),n)
VBE_OBJS = $(FB_DRIVERS_OBJ) drivers/video/vbe.o drivers/video/textfb.o \
	drivers/video/fbcon.o
else
VBE_OBJS =
endif

# Architecture source inventories.
-include scripts/make/arch-sources.mk

# Platform devices: each ISA names the platform it boots on, and that
# platform's fragment lists its device objects (PLATFORM_OBJS). A new platform
# is a new registry entry and file, never a branch here.
PLATFORM_x86-64 := pc
PLATFORM_arm64 := dt
PLATFORM := $(PLATFORM_$(ARCH))
include scripts/make/platform/$(PLATFORM).mk

ifeq ($(ARCH),arm64)
# Avoid libgcc LSE init that calls glibc __getauxval.
CFLAGS += -mno-outline-atomics
endif

CPP_OBJS = \
	cpp/runtime/compat.o

# Multi-language driver objects (Rust and C++) - Optional, only included if enabled
RUST_DRIVER_OBJS = 
CPP_DRIVER_OBJS = 
MULTILANG_DRIVER_SUPPORT_OBJ = 

# Example drivers are a normal Kconfig choice.  The old workspace-local
# .example_drivers_enabled override made identical source trees build
# differently and kept a second, undocumented Make interface alive.
ifeq ($(CONFIG_ENABLE_EXAMPLE_DRIVERS),y)
RUST_DRIVER_OBJS += rust/drivers/rust_simple_driver.o
CPP_DRIVER_OBJS += cpp/examples/cpp_example.o
MULTILANG_DRIVER_SUPPORT_OBJ += drivers/multilang_drivers.o
CFLAGS += -DKERNEL_ENABLE_EXAMPLE_DRIVERS=1
else
CFLAGS += -DKERNEL_ENABLE_EXAMPLE_DRIVERS=0
endif

# .config is the single source of CONFIG_* (Kbuild model). config.h pulls in
# includes/generated/autoconf.h (generated from .config before any object
# builds) and then fills defaults for symbols Kconfig does not emit. Force-
# include it so a CONFIG_* test placed ahead of an explicit <config.h> sees the
# same value. Decide on .config, not autoconf.h: after `make clean` the header
# is not on disk yet when this Makefile is parsed.
ifneq ($(wildcard $(KERNEL_ROOT)/.config),)
CFLAGS += -include $(KERNEL_ROOT)/config.h
endif

# All objects (kernel sin tests in-kernel)
ALL_OBJS = $(KERNEL_OBJS) $(MEMORY_OBJS) $(LIB_OBJS) $(INTERRUPT_OBJS) \
           $(DRIVER_OBJS) $(PLATFORM_OBJS) $(FS_OBJS) $(ARCH_OBJS) $(DISK_OBJS) \
           $(CPP_OBJS) $(CPP_DRIVER_OBJS) $(RUST_DRIVER_OBJS) \
           $(NET_OBJS) $(NET_DRIVER_OBJS) $(VBE_OBJS)

ifeq ($(ARCH),arm64)
ALL_OBJS := $(filter-out cpp/runtime/compat.o,$(ALL_OBJS))
endif

# Keep test-only entry objects separate: their IR0_KERNEL_TESTS references must
# never contaminate an incremental production link.
KERNEL_TEST_ENTRY_OBJS = build/test/kernel/boot/boot_init.o \
	build/test/mm/alloc/allocator.o \
	build/test/mm/alloc/slab.o
ifeq ($(CONFIG_KTM),y)
KERNEL_TEST_ENTRY_OBJS += build/test/tests/ktm/scenarios/ktest_bridge.o
endif

# Same boot_arch objects as production, rebuilt with -DIR0_KERNEL_TESTS=1 for test link.
KERNEL_TEST_BOOT_ARCH_OBJS =
ifeq ($(ARCH),arm64)
KERNEL_TEST_BOOT_ARCH_OBJS += build/test/arch/arm64/sources/boot_arch.o
endif

# Objetos para kernel con tests in-kernel (make tests / kernel-tests)
ALL_OBJS_TEST = $(filter-out kernel/boot/boot_init.o \
	tests/ktm/scenarios/ktest_bridge.o \
	arch/arm64/sources/boot_arch.o,$(KERNEL_OBJS)) \
                $(KERNEL_TEST_ENTRY_OBJS) $(KERNEL_TEST_BOOT_ARCH_OBJS) $(KERNEL_TEST_OBJS) $(filter-out mm/alloc/allocator.o mm/alloc/slab.o,$(MEMORY_OBJS)) $(LIB_OBJS) $(INTERRUPT_OBJS) \
                $(DRIVER_OBJS) $(PLATFORM_OBJS) $(FS_OBJS) $(ARCH_OBJS) $(DISK_OBJS) \
                $(CPP_OBJS) $(CPP_DRIVER_OBJS) $(RUST_DRIVER_OBJS) \
                $(NET_OBJS) $(NET_DRIVER_OBJS) $(VBE_OBJS)

AUTOCONF_HDR := $(KERNEL_ROOT)/includes/generated/autoconf.h
ifneq ($(wildcard $(KERNEL_ROOT)/.config),)
$(AUTOCONF_HDR): $(KERNEL_ROOT)/.config
	@python3 $(KERNEL_ROOT)/scripts/kconfig/menuconfig.py --sync >/dev/null
$(ALL_OBJS): $(AUTOCONF_HDR)
$(ALL_OBJS_TEST): $(AUTOCONF_HDR)
endif

# make cannot see CFLAGS changes. Depend on the Makefile so editing a flag
# cannot leave a mixed object tree (e.g. -O0 and -O2 objects in one link).
$(ALL_OBJS) $(ALL_OBJS_TEST): $(KERNEL_ROOT)/Makefile

# BUILD RULES

# Each ISA's vDSO: the generic clock reads of lib/vdso with its counter.
include $(wildcard arch/*/vdso/vdso.mk)

IR0_BUILD_DEFINES = \
	-DIR0_BUILD_DATE_STRING="\"$(IR0_BUILD_DATE)\"" \
	-DIR0_BUILD_TIME_STRING="\"$(IR0_BUILD_TIME)\"" \
	-DIR0_BUILD_USER_STRING="\"$(IR0_BUILD_USER)\"" \
	-DIR0_BUILD_HOST_STRING="\"$(IR0_BUILD_HOST)\"" \
	-DIR0_BUILD_CC_STRING="\"$(IR0_BUILD_CC)\"" \
	-DIR0_BUILD_NUMBER_STRING="\"$(IR0_BUILD_NUMBER)\""

# A platform that is not linked like the bare-metal kernels says how here.
-include scripts/make/platform/$(PLATFORM)-link.mk

# Compile C files
%.o: %.c
	@echo "  CC      $<"
	@$(CC) $(CFLAGS) \
		$(IR0_BUILD_DEFINES) \
		-c $< -o $@

# Compile C++ files
%.o: %.cpp
	@echo "  CXX     $<"
	@g++ $(CXXFLAGS_COMPILE) -c $< -o $@

# Compile Rust files (using unibuild script)
%.o: %.rs
	@echo "  RUST    $<"
	@$(KERNEL_ROOT)/scripts/unibuild.sh -rust $<

# Compile ASM files
%.o: %.asm
	@echo "  ASM     $<"
	@$(ASM) $(ASMFLAGS) $< -o $@

ifeq ($(ARCH),arm64)
%.o: %.S
	@echo "  AS      $<"
	@$(CC) $(CFLAGS) -c $< -o $@

arch/arm64/asm/context/switch_early.o: arch/arm64/asm/context/switch_early.S
	@echo "  AS      $<"
	@$(CC) $(CFLAGS) -c $< -o $@
endif


# Link kernel
kernel-x64.bin: $(ALL_OBJS) arch/x86-64/linker.ld
	@echo "  LD      $@"
	@$(LD) $(LDFLAGS) --defsym=ir0_build_number=$(IR0_BUILD_NUMBER) -o $@ $(ALL_OBJS)
	@echo "✓ Kernel linked: $@"
	@echo "$(IR0_BUILD_NUMBER)" > .kernel_build_number
	@echo "  BUILD   Incrementing build number..."
	@if [ -f .build_number ]; then \
		BUILD_NUM=$$(cat .build_number); \
		BUILD_NUM=$$((BUILD_NUM + 1)); \
		echo $$BUILD_NUM > .build_number; \
	else \
		echo "1" > .build_number; \
	fi

# ARM64 public image: same portable link as kernel-arm64-product.bin (validated
# by arm64-common-core-compile + arm64-provider-audit).
kernel-arm64.bin: kernel-arm64-product.bin arm64-common-core-compile arm64-provider-audit
	@echo "  COPY    $@ (ARM64 product kernel)"
	@cp kernel-arm64-product.bin $@
	@echo "  OBJCOPY kernel-arm64.img (Linux Image; QEMU sets x0 to the DTB)"
	@aarch64-linux-gnu-objcopy -O binary $@ kernel-arm64.img
	@echo "✓ Kernel image ready: $@"

# Portable ARM64 kernel: same kmain() boot sequence as x86.
# `make kernel-arm64-product.bin` forces ARCH=arm64 via goal detection.
kernel-arm64-product.bin: $(ALL_OBJS) arch/arm64/linker.ld
	@echo "  LD      $@"
	@$(KERNEL_ARM64_PRODUCT_LINK_CMD) $(KERNEL_ARM64_PRODUCT_LINK_FLAGS) \
		-Wl,--defsym,ir0_build_number=$(IR0_BUILD_NUMBER) -o $@ $(ALL_OBJS) -lgcc
	@echo "✓ Kernel linked: $@"
	@echo "  OBJCOPY kernel-arm64-product.img (Linux Image; QEMU sets x0 to the DTB)"
	@aarch64-linux-gnu-objcopy -O binary $@ kernel-arm64-product.img

# IR0 as a program of this machine (scripts/make/platform/hosted.mk), for
# the ISA of the machine that builds it. `make hosted-run ARGS="mem=512M
# disk=FILE ktm=SOCKET"` builds it and runs it; it needs no root. Without
# disk= it boots the root disk `make run` would (scripts/root_disk.sh).
HOSTED_ARCH := $(shell uname -m)
.PHONY: hosted hosted-build hosted-run
# HOSTED_SAN=address or undefined: build/hosted-<sanitizer>/ir0 instead.
hosted-build:
	@$(MAKE) PLATFORM=hosted ARCH=$(HOSTED_ARCH) \
		build/hosted$(if $(HOSTED_SAN),-$(HOSTED_SAN))/ir0

# Next to ir0 or run, hosted is a word of theirs (see IR0_GOAL_HOSTED).
ifeq ($(IR0_GOAL_HOSTED),)
hosted: hosted-build
else
hosted:
	@:
endif

hosted-run: hosted-build
	@$(HOSTED_RUN)

define HOSTED_RUN
args='$(ARGS)'; \
	case " $$args" in \
	*" disk="*) ;; \
	*) disk=$$(ARCH=$(HOSTED_ARCH) IR0_ISD_ROOT="$(IR0_ISD_ROOT)" \
		scripts/root_disk.sh) || { \
		echo "✗ hosted-run: no root disk; pass ARGS=\"disk=IMAGE root=/dev/vda\"" >&2; \
		exit 1; }; \
	args="$$args disk=$$disk root=/dev/vda" ;; \
	esac; \
	exec build/hosted/ir0 $$args
endef

# The in-kernel suite (kernel-tests) without a virtual machine, as it is and
# with each sanitizer.
HOSTED_SANITIZERS := undefined address
.PHONY: hosted-tests
hosted-tests:
	@$(MAKE) PLATFORM=hosted ARCH=$(HOSTED_ARCH) HOSTED_TESTS=1 \
		build/hosted-test/ir0
	@python3 tests/tools/hosted_tests.py build/hosted-test/ir0
	@set -e; for san in $(HOSTED_SANITIZERS); do \
		$(MAKE) PLATFORM=hosted ARCH=$(HOSTED_ARCH) HOSTED_TESTS=1 \
			HOSTED_SAN=$$san \
			build/hosted-test-$$san/ir0; \
		python3 tests/tools/hosted_tests.py build/hosted-test-$$san/ir0; \
	done

# Create ISO
kernel-x64.iso: kernel-x64.bin arch/x86-64/grub.cfg
	@echo "  ISO     $@"
	@rm -rf iso
	@mkdir -p iso/boot/grub
	@cp arch/x86-64/grub.cfg iso/boot/grub/
	@cp kernel-x64.bin iso/boot/
	@echo "Running grub-mkrescue (will print errors if it fails)..."
	@grub-mkrescue -o $@ iso
	@echo "✓ ISO created: $@"

# The automated runs (selftests, conformance, smokes) boot this one: the
# product ISO plus boot/grub/test.cfg, so GRUB boots at once instead of
# showing the 5 s menu kernel-x64.iso keeps for people.
# Automated-run ISOs: no GRUB menu wait. Each variant's test.cfg appends its
# kernel arguments (ISO_CMDLINE_<variant>) to every boot entry.
ISO_CMDLINE_userspace :=
# The cases of sound have a card without hardware (drivers/sound/dummy.rs).
ISO_CMDLINE_conformance := snd_dummy.enable=1
ISO_CMDLINE_nvme := root=/dev/nvme0n1
ISO_CMDLINE_sata := root=/dev/sda
X64_TEST_ISOS := kernel-x64-userspace.iso kernel-x64-conformance.iso kernel-x64-nvme.iso kernel-x64-sata.iso

$(X64_TEST_ISOS): kernel-x64-%.iso: kernel-x64.bin arch/x86-64/grub.cfg
	@echo "  ISO     $@ (no GRUB menu wait)"
	@rm -rf iso_auto_$*
	@mkdir -p iso_auto_$*/boot/grub
	@cp arch/x86-64/grub.cfg iso_auto_$*/boot/grub/
	@printf 'set timeout=0\nset ir0_cmdline="%s"\n' '$(ISO_CMDLINE_$*)' \
		> iso_auto_$*/boot/grub/test.cfg
	@cp kernel-x64.bin iso_auto_$*/boot/
	@grub-mkrescue -o $@ iso_auto_$* 2>/dev/null
	@rm -rf iso_auto_$*

# Kernel con tests in-kernel (solo al hacer make tests / kernel-tests)
# config.h documents IR0_KERNEL_TESTS; Makefile ensures it for this target.
# The boot step object (boot_init) must be built with that flag: production objects would skip kernel_test_run_all().
kernel-x64-test.bin: $(ALL_OBJS_TEST) arch/x86-64/linker.ld
	@echo "  LD      $@ (with in-kernel tests)"
	@$(LD) $(LDFLAGS) --defsym=ir0_build_number=$(IR0_BUILD_NUMBER) -o $@ $(ALL_OBJS_TEST)
	@echo "✓ Kernel (test) linked: $@"

build/test/%.o: %.c
	@mkdir -p $(@D)
	@echo "  CC      $< (test variant)"
	@$(CC) $(CFLAGS) -DIR0_KERNEL_TESTS=1 \
		$(IR0_BUILD_DEFINES) \
		-c $< -o $@

kernel-x64-test.iso: kernel-x64-test.bin arch/x86-64/grub.cfg
	@echo "  ISO     $@"
	@rm -rf iso_test
	@mkdir -p iso_test/boot/grub
	@cp arch/x86-64/grub.cfg iso_test/boot/grub/
	@echo "set timeout=0" > iso_test/boot/grub/test.cfg
	@cp kernel-x64-test.bin iso_test/boot/kernel-x64.bin
	@grub-mkrescue -o $@ iso_test
	@rm -rf iso_test
	@echo "✓ ISO (test) created: $@"

# Create a raw disk image used by QEMU. If you want a persistent filesystem
# you can format and populate this image separately. This target will
# create a raw disk image if it doesn't already exist.
# Supports filesystem selection via FS=ext2|minix|fat16|fat32|ext4 and size via SIZE=MB (legacy)
# For new usage, use: make create-disk FS=ext2 SIZE=200
disk.img:
	@if [ -f $@ ]; then \
		echo "  DISK    $@ already exists"; \
	else \
		echo "  DISK    creating $@ using scripts/create_disk.sh"; \
		if [ -n "$(FS)" ]; then \
			if [ -n "$(SIZE)" ]; then \
				./scripts/create_disk.sh $(FS) $(SIZE) --output $@; \
			else \
				./scripts/create_disk.sh $(FS) --output $@; \
			fi; \
		else \
			./scripts/create_disk.sh --output $@; \
		fi; \
	fi
	@echo "✓ Disk image ready: $@"

# ============================================
# BUILD CONFIGURATION
# ============================================

# Parallel jobs: one per CPU core, but at most one per IR0_JOB_RAM_MB of the
# RAM free when make starts, so a loaded or small host is not pushed into
# swap (override: make -j1 or PARALLEL_JOBS=1). getconf is POSIX; sysctl
# covers BSD/macOS where nproc does not exist; without /proc/meminfo only
# the core count applies.
NPROC := $(shell getconf _NPROCESSORS_ONLN 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)
IR0_JOB_RAM_MB ?= 400
FREE_RAM_MB := $(shell awk '/^MemAvailable:/ { print int($$2 / 1024) }' /proc/meminfo 2>/dev/null)
ifeq ($(origin PARALLEL_JOBS),undefined)
PARALLEL_JOBS := $(shell n=$(NPROC); r=$(if $(FREE_RAM_MB),$$(( $(FREE_RAM_MB) / $(IR0_JOB_RAM_MB) )),$(NPROC)); \
	[ "$$r" -lt "$$n" ] && n=$$r; [ "$$n" -ge 1 ] || n=1; echo $$n)
endif

# Top-level invocations compile object files in parallel unless -j is already set.
ifeq ($(MAKELEVEL), 0)
  ifeq ($(filter -j%,$(MAKEFLAGS)),)
    MAKEFLAGS += -j$(PARALLEL_JOBS)
  endif
endif

# ARCH is already set at the top of the file

# Process architecture parameter and .config selection.
ifneq ($(filter $(ARCH),x86-64 arm64),$(ARCH))
$(error Unsupported architecture: $(ARCH). Valid values: x86-64, arm64 (aliases: x86_64, aarch64))
endif



ifeq ($(ARCH),x86-64)
CFLAGS += -DARCH_X86_64 -DARCH_X86
QEMU = qemu-system-x86_64
else
CFLAGS += -DARCH_ARM64 $(ARM64_BOARD_CFLAGS)
QEMU = qemu-system-aarch64
endif

# ============================================
# BUILD TARGETS
# ============================================

# `ir0` is the single build entry point. It compiles with -Werror and selects
# the artifact from ARCH: x86 ISO or ARM64 product kernel. On ARM64, BOARD
# selects the board macros the product kernel is compiled with.
ir0: CFLAGS += -Werror

# IR0_WERROR=1 applies the same -Werror to any kernel goal (build matrix).
ifeq ($(IR0_WERROR),1)
CFLAGS += -Werror
endif

# Auto-run the host dependency check when menuconfig asks for it.
ifeq ($(CONFIG_TOOL_AUTO_RUN_DEPTEST),y)
IR0_PRECHECK_TARGETS := check-env
else
IR0_PRECHECK_TARGETS :=
endif

ifeq ($(IR0_GOAL_HOSTED),)
ir0: $(IR0_PRECHECK_TARGETS) $(DEFAULT_BUILD_TARGET)
	@mkdir -p build
	@printf 'ARCH=%s\nBOARD=%s\nSMP=%s\n' '$(ARCH)' '$(BOARD)' '$(CONFIG_SMP)' > build/last-product.env
else
ir0: $(IR0_PRECHECK_TARGETS) hosted-build
	@printf 'PLATFORM=hosted\nSMP=%s\n' '$(CONFIG_SMP)' > build/last-product.env
endif

# ============================================
# RUN
# ============================================

# `run` launches an artifact that is already on disk. It never builds.
# With no arch/board on the command line it reuses build/last-product.env,
# written by the last `make ir0`, so `make run console` boots the ISA just
# compiled. A board word alone implies arm64; only qemu-virt has a QEMU run.
# x86 attaches the ISD profile root (custom OpenRC + X by default; override
# with PROFILE=... or ISD_PROFILE=... for another built profile).
#
#   make run                 GUI (x86) / serial (ARM64)
#   make run console         -nographic
#   make run debug           QEMU guest-error/int log + monitor
#   make run fullscreen      GTK full screen
#   make run gdb             wait for GDB on localhost:1234
#   make run x86-64          force x86 even after an ARM build
RUN_MODE := $(or $(IR0_RUN_MODE),gui)
# CPUs `make run` gives an SMP kernel (QEMU_SMP=N overrides).
IR0_RUN_SMP_CPUS ?= 4

# The last product, or the hosted word, picks IR0 hosted: it runs here.
IR0_RUN_HOSTED := $(or $(IR0_GOAL_HOSTED),$(if $(IR0_GOAL_ARCH)$(IR0_GOAL_BOARD),,$(shell grep -qx 'PLATFORM=hosted' build/last-product.env 2>/dev/null && echo y)))

ifneq ($(IR0_RUN_HOSTED),)
run:
	@[ -x build/hosted/ir0 ] || { echo "✗ run: no hosted build; make ir0 hosted" >&2; exit 1; }
	@$(HOSTED_RUN)
else
run:
	@arch='$(ARCH)'; board='$(BOARD)'; smp='$(CONFIG_SMP)'; \
	goal_arch='$(IR0_GOAL_ARCH)'; goal_board='$(IR0_GOAL_BOARD)'; \
	if [ -n "$$goal_board" ] && [ -z "$$goal_arch" ]; then \
		arch=arm64; board=$$goal_board; \
	elif [ -z "$$goal_arch" ] && [ -z "$$goal_board" ] && [ -f build/last-product.env ]; then \
		while IFS= read -r line; do \
			case $$line in \
			ARCH=x86-64|ARCH=x86_64|ARCH=amd64|ARCH=arm64|ARCH=aarch64) \
				arch=$${line#ARCH=} ;; \
			BOARD=|BOARD=qemu-virt|BOARD=rpi3|BOARD=rpi4|BOARD=rpi5) \
				board=$${line#BOARD=} ;; \
			SMP=y|SMP=n) smp=$${line#SMP=} ;; \
			esac; \
		done < build/last-product.env; \
	fi; \
	case $$arch in \
	x86_64|amd64) arch=x86-64 ;; \
	aarch64) arch=arm64 ;; \
	esac; \
	cpus=1; [ "$$smp" = y ] && cpus=$(IR0_RUN_SMP_CPUS); \
	ARCH="$$arch" BOARD="$$board" QEMU_SMP="$${QEMU_SMP:-$$cpus}" \
		IR0_ISD_ROOT="$(IR0_ISD_ROOT)" \
		ISD_PROFILE="$${ISD_PROFILE:-$${PROFILE:-$(IR0_ISD_PROFILE)}}" \
		ISD_CONFIG="$${ISD_CONFIG:-$(IR0_ISD_CONFIG)}" \
		./scripts/run_qemu.sh $(RUN_MODE)
endif

# Serial console input: the firstboot wizard, the login and one command on
# an ISD image, typed on COM1 only (no QEMU sendkey). The ISD image is never
# modified (the smoke boots a copy).
ISD_SERIAL_DISK ?= $(or $(IR0_ISD_ROOT),$(KERNEL_ROOT)/../ISD)/out/x86_64/images/$(or $(PROFILE),minimal)/disk.img
.PHONY: smoke-isd-serial-login
smoke-isd-serial-login: kernel-x64.iso
	@python3 $(KERNEL_ROOT)/tests/smoke/smoke_serial_login.py --arch x86_64 \
		--iso kernel-x64.iso --disk "$(ISD_SERIAL_DISK)" \
		--log $(HOST_TMP)/smoke-isd-serial-login.log

# Historical mode names remain valid shortcuts (`make debug` == run debug).
.PHONY: gui console debug fullscreen gdb
gui console debug fullscreen gdb: run

# Create disk image (wrapper for scripts/create_disk.sh)
# Usage: make create-disk [FS=ext2] [SIZE=200]
create-disk:
	@./scripts/create_disk.sh "$(or $(FS),$(TOOL_DEFAULT_DISK_FS_NAME))" \
		"$(or $(SIZE),$(CONFIG_TOOL_DEFAULT_DISK_SIZE_MB))"
	@echo "Disk image is ready"

# Delete disk image (useful to reset persistent disk for QEMU)
# Usage: make delete-disk [FS=minix] [DISK=disk.img]
delete-disk:
	@./scripts/delete_disk.sh $(FS) $(DISK)

# Reset dev disk + inject stamps (explicit wipe; ignores IR0_DEV_PERSIST).
disk-reset:
	@DISK=$${DISK:-$(IR0_DISK)}; \
	./scripts/delete_disk.sh $$DISK; \
	rm -f $$DISK.runit.stamp $$DISK.devtools.stamp; \
	echo "✓ disk-reset: $$DISK + inject stamps cleared"

# Load Init binary into virtual disk
# Usage: make load-init [FS=minix] [DISK=disk.img] [INIT=setup/pid1/init]
load-init:
	@./scripts/load_init.sh $(FS) $(DISK) $(INIT)

# Focused target fragments. Each one is small and always parsed; the old QA
# catalog is gone, so every goal stays in the same fast parse path.
-include scripts/make/docs.mk
-include scripts/make/ktm.mk
-include scripts/make/ktm-userdev.mk
-include scripts/make/selftest.mk
-include scripts/make/conformance.mk
-include scripts/make/smp.mk
-include scripts/make/wasm.mk
-include scripts/make/clean.mk

.PHONY: arch-guard
arch-guard:
	@python3 $(KERNEL_ROOT)/scripts/architecture_guard.py --self-test
	@python3 $(KERNEL_ROOT)/scripts/architecture_guard.py

# SMP entry gate (Documentation/ai_driven_dev/smp-entry-gate.md): PASS/FAIL/
# UNKNOWN per criterion, non-zero while SMP work must wait. Not in test-fast.
.PHONY: smp-entry-gate
smp-entry-gate:
	@python3 $(KERNEL_ROOT)/tests/tools/smp_entry_gate.py

# Run the gate battery on a branch and report (scripts/gate_check.sh).
# Reports only: never merges, pushes or deletes branches.
.PHONY: gate-check
gate-check:
	@test -n "$(BRANCH)" || { echo "usage: make gate-check BRANCH=<branch> [GATES=full|quick|docs]"; exit 2; }
	@BRANCH="$(BRANCH)" GATES="$(or $(GATES),full)" $(KERNEL_ROOT)/scripts/gate_check.sh

# Host↔guest clipboard via 9p dennis (.ir0/clipboard → guest ir0-paste)
# HELP

# DEV TOOLING

format:
	@echo "  FMT     Formatting tracked *.c *.h (excluding toolchain/ and setup/) ..."
	@files=$$(git ls-files '*.c' '*.h' | while IFS= read -r f; do \
		case "$$f" in \
			toolchain/*|setup/*) continue ;; \
		esac; \
		printf '%s\n' "$$f"; \
	done); \
	if [ -z "$$files" ]; then \
		echo "✓ Format done (no files)"; \
		exit 0; \
	fi; \
	printf '%s\n' "$$files" | xargs clang-format -i; \
	echo "✓ Format done"

# Static analysis with cppcheck when it is installed. Scope is the kernel
# trees; third-party checkouts and generated images stay out.
analyze:
	@if command -v cppcheck >/dev/null 2>&1; then \
		echo "  CPPCHECK kernel mm fs net drivers arch sched"; \
		cppcheck --enable=warning,style --quiet \
			-i toolchain -i build -i iso -i iso_test \
			kernel mm fs net drivers arch sched; \
	else \
		echo "cppcheck is not installed; skipping static analysis."; \
		echo "Install cppcheck to enable this target (e.g. apt install cppcheck, dnf install cppcheck, pacman -S cppcheck, brew install cppcheck)."; \
	fi

compile-commands:
	@echo "  CC_JSON Generating compile_commands.json ..."
	@echo "[" > compile_commands.json
	@first=true; count=0; \
	for src in $(patsubst %.o,%.c,$(filter %.o,$(ALL_OBJS))); do \
		if [ -f "$$src" ]; then \
			if [ "$$first" = true ]; then first=false; else echo "," >> compile_commands.json; fi; \
			printf '  { "directory": "%s", "file": "%s", "command": "%s %s -c %s" }' \
				"$(CURDIR)" "$$src" "$(CC)" "$(CFLAGS)" "$$src" >> compile_commands.json; \
			count=$$((count + 1)); \
		fi; \
	done; \
	for src in $(patsubst %.o,%.cpp,$(filter %.o,$(ALL_OBJS))); do \
		if [ -f "$$src" ]; then \
			if [ "$$first" = true ]; then first=false; else echo "," >> compile_commands.json; fi; \
			printf '  { "directory": "%s", "file": "%s", "command": "%s %s -c %s" }' \
				"$(CURDIR)" "$$src" "g++" "$(CXXFLAGS_COMPILE)" "$$src" >> compile_commands.json; \
			count=$$((count + 1)); \
		fi; \
	done; \
	echo "" >> compile_commands.json; \
	echo "]" >> compile_commands.json; \
	echo "✓ compile_commands.json generated ($$count entries)"

.PHONY: print-build-objects build-graph-audit

# Machine-readable expansion for build tooling. Keep this free of formatting.
print-build-objects:
	@printf '%s\n' "$(ALL_OBJS)"

# Detect list drift before refactoring Makefile source sets or architecture wiring.
build-graph-audit:
	@$(PYTHON) scripts/build_graph_audit.py --root "$(KERNEL_ROOT)" --make "$(MAKE)"

disasm: kernel-x64.bin
	@echo "  OBJDUMP kernel-x64.disasm ..."
	@objdump -d -S kernel-x64.bin > kernel-x64.disasm
	@echo "✓ Disassembly: kernel-x64.disasm ($(shell wc -l < kernel-x64.disasm 2>/dev/null || echo ?) lines)"

stack-usage:
	@echo "  STACK   Rebuilding kernel objects with -fstack-usage ..."
	@find . \( -path ./.git -o -path ./toolchain -o -path ./third-party \
		-o -path ./setup/third-party -o -path ./build -o -path ./rust/target \) -prune -o \
		-type f -name '*.su' -exec rm -f {} +
	@$(MAKE) -B CFLAGS="$(CFLAGS) -fstack-usage" kernel-x64.bin
	@echo ""
	@echo "Top 30 stack consumers:"
	@echo "-----------------------------------------------"
	@find . \( -path ./.git -o -path ./toolchain -o -path ./third-party \
		-o -path ./setup/third-party -o -path ./build -o -path ./rust/target \) -prune -o \
		-type f -name '*.su' -exec cat {} + 2>/dev/null | sort -t: -k3 -rn | head -30
	@echo ""

help:
	@echo "IR0 kernel — lean build system"
	@echo ""
	@echo "Start here:"
	@echo "  make onboard                 check-env → defconfig (if missing) → ir0 → test-fast"
	@echo ""
	@echo "Build:"
	@echo "  make ir0                     x86-64 kernel ISO (default)"
	@echo "  make ir0 arm64               ARM64 qemu-virt product kernel"
	@echo "  make kernel-arm64.bin        same (forces ARCH=arm64)"
	@echo "  make smoke-arm64-hypervisor-log  QEMU virt: HYPERVISOR line + ARM64_BOOT_OK (product)"
	@echo "  make smoke-arm64-product-log     QEMU virt: kernel-arm64-product.bin handoff tag"
	@echo "  make smoke-arm64-product-usermode-log  QEMU: handoff + first EL0 syscall (init)"
	@echo "  make ir0 arm64 rpi5          ARM64 product kernel built for a board (rpi3|rpi4|rpi5)"
	@echo "  make defconfig               Write setup/defconfig → .config"
	@echo "  make menuconfig              Configuration TUI (MENUCONFIG_LANG=es)"
	@echo "  make clean                   Remove objects, images and generated headers"
	@echo ""
	@echo "Run (launches an already built artifact; never builds):"
	@echo "  make run                     Last built ISA; GUI on x86, serial on ARM64"
	@echo "  make run console             -nographic, same ISA"
	@echo "  make run x86-64              x86 with the ISD userspace disk"
	@echo "  make run debug|fullscreen|gdb"
	@echo ""
	@echo "Check:"
	@echo "  make check-env               Host toolchain diagnostic"
	@echo "  make test-fast               Kernel + arch-guard + host tests + KTM"
	@echo "  make wave-a-gates            Oleada A: T1 slice + linux-abi audits"
	@echo "  make kernel-tests            In-kernel tests in QEMU"
	@echo "  make ctr                     Merge gate (includes the daily matrix)"
	@echo "  make arch-guard              Architecture boundary"
	@echo "  make smp-entry-gate          SMP entry gate (non-zero until SMP may start)"
	@echo "  make gate-check BRANCH=<b>   gate battery (GATES=full|quick|docs); reports only, never merges or pushes"
	@echo "  make build-matrix-min        Daily .config matrix"
	@echo "  make build-matrix-full       Daily matrix plus CI cases"
	@echo "  make test                    Test TUI"
	@echo "  make test SUITE=host,ktest   Run catalog suites"
	@echo "  make test SUITE=list         List catalog suites"
	@echo "  make make-interface-check    Verify the documented Make interface"
	@echo ""
	@echo "Documentation:"
	@echo "  make sync-mandocs            Rebuild + install man pages (no sudo)"
	@echo "  man ir0 boot                 Open the boot topic (source completion first)"
	@echo "  make mandocs | mandocs-en | mandocs-es  Build manuals"
	@echo "  make mandocs-view            Open installed ir0 krnl overview"
	@echo "  make ai-dev-rules-install    Install tracked rules into .cursor/"
	@echo ""
	@echo "Develop:"
	@echo "  make format                  clang-format tracked C/H, skip toolchain/ and setup/"
	@echo "  make analyze                 cppcheck on kernel trees when installed"
	@echo "  make stack-usage             Rebuild with -fstack-usage (keeps ISO and disk)"
	@echo "  make unibuild FILE=fs/tmpfs/tmpfs.c"
	@echo "  make headers_install [arm64] Export the UAPI to DESTDIR (default: build/uapi-install)"
	@echo "  make create-disk [FS=ext2] [SIZE=200]"
	@echo "  make delete-disk | disk-reset | load-init"
	@echo ""
	@echo "Debug flags (rebuild after change): IR0_DEBUG_PMM=1 IR0_DEBUG_WAIT=1 IR0_DEBUG_PROC=1"
	@echo "Build uses -j$(PARALLEL_JOBS) by default (override: make -j1 or PARALLEL_JOBS=4)."
	@echo ""

# DEPENDENCY TEST
# check-env is the public host diagnostic. The script keeps its historical
# deptest.sh name so existing automation can still call it directly.

check-env:
	@chmod +x $(KERNEL_ROOT)/scripts/deptest.sh
	@PROFILE="$(PROFILE)" BOARD="$(BOARD)" $(KERNEL_ROOT)/scripts/deptest.sh

# UNIBUILD - ISOLATED FILE COMPILATION

# One implementation for all isolated compilation modes. FILE may contain a
# whitespace-separated source list; unknown make targets now fail normally.
define run-unibuild
	@FILE_ARG="$(or $(FILE),$(CONFIG_TOOL_UNIBUILD_DEFAULT_FILES))"; \
	if [ -n "$(CONFIG_TOOL_UNIBUILD_EXCLUDE_FILE)" ]; then \
		FILTERED=""; \
		for f in $$FILE_ARG; do \
			[ "$$f" = "$(CONFIG_TOOL_UNIBUILD_EXCLUDE_FILE)" ] || FILTERED="$$FILTERED $$f"; \
		done; \
		FILE_ARG="$$FILTERED"; \
	fi; \
	if [ -z "$$FILE_ARG" ]; then \
		echo "Error: FILE is required (example: make $@ FILE=fs/tmpfs/tmpfs.c)"; \
		exit 2; \
	fi; \
	$(KERNEL_ROOT)/scripts/unibuild.sh $(1) $$FILE_ARG
endef

unibuild:
	$(call run-unibuild,)
unibuild-cpp:
	$(call run-unibuild,-cpp)
unibuild-rust:
	$(call run-unibuild,-rust)

unibuild-clean:
	@if [ -z "$(FILE)" ]; then \
		echo "Error: FILE parameter required"; \
		echo "Usage: make unibuild-clean <source_file>"; \
		echo "Example: make unibuild-clean fs/tmpfs/tmpfs.c"; \
		exit 1; \
	fi
	@$(KERNEL_ROOT)/scripts/unibuild-clean.sh "$(FILE)"

# PHONY TARGETS

.PHONY: all clean ir0 run help gui console debug fullscreen gdb \
	create-disk delete-disk disk-reset load-init \
	menuconfig defconfig \
	sync-menuconfig sync-menuconfig-defconfig sync-menuconfig-check \
	sync-menuconfig-defconfig-check \
	headers_install uapi-check ir0-minix-inject-path ir0-verify-minix-path verify-ext2-rootfs verify-rootfs check-env \
	unibuild unibuild-cpp unibuild-rust unibuild-clean \
	format analyze compile-commands disasm stack-usage print-build-objects build-graph-audit \
	arch-guard make-interface-check

make-interface-check:
	@bash $(KERNEL_ROOT)/scripts/check-make-interface.sh

# Positional modifiers are accepted as goals and intentionally do nothing on
# their own: `make ir0 arm64` and `make run arm64 console` carry the action.
.PHONY: $(IR0_ARCH_GOALS) $(IR0_BOARD_GOALS) $(IR0_CPU_GOALS)
$(IR0_ARCH_GOALS) $(IR0_BOARD_GOALS) $(IR0_CPU_GOALS):
	@:

# Include dependency files. The wildcard keeps make from searching its
# implicit rule database for every missing .d on the first build, which costs
# more than parsing this Makefile.
-include $(wildcard $(patsubst %.o,%.d,$(sort $(filter %.o,$(ALL_OBJS) $(ALL_OBJS_TEST)))))
