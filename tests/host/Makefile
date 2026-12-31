# IR0 Kernel - Test suite Makefile
# Solo se activa con make tests desde la raíz (o make -C tests/host).
# Los tests se compilan con libc del host; no se usan includes del kernel
# para evitar conflictos (stdint, stdarg, etc.). Para tests que enlacen
# código del kernel haría falta un árbol de stubs.

# Repository root (this Makefile lives in tests/host/).
KERNEL_ROOT ?= ../..
CC         = gcc
BASE_CFLAGS = -Wall -Wextra -g -I. -DTEST_HOST -MMD -MP
# idirafter: resolve <ir0/...> after system headers so host <string.h> wins over includes/string.h
HOST_KERNEL_CPPFLAGS = -I$(KERNEL_ROOT) -I$(KERNEL_ROOT)/ktm/include \
	-I$(KERNEL_ROOT)/arch/x86-64/include \
	-I$(KERNEL_ROOT)/arch/arm64/include \
	-I$(KERNEL_ROOT)/arch/arm64/sources \
	-I$(KERNEL_ROOT)/includes/uapi \
	-idirafter $(KERNEL_ROOT)/includes
KERNEL_CFLAGS = $(BASE_CFLAGS) $(HOST_KERNEL_CPPFLAGS)
LDFLAGS    = -pthread

TEST_SRCS  = test_runner.c test_example.c \
	test_pseudo_fs_registry.c test_pseudo_fs_proc_registry.c \
	test_pseudo_fs_children.c test_heartfs_vfs.c test_sysfs_vfs.c \
	test_usb_pci_scan.c \
	test_vfs_backend_contract.c 	test_stat_user_abi.c \
	test_path_resolve_at.c \
	test_path_chroot.c \
	test_ktm_sched_contract.c test_musl_cred_abi.c \
	test_credential_saved_ids.c \
	test_signal_rt_sigaction_abi.c test_syscall_restart_abi.c \
	test_elf_machine_abi.c test_blockdev_facade.c \
	test_arch_irq_facade.c test_arch_mm_pte_facade.c \
	test_open_flags_abi.c test_fcntl_abi.c test_ktm_panic_inventory.c test_ktm_facade_contract.c \
	test_ps2_set1_modifiers.c \
	test_ps2_mouse_pkt.c \
	test_pipe_close_refcount.c \
	test_rtc_calendar.c \
	test_arch_task_contract.c \
	test_pseudo_fs_contract.c \
	test_mm_mirror_contract.c \
	test_netdev_contract.c \
	test_block_backend_contract.c \
	test_usercopy_contract.c \
	test_procfs_linux_abi.c \
	test_pseudo_fs_honesty.c \
	test_backend_mock_contract.c
TEST_SRCS += test_pmm_banks.c test_boot_memory.c test_no_mmu_policy.c
TEST_SRCS += test_oom_policy.c test_mutex.c
TEST_SRCS += test_mm_reclaim.c
TEST_SRCS += test_open_file.c
TEST_SRCS += test_harness_contract.c
TEST_SRCS += test_mm_root_slots.c
# ARM64 firmware contract is pure C and host-testable.
TEST_SRCS += test_arm64_boot_info.c test_arm64_syscall_decode.c \
	test_x86_syscall_decode.c
	TEST_SRCS += test_syscall_table.c
	TEST_SRCS += test_architecture_guard.c
