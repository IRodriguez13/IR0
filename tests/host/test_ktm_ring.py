#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Write to the KTM event ring from several host threads while it is read."""

import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
CC = os.environ.get("CC", "gcc")
FLAGS = ["-O2", "-g", "-Wall", "-Werror",
         "-DCONFIG_KTM=1", "-DCONFIG_KTM_EVENTS=1"]
INCLUDES = [str(ROOT / d) for d in
            ("tests/host", "includes", ".", "arch/x86-64/include", "ktm/include")]


def run(*command, **options):
    done = subprocess.run(command, capture_output=True, text=True, **options)
    if done.returncode != 0:
        sys.stderr.write(done.stdout[-4000:] + done.stderr[-4000:])
        sys.exit(f"test_ktm_ring: {command[0]} failed ({done.returncode})")


def main():
    with tempfile.TemporaryDirectory() as tmp:
        ring, stress = f"{tmp}/event_ring.o", f"{tmp}/stress"
        # The ring sees the kernel's headers; the threads, those of libc first.
        run(CC, *FLAGS, *(f"-I{d}" for d in INCLUDES), "-ffunction-sections",
            "-c", str(ROOT / "ktm" / "event_ring.c"), "-o", ring)
        run(CC, *FLAGS, *(a for d in INCLUDES for a in ("-idirafter", d)),
            str(ROOT / "tests" / "host" / "ktm_ring_stress.c"), ring,
            "-Wl,--gc-sections", "-lpthread", "-o", stress)
        run(stress, timeout=60)
    print("test_ktm_ring: OK")


if __name__ == "__main__":
    main()
