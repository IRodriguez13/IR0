#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Type a line on the guest serial port and check that init reads it.

The guest init is tests/selftests/kernel/serial_input.c built with the
conformance runner. It prints IR0_SERIAL_INPUT_READY and reads a line from
/dev/console; this script answers over the serial line only (COM1 on x86,
the PL011 on arm64) and waits for the case's KTAP verdict.

    smoke_serial_input.py --arch arm64 --kernel kernel-arm64-product.bin \
        --binary build/selftests/arm64/serial_input --log <log>
"""

from __future__ import annotations

import argparse
import re
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import ktm_host_safety as safety  # noqa: E402
from ir0_conformance import root_disk  # noqa: E402
from smoke_serial_login import Serial, qemu_argv  # noqa: E402

READY = re.compile(r"IR0_SERIAL_INPUT_READY")
VERDICT = re.compile(r"^(not )?ok 1 serial_line_reaches_console", re.M)


def main() -> int:
    p = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    p.add_argument("--arch", choices=("x86_64", "arm64"), required=True)
    p.add_argument("--iso", type=Path)
    p.add_argument("--kernel", type=Path)
    p.add_argument("--binary", type=Path, required=True)
    p.add_argument("--log", type=Path, required=True)
    args = p.parse_args()
    boot = args.iso if args.arch == "x86_64" else args.kernel
    if not boot or not boot.is_file() or not args.binary.is_file():
        print("smoke-serial-input: missing kernel image or binary",
              file=sys.stderr)
        return 2

    disk = safety.make_temp_path(prefix="ir0-serial-input.", suffix=".img")
    sock = safety.make_temp_path(prefix="ir0-serial-input.", suffix=".sock")
    sock.unlink(missing_ok=True)
    if root_disk(args.binary.resolve(), disk, None) != 0:
        disk.unlink(missing_ok=True)
        return 2
    args.log.parent.mkdir(parents=True, exist_ok=True)
    args.log.write_text("")
    proc = subprocess.Popen(qemu_argv(args, disk, sock),
                            stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL,
                            start_new_session=True)
    failed = ""
    try:
        con = Serial(sock, args.log)
        if not con.expect(READY, 180):
            failed = "ready tag from init"
        else:
            con.line("serialok")
            if not con.expect(VERDICT, 90):
                failed = "verdict (the typed line never reached init)"
            elif "not ok 1" in con.text:
                failed = "pass (init got no line, or the wrong bytes)"
    finally:
        proc.kill()
        proc.wait(timeout=10)
        disk.unlink(missing_ok=True)
        sock.unlink(missing_ok=True)
    if failed:
        print(f"✗ smoke-serial-input ({args.arch}): no {failed}; "
              f"log {args.log}", file=sys.stderr)
        return 1
    print(f"✓ smoke-serial-input ({args.arch}): a line typed on the serial "
          "port reached /dev/console")
    return 0


if __name__ == "__main__":
    sys.exit(main())