TEST_SRCS += test_utsname_abi.c
TEST_SRCS += test_cpu_topology.c
TEST_SRCS += test_percpu.c
TEST_SRCS += test_spinlock_ticket.c
TEST_SRCS += test_tlb_sync.c
TEST_SRCS += test_swap.c test_bcmgenet.c test_dma_irq.c
TEST_SRCS += test_vbe_boot.c
TEST_SRCS += test_acpi_rsdp.c
TEST_SRCS += test_fault_signal.c
# The freestanding string library is compiled into the host suite under
# ir0_* names so width/precision and alignment fast paths are unit-tested.
TEST_SRCS += test_kernel_string.c
TEST_SRCS += test_crypto.c
TEST_SRCS += test_random.c
TEST_SRCS += test_rbtree.c
TEST_SRCS += test_vt_osc.c
KERNEL_HOST_OBJS = host_pseudo_fs_registry.o host_libfs.o host_heartfs.o host_sysfs.o \
	host_kernfs.o host_ksysfs.o host_base_core.o host_base_cpu.o \
	host_base_topology.o host_base_cacheinfo.o \
	host_usb_host_disabled.o \
	host_kernel_string.o \
	host_rtc_calendar.o \
	host_kmem_stub.o host_serial_stub.o host_klog_stub.o host_pipe_fd_stub.o \
	host_video_stub.o \
	host_open_flags.o \
	host_sysfs_attr_stub.o \
	host_path.o host_pipe.o host_blockdev.o host_genhd.o \
	host_arch_irq_stub.o host_arch_mm_stub.o host_spinlock.o \
	host_ps2_set1.o host_kbd_translate.o host_keymap.o host_ps2_mouse_pkt.o \
	host_vt.o host_vt_stub.o
KERNEL_HOST_OBJS += host_pmm.o host_pmm_stubs.o host_boot_memory.o \
	host_alloc_policy.o host_no_mmu.o
KERNEL_HOST_OBJS += host_oom.o
KERNEL_HOST_OBJS += host_reclaim.o
KERNEL_HOST_OBJS += host_arm64_boot_info.o host_arm64_fdt_reader.o \
	host_arm64_boot_info_platform.o host_arm64_boot_info_devices.o \
	host_arm64_syscall_decode.o \
	host_x86_syscall_decode.o host_arm64_elf_policy.o host_x86_elf_policy.o
KERNEL_HOST_OBJS += host_syscall_table.o
KERNEL_HOST_OBJS += host_file_table.o
KERNEL_HOST_OBJS += host_cpu_topology.o
KERNEL_HOST_OBJS += host_percpu.o
KERNEL_HOST_OBJS += host_mutex.o host_rwsem.o host_wait.o \
	host_registry.o host_registry_lock.o host_cgroup_stub.o
KERNEL_HOST_OBJS += host_tlb_sync.o
KERNEL_HOST_OBJS += host_vbe.o host_fbmem.o host_x86_ioremap.o
KERNEL_HOST_OBJS += host_fault.o
KERNEL_HOST_OBJS += host_swap_header.o host_swap.o host_swap_reclaim.o host_dma.o host_irq_dispatch.o
KERNEL_HOST_OBJS += host_net_dev.o host_net_sysfs.o
KERNEL_HOST_OBJS += host_blake2s.o host_chacha20.o host_random_seam.o host_rbtree.o
KERNEL_HOST_OBJS += host_ktm_console_mock.o \
	host_ktm_video_mock.o host_ktm_audio_mock.o \
	host_ktm_mm_port_mock.o host_ktm_platform_mock.o
TEST_OBJS  = $(TEST_SRCS:.c=.o) $(KERNEL_HOST_OBJS)
TEST_BIN   = ir0_test_suite

# Sibling ISD checkout. A linked worktree (../IR0-wt/<topic>) has no sibling,
# so fall back to the one next to the main checkout.
include $(KERNEL_ROOT)/scripts/make/worktree.mk
IR0_ISD_ROOT ?= $(call ir0_local_path,../ISD)
# Backward-compatible override name; the maintained userspace is ISD.
IR0_USERSPACE_ROOT ?= $(IR0_ISD_ROOT)

.PHONY: all clean memsafe run

all: $(TEST_BIN)

# Compile a kernel object from an explicitly named source.
KERNEL_CC = $(CC) $(KERNEL_CFLAGS) -c -o $@ $<

# Tests in this directory use the implicit %.o: %.c rule.
%.o: %.c
	$(KERNEL_CC)

host_pseudo_fs_registry.o: $(KERNEL_ROOT)/fs/pseudo_fs_registry.c
	$(CC) $(KERNEL_CFLAGS) -include stdio.h -c -o $@ $<

