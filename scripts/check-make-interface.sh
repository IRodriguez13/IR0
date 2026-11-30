#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
#
# Keep the small, public Make interface deliberate. This is intentionally not
# a dump of every graph node: object, image and harness targets are internal
# implementation details. It verifies that each supported command stays
# defined and documented, and that retired workspace-local compatibility names
# do not silently return.
set -euo pipefail

ROOT="$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
unset MAKEFLAGS MFLAGS

public_targets=(
    onboard ir0 kernel-arm64.bin smoke-arm64-hypervisor-log
    smoke-arm64-product-log smoke-arm64-product-usermode-log
    defconfig menuconfig clean run check-env test-fast wave-a-gates
    kernel-tests ctr arch-guard smp-entry-gate build-matrix-min
    build-matrix-full test sync-mandocs man mandocs mandocs-en mandocs-es
    mandocs-view ai-dev-rules-install format analyze stack-usage unibuild
    headers_install create-disk delete-disk disk-reset load-init
    make-interface-check
)

help="$(make -s help)"
make_db="$(make -pRrn help 2>/dev/null)"
for target in "${public_targets[@]}"; do
    # Read Make's resolved graph once instead of spawning one Make process per
    # command. This keeps the merge-gate check predictable.
    escaped_target="${target//./\\.}"
    case "$target" in
        # ARM product rules are deliberately parsed only for ARM builds.
        # Inspect their explicit declarations directly rather than reparsing
        # the entire Make graph for a second architecture.
        kernel-arm64.bin|smoke-arm64-*)
            if ! grep -Eq "^${escaped_target}:" Makefile scripts/make/arm64.mk; then
                echo "✗ public target '$target' is not defined" >&2
                exit 1
            fi
            continue
            ;;
        *) db="$make_db" ;;
    esac
    if ! grep -Eq "^${escaped_target}:" <<<"$db"; then
        echo "✗ public target '$target' is not defined" >&2
        exit 1
    fi
    # Help may group close variants on one line (for example
    # `make mandocs | mandocs-en|es`), so require the target token rather than
    # repeating the `make` prefix for every variant.
    if ! grep -Fq "$target" <<<"$help"; then
        echo "✗ public target '$target' is missing from make help" >&2
        exit 1
    fi
done

for retired in en-ext-drv dis-ext-drv test-driver-rust test-driver-cpp test-drivers test-drivers-clean; do
    escaped_retired="${retired//./\\.}"
    if grep -Eq "^${escaped_retired}:" <<<"$make_db"; then
        echo "✗ retired target '$retired' became available again" >&2
        exit 1
    fi
done

echo "✓ Make interface: public targets documented; retired compatibility targets absent"
