#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Build kwemu, the arm64 emulator of `make wasm KWEMU=`, from one commit of
# its repository. build_kwemu.sh DIR [jit]
#
# Everything is kept in DIR, outside this tree: Zig (ZIG= takes another one),
# kwemu's source, Zig's caches and the library, whose path is the last line.
# With `jit` it also compiles hot arm64 code to WebAssembly. What is missing
# in DIR is downloaded, from ziglang.org and github.com only.
#
# kwemu is part of https://github.com/pithings/unkernel, GPL-2.0-or-later.
# Only its src/, include/kw_emu.h and build.zig are built for the kernel.
set -eu

COMMIT=613cc77aea5cb1fa7c7e935a1ccac8e67fcc6d33
SOURCE=https://github.com/pithings/unkernel
ZIG_VERSION=0.16.0
# Of zig-x86_64-linux-0.16.0.tar.xz, in https://ziglang.org/download/index.json
ZIG_SHA256=70e49664a74374b48b51e6f3fdfbf437f6395d42509050588bd49abe52ba3d00

ROOT=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
die() {
	echo "✗ build_kwemu: $1" >&2
	exit 1
}

[ $# -ge 1 ] && [ $# -le 2 ] || die "usage: build_kwemu.sh DIR [jit]"
case ${2-} in
'') out=interp options= ;;
jit) out=jit options=-Dkwemu-jit ;;
*) die "usage: build_kwemu.sh DIR [jit]" ;;
esac
for tool in curl git python3 tar; do
	command -v "$tool" >/dev/null || die "$tool is missing"
done
mkdir -p "$1"
dir=$(CDPATH= cd -- "$1" && pwd)

if [ -z "${ZIG-}" ]; then
	name=zig-x86_64-linux-$ZIG_VERSION
	ZIG=$dir/$name/zig
	if [ ! -x "$ZIG" ]; then
		[ "$(uname -sm)" = "Linux x86_64" ] ||
			die "set ZIG= to a Zig $ZIG_VERSION for this machine"
		curl -fsSL -o "$dir/$name.tar.xz" \
			"https://ziglang.org/download/$ZIG_VERSION/$name.tar.xz"
		python3 - "$dir/$name.tar.xz" "$ZIG_SHA256" <<'EOF' || die "wrong checksum: $dir/$name.tar.xz"
import hashlib
import sys

digest = hashlib.sha256()
with open(sys.argv[1], "rb") as f:
    for block in iter(lambda: f.read(1 << 20), b""):
        digest.update(block)
sys.exit(digest.hexdigest() != sys.argv[2])
EOF
		tar -xf "$dir/$name.tar.xz" -C "$dir"
	fi
fi
[ "$("$ZIG" version)" = "$ZIG_VERSION" ] || die "$ZIG is not Zig $ZIG_VERSION"

src=$dir/unkernel
[ -d "$src/.git" ] || git clone -q --filter=blob:none --no-checkout "$SOURCE" "$src"
git -C "$src" cat-file -e "$COMMIT^{commit}" 2>/dev/null || git -C "$src" fetch -q origin
git -C "$src" checkout -q --detach "$COMMIT"
[ -z "$(git -C "$src" status --porcelain)" ] || die "$src has changes of its own"
# The kernel compiles against its copy of the interface.
cmp "$src/include/kw_emu.h" "$ROOT/arch/wasm/kwemu/kw_emu.h" ||
	die "arch/wasm/kwemu/kw_emu.h is not that of kwemu $COMMIT"

# Atomics: the kernel's memory is shared, and the linker refuses an object
# without them.
cd "$src"
ZIG_GLOBAL_CACHE_DIR=$dir/cache/global ZIG_LOCAL_CACHE_DIR=$dir/cache/local \
	"$ZIG" build -j4 -Dkwemu-atomics $options --prefix "$dir/out/$out"
echo "$dir/out/$out/lib/libkwemu.a"
