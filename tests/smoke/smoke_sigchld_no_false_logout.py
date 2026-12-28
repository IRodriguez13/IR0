#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""SIGCHLD during interactive shell must not voluntary-logout (REPROMPT).

Regression: innocuous SIGCHLD (ps, ls) aborted lineedit with errno==0 → ash
exitshell → CONSOLE_SESSION_END+REPROMPT while the user still sees a shell.
"""
from __future__ import annotations

import crypt
import os
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DEFAULT_ISD_DISK = ROOT.parent / "ISD/out/x86_64/images/development/disk.img"

import importlib.util

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import ktm_host_safety as safety  # noqa: E402

_spec = importlib.util.spec_from_file_location(
    "relogin", str(ROOT / "tests" / "smoke" / "smoke_desktop_relogin.py"))
relogin = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(relogin)

read_log = relogin.read_log
kill_qemu = relogin.kill_qemu
mon = relogin.mon
type_str = relogin.type_str
wait_tags = relogin.wait_tags
login = relogin.login
NEED_BOOT = relogin.NEED_BOOT
FATAL = relogin.FATAL

MARKER = "SIGCHLDNOLOGOUT42"

_guards_spec = importlib.util.spec_from_file_location(
    "guards", str(ROOT / "tests" / "smoke" / "smoke_tty_guards.py"))
guards = importlib.util.module_from_spec(_guards_spec)
_guards_spec.loader.exec_module(guards)


def main() -> int:
    iso = Path(os.environ.get("ISO", str(ROOT / "kernel-x64-userspace.iso")))
    # Product smokes must exercise the ISD-owned rootfs.  The legacy IR0
    # disk.img can be stale and silently omit current shell/profile policy.
    src = Path(os.environ.get("DISK", str(DEFAULT_ISD_DISK)))
    log = safety.host_temp_dir() / "ir0-sigchld-no-false-logout.log"
    port = int(os.environ.get("PORT", "46745"))
    if not iso.is_file() or not src.is_file():
        print("✗ missing iso/disk", file=sys.stderr)
        return 1

    user, password = "labuser", "testpass"
    hashed = crypt.crypt(password, crypt.METHOD_SHA512)
    seed_body = (
        f"username={user}\nhostname=unix\npassword_hash={hashed}\n"
        "wheel=1\nlock_root=1\nrecovery=1\n"
    )

    disk = safety.make_temp_path(prefix="ir0-sigchld-nolog.", suffix=".img")
    seed = safety.make_temp_path(prefix="ir0-sigchld-nolog-seed.", suffix=".txt")
    proc = None
    try:
        subprocess.run(["cp", "-f", str(src), str(disk)], check=True)
        seed.write_text(seed_body, encoding="utf-8")
        subprocess.run(
            [sys.executable, str(ROOT / "scripts" / "rootfs" / "image.py"),
             str(disk), str(seed), "etc/firstboot.seed"], check=True)

        log.unlink(missing_ok=True)
        proc = subprocess.Popen(
            [os.environ.get("QEMU", "qemu-system-x86_64"),
             "-cdrom", str(iso),
             "-drive", f"file={disk},format=raw,if=ide,index=0",
             "-serial", f"file:{log}",
             "-display", "none", "-m", "256M", "-no-reboot",
             "-monitor", f"tcp:127.0.0.1:{port},server,nowait"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

        if not wait_tags(log, NEED_BOOT, proc, 120):
            print("✗ boot tags missing", file=sys.stderr)
            return 1
        wait_tags(log, ["RUNSV_LOGGER_START"], proc, 15)
        time.sleep(3.0)

        if not login(port, log, proc, user, password, 0, 0, 0):
            print("✗ login failed", file=sys.stderr)
            return 1

        text = read_log(log)
        reprompt_base = text.count("CONSOLE_SESSION_REPROMPT")
        end_base = text.count("CONSOLE_SESSION_END")
        mark = len(text)

        for cmd in ("alias ll", "alias llh", "ll", "llh",
                    "ps", "ls /sys/kernel", "true", "ps"):
            type_str(port, cmd, delay=0.04)
            mon(port, "sendkey ret", 0.5)
            time.sleep(0.4)

        # Idle at prompt after cd/ls (user report: SIGCHLD during read → false logout)
        type_str(port, "cd /tmp", delay=0.04)
        mon(port, "sendkey ret", 0.5)
        time.sleep(0.3)
        type_str(port, "ls", delay=0.04)
        mon(port, "sendkey ret", 0.5)
        time.sleep(2.5)

        type_str(port, f"echo {MARKER}", delay=0.05)
        mon(port, "sendkey ret", 0.8)
        time.sleep(0.6)

        text = read_log(log)
        errs = guards.check_typing_garbage(text, mark=mark)
        if text.count("CONSOLE_SESSION_REPROMPT") > reprompt_base:
            errs.append("false REPROMPT after SIGCHLD-heavy cmds")
        if text.count("CONSOLE_SESSION_END") > end_base:
            errs.append("false SESSION_END after SIGCHLD-heavy cmds")
        if MARKER not in text[mark:]:
            errs.append("shell lost after SIGCHLD cmds")
        delta = text[mark:]
        if "labuser@unix:~$" not in delta:
            errs.append("home prompt was not abbreviated to ~")
        if "ll='ls -l'" not in delta:
            errs.append("ll alias missing or incorrect")
        if "llh='ls -lah'" not in delta:
            errs.append("llh alias missing or incorrect")
        if errs:
            return guards.report_guard_failures(errs, text[mark:])

        print("✓ smoke-sigchld-no-false-logout PASS")
        return 0
    finally:
        if proc is not None:
            kill_qemu(proc)
        disk.unlink(missing_ok=True)
        seed.unlink(missing_ok=True)


if __name__ == "__main__":
    sys.exit(main())
