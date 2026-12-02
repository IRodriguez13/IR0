#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Keep current developer/man pages aligned with the source tree.

Historical changelogs and migration records may mention retired paths.  The
active pages below must point at the files that a contributor can open today.
"""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]

CONTRACTS = {
    "Documentation/PROCESSES.md": ("kernel/signals/signals.c", "kernel/lib/signals.c"),
    "Documentation/HARDENING.md": ("fs/pipe.c", "kernel/lib/pipe.c"),
    "Documentation/uaccess.md": ("kernel/signals/signals.c", "kernel/lib/signals.c"),
    "Documentation/mandocs/en/syscalls.md": ("fs/open_sys.c", "fs_syscalls.c"),
    "Documentation/mandocs/esp/syscalls.md": ("fs/open_sys.c", "fs_syscalls.c"),
    "Documentation/mandocs/en/vfs.md": ("fs/open_sys.c", "fs_syscalls.c"),
    "Documentation/mandocs/esp/vfs.md": ("fs/open_sys.c", "fs_syscalls.c"),
    "Documentation/mandocs/en/signals.md": (
        "kernel/signals/signals.c",
        "includes/ir0/signals.c",
    ),
    "Documentation/mandocs/esp/signals.md": (
        "kernel/signals/signals.c",
        "includes/ir0/signals.c",
    ),
}

for rel, (current, retired) in CONTRACTS.items():
    text = (ROOT / rel).read_text(encoding="utf-8")
    assert current in text, f"{rel}: missing current source reference {current}"
    assert retired not in text, f"{rel}: stale source reference {retired}"

print(f"documentation source references ok ({len(CONTRACTS)} pages)")
