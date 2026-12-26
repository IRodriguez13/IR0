# SPDX-License-Identifier: GPL-3.0-only
#
# How `make wasm` compiles. Read once ALL_OBJS is complete.

WASM_KERNEL_OBJS = $(patsubst %.o,$(WASM_BUILD)/%.o,$(filter %.o,$(ALL_OBJS)))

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

-include $(WASM_KERNEL_OBJS:.o=.d)
