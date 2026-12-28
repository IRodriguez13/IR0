#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Run the arm64 conformance suite as init of IR0 in a headless Chrome.

For the kernel of `make wasm KWEMU=`, with the disks that the suite has under
QEMU: the root, an ext2 one, a FAT16 one and a blank one for swap. The judge
is that of tests/tools/ir0_conformance.py, against the arm64 baseline and what
tests/wasm/conformance.txt adds to it: the devices this machine has not.
"""

import argparse
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import ir0_conformance as conformance  # noqa: E402

ROOT = conformance.ROOT
SUITE = ROOT / "build" / "conformance" / "arm64" / "conformance"
BASELINES = (ROOT / "tests" / "conformance" / "baseline-arm64.txt",
             ROOT / "tests" / "wasm" / "conformance.txt")
SWAP_MIB = 128


def boot(args, tmp, only):
    """The suite's console in args.log; what wasm_run.py answers."""
    root, ext2, fat = (tmp / name for name in ("root.img", "ext2.img", "fat.img"))
    chosen = None
    if only:
        chosen = tmp / "only"
        chosen.write_text("".join(f"{name}\n" for name in only))
    if conformance.root_disk(SUITE, root, None, None, None, chosen) != 0:
        return 2
    # A disk less would give the next one its name.
    if not conformance.ext2_disk(ext2) or not conformance.fat16_disk(fat):
        print("✗ wasm_conformance: mke2fs or mkfs.fat is missing; "
              "run: make deptest", file=sys.stderr)
        return 2
    return subprocess.run(
        [sys.executable, str(ROOT / "scripts" / "wasm_run.py"),
         "--kernel", str(args.kernel), "--mem", "256",
         "--disk", str(root), "--disk", str(ext2), "--disk", str(fat),
         "--empty-disk", str(SWAP_MIB), "--cmdline", "root=/dev/vda",
         "--expect", conformance.CONF_DONE, "--fail", "KERNEL PANIC",
         "--timeout", str(args.timeout), "--log", str(args.log)],
        stdout=subprocess.DEVNULL, check=False).returncode


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kernel", type=Path,
                        default=ROOT / "build" / "wasm" / "ir0.wasm")
    parser.add_argument("--log", type=Path, required=True)
    parser.add_argument("--timeout", type=int, default=900)
    parser.add_argument("--only", default="",
                        help="comma-separated shell patterns of the cases to run")
    args = parser.parse_args()
    if not SUITE.is_file():
        parser.error(f"no {SUITE}: make -C tests/conformance ARCH=arm64 conformance")
    only = (conformance.select_cases(args.only, conformance.DEFAULT_CASES, None)
            if args.only else None)
    with tempfile.TemporaryDirectory(prefix="ir0-wasm-conf.") as name:
        tmp = Path(name)
        rc = boot(args, tmp, only)
        if rc == 2 or not args.log.is_file():
            return 2
        baseline = tmp / "baseline.txt"
        baseline.write_text("".join(path.read_text() for path in BASELINES))
        bad = conformance.judge_conformance(args.log, baseline, "arm64", None,
                                            True, only=only)
    return 1 if rc or bad else 0


if __name__ == "__main__":
    sys.exit(main())
