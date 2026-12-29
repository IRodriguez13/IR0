#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
#
# run_qemu.sh — boot an IR0 artifact that is already on disk.
#
# This script never invokes make and never depends on ISD. It resolves the
# product from ARCH/BOARD, validates the QEMU machine, and then execs QEMU.
#
#   scripts/run_qemu.sh gui|console|debug|fullscreen|gdb
#
# Environment:
#   ARCH=x86-64|arm64       target architecture (default: .config / x86-64)
#   BOARD=qemu-virt          ARM64 board (default: qemu-virt; Raspberry Pi
#                           boards are build-only)
#   IR0_PRODUCT=path        explicit product (default: per ARCH/BOARD)
#   DISK=path|none          raw root disk (x86 IDE; arm64 virt virtio-blk "vda")
#                           default: ISD profile image when present, else disk.img (x86
#                           requires a disk; arm64 virt keeps DISK optional)
#   QEMU=path               explicit QEMU binary
#   IR0_MEM=512M|1G|...     guest memory (default: 512M x86, 1G ARM64)
#   IR0_NET=0               disable the default user-mode NIC
#   IR0_DENNIS_9P=0         disable the host tree 9p share
#   IR0_DISPLAY=sdl|gtk|... window of the gui mode (x86; default: sdl where QEMU
#                           has it, else gtk)
#   IR0_AUDIO=hda|sb16|0    sound card (x86 only; default: hda, an Intel HDA for
#                           /dev/snd; sb16: SB16 and AdLib for /dev/audio)
#   QEMU_AUDIO_BACKEND=...  where QEMU plays it (default: the sound server that
#                           the host runs, else none, a card nobody hears)
#   IR0_QEMU_EXTRA="..."    extra arguments appended verbatim
#
# Keep this POSIX: contributors run it on Linux, BSD and macOS hosts.

set -eu

usage() {
	cat <<'EOF'
usage: scripts/run_qemu.sh [gui|console|debug|fullscreen|gdb]

Boots the artifact already built for ARCH/BOARD. It never invokes make.
Build it first with:
  make ir0 x86-64
  make ir0 arm64
EOF
}

MODE="${1:-gui}"
case "$MODE" in
gui | console | debug | fullscreen | gdb) ;;
-h | --help | help)
	usage
	exit 0
	;;
*)
	usage >&2
	exit 2
	;;
esac

ROOT=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
cd "$ROOT"

ARCH="${ARCH:-}"
BOARD="${BOARD:-}"
PRODUCT="${IR0_PRODUCT:-}"
DISK="${DISK:-}"

# Resolve the architecture from .config when the caller did not pass one.
if [ -z "$ARCH" ]; then
	if [ -f "$ROOT/.config" ] && grep -q '^CONFIG_ARCH_ARM64=y' "$ROOT/.config"; then
		ARCH=arm64
	else
		ARCH=x86-64
	fi
fi
case "$ARCH" in
x86_64 | amd64) ARCH=x86-64 ;;
aarch64) ARCH=arm64 ;;
x86-64 | arm64) ;;
*)
	echo "✗ run: unsupported ARCH=$ARCH (use x86-64 or arm64)" >&2
	exit 2
	;;
esac

# BOARD is only meaningful on ARM64. Keep qemu-virt as the default so
# `make run ARCH=arm64` matches `make ir0 ARCH=arm64`.
if [ "$ARCH" = arm64 ]; then
	BOARD="${BOARD:-qemu-virt}"
	case "$BOARD" in
	qemu-virt) ;;
	rpi3 | rpi4 | rpi5)
		echo "✗ run: BOARD=$BOARD is build-only (make ir0 arm64 $BOARD)" >&2
		echo "  QEMU runs the qemu-virt product kernel: make run arm64" >&2
		exit 2
		;;
	*)
		echo "✗ run: unsupported BOARD=$BOARD" >&2
		echo "  valid: qemu-virt, rpi3, rpi4, rpi5" >&2
		exit 2
		;;
	esac
else
	BOARD=""
fi

# Product resolution. qemu-virt boots the raw Linux Image so QEMU's
# bootloader passes the DTB in x0. An ELF -kernel leaves x0 clear.
if [ -z "$PRODUCT" ]; then
	if [ "$ARCH" = arm64 ]; then
		PRODUCT="kernel-arm64.img"
	else
		PRODUCT="kernel-x64.iso"
	fi
