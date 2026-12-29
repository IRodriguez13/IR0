# SPDX-License-Identifier: GPL-3.0-only
#
# How `make wasm` compiles and links. Read once ALL_OBJS is complete.

# The linker that comes with Rust: LLVM's of the distribution may be older
# than what wasm64 needs.
WASM_RUSTC := $(shell $(KERNEL_ROOT)/scripts/rust_toolchain.sh --rustc 2>/dev/null)
WASM_LD ?= $(shell ls $$($(WASM_RUSTC) --print sysroot 2>/dev/null)/lib/rustlib/*/bin/gcc-ld/wasm-ld 2>/dev/null | head -1)

# For arm64's own compiler; clang only says that it ignores it.
CFLAGS := $(filter-out -mno-outline-atomics,$(CFLAGS))

# Without the firmware of an arm64 machine, nor C++'s runtime, as on arm64.
WASM_LIST = $(filter-out arch/arm64/sources/boot_arch.o cpp/runtime/compat.o,$(if $(WASM_TESTS),$(patsubst build/test/%,%,$(ALL_OBJS_TEST)),$(ALL_OBJS)))
WASM_KERNEL_OBJS = $(patsubst %.o,$(WASM_BUILD)/%.o,$(filter %.o,$(WASM_LIST)))
# make does not see a flag change: these say the flags.
$(WASM_KERNEL_OBJS): $(KERNEL_ROOT)/Makefile \
	scripts/make/platform/wasm.mk scripts/make/platform/wasm-link.mk

ifneq ($(wildcard $(KERNEL_ROOT)/.config),)
$(WASM_KERNEL_OBJS): $(AUTOCONF_HDR)
endif
$(WASM_BUILD)/kernel/entry/syscall_decode.o: $(SYSCALL_DECODE_HDR)
$(WASM_BUILD)/fs/heartfs/heartfs.o: $(HEART_SRC_BLOB)

$(WASM_BUILD)/%.o: %.c
	@mkdir -p $(@D)
	@echo "  CC      $< (wasm)"
	@$(CC) $(CFLAGS) $(IR0_BUILD_DEFINES) -c $< -o $@

# The vDSO of arm64, as the numbers of a C array.
$(WASM_BUILD)/arch/wasm/vdso_blob.inc: arch/arm64/vdso/vdso.so
	@mkdir -p $(@D)
	@od -An -v -tu1 $< | sed 's/ *\([0-9][0-9]*\)/\1,/g' > $@
$(WASM_BUILD)/arch/wasm/vdso_blob.o: $(WASM_BUILD)/arch/wasm/vdso_blob.inc
$(WASM_BUILD)/arch/wasm/vdso_blob.o: CFLAGS += -I$(WASM_BUILD)/arch/wasm

.PHONY: wasm-objs
wasm-objs: $(WASM_KERNEL_OBJS)

# What the common code has another way on this port, without a change to it.
WASM_WRAP := ir0_utsname_fill_version virtio_9p_exchange $(if $(WASM_TESTS),clock_get_tick_count \
	$(addprefix ktest_,proc_cpuinfo_contract devfs_hci_open_contract \
	signal_segv_deliver_irq_frame user_root_holds_no_kernel_page))
$(WASM_BUILD)/tests/wasm/ktest_wrap.o: CFLAGS += -I$(KERNEL_ROOT)/arch/wasm

# A call through a pointer or a prototype of another type traps here, where
# on a machine it works: the linker's warning of that is an error.
# The host makes the memory, as large as the RAM it gives, up to the most
# that engines take. The boot stack is below the image: past its end there
# is no memory, not the kernel's data. An emulator with a JIT has its host
# put functions in the table.
WASM_LDFLAGS = -mwasm64 --no-entry --fatal-warnings --error-limit=0 \
	--import-memory --shared-memory --max-memory=17179869184 \
	--thinlto-jobs=4 --thinlto-cache-dir=$(WASM_BUILD)/lto \
	--stack-first -z stack-size=262144 --export=__stack_pointer --export-table \
	--table-base=$(WASM_TABLE_BASE) \
	$(addprefix --wrap=,$(WASM_WRAP))

# Another KWEMU= is another kernel.
$(WASM_BUILD)/emulator: FORCE
	@mkdir -p $(@D)
	@echo '$(KWEMU)' | cmp -s - $@ || echo '$(KWEMU)' > $@
.PHONY: FORCE
FORCE:

WASM_INPUTS = $(WASM_KERNEL_OBJS) $(filter %.a,$(WASM_LIST)) $(KWEMU)
$(WASM_BIN): $(WASM_INPUTS) $(WASM_BUILD)/emulator arch/wasm/build_number.c
	@[ -n "$(WASM_LD)" ] || { echo "✗ wasm: no wasm-ld; install it with: rustup toolchain install nightly --component rust-src" >&2; exit 1; }
	@echo "  LD      $@"
	@$(CC) $(CFLAGS) $(IR0_BUILD_DEFINES) -c arch/wasm/build_number.c -o $(WASM_BUILD)/build_number.o
	@$(WASM_LD) $(WASM_LDFLAGS) -o $@ $(WASM_BUILD)/build_number.o $(WASM_INPUTS)
	@echo $$(($(IR0_BUILD_NUMBER) + 1)) > .build_number
	@echo "✓ Kernel linked: $@"

-include $(WASM_KERNEL_OBJS:.o=.d)