HEART_SRC_BLOB := $(KERNEL_ROOT)/includes/generated/heart_src_blob.h

$(HEART_SRC_BLOB): $(KERNEL_ROOT)/scripts/gen_heart_src_blob.py
	python3 $< --root $(KERNEL_ROOT) --out $@

host_heartfs.o: $(KERNEL_ROOT)/fs/heartfs/heartfs.c $(HEART_SRC_BLOB)
	$(CC) $(KERNEL_CFLAGS) -include stdio.h \
		-DIR0_BUILD_DATE_STRING='"host"' -DIR0_BUILD_TIME_STRING='"host"' \
		-DIR0_BUILD_USER_STRING='"host"' -DIR0_BUILD_HOST_STRING='"host"' \
		-DIR0_BUILD_CC_STRING='"$(CC)"' -c -o $@ $<

host_libfs.o: $(KERNEL_ROOT)/fs/libfs.c
	$(KERNEL_CC)

host_sysfs.o: $(KERNEL_ROOT)/fs/sysfs/sysfs.c
	$(CC) $(KERNEL_CFLAGS) -include stdio.h -DTEST_HOST -c -o $@ $<

host_kernfs.o: $(KERNEL_ROOT)/fs/sysfs/kernfs.c
	$(CC) $(KERNEL_CFLAGS) -include stdio.h -DTEST_HOST -c -o $@ $<

host_ksysfs.o: $(KERNEL_ROOT)/fs/sysfs/ksysfs.c
	$(CC) $(KERNEL_CFLAGS) -include stdio.h -DTEST_HOST -c -o $@ $<

host_base_core.o: $(KERNEL_ROOT)/drivers/base/core.c
	$(CC) $(KERNEL_CFLAGS) -include stdio.h -DTEST_HOST -c -o $@ $<

host_base_cpu.o: $(KERNEL_ROOT)/drivers/base/cpu.c
	$(CC) $(KERNEL_CFLAGS) -include stdio.h -DTEST_HOST -c -o $@ $<

host_base_topology.o: $(KERNEL_ROOT)/drivers/base/topology.c
	$(CC) $(KERNEL_CFLAGS) -include stdio.h -DTEST_HOST -c -o $@ $<

host_base_cacheinfo.o: $(KERNEL_ROOT)/drivers/base/cacheinfo.c
	$(CC) $(KERNEL_CFLAGS) -include stdio.h -DTEST_HOST -c -o $@ $<

host_sysfs_attr_stub.o: host_sysfs_attr_stub.c
	$(CC) $(KERNEL_CFLAGS) -include stdio.h -c -o $@ $<

host_usb_host_disabled.o: $(KERNEL_ROOT)/drivers/usb/usb_host.c
	$(CC) $(KERNEL_CFLAGS) -DCONFIG_ENABLE_USB_HOST=0 -c -o $@ $<

host_kmem_stub.o: host_kmem_stub.c
	$(CC) $(KERNEL_CFLAGS) -c -o $@ $<

host_kernel_string.o: kernel_string_wrapper.c $(KERNEL_ROOT)/lib/string.c
	$(KERNEL_CC)

host_pmm.o: $(KERNEL_ROOT)/mm/alloc/pmm.c $(KERNEL_ROOT)/includes/ir0/pmm.h
	$(CC) $(KERNEL_CFLAGS) -DIR0_DEBUG_PMM=0 -c -o $@ $<

host_boot_memory.o: $(KERNEL_ROOT)/mm/boot/boot_memory.c
	$(KERNEL_CC)

host_vbe.o: host_vbe_seam.c
	$(KERNEL_CC)

host_blake2s.o: $(KERNEL_ROOT)/crypto/blake2s.c
	$(KERNEL_CC)

host_chacha20.o: $(KERNEL_ROOT)/crypto/chacha20.c
	$(KERNEL_CC)

host_random_seam.o: host_random_seam.c $(KERNEL_ROOT)/drivers/char/random.c \
		$(KERNEL_ROOT)/crypto/blake2s.c
	$(KERNEL_CC)

