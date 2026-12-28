# SPDX-License-Identifier: GPL-3.0-only
# IR0 compiled to WebAssembly (scripts/make/platform/wasm.mk): the kernel of a
# browser page. Its programs are arm64 ones, so ARCH is arm64's.
#
#   make wasm                     build/wasm/ir0.wasm (quiet: no boot KTM suite)
#   make wasm KWEMU=libkwemu.a    the same, able to run programs
#   make wasm-debug KWEMU=        build/wasm-debug/ir0.wasm, boot suite on
#   make wasm-run ARGS="..."      boot it in a headless Chrome; the options
#                                 are those of scripts/wasm_run.py
#   make smoke-wasm-boot          boot it to its first program
#   make smoke-wasm-user          a program's system calls, faults, signals,
#                                 on the interpreter of tests/wasm
#   make wasm-tests               the in-kernel test suite
#
# With the emulator, that scripts/build_kwemu.sh builds outside this tree;
# without KWEMU= these two are skipped, and say so:
#   make smoke-wasm-kwemu KWEMU=  compiled programs, static and dynamic
#   make wasm-conformance KWEMU=  the arm64 conformance suite, as init

WASM_MAKE = $(MAKE) PLATFORM=wasm ARCH=arm64

.PHONY: wasm wasm-debug wasm-run smoke-wasm-boot smoke-wasm-user wasm-tests \
	smoke-wasm-kwemu wasm-conformance
wasm:
	@$(WASM_MAKE) build/wasm/ir0.wasm

wasm-debug:
	@$(WASM_MAKE) WASM_DEBUG=1 build/wasm-debug/ir0.wasm

wasm-run: wasm
	@python3 scripts/wasm_run.py $(ARGS)

smoke-wasm-boot:
	@$(WASM_MAKE) KWEMU= build/wasm/ir0.wasm
	@sh tests/smoke/smoke_wasm.sh boot $(HOST_TMP)

smoke-wasm-user:
	@$(WASM_MAKE) WASM_MINI=1 build/wasm-mini/ir0.wasm
	@sh tests/smoke/smoke_wasm.sh user $(HOST_TMP)

# The suite writes on the disk it finds: an empty one.
wasm-tests:
	@$(WASM_MAKE) WASM_TESTS=1 build/wasm-test/ir0.wasm
	@python3 scripts/wasm_run.py --kernel build/wasm-test/ir0.wasm \
		--empty-disk 16 --expect 'TEST_END\|kernel\.ktest\|PASS' \
		--fail 'TEST_END\|kernel\.ktest\|FAIL' \
		--log $(HOST_TMP)/wasm-tests.log
	@echo "  of those, not run: $$(grep -ac 'wasm-tests: not run' $(HOST_TMP)/wasm-tests.log) (tests/wasm/ktest_wrap.c)"

ifeq ($(strip $(KWEMU)),)
smoke-wasm-kwemu wasm-conformance:
	@echo "- $@: SKIPPED, nothing was tested: it needs KWEMU=/path/of/libkwemu.a (scripts/build_kwemu.sh)"
else
smoke-wasm-kwemu: wasm
	@sh tests/smoke/smoke_wasm.sh kwemu $(HOST_TMP)

wasm-conformance: wasm
	@$(MAKE) -C tests/conformance ARCH=arm64 conformance
	@python3 tests/tools/wasm_conformance.py --log $(HOST_TMP)/wasm-conformance.log \
		$(if $(CONF_ONLY),--only "$(CONF_ONLY)")
endif
