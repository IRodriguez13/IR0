# SPDX-License-Identifier: GPL-3.0-only
# The arm64 vDSO, embedded in the kernel as vdso_blob_embed.o.

VDSO_ARM64_DIR = arch/arm64/vdso
VDSO_ARM64_CROSS ?= aarch64-linux-gnu-
VDSO_ARM64_CFLAGS = -O2 -fPIC -ffreestanding -fno-stack-protector -fno-builtin \
	-nostdlib -fvisibility=hidden -fasynchronous-unwind-tables -Wall -Wextra \
	-I$(KERNEL_ROOT)/includes -I$(KERNEL_ROOT)/includes/uapi \
	-I$(KERNEL_ROOT)/arch/arm64/include/uapi -I$(KERNEL_ROOT)/arch/arm64/include -MMD -MP

$(VDSO_ARM64_DIR)/vclock_gettime.o: $(VDSO_ARM64_DIR)/vclock_gettime.c
	@echo "  CC      $< (vDSO)"
	@$(VDSO_ARM64_CROSS)gcc $(VDSO_ARM64_CFLAGS) -c $< -o $@

-include $(VDSO_ARM64_DIR)/vclock_gettime.d

$(VDSO_ARM64_DIR)/vdso.so: $(VDSO_ARM64_DIR)/vclock_gettime.o $(VDSO_ARM64_DIR)/vdso.lds $(VDSO_ARM64_DIR)/vdso.ver
	@echo "  LD      $@ (vDSO)"
	@$(VDSO_ARM64_CROSS)ld -m aarch64linux -shared -nostdlib -soname=linux-vdso.so.1 \
		--hash-style=both --eh-frame-hdr -z max-page-size=4096 \
		--version-script=$(VDSO_ARM64_DIR)/vdso.ver -T $(VDSO_ARM64_DIR)/vdso.lds -o $@ $<

$(VDSO_ARM64_DIR)/vdso_blob_embed.o: $(VDSO_ARM64_DIR)/vdso.so
	@echo "  OBJCOPY $< → $@"
	@cd $(VDSO_ARM64_DIR) && $(VDSO_ARM64_CROSS)objcopy -I binary -O elf64-littleaarch64 \
		-B aarch64 --rename-section .data=.rodata,alloc,load,readonly,data,contents \
		--add-section .note.GNU-stack=/dev/null \
		--set-section-flags .note.GNU-stack=noload,readonly \
		vdso.so vdso_blob_embed.o
