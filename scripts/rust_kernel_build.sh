#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Build the IR0 Rust static library for ARCH=x86-64 or ARCH=arm64.
set -eu

ROOT=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
ARCH="${ARCH:-x86-64}"
case "$ARCH" in
x86-64) TARGET="$ROOT/rust/x86_64-ir0-kernel.json" ;;
arm64) TARGET="$ROOT/rust/aarch64-ir0-kernel.json" ;;
*) echo "rust_kernel_build: unsupported ARCH=$ARCH" >&2; exit 2 ;;
esac

OUT="$ROOT/build/rust/$ARCH"
mkdir -p "$OUT"
export IR0_ROOT="$ROOT"

cfg=
if [ "${CONFIG_ENABLE_USB_HOST:-n}" != n ] && [ "$ARCH" = x86-64 ]; then
	cfg="$cfg --cfg ir0_usb"
fi
if [ "${CONFIG_ENABLE_BLUETOOTH:-n}" != n ] && [ "$ARCH" = x86-64 ]; then
	cfg="$cfg --cfg ir0_bluetooth"
fi
export RUSTFLAGS="$cfg"

json_spec=
if cargo +nightly -Z help 2>/dev/null | grep -q 'json-target-spec'; then
	json_spec=-Zjson-target-spec
fi

cd "$ROOT/rust/kernel"
cargo +nightly build --release --target "$TARGET" -Zbuild-std=core $json_spec \
	--target-dir "$OUT/target"

lib=$(find "$OUT/target" -name 'libir0_kernel.a' -type f | head -1)
if [ -z "$lib" ]; then
	echo "rust_kernel_build: libir0_kernel.a missing" >&2
	exit 1
fi
cp "$lib" "$OUT/libir0_kernel.a"
echo "  RUST    $OUT/libir0_kernel.a"
