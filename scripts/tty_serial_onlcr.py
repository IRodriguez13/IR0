#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Check what two conformance cases left on the serial port.

tty_console_onlcr_once writes IR0_ONLCR_SET\\n with OPOST|ONLCR and IR0_ONLCR_CLEAR\\n
without ONLCR, on stdout and (*_TTY_*) on an fd that opened /dev/console.
Linux n_tty (do_output_char) emits CR NL once for a SET line and a bare NL
for a CLEAR line; the serial log must hold exactly that.

smp_log_lines_whole says "# IR0_LOG_LINES <n>" and logs that many
IR0_LOG_LINE while another CPU writes to the console: none may be broken.

Usage: tty_serial_onlcr.py <serial log>. Exit 0 when every line matches.
"""

import re
import sys
from pathlib import Path

EXPECT = (
    (b"IR0_ONLCR_SET", b"\r\n"),
    (b"IR0_ONLCR_CLEAR", b"\n"),
    (b"IR0_ONLCR_TTY_SET", b"\r\n"),
    (b"IR0_ONLCR_TTY_CLEAR", b"\n"),
)


def check(data: bytes) -> list[str]:
    errors = []
    for marker, tail in EXPECT:
        at = data.rfind(marker)
        if at < 0:
            errors.append(f"{marker.decode()}: not on the serial log")
            continue
        got = data[at + len(marker):at + len(marker) + 3]
        if not got.startswith(tail):
            errors.append(f"{marker.decode()}: want {tail!r}, got {got!r}")
    said = re.search(rb"# IR0_LOG_LINES[ :=]+(\d+)", data)
    if said:
        want = int(said.group(1))
        whole = set(re.findall(rb"IR0_LOG_LINE (\d{3}) [a-z]{26} end\r?\n", data))
        if len(whole) != want:
            errors.append(f"IR0_LOG_LINE: {want - len(whole)} of {want} broken")
    return errors


def main() -> int:
    if len(sys.argv) != 2:
        print(__doc__.strip().splitlines()[-1], file=sys.stderr)
        return 2
    errors = check(Path(sys.argv[1]).read_bytes())
    for line in errors:
        print(f"tty_serial_onlcr: FAIL {line}")
    if not errors:
        print("tty_serial_onlcr: ok (SET ends CR NL, CLEAR ends NL; log lines whole)")
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