host_rbtree.o: $(KERNEL_ROOT)/lib/rbtree.c $(KERNEL_ROOT)/includes/ir0/rbtree.h
	$(KERNEL_CC)

host_mutex.o: $(KERNEL_ROOT)/kernel/locking/mutex.c
	$(KERNEL_CC)

host_rwsem.o: $(KERNEL_ROOT)/kernel/locking/rwsem.c
	$(KERNEL_CC)

host_registry.o: $(KERNEL_ROOT)/kernel/process/registry.c
	$(KERNEL_CC)

host_registry_lock.o: $(KERNEL_ROOT)/kernel/process/registry_lock.c
	$(KERNEL_CC)

host_wait.o: $(KERNEL_ROOT)/sched/wait.c
	$(KERNEL_CC)

host_fbmem.o: $(KERNEL_ROOT)/drivers/video/fbmem.c
	$(KERNEL_CC)

host_x86_ioremap.o: $(KERNEL_ROOT)/arch/x86-64/sources/ioremap.c
	$(KERNEL_CC)

host_alloc_policy.o: $(KERNEL_ROOT)/mm/alloc/alloc_policy.c
	$(KERNEL_CC)

host_no_mmu.o: $(KERNEL_ROOT)/mm/nommu/no_mmu.c
	$(KERNEL_CC)

host_oom.o: $(KERNEL_ROOT)/mm/reclaim/oom.c
	$(KERNEL_CC)

host_reclaim.o: $(KERNEL_ROOT)/mm/reclaim/reclaim.c
	$(KERNEL_CC)

host_pipe_fd_stub.o: host_pipe_fd_stub.c
	$(CC) $(BASE_CFLAGS) -c -o $@ $<

host_cgroup_stub.o: host_cgroup_stub.c
	$(CC) $(BASE_CFLAGS) -c -o $@ $<

host_path.o: $(KERNEL_ROOT)/fs/path.c
	$(KERNEL_CC)

host_arm64_boot_info.o: $(KERNEL_ROOT)/arch/arm64/sources/boot_info.c
	$(KERNEL_CC)

host_arm64_fdt_reader.o: $(KERNEL_ROOT)/arch/arm64/sources/fdt_reader.c
	$(KERNEL_CC)

host_arm64_boot_info_platform.o: $(KERNEL_ROOT)/arch/arm64/sources/boot_info_platform.c
	$(KERNEL_CC)

host_arm64_boot_info_devices.o: $(KERNEL_ROOT)/arch/arm64/sources/boot_info_devices.c
	$(KERNEL_CC)

# Syscall-number consumers see exactly one ISA's exported <asm/unistd.h>.
host_x86_syscall_decode.o test_x86_syscall_decode.o test_musl_cred_abi.o: \
	BASE_CFLAGS += -I$(KERNEL_ROOT)/arch/x86-64/include/uapi
host_arm64_syscall_decode.o: BASE_CFLAGS += -I$(KERNEL_ROOT)/arch/arm64/include/uapi

# One decoder for every ISA (kernel/entry/syscall_decode.c), built once per
# ISA against that ISA's <asm/unistd.h>.
SYSCALL_DECODE_HDR := $(KERNEL_ROOT)/includes/generated/syscall_decode.h

$(SYSCALL_DECODE_HDR): $(KERNEL_ROOT)/scripts/gen_syscall_decode.py \
	$(KERNEL_ROOT)/includes/ir0/syscall_id.h
	python3 $(KERNEL_ROOT)/scripts/gen_syscall_decode.py \
		--id-header $(KERNEL_ROOT)/includes/ir0/syscall_id.h --out $@

host_arm64_syscall_decode.o: $(KERNEL_ROOT)/kernel/entry/syscall_decode.c \
	$(SYSCALL_DECODE_HDR) \
	$(KERNEL_ROOT)/arch/arm64/include/uapi/asm/unistd.h
	$(KERNEL_CC)

