#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Boot IR0 in a browser's worker from a small ext2 disk with a program of
# tests/wasm as /sbin/init. smoke_wasm.sh boot|user|kwemu DIR
#
# boot: the kernel without an emulator, build/wasm: from the disk to the
#       first instruction of init, that it cannot run and says so.
# user: the kernel with the interpreter of tests/wasm, build/wasm-mini: init
#       runs, and turns the machine off. Both with init.S.
# kwemu: build/wasm with the real emulator (KWEMU=): guest.c, compiled for
#       glibc, as a static init and as a program that it runs, dynamic.
set -eu

ROOT=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
mode=$1
tmp=$(mktemp -d "$2/ir0-wasm.XXXXXX")
trap 'rm -rf "$tmp"' EXIT INT TERM

CROSS=${CROSS_ARM64:-aarch64-linux-gnu-}
PATH=$PATH:/sbin:/usr/sbin
for tool in "${CROSS}gcc" mke2fs; do
	command -v "$tool" >/dev/null || {
		echo "✗ smoke_wasm: $tool is missing; run: make deptest" >&2
		exit 2
	}
done

mkdir -p "$tmp/root/sbin" "$tmp/root/proc" "$tmp/root/sys" "$tmp/root/dev" \
	"$tmp/root/tmp"
if [ "$mode" = kwemu ]; then
	mkdir "$tmp/root/bin" "$tmp/root/lib"
	"${CROSS}gcc" -O2 -Wall -static -o "$tmp/root/sbin/init" \
		"$ROOT/tests/wasm/guest.c" -lm
	"${CROSS}gcc" -O2 -Wall -o "$tmp/root/bin/dynamic" \
		"$ROOT/tests/wasm/guest.c" -lm
	for lib in ld-linux-aarch64.so.1 libc.so.6 libm.so.6; do
		cp -L "$("${CROSS}gcc" -print-file-name=$lib)" "$tmp/root/lib/"
	done
else
	"${CROSS}gcc" -nostdlib -static -Wl,--build-id=none \
		-o "$tmp/root/sbin/init" "$ROOT/tests/wasm/init.S"
fi
mke2fs -q -F -t ext2 -b 1024 -d "$tmp/root" "$tmp/root.img" 16384

case $mode in
boot)
	kernel=$ROOT/build/wasm/ir0.wasm
	expect='(?s)EXT2_MOUNT_OK.*KTM_SUITE_OK.*INIT_EXEC_LOADED_OK.*no arm64 emulator is linked in'
	;;
user)
	kernel=$ROOT/build/wasm-mini/ir0.wasm
	expect='(?s)ok 1 .*ok 2 .*ok 3 .*ok 4 .*ok 5 .*ok 6 .*ok 7 .*wasm init: all 7 done'
	;;
kwemu)
	kernel=$ROOT/build/wasm/ir0.wasm
	expect='(?s)ok 7 static.*ok 7 dynamic.*ok 8 static.*wasm guest: all done'
	;;
*)
	echo "usage: smoke_wasm.sh boot|user|kwemu DIR" >&2
	exit 2
	;;
esac
python3 "$ROOT/scripts/wasm_run.py" --kernel "$kernel" --mem 128 \
	--disk "$tmp/root.img" --cmdline root=/dev/vda --expect "$expect" \
	--log "$2/smoke-wasm-$mode.log" --timeout 60
echo "✓ smoke-wasm-$mode"
