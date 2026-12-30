#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Build the IR0 Rust static library for ARCH=x86-64, arm64 or wasm.
set -eu

ROOT=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
ARCH="${ARCH:-x86-64}"
case "$ARCH" in
x86-64) TARGET="$ROOT/rust/x86_64-ir0-kernel.json" ;;
arm64) TARGET="$ROOT/rust/aarch64-ir0-kernel.json" ;;
wasm) TARGET="$ROOT/rust/wasm64-ir0-kernel.json" ;;
*) echo "rust_kernel_build: unsupported ARCH=$ARCH" >&2; exit 2 ;;
esac

OUT="${IR0_RUST_OUT:-$ROOT/build/rust/$ARCH}"
mkdir -p "$OUT"
export IR0_ROOT="$ROOT" ARCH

cfg=
if [ "${CONFIG_ENABLE_USB_HOST:-n}" != n ] && [ "$ARCH" = x86-64 ]; then
	cfg="$cfg --cfg ir0_usb"
fi
if [ "${CONFIG_ENABLE_BLUETOOTH:-n}" != n ] && [ "$ARCH" = x86-64 ]; then
	cfg="$cfg --cfg ir0_bluetooth"
fi
if [ "${CONFIG_ENABLE_STORAGE_ATA_BLOCK:-n}" != n ] && [ "$ARCH" = x86-64 ]; then
	cfg="$cfg --cfg ir0_ata"
fi
if [ "${CONFIG_ENABLE_FS_VFAT:-n}" != n ]; then
	cfg="$cfg --cfg ir0_vfat"
fi
if [ "${CONFIG_ENABLE_SOUND:-n}" != n ]; then
	cfg="$cfg --cfg ir0_sound"
fi
if [ "${CONFIG_ENABLE_NETWORKING:-n}" != n ]; then
	cfg="$cfg --cfg ir0_net"
	if [ "${CONFIG_DRV_NIC_VIRTIO_NET:-n}" != n ]; then
		cfg="$cfg --cfg ir0_virtio_net"
	fi
	# The PC's NIC table names it; arm64 has no PCI bus yet.
	if [ "${CONFIG_DRV_NIC_E1000:-n}" != n ] && [ "$ARCH" = x86-64 ]; then
		cfg="$cfg --cfg ir0_e1000"
	fi
fi
export RUSTFLAGS="$cfg"

toolchain=$("$ROOT/scripts/rust_toolchain.sh")
if [ -n "$toolchain" ]; then
	set -- +"$toolchain"
else
	set --
fi

json_spec=
if cargo "$@" -Z help 2>/dev/null | grep -q 'json-target-spec'; then
	json_spec=-Zjson-target-spec
fi

cd "$ROOT/rust/kernel"
cargo "$@" build --release --target "$TARGET" -Zbuild-std=core $json_spec \
	--target-dir "$OUT/target"

lib=$(find "$OUT/target" -name 'libir0_kernel.a' -type f | head -1)
if [ -z "$lib" ]; then
	echo "rust_kernel_build: libir0_kernel.a missing" >&2
	exit 1
fi

# The kernel keeps the user's floating point registers only when it switches
# tasks: its own code must not touch them, as -mno-sse and
# -mgeneral-regs-only ensure for C.
case "$ARCH" in
x86-64) dump=objdump; fp='%[xyz]mm[0-9]' ;;
arm64) dump=aarch64-linux-gnu-objdump; fp='[[:space:],{[][vqdshb][0-9]+[],.[:space:]]' ;;
wasm) dump=true; fp='no registers' ;;
esac
# Branch targets are hexadecimal numbers that look like register names.
"$dump" -d --no-show-raw-insn "$lib" |
	sed 's/[0-9a-f]* <[^>]*>//g' > "$OUT/libir0_kernel.dis"
if grep -m 3 -E "^ +[0-9a-f]+:.*$fp" "$OUT/libir0_kernel.dis" >&2; then
	echo "rust_kernel_build: Rust code uses floating point registers" >&2
	exit 1
fi
rm -f "$OUT/libir0_kernel.dis"

cp "$lib" "$OUT/libir0_kernel.a"
echo "  RUST    $OUT/libir0_kernel.a"
