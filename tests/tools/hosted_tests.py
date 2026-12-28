#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Run the in-kernel test suite of a hosted kernel and judge its log.

The kernel is the program given as argument (make hosted-tests builds it).
It ends in the panic of a machine without /sbin/init, after the suite. A
second run answers requests on the socket of KTM.
"""

import os
import re
import subprocess
import sys
import tempfile

from ktm_host_safety import SOCKET_ROOT
from ktm_link import KtmError, KtmLink

TIMEOUT_S = 60
DISK_BYTES = 16 << 20
DONE = "TEST_END|kernel.ktest|PASS"
BAD = re.compile(r"^not ok |Some tests FAILED|# SKIP need process|"
                 r"TEST_END\|.*\|FAIL|fault_ip=|runtime error:|"
                 r"AddressSanitizer", re.M)


def check_link(kernel: str, scratch: str) -> str:
    """Drive KTM over its socket; what went wrong, or nothing."""
    path = os.path.join(scratch, "ktm.sock")
    with subprocess.Popen([kernel, f"ktm={path}"], stdin=subprocess.DEVNULL,
                          stdout=subprocess.DEVNULL,
                          stderr=subprocess.DEVNULL) as run:
        try:
            link = KtmLink(path)
            link.sock.settimeout(TIMEOUT_S)
            before = link.snapshot()
            results = link.run("mm.vma"), link.invariants()
            after = link.snapshot()
            events = link.events()
            link.close()
            run.wait(TIMEOUT_S)
        except (KtmError, OSError, subprocess.TimeoutExpired) as err:
            run.kill()
            return f"{type(err).__name__}: {err}"
    if results != (0, 0):
        return f"mm.vma and invariants gave {results}"
    if before["used_frames"] != after["used_frames"]:
        return f"frames in use went from {before} to {after}"
    if not events:
        return "no events"
    return ""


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
        with tempfile.TemporaryDirectory(
                prefix="ir0-hosted-", dir=SOCKET_ROOT) as scratch:
            wrong = check_link(sys.argv[1], scratch)
        if wrong:
            print(f"hosted-tests: FAILED, KTM socket: {wrong}")
            return 1
        print(f"hosted-tests: {passed} tests passed, KTM socket answers")
        return 0
    print(log[-6000:])
    print(f"hosted-tests: FAILED, {passed} passed")
    print("\n".join(bad))
    return 1


if __name__ == "__main__":
    sys.exit(main())
