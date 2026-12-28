#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""A system that powers off or restarts leaves its disk clean.

The guest (tests/conformance/power.c) writes a file, remounts its root
read-only and calls reboot(2). QEMU has to end by itself, by the way the
machine offers, and e2fsck has to find the disk clean and consistent. An NVMe
drive next to it has to be told: its controller shuts down in order.
"""

from __future__ import annotations

import argparse
import os
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import ir0_conformance as conf  # noqa: E402
import ktm_host_safety as safety  # noqa: E402

# name -> machine, action, what the kernel says it used. The 8042 can reset
# only the machines that have one; the PC of 1996 has no ACPI register.
CASES = {
    "poweroff": ("pc", "poweroff", "ACPI_PM1A_POWEROFF"),
    "reboot-acpi": ("q35,i8042=off", "reboot", "ACPI_RESET_REG"),
    "reboot-last": ("pc,i8042=off", "reboot", "REBOOT_TRIPLE_FAULT"),
}
BLOCKS_BYTES = 64 * 4096
# QEMU's trace of an NVMe controller that is asked to shut down.
NVME_OFF = "pci_nvme_mmio_shutdown_set"


def make_disk(init: Path, action: str, tmp: Path, disk: Path) -> bool:
    text = tmp / f"{disk.stem}.action"
    text.write_text(action)
    image = conf.ROOT / "scripts" / "rootfs" / "image.py"
    return (conf.root_disk(init, disk, None) == 0 and
            conf.run_cmd([sys.executable, str(image), str(disk), str(text),
                          "power-action"], 60) == 0)


def fsck(disk: Path) -> list[str]:
    errors = []
    c_locale = {**os.environ, "LC_ALL": "C"}
    quick = subprocess.run(["e2fsck", "-n", str(disk)], capture_output=True,
                           text=True, env=c_locale)
    if quick.returncode != 0 or ": clean," not in quick.stdout:
        errors.append(f"the disk was not left clean: {quick.stdout.strip()[:200]}")
    full = subprocess.run(["e2fsck", "-fn", str(disk)], capture_output=True,
                          text=True, env=c_locale)
    if full.returncode != 0:
        errors.append(f"e2fsck -f found errors: {full.stdout.strip()[:400]}")
    size = subprocess.run(["debugfs", "-R", "stat /written", str(disk)],
                          capture_output=True, text=True).stdout
    if f"Size: {BLOCKS_BYTES}" not in size:
        errors.append("the file written before is not whole")
    return errors


def run(name: str, args: argparse.Namespace, tmp: Path) -> list[str]:
    machine, action, how = CASES[name]
    log = args.log.with_name(f"{args.log.stem}-{name}{args.log.suffix}")
    disk = tmp / f"{name}.img"
    if not make_disk(args.init, action, tmp, disk):
        return ["no disk"]
    log.write_text("")
    # The kernel looks for its root on an IDE disk; a Q35 has to be given one.
    bus = [] if machine.startswith("pc") else ["-device", "piix3-ide,id=pata"]
    drive = (["-drive", f"file={disk},format=raw,if=ide,index=0"] if not bus else
             ["-drive", f"file={disk},format=raw,if=none,id=root",
              "-device", "ide-hd,drive=root,bus=pata.0"])
    argv = ["qemu-system-x86_64", "-machine", machine, "-m", "256M",
            "-cdrom", str(args.iso), "-boot", "d", "-no-reboot",
            "-display", "none", "-nic", "none", "-serial", f"file:{log}",
            "-smp", str(args.smp), *bus, *drive]
    spare = tmp / f"{name}-nvme.img"
    with spare.open("wb") as fp:
        fp.truncate(16 * 1024 * 1024)
    argv += ["-drive", f"file={spare},format=raw,if=none,id=spare",
             "-device", "nvme,serial=ir0,drive=spare", "-trace", NVME_OFF]
    if args.accel:
        argv += ["-accel", args.accel]
    errors = []
    trace = tmp / f"{name}.trace"
    try:
        with trace.open("w") as err:
            subprocess.run(argv, stdin=subprocess.DEVNULL, stderr=err,
                           timeout=args.timeout, check=True)
    except subprocess.TimeoutExpired:
        errors.append("the machine is still on")
    except subprocess.CalledProcessError as failure:
        errors.append(f"QEMU ended with {failure.returncode}")
    text = safety.read_log_text(log)
    if how not in text:
        errors.append(f"the kernel did not use {how}")
    if NVME_OFF not in trace.read_text():
        errors.append("the NVMe controller was not shut down")
    if conf.PANIC_RE.search(text):
        errors.append("the kernel panicked")
    errors += [f"guest: {line.strip()}" for line in text.splitlines()
               if line.startswith("POWER ") and "going" not in line]
    return errors + fsck(disk)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--iso", type=Path, required=True)
    parser.add_argument("--init", type=Path, required=True)
    parser.add_argument("--log", type=Path, required=True)
    parser.add_argument("--smp", type=int, default=4)
    parser.add_argument("--accel")
    parser.add_argument("--timeout", type=float, default=60)
    parser.add_argument("--only", choices=CASES)
    args = parser.parse_args()
    failed = False
    with tempfile.TemporaryDirectory(prefix="ir0-power-") as tmp:
        for name in [args.only] if args.only else CASES:
            errors = run(name, args, Path(tmp))
            print(f"{name}: {'OK' if not errors else 'FAIL'}")
            for error in errors:
                failed = True
                print(f"  {error}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
