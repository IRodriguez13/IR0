#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Run the in-kernel test suite of a hosted kernel and judge its log.

The kernel is the program given as argument (make hosted-tests builds it).
It ends in the panic of a machine without /sbin/init, after the suite.
"""

import os
import re
import subprocess
import sys
import tempfile

TIMEOUT_S = 60
DISK_BYTES = 16 << 20
DONE = "TEST_END|kernel.ktest|PASS"
BAD = re.compile(r"^not ok |Some tests FAILED|# SKIP need process|"
                 r"TEST_END\|.*\|FAIL|fault_ip=|runtime error:", re.M)


def main() -> int:
    if len(sys.argv) != 2:
        print(__doc__, file=sys.stderr)
        return 2
    with tempfile.NamedTemporaryFile(prefix="ir0-hosted-") as disk:
        os.ftruncate(disk.fileno(), DISK_BYTES)
        try:
            run = subprocess.run([sys.argv[1], f"disk={disk.name}"],
                                 stdin=subprocess.DEVNULL,
                                 stdout=subprocess.PIPE,
                                 stderr=subprocess.STDOUT, timeout=TIMEOUT_S)
        except subprocess.TimeoutExpired as err:
            print((err.stdout or b"").decode(errors="replace")[-4000:])
            print(f"hosted-tests: no end in {TIMEOUT_S} s")
            return 1
    log = run.stdout.decode(errors="replace")
    passed = len(re.findall(r"^ok \d+ - ", log, re.M))
    bad = [line for line in log.splitlines() if BAD.search(line)]
    if DONE in log and passed and not bad:
        print(f"hosted-tests: {passed} tests passed")
        return 0
    print(log[-6000:])
    print(f"hosted-tests: FAILED, {passed} passed")
    print("\n".join(bad))
    return 1


if __name__ == "__main__":
    sys.exit(main())