fi
case "$PRODUCT" in
/*) ;;
*) PRODUCT="$ROOT/$PRODUCT" ;;
esac

if [ ! -f "$PRODUCT" ]; then
	echo "✗ run: product not built: $PRODUCT" >&2
	if [ "$ARCH" = arm64 ]; then
		echo "  build it: make ir0 arm64" >&2
	else
		echo "  build it: make ir0 x86-64" >&2
	fi
	exit 1
fi

# Disk is optional only with DISK=none. On x86 the userspace root is the ISD
# profile image. The repo's disk.img is a local Minix volume and often has no
# /sbin/init; attaching it hides the ISD root and boots a kernel with no shell.
NO_DISK=0
case "$DISK" in
none | -) DISK=""; NO_DISK=1 ;;
esac

if [ -z "$DISK" ] && [ "$NO_DISK" = 0 ] && [ "$ARCH" = x86-64 ]; then
	DISK=$(ARCH="$ARCH" "$ROOT/scripts/root_disk.sh" || true)
	if [ -z "$DISK" ]; then
		echo "✗ run: no userspace disk for x86-64" >&2
		echo "  build one: make -C \"\${IR0_ISD_ROOT:-../ISD}\" image-minix PROFILE=minimal" >&2
		echo "  or pass DISK=<image>  (DISK=none boots the kernel alone)" >&2
		exit 1
	fi
fi
# ARM64 qemu-virt: optional virtio-blk root (the kernel mounts vda with root=/dev/vda).
if [ -z "$DISK" ] && [ "$NO_DISK" = 0 ] && [ "$ARCH" = arm64 ]; then
	DISK=$(ARCH="$ARCH" "$ROOT/scripts/root_disk.sh" || true)
fi
if [ -n "$DISK" ] && [ ! -f "$DISK" ]; then
	echo "✗ run: disk image not found: $DISK" >&2
	exit 1
fi

if [ -n "${QEMU:-}" ]; then
	qemu=$QEMU
elif [ "$ARCH" = arm64 ]; then
	qemu=qemu-system-aarch64
else
	qemu=qemu-system-x86_64
fi
if ! command -v "$qemu" >/dev/null 2>&1; then
	echo "✗ run: QEMU not found: $qemu" >&2
	echo "  install qemu-system-$([ "$ARCH" = arm64 ] && echo aarch64 || echo x86_64)" >&2
	exit 1
fi

MEM="${IR0_MEM:-}"
if [ -z "$MEM" ]; then
	if [ "$ARCH" = arm64 ]; then MEM=1G; else MEM=512M; fi
fi

# Validate the machine before QEMU prints a wall of text.
if [ "$ARCH" = arm64 ]; then
	MACHINE=virt
	if ! "$qemu" -machine help 2>/dev/null | awk '{print $1}' | grep -qx "$MACHINE"; then
		echo "✗ run: $qemu has no '$MACHINE' machine" >&2
		echo "  available ARM machines:" >&2
		"$qemu" -machine help 2>/dev/null | awk '{print "    " $1}' >&2 || true
		exit 1
	fi
fi

set -- -m "$MEM" -smp "${QEMU_SMP:-1}"

if [ "$ARCH" = arm64 ]; then
	set -- "$@" -M "$MACHINE" -kernel "$PRODUCT" -no-reboot
	set -- "$@" -cpu cortex-a57
	# Modern virtio-mmio. A NIC is enough for the probe; a block
	# device is only present when the caller passes one.
	set -- "$@" -global virtio-mmio.force-legacy=false
	if [ -n "$DISK" ]; then
		set -- "$@" -drive "file=$DISK,format=raw,if=none,id=ir0_root" \
			-device virtio-blk-device,drive=ir0_root \
			-append "root=/dev/vda"
	fi
	if [ "${IR0_NET:-1}" != 0 ]; then
		set -- "$@" -netdev user,id=net0 \
			-device virtio-net-device,netdev=net0
	fi
	case "$MODE" in
	gdb)
		set -- "$@" -serial stdio -display none -s -S
		;;
	*)
		# The ARM64 early console is PL011 serial; there is no framebuffer yet.
		set -- "$@" -nographic
		;;
	esac
else
	# The host's own CPU where it can: IR0_KVM=0 emulates it.
	if [ "${IR0_KVM:-1}" != 0 ] && [ "$(uname -m)" = x86_64 ] &&
		[ -r /dev/kvm ] && [ -w /dev/kvm ]; then
		set -- "$@" -enable-kvm -cpu host
	fi
	set -- "$@" -cdrom "$PRODUCT" -no-reboot \
		-device isa-debug-exit,iobase=0xf4,iosize=0x04
	if [ -n "$DISK" ]; then
		set -- "$@" -drive "file=$DISK,format=raw,if=ide,index=0"
	fi
	case "$MODE" in
	gui)
		# virtio-gpu has a DRM driver, which desktops ask for. QEMU's GTK
		# window opens at 640x480 and tells the card that this is the
		# monitor, so a desktop (on Linux too) comes up that small. The SDL
		# one takes the guest's size and only tells of a resize by hand.
		display="${IR0_DISPLAY:-}"
		if [ -z "$display" ]; then
			display=gtk
			if "$qemu" -display help 2>/dev/null | grep -qx sdl; then
				display=sdl
			fi
		fi
		set -- "$@" -vga virtio -display "$display" -serial stdio
		;;
	console)
		set -- "$@" -nographic
		;;
	fullscreen)
		set -- "$@" -vga virtio -display gtk,zoom-to-fit=on,full-screen=on -serial stdio
		;;
	debug)
		set -- "$@" -display none -serial stdio -no-shutdown \
			-monitor telnet:127.0.0.1:1234,server,nowait \
			-d guest_errors,int -D "$ROOT/qemu_debug.log"
		;;
	gdb)
		set -- "$@" -display none -serial stdio -no-shutdown -s -S
		;;
	esac
	if [ "${IR0_NET:-1}" != 0 ]; then
		set -- "$@" -netdev user,id=net0 -device rtl8139,netdev=net0
	fi
	if [ "${IR0_DENNIS_9P:-1}" != 0 ]; then
		set -- "$@" \
			-fsdev "local,id=dennisfs,path=$ROOT,security_model=none" \
			-device virtio-9p-pci,fsdev=dennisfs,mount_tag=dennis,disable-legacy=on
	fi
fi

# QEMU does not start when it cannot reach the sound server it is told of, so
# only one that is there is named.
audio_backend() {
	known=$("$qemu" -audiodev help 2>/dev/null) || known=
	run="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}"
	for backend in pa pipewire coreaudio; do
		echo "$known" | grep -qx "$backend" || continue
		case "$backend" in
		pa) [ -n "${PULSE_SERVER:-}" ] || [ -S "$run/pulse/native" ] || continue ;;
		pipewire) [ -S "$run/pipewire-0" ] || continue ;;
		esac
		echo "$backend"
		return
	done
	echo none
}

# The ARM64 kernel has no PCI yet, and so no card.
if [ "$ARCH" = x86-64 ]; then
	audio="${IR0_AUDIO:-hda}"
else
	audio=0
fi
if [ "$audio" != 0 ]; then
	backend="${QEMU_AUDIO_BACKEND:-$(audio_backend)}"
	set -- "$@" -audiodev "$backend,id=snd0"
	case "$audio" in
	hda | 1) set -- "$@" -device intel-hda -device hda-duplex,audiodev=snd0 ;;
	sb16)
		set -- "$@" -device sb16,audiodev=snd0 -device adlib,audiodev=snd0
		;;
	*)
		echo "✗ run: IR0_AUDIO=$audio (use hda, sb16 or 0)" >&2
		exit 2
		;;
	esac
fi

# Extra arguments are intentionally word-split: callers use this for ad-hoc
# QEMU flags, not for paths with spaces.
if [ -n "${IR0_QEMU_EXTRA:-}" ]; then
	# shellcheck disable=SC2086
	set -- "$@" $IR0_QEMU_EXTRA
fi

if [ "${IR0_QUIET:-0}" != 1 ]; then
	echo "  RUN     $qemu $MODE ARCH=$ARCH${BOARD:+ BOARD=$BOARD}"
	echo "          product: $PRODUCT"
	[ -n "$DISK" ] && echo "          disk:    $DISK"
fi

if [ "${IR0_RUN_DRY:-0}" = 1 ]; then
	exit 0
fi

exec "$qemu" "$@"
