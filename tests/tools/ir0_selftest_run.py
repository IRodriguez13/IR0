#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Run one IR0 userspace selftest under QEMU with bounded host resources."""

from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import ktm_host_safety as safety  # noqa: E402

ROOT = Path(__file__).resolve().parents[2]


def run(argv: list[str], timeout: int) -> int:
    return subprocess.run(argv, cwd=str(ROOT), check=False, timeout=timeout).returncode


def require(path: Path, hint: str) -> None:
    if not path.exists():
        raise SystemExit(f"ir0-selftest: missing {path} ({hint})")


def inject_extra(disk: Path, extra: list[str]) -> int:
    """Copy each SRC:DEST host file onto the MINIX disk."""
    for item in extra:
        src, sep, dest = item.partition(":")
        if not sep or not dest:
            print(f"--extra needs SRC:DEST, got {item!r}", file=sys.stderr)
            return 1
        require(Path(src), "build the selftest first")
        if run(
            [
                sys.executable,
                str(ROOT / "scripts" / "rootfs" / "image.py"),
                "--mode",
                "755",
                str(disk),
                src,
                dest,
            ],
            timeout=30,
        ) != 0:
            return 1
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--arch", choices=("x86_64", "arm64"), required=True)
    parser.add_argument("--binary", required=True)
    parser.add_argument("--log", required=True)
    parser.add_argument("--timeout", type=int, default=90)
    parser.add_argument("--mem", default="256M",
                        help="Guest RAM passed to smoke_autokill (default 256M)")
    parser.add_argument("--stale-sec", type=int, default=0,
                        help="Seconds without serial output before smoke stops the guest")
    parser.add_argument(
        "--expected-panic",
        action="store_true",
        help="The selftest ends in a kernel panic (allow panic text on x86_64)",
    )
    parser.add_argument(
        "--done",
        default="",
        help="KTAP success tag (default from binary basename)",
    )
    parser.add_argument(
        "--extra",
        action="append",
        default=[],
        metavar="SRC:DEST",
        help="Also copy host file SRC to DEST on the disk (repeatable)",
    )
    parser.add_argument(
        "--expect-log",
        action="append",
        default=[],
        help="Substring the serial log must contain (repeatable)",
    )
    parser.add_argument(
        "--reject-log",
        action="append",
        default=[],
        help="Substring the serial log must not contain (repeatable)",
    )
    parser.add_argument(
        "--qemu-arg",
        action="append",
        default=[],
        help="Extra argument passed to QEMU (repeatable)",
    )
    args = parser.parse_args()

    binary = Path(args.binary)
    log = Path(args.log)
    require(binary, "build the selftest first")
    log.parent.mkdir(parents=True, exist_ok=True)
    if log.exists():
        log.unlink()

    smoke = ROOT / "tests" / "tools" / "smoke_qemu_run.sh"
    tap = ROOT / "tests" / "tools" / "ir0_selftest_tap.py"
    require(smoke, "host QEMU runner")
    require(tap, "KTAP parser")

    done_tag = args.done
    if not done_tag:
        name = binary.name
        if name == "identity":
            done_tag = "ok 2 write_stdout"
        else:
            done_tag = "ok 4 close_ebadf"

    if args.arch == "x86_64":
        iso = ROOT / "kernel-x64-userspace.iso"
        require(iso, "make kernel-x64-userspace.iso")
        fd, disk_name = tempfile.mkstemp(
            prefix="ir0-selftest-x86.", suffix=".img", dir=os.environ.get("TMPDIR", "/tmp")
        )
        os.close(fd)
        disk = Path(disk_name)
        try:
            with disk.open("wb") as fp:
                fp.truncate(32 * 1024 * 1024)
            if run(
                [
                    sys.executable,
                    str(ROOT / "scripts" / "rootfs" / "image.py"),
                    "--format",
                    str(disk),
                ],
                timeout=30,
            ) != 0:
                return 1
            if run(
                [
                    sys.executable,
                    str(ROOT / "scripts" / "rootfs" / "image.py"),
                    str(disk),
                    str(binary),
                    "sbin/init",
                ],
                timeout=30,
            ) != 0:
                return 1
            if inject_extra(disk, args.extra) != 0:
                return 1
            rc = run(
                [
                    str(smoke),
                    "--log",
                    str(log),
                    "--timeout",
                    str(args.timeout),
                    "--stale-sec",
                    str(args.stale_sec or 12),
                    "--mem",
                    args.mem,
                    *(["--expected-panic"] if args.expected_panic else []),
                    "--done",
                    done_tag,
                    "--",
                    "qemu-system-x86_64",
                    "-cdrom",
                    str(iso),
                    "-drive",
                    f"file={disk},format=raw,if=ide,index=0",
                    "-serial",
                    "stdio",
                    "-display",
                    "none",
                    "-no-reboot",
                    "-net",
                    "none",
                    *args.qemu_arg,
                ],
                timeout=args.timeout + 30,
            )
        finally:
            disk.unlink(missing_ok=True)
    else:
        product = ROOT / "kernel-arm64-product.img"
        if not product.is_file():
            product = ROOT / "kernel-arm64-product.bin"
        require(product, "ARCH=arm64 make kernel-arm64-product.bin")
        fd, disk_name = tempfile.mkstemp(
            prefix="ir0-selftest-arm64.", suffix=".img", dir=os.environ.get("TMPDIR", "/tmp")
        )
        os.close(fd)
        disk = Path(disk_name)
        try:
            with disk.open("wb") as fp:
                fp.truncate(32 * 1024 * 1024)
            if run(
                [
                    sys.executable,
                    str(ROOT / "scripts" / "rootfs" / "image.py"),
                    "--format",
                    str(disk),
                ],
                timeout=30,
            ) != 0:
                return 1
            if run(
                [
                    sys.executable,
                    str(ROOT / "scripts" / "rootfs" / "image.py"),
                    str(disk),
                    str(binary),
                    "sbin/init",
                ],
                timeout=30,
            ) != 0:
                return 1
            if inject_extra(disk, args.extra) != 0:
                return 1
            rc = run(
                [
                    str(smoke),
                    "--log",
                    str(log),
                    "--timeout",
                    str(args.timeout),
                    "--stale-sec",
                    str(args.stale_sec or 20),
                    "--mem",
                    args.mem,
                    "--expected-panic",
                    "--success-mode",
                    "all",
                    "--done",
                    "INIT_EXEC_LOADED_OK",
                    "--done",
                    done_tag,
                    "--",
                    "qemu-system-aarch64",
                    "-M",
                    "virt,gic-version=2",
                    "-cpu",
                    "cortex-a57",
                    "-global",
                    "virtio-mmio.force-legacy=false",
                    "-kernel",
                    str(product),
                    "-nographic",
                    "-serial",
                    "mon:stdio",
                    "-append",
                    "root=/dev/vda",
                    "-drive",
                    f"file={disk},format=raw,if=none,id=selftest",
                    "-device",
                    "virtio-blk-device,drive=selftest",
                    "-display",
                    "none",
                    "-no-reboot",
                ],
                timeout=args.timeout + 30,
            )
        finally:
            disk.unlink(missing_ok=True)

    if rc != 0:
        print(f"ir0-selftest: QEMU failed rc={rc} log={log}", file=sys.stderr)
        return rc
    if args.expect_log:
        missing = set(args.expect_log)
        for line in safety.iter_log_lines(log):
            missing = {want for want in missing if want not in line}
            if not missing:
                break
        if missing:
            for want in sorted(missing):
                print(f"ir0-selftest: log lacks {want!r} log={log}", file=sys.stderr)
            return 1
    for line in safety.iter_log_lines(log) if args.reject_log else ():
        found = [bad for bad in args.reject_log if bad in line]
        if found:
            print(f"ir0-selftest: log has {found[0]!r}: {line.strip()} log={log}",
                  file=sys.stderr)
            return 1
    if args.expected_panic:
        # The panic stops userspace before KTAP can report; the done tags
        # matched above are the verdict. A "not ok" printed first still fails.
        if any(
            line.strip().startswith("not ok") for line in safety.iter_log_lines(log)
        ):
            print(f"ir0-selftest: failed before panic log={log}", file=sys.stderr)
            return 1
        print("ir0-selftest: expected panic reached")
        return 0
    return run([sys.executable, str(tap), str(log)], timeout=15)


if __name__ == "__main__":
    raise SystemExit(main())
