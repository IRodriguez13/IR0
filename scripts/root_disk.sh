#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
#
# root_disk.sh — print the userspace root disk that `make run` boots for
# $ARCH (x86-64 or arm64): the ISD profile's packed image when there is one
# ($IR0_ISD_ROOT, $PROFILE or $ISD_PROFILE; with neither set, minimal or else
# a profile that is built), else the repository's disk.img.
# Exits 1, printing nothing, when there is neither.

set -eu

ROOT=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
ARCH=${ARCH:-x86-64}

resolve_isd_root_disk() {
	isd_root=${IR0_ISD_ROOT:-$ROOT/../ISD}
	profile=${PROFILE:-${ISD_PROFILE:-minimal}}
	manifest=$isd_root/scripts/print-artifacts.sh
	command -v bash >/dev/null 2>&1 || return 1
	[ -f "$manifest" ] || return 1
	# ISD layout is per-tuple (e.g. out/aarch64/images/... vs out/x86_64/...).
	isd_manifest_arch=x86_64
	case "$ARCH" in
	arm64 | aarch64) isd_manifest_arch=aarch64 ;;
	esac
	# print-artifacts.sh is bash. Its paths are the profile's packed images.
	root_disk=
	root_ext2=
	root_fs=minix
	while IFS= read -r line; do
		case $line in
		ROOT_DISK=*) root_disk=${line#ROOT_DISK=} ;;
		ROOT_DISK_EXT2=*) root_ext2=${line#ROOT_DISK_EXT2=} ;;
		ROOT_FS=*) root_fs=${line#ROOT_FS=} ;;
		esac
	done <<EOF
$(ARCH="$isd_manifest_arch" PROFILE="$profile" IR0_ROOT="$ROOT" bash "$manifest")
EOF
	case "$root_fs" in
	ext2)
		[ -n "$root_ext2" ] && [ -f "$root_ext2" ] || return 1
		echo "$root_ext2"
		;;
	*)
		[ -n "$root_disk" ] && [ -f "$root_disk" ] || return 1
		echo "$root_disk"
		;;
	esac
	return 0
}

resolve_isd_root_disk && exit 0
# No profile asked for and the default one is not built: a profile that is.
if [ -z "${PROFILE:-}${ISD_PROFILE:-}" ]; then
	isd_arch=x86_64
	case "$ARCH" in
	arm64 | aarch64) isd_arch=aarch64 ;;
	esac
	for dir in "${IR0_ISD_ROOT:-$ROOT/../ISD}/out/$isd_arch/images"/*/; do
		[ -d "$dir" ] || continue
		PROFILE=$(basename "$dir") resolve_isd_root_disk && exit 0
	done
fi
if [ -f "$ROOT/disk.img" ]; then
	echo "$ROOT/disk.img"
	exit 0
fi
exit 1
