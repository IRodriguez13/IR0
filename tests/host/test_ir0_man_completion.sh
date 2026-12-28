#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
set -euo pipefail

ROOT="$(CDPATH= cd -- "$(dirname "$0")/../.." && pwd)"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/man7"
touch "$tmp/man7/IR0-boot.7" "$tmp/man7/IR0-kmang.7" "$tmp/man7/IR0-krnl.7"

result="$({
    IR0_MAN_PATHS="$tmp" bash -c '
        source "$1"
        COMP_WORDS=(man ir0 k)
        COMP_CWORD=2
        _ir0_man_topics
        printf "%s\n" "${COMPREPLY[@]}"
    ' bash "$ROOT/scripts/completions/ir0-man.bash"
})"

grep -qx kmang <<<"$result"
grep -qx krnl <<<"$result"
! grep -qx boot <<<"$result"
echo "ir0 man completion contract ok"