host_x86_syscall_decode.o: $(KERNEL_ROOT)/kernel/entry/syscall_decode.c \
	$(SYSCALL_DECODE_HDR) \
	$(KERNEL_ROOT)/arch/x86-64/include/uapi/asm/unistd_ir0.h \
	$(KERNEL_ROOT)/arch/x86-64/include/uapi/asm/unistd.h
	$(CC) $(KERNEL_CFLAGS) \
		-Dsyscall_decode_number=x86_test_syscall_decode_number -c -o $@ $<

host_syscall_table.o: $(KERNEL_ROOT)/kernel/entry/syscall_table.c \
	$(KERNEL_ROOT)/includes/ir0/syscall_table.h
	$(KERNEL_CC)

host_file_table.o: $(KERNEL_ROOT)/fs/file_table.c
	$(KERNEL_CC)

host_cpu_topology.o: $(KERNEL_ROOT)/smp/cpu_topology.c
	$(KERNEL_CC)

host_percpu.o: $(KERNEL_ROOT)/smp/percpu.c
	$(KERNEL_CC)

host_tlb_sync.o: $(KERNEL_ROOT)/mm/paging/tlb_sync.c
	$(KERNEL_CC)

host_swap_header.o: $(KERNEL_ROOT)/mm/swap/swap_header.c
	$(KERNEL_CC)

host_swap.o: $(KERNEL_ROOT)/mm/swap/swap.c
	$(KERNEL_CC)

host_swap_reclaim.o: $(KERNEL_ROOT)/mm/swap/swap_reclaim.c
	$(KERNEL_CC)

host_dma.o: $(KERNEL_ROOT)/arch/x86-64/sources/dma.c
	$(KERNEL_CC)

host_irq_dispatch.o: $(KERNEL_ROOT)/kernel/irq/irq_dispatch.c
	$(KERNEL_CC)

host_net_sysfs.o: $(KERNEL_ROOT)/net/net-sysfs.c
	$(KERNEL_CC)

host_net_dev.o: $(KERNEL_ROOT)/net/dev.c
	$(KERNEL_CC)

host_ktm_console_mock.o: $(KERNEL_ROOT)/ktm/mocks/console/ktm_console_mock.c
	$(KERNEL_CC)

host_ktm_video_mock.o: $(KERNEL_ROOT)/ktm/mocks/video/ktm_video_mock.c
	$(KERNEL_CC)

host_ktm_audio_mock.o: $(KERNEL_ROOT)/ktm/mocks/audio/ktm_audio_mock.c
	$(KERNEL_CC)

host_ktm_mm_port_mock.o: $(KERNEL_ROOT)/ktm/mocks/mm/ktm_mm_port_mock.c
	$(KERNEL_CC)

host_ktm_platform_mock.o: $(KERNEL_ROOT)/ktm/mocks/platform/ktm_platform_mock.c
	$(KERNEL_CC)

host_arm64_elf_policy.o: $(KERNEL_ROOT)/arch/arm64/sources/elf_policy.c
	$(CC) $(KERNEL_CFLAGS) \
		-Delf_machine_supported=arm64_test_elf_machine_supported \
		-c -o $@ $<

host_x86_elf_policy.o: $(KERNEL_ROOT)/arch/x86-64/sources/elf_policy.c
	$(CC) $(KERNEL_CFLAGS) \
		-Delf_machine_supported=x86_test_elf_machine_supported \
		-c -o $@ $<

host_fault.o: $(KERNEL_ROOT)/kernel/panic/fault.c $(KERNEL_ROOT)/includes/ir0/fault.h
	$(KERNEL_CC)

test_arm64_syscall_decode.o: test_arm64_syscall_decode.c \
	$(KERNEL_ROOT)/includes/ir0/syscall_id.h
	$(KERNEL_CC)

test_x86_syscall_decode.o: test_x86_syscall_decode.c \
	$(KERNEL_ROOT)/includes/ir0/syscall_id.h \
	$(KERNEL_ROOT)/includes/uapi/ir0/syscall_linux.h \
	$(KERNEL_ROOT)/arch/x86-64/include/uapi/asm/unistd_ir0.h
	$(KERNEL_CC)

