# SPDX-License-Identifier: GPL-3.0-only
#
# How `make hosted` compiles and links. Read once ALL_OBJS is complete.

# The half that is a program of the host, with the host's libc and flags.
HOSTED_HOST_OBJS = $(patsubst %.c,$(HOSTED_BUILD)/%.o,$(filter-out arch/hosted/host/registers_% arch/hosted/host/stub_%,$(wildcard arch/hosted/host/*.c)) \
	arch/hosted/host/registers_$(ARCH).c arch/hosted/host/stub_$(ARCH).c)
HOSTED_LIST = $(if $(HOSTED_TESTS),$(patsubst build/test/%,%,$(ALL_OBJS_TEST)),$(ALL_OBJS))
HOSTED_KERNEL_OBJS = $(patsubst %.o,$(HOSTED_BUILD)/%.o,$(filter %.o,$(HOSTED_LIST)))
HOSTED_KERNEL_LIBS = $(filter %.a,$(HOSTED_LIST))

# config.h takes CONFIG_* from autoconf.h: after `make clean` it must be made
# from .config before any object, as for the kernel's own objects.
ifneq ($(wildcard $(KERNEL_ROOT)/.config),)
$(HOSTED_KERNEL_OBJS): $(AUTOCONF_HDR)
endif
$(HOSTED_BUILD)/kernel/entry/syscall_decode.o: $(SYSCALL_DECODE_HDR)

# The stub runs in a guest with nothing of libc and no TLS of its own: no
# canary, no calls out of its section, no vector registers.
$(HOSTED_BUILD)/arch/hosted/host/stub_%.o: HOSTED_HOST_CFLAGS = -ffreestanding \
	-fno-stack-protector -fno-builtin -fno-jump-tables \
	-fno-tree-loop-distribute-patterns -mgeneral-regs-only -U_FORTIFY_SOURCE

$(HOSTED_BUILD)/arch/hosted/host/%.o: arch/hosted/host/%.c arch/hosted/host.h
	@mkdir -p $(@D)
	@echo "  HOSTCC  $<"
	@$(HOSTCC) -std=gnu11 -g -O2 -Wall -Wextra -fno-omit-frame-pointer \
		$(HOSTED_HOST_CFLAGS) \
		-fno-pie -DHOSTED_ISA='"$(ARCH)"' \
		$(if $(filter address,$(HOSTED_SAN)),-DIR0_KASAN=1) \
		-MMD -MP -c $< -o $@

# The heap reads its headers, which are red zones to everybody else.
$(HOSTED_BUILD)/mm/alloc/allocator.o: HOSTED_CFLAGS += -fno-sanitize=address

$(HOSTED_BUILD)/%.o: %.c
	@mkdir -p $(@D)
	@echo "  CC      $< (hosted)"
	@$(CC) $(CFLAGS) $(HOSTED_CFLAGS) $(IR0_BUILD_DEFINES) -c $< -o $@

$(HOSTED_BUILD)/%.o: %.cpp
	@mkdir -p $(@D)
	@echo "  CXX     $< (hosted)"
	@g++ $(CXXFLAGS_COMPILE) -c $< -o $@

$(HOSTED_BUILD)/%.o: %.S
	@mkdir -p $(@D)
	@echo "  AS      $< (hosted)"
	@$(CC) $(CFLAGS) -c $< -o $@

# Made by rules of their own, the same for every platform.
$(HOSTED_BUILD)/arch/x86-64/vdso/vdso_blob_embed.o: arch/x86-64/vdso/vdso_blob_embed.o
	@mkdir -p $(@D)
	@cp $< $@

# The kernel has its own memcpy(), printf() and open(): link it by itself
# and leave only the entry points of host.h to be seen by the libc half.
$(HOSTED_BUILD)/kernel.o: $(HOSTED_KERNEL_OBJS) $(HOSTED_KERNEL_LIBS)
	@echo "  LD      $@"
	@$(LD) -m elf_x86_64 -r --defsym=ir0_build_number=$(IR0_BUILD_NUMBER) \
		-o $@.all $(HOSTED_KERNEL_OBJS) $(HOSTED_KERNEL_LIBS)
	@$(OBJCOPY) -w --keep-global-symbol='hosted_*' $@.all $@
	@rm -f $@.all

$(HOSTED_BIN): $(HOSTED_BUILD)/kernel.o $(HOSTED_HOST_OBJS)
	@echo "  HOSTLD  $@"
	@$(HOSTCC) -no-pie $(if $(HOSTED_SAN),-fsanitize=$(HOSTED_SAN)) -o $@ $^ -lrt

-include $(HOSTED_KERNEL_OBJS:.o=.d) $(HOSTED_HOST_OBJS:.o=.d)

$(HOSTED_BUILD)/fs/heartfs/heartfs.o: $(HEART_SRC_BLOB)
