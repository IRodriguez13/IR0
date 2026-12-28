#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Log in to an ISD image over the serial line only (no QEMU sendkey).

getty and login read /dev/console. With a serial console the bytes typed on
the UART must reach the console line discipline exactly like PS/2 keys: the
firstboot wizard and the login prompt are answered over COM1 (x86) or the
PL011 (arm64), then a shell command must echo its marker back.

    smoke_serial_login.py --arch x86_64 --iso kernel-x64.iso --disk disk.img
    smoke_serial_login.py --arch arm64 --kernel kernel-arm64-product.img \
        --disk disk.img
"""

from __future__ import annotations

import argparse
import re
import shutil
import socket
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import ktm_host_safety as safety  # noqa: E402

FAIL_RE = re.compile(r"KERNEL PANIC|#UD\b|Unhandled kernel|DOUBLE FAULT")
USER_PROMPT = re.compile(r"Enter your Unix username:")
HOST_PROMPT = re.compile(r"Hostname")
LAYOUT_PROMPT = re.compile(r"Keyboard layout")
PASS_PROMPT = re.compile(r"Password:")
CONFIRM_PROMPT = re.compile(r"Confirm password:")
ACCOUNT_CREATED = re.compile(r"Account '.+' created")
SHELL_PROMPT = re.compile(r"[a-zA-Z0-9_-]+@[a-zA-Z0-9_-]+:\S*[#$] ?$", re.M)
MARKER = "SERIALOK"
MARKER_OUT = re.compile(r"^" + MARKER + r"42\s*$", re.M)


class Serial:
    """QEMU serial over a UNIX socket; every byte read is appended to log."""

    def __init__(self, path: Path, log: Path):
        self.log = log
        self.text = ""
        self.mark = 0
        deadline = time.time() + 20
        while True:
            try:
                self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                self.sock.connect(str(path))
                break
            except OSError:
                self.sock.close()
                if time.time() > deadline:
                    raise
                time.sleep(0.2)
        self.sock.settimeout(0.2)

    def pump(self) -> None:
        try:
            data = self.sock.recv(65536)
        except socket.timeout:
            return
        if data:
            chunk = data.decode("utf-8", "replace")
            self.text += chunk
            with self.log.open("a", encoding="utf-8") as f:
                f.write(chunk)

    def expect(self, rx: re.Pattern[str], limit: float) -> bool:
        t0 = time.time()
        while time.time() - t0 < limit:
            self.pump()
            tail = self.text[self.mark:]
            if FAIL_RE.search(tail):
                return False
            m = rx.search(tail)
            if m:
                self.mark += m.end()
                return True
        return False

    def line(self, text: str) -> None:
        for ch in text + "\r":
            self.sock.sendall(ch.encode())
            time.sleep(0.03)
            self.pump()


def qemu_argv(args: argparse.Namespace, disk: Path, sock: Path) -> list[str]:
    # Not before the reader is there: what the guest prints until then is lost.
    serial = ["-chardev", f"socket,id=ser0,path={sock},server=on,wait=on",
              "-serial", "chardev:ser0"]
    if args.arch == "x86_64":
        return ["qemu-system-x86_64", "-cdrom", str(args.iso),
                "-drive", f"file={disk},format=raw,if=ide,index=0",
                *serial, "-display", "none", "-m", "512M", "-no-reboot",
                "-net", "none"]
    return ["qemu-system-aarch64", "-M", "virt,gic-version=2",
            "-cpu", "cortex-a57", "-m", "512M",
            "-global", "virtio-mmio.force-legacy=false",
            "-kernel", str(args.kernel), "-append", "root=/dev/vda",
            "-drive", f"file={disk},format=raw,if=none,id=root",
            "-device", "virtio-blk-device,drive=root",
            *serial, "-display", "none", "-no-reboot"]


def login(con: Serial, args: argparse.Namespace) -> str:
    con.line(args.password)
    if not con.expect(SHELL_PROMPT, 45):
        return "shell prompt after login"
    con.line(f"echo {MARKER}$((40+2))")
    if not con.expect(MARKER_OUT, 20):
        return "command output"
    return ""


def session(con: Serial, args: argparse.Namespace) -> str:
    """Returns '' on success, else the step that failed."""
    if not con.expect(USER_PROMPT, args.timeout):
        return "username prompt"
    time.sleep(0.5)
    con.line(args.user)
    # A fresh image runs the firstboot wizard; a configured one asks the
    # password of an existing account.
    if not con.expect(re.compile(f"{HOST_PROMPT.pattern}|{PASS_PROMPT.pattern}"),
                      40):
        return "answer to the username typed on the serial line"
    if not HOST_PROMPT.search(con.text[:con.mark][-40:]):
        return login(con, args)
    con.line("unix")
    for rx, answer, step in ((LAYOUT_PROMPT, "us", "keyboard layout"),
                             (PASS_PROMPT, args.password, "password"),
                             (CONFIRM_PROMPT, args.password, "confirm")):
        if not con.expect(rx, 40):
            return f"{step} prompt"
        con.line(answer)
    if not con.expect(ACCOUNT_CREATED, 60):
        return "account creation"
    if not con.expect(USER_PROMPT, 45):
        return "login prompt"
    time.sleep(0.5)
    con.line(args.user)
    if not con.expect(PASS_PROMPT, 30):
        return "login password prompt"
    return login(con, args)


def main() -> int:
    p = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    p.add_argument("--arch", choices=("x86_64", "arm64"), default="x86_64")
    p.add_argument("--iso", type=Path)
    p.add_argument("--kernel", type=Path)
    p.add_argument("--disk", type=Path, required=True)
    p.add_argument("--log", type=Path, required=True)
    p.add_argument("--user", default="serial")
    p.add_argument("--password", default="serialpw1")
    p.add_argument("--timeout", type=float, default=180.0)
    args = p.parse_args()
    boot = args.iso if args.arch == "x86_64" else args.kernel
    if not boot or not boot.is_file() or not args.disk.is_file():
        print("smoke-serial-login: missing kernel image or disk", file=sys.stderr)
        return 2

    disk = safety.make_temp_path(prefix="ir0-serial-login.", suffix=".img")
    sock = safety.make_temp_path(prefix="ir0-serial-login.", suffix=".sock")
    sock.unlink(missing_ok=True)
    shutil.copy2(args.disk, disk)
    args.log.parent.mkdir(parents=True, exist_ok=True)
    args.log.write_text("")
    proc = subprocess.Popen(qemu_argv(args, disk, sock),
                            stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL,
                            start_new_session=True)
    try:
        con = Serial(sock, args.log)
        failed = session(con, args)
    finally:
        proc.kill()
        proc.wait(timeout=10)
        disk.unlink(missing_ok=True)
        sock.unlink(missing_ok=True)
    if failed:
        print(f"✗ smoke-serial-login ({args.arch}): no {failed}; "
              f"log {args.log}", file=sys.stderr)
        return 1
    print(f"✓ smoke-serial-login ({args.arch}): firstboot, login and a "
          "command over the serial line only")
    return 0


if __name__ == "__main__":
    sys.exit(main())