test_syscall_table.o: test_syscall_table.c \
	$(KERNEL_ROOT)/includes/ir0/syscall_table.h
	$(KERNEL_CC)

test_utsname_abi.o: test_utsname_abi.c \
	$(KERNEL_ROOT)/includes/ir0/utsname.h
	$(KERNEL_CC)

host_pipe.o: $(KERNEL_ROOT)/fs/pipe.c
	$(CC) $(KERNEL_CFLAGS) -DIR0_DEBUG_PROC=0 -c -o $@ $<

host_blockdev.o: $(KERNEL_ROOT)/drivers/block/blockdev.c
	$(CC) $(KERNEL_CFLAGS) -DTEST_HOST -c -o $@ $<

host_genhd.o: $(KERNEL_ROOT)/drivers/block/genhd.c
	$(CC) $(KERNEL_CFLAGS) -DTEST_HOST -c -o $@ $<

host_arch_irq_stub.o: host_arch_irq_stub.c
	$(CC) $(BASE_CFLAGS) -c -o $@ $<

host_arch_mm_stub.o: host_arch_mm_stub.c
	$(CC) $(BASE_CFLAGS) -c -o $@ $<

host_spinlock.o: $(KERNEL_ROOT)/kernel/locking/spinlock.c
	$(KERNEL_CC)

host_ps2_set1.o: $(KERNEL_ROOT)/drivers/input/ps2_set1.c
	$(KERNEL_CC)

host_keymap.o: $(KERNEL_ROOT)/drivers/input/keymap.c
	$(KERNEL_CC)

host_kbd_translate.o: $(KERNEL_ROOT)/drivers/tty/vt/kbd_translate.c
	$(KERNEL_CC)

host_ps2_mouse_pkt.o: $(KERNEL_ROOT)/drivers/input/ps2_mouse_pkt.c
	$(KERNEL_CC)

host_vt.o: $(KERNEL_ROOT)/drivers/tty/vt/vt.c
	$(CC) $(KERNEL_CFLAGS) -I$(KERNEL_ROOT)/drivers -c -o $@ $<

host_vt_stub.o: host_vt_stub.c
	$(KERNEL_CC)

host_rtc_calendar.o: $(KERNEL_ROOT)/drivers/rtc/rtc_calendar.c
	$(KERNEL_CC)

test_runner.o: test_runner.c
	$(CC) $(BASE_CFLAGS) -c -o $@ $<

test_blockdev_facade.o: test_blockdev_facade.c
	$(CC) $(KERNEL_CFLAGS) -DTEST_HOST -c -o $@ $<

host_open_flags.o: $(KERNEL_ROOT)/fs/open_flags.c
	$(KERNEL_CC)

test_ktm_panic_inventory.o: test_ktm_panic_inventory.c
	$(CC) $(BASE_CFLAGS) -c -o $@ $<

test_arch_irq_facade.o: test_arch_irq_facade.c
	$(CC) $(BASE_CFLAGS) -c -o $@ $<

test_arch_mm_pte_facade.o: test_arch_mm_pte_facade.c
	$(CC) $(BASE_CFLAGS) -c -o $@ $<

test_example.o: test_example.c
	$(CC) $(BASE_CFLAGS) -c -o $@ $<

test_stat_user_abi.o: test_stat_user_abi.c
	$(CC) $(BASE_CFLAGS) -c -o $@ $<

test_ktm_sched_contract.o: test_ktm_sched_contract.c
	$(CC) $(BASE_CFLAGS) -c -o $@ $<

test_harness_contract.o: test_harness_contract.c
	$(CC) $(BASE_CFLAGS) -c -o $@ $<

-include $(TEST_OBJS:.o=.d)

$(TEST_BIN): $(TEST_OBJS)
	$(CC) -o $@ $(TEST_OBJS) $(LDFLAGS)

run: $(TEST_BIN)
	./$(TEST_BIN)

memsafe: $(TEST_BIN)
	valgrind --leak-check=full --error-exitcode=1 ./$(TEST_BIN)

clean:
	rm -f $(TEST_OBJS) $(TEST_OBJS:.o=.d) $(TEST_BIN)
