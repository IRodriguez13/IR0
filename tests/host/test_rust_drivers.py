#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Run the Rust drivers of the kernel on the host against simulated devices.

Builds libir0_kernel.a with every driver on, as the kernel links it, and
links it to rust_drivers.c.
"""

import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
OUT = ROOT / "build" / "rust" / "host-test"
SEEDS = ("1", "2", "3")


def run(*command, **options):
    """The command, whose output is shown only when it fails."""
    done = subprocess.run(command, capture_output=True, text=True, **options)
    if done.returncode != 0:
        sys.stderr.write(done.stdout[-4000:] + done.stderr[-4000:])
        sys.exit(f"{Path(sys.argv[0]).stem}: {command[0]} failed ({done.returncode})")


def build():
    """The kernel's Rust library with every driver on."""
    env = dict(os.environ, ARCH="x86-64", IR0_RUST_OUT=str(OUT),
               CONFIG_ENABLE_USB_HOST="y", CONFIG_ENABLE_BLUETOOTH="y",
               CONFIG_ENABLE_NETWORKING="y", CONFIG_ENABLE_STORAGE_ATA_BLOCK="y",
               CONFIG_DRV_NIC_E1000="y", CONFIG_ENABLE_FS_VFAT="y")
    run(str(ROOT / "scripts" / "rust_kernel_build.sh"), env=env)


def main():
    build()
    # The archive uses the kernel code model: addresses below 2 GiB.
    binary = OUT / "rust_drivers"
    run("gcc", "-O1", "-g", "-no-pie", "-Wall", "-Wextra", "-Werror",
        "-idirafter", str(ROOT),
        "-idirafter", str(ROOT / "includes"),
        "-idirafter", str(ROOT / "arch" / "x86-64" / "include"),
        str(ROOT / "tests" / "host" / "rust_drivers.c"),
        str(ROOT / "tests" / "host" / "rust_netcore.c"),
        str(ROOT / "tests" / "host" / "rust_ata.c"),
        str(ROOT / "tests" / "host" / "rust_virtio.c"),
        str(ROOT / "tests" / "host" / "rust_e1000.c"),
        str(ROOT / "tests" / "host" / "rust_usb.c"),
        str(ROOT / "tests" / "host" / "rust_devmodel.c"),
        str(ROOT / "tests" / "host" / "rust_no_disk.c"),
        str(OUT / "libir0_kernel.a"), "-o", str(binary))
    for seed in SEEDS:
        run(str(binary), seed, timeout=60)
    print(f"test_rust_drivers: OK ({len(SEEDS)} seeds)")


if __name__ == "__main__":
    main()
