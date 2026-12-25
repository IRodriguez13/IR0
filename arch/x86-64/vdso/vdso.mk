# SPDX-License-Identifier: GPL-3.0-only
# The x86-64 vDSO, embedded in the kernel as vdso_blob_embed.o.

VDSO_X86_DIR = arch/x86-64/vdso
VDSO_X86_CFLAGS = -m64 -O2 -fPIC -ffreestanding -fno-stack-protector -fno-builtin \
	-nostdlib -fvisibility=hidden -fasynchronous-unwind-tables -Wall -Wextra \
	-I$(KERNEL_ROOT)/includes -I$(KERNEL_ROOT)/includes/uapi \
	-I$(KERNEL_ROOT)/arch/x86-64/include/uapi -I$(KERNEL_ROOT)/arch/x86-64/include -MMD -MP

$(VDSO_X86_DIR)/vclock_gettime.o: $(VDSO_X86_DIR)/vclock_gettime.c
	@echo "  CC      $< (vDSO)"
	@gcc $(VDSO_X86_CFLAGS) -c $< -o $@

-include $(VDSO_X86_DIR)/vclock_gettime.d

$(VDSO_X86_DIR)/vdso.so: $(VDSO_X86_DIR)/vclock_gettime.o $(VDSO_X86_DIR)/vdso.lds $(VDSO_X86_DIR)/vdso.ver
	@echo "  LD      $@ (vDSO)"
	@ld -m elf_x86_64 -shared -nostdlib -soname=linux-vdso.so.1 --hash-style=both \
		--eh-frame-hdr -z max-page-size=4096 --version-script=$(VDSO_X86_DIR)/vdso.ver \
		-T $(VDSO_X86_DIR)/vdso.lds -o $@ $<

$(VDSO_X86_DIR)/vdso_blob_embed.o: $(VDSO_X86_DIR)/vdso.so
	@echo "  OBJCOPY $< → $@"
	@cd $(VDSO_X86_DIR) && objcopy -I binary -O elf64-x86-64 -B i386:x86-64 \
		--rename-section .data=.rodata,alloc,load,readonly,data,contents \
		--add-section .note.GNU-stack=/dev/null \
		--set-section-flags .note.GNU-stack=noload,readonly \
		vdso.so vdso_blob_embed.o
