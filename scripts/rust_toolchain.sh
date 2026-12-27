#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Choose a Rust toolchain that can build the kernel: nightly, with rust-src,
# so -Zbuild-std and a .json target work. The name is not fixed: rustup may
# call it nightly, nightly-<date>, or the default compiler may already be one.
#
#   scripts/rust_toolchain.sh            toolchain name, or empty for the default rustc
#   scripts/rust_toolchain.sh --rustc    the rustc that toolchain runs
#   scripts/rust_toolchain.sh --cargo    the cargo that toolchain runs
set -eu

cargo_bin=${CARGO_HOME:-$HOME/.cargo}/bin
PATH="$cargo_bin:$PATH"
export PATH

die() { echo "rust_toolchain: $*" >&2; exit 1; }

# @tc is a rustup name, or empty for the rustc on PATH.
usable() {
	tc=$1
	if [ -n "$tc" ]; then
		rustc +"$tc" -Z unstable-options --version >/dev/null 2>&1 || return 1
		sys=$(rustc +"$tc" --print sysroot 2>/dev/null) || return 1
	else
		command -v rustc >/dev/null 2>&1 || return 1
		rustc -Z unstable-options --version >/dev/null 2>&1 || return 1
		sys=$(rustc --print sysroot 2>/dev/null) || return 1
	fi
	[ -f "$sys/lib/rustlib/src/rust/library/core/src/lib.rs" ]
}

pick() {
	if [ -n "${IR0_RUST_TOOLCHAIN:-}" ]; then
		usable "$IR0_RUST_TOOLCHAIN" || die "$IR0_RUST_TOOLCHAIN cannot build the kernel (need nightly and rust-src)"
		echo "$IR0_RUST_TOOLCHAIN"
		return
	fi
	if usable nightly; then
		echo nightly
		return
	fi
	if command -v rustup >/dev/null 2>&1; then
		# "nightly-2026-07-26-x86_64-..." and the host nightly both qualify.
		# Prefer a name that says nightly, then any other that can build.
		list=$(rustup toolchain list)
		for pass in nightly any; do
			while read -r name rest; do
				name=${name%% *}
				[ -n "$name" ] || continue
				if [ "$pass" = nightly ]; then
					case "$name" in nightly*) ;; *) continue ;; esac
				fi
				if usable "$name"; then
					echo "$name"
					return
				fi
			done <<EOF
$list
EOF
		done
	fi
	if usable ""; then
		echo ""
		return
	fi
	die "no Rust nightly with rust-src: rustup toolchain install nightly && rustup component add rust-src --toolchain nightly"
}

toolchain=$(pick)
mode=${1:-}
case "$mode" in
"")
	printf '%s\n' "$toolchain"
	;;
--rustc)
	if [ -n "$toolchain" ]; then
		rustup which rustc --toolchain "$toolchain" 2>/dev/null || command -v rustc
	else
		command -v rustc
	fi
	;;
--cargo)
	if [ -n "$toolchain" ]; then
		rustup which cargo --toolchain "$toolchain" 2>/dev/null || command -v cargo
	else
		command -v cargo
	fi
	;;
*)
	die "usage: $0 [--rustc|--cargo]"
	;;
esac
