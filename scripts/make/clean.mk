# SPDX-License-Identifier: GPL-3.0-only
#
# `make clean` — remove generated build output, keep sources, disks and caches.

.PHONY: clean

# Trees that only contain generated output (gitignored).
IR0_CLEAN_DIRS := build iso iso_test includes/generated

# Root-level link/boot products (gitignored). Patterns stay narrow so tracked
# assets under dist/, setup/ or Documentation/ are never touched.
IR0_CLEAN_PRODUCTS := \
	kernel-x64.bin kernel-x64-test.bin \
	kernel-x64.iso kernel-x64-test.iso kernel-x64-userspace.iso kernel-x64-conformance.iso kernel-x64-nvme.iso kernel-x64-sata.iso \
	kernel-arm64.bin kernel-arm64.img kernel-arm64-product.bin kernel-arm64-product.img \
	kernel-x64.map kernel-arm64.map kernel-x64.disasm \
	compile_commands.json qemu_debug.log

IR0_CLEAN_TEST_BINS := \
	tests/host/ir0_test_suite tests/kernel_memsafe/ir0_kernel_memsafe

clean:
	@echo "  CLEAN   objects, deps, images, generated headers"
	@rm -rf $(IR0_CLEAN_DIRS)
	@rm -f $(IR0_CLEAN_PRODUCTS) $(IR0_CLEAN_TEST_BINS)
	@find . \( -path ./.git -o -path ./dist -o -path ./out \
		-o -path ./toolchain -o -path ./third-party \
		-o -path ./setup/third-party -o -path ./.cache \
		-o -path ./rust/target \) -prune -o \
		-type f \( -name '*.o' -o -name '*.d' -o -name '*.su' \) \
		-exec rm -f {} +
	@echo "✓ clean done (disk images, toolchain/, staging caches, dist/ and out/ preserved)"
