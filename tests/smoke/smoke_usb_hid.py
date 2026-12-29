#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""USB keyboard, mouse and tablet of QEMU, read by a guest from /dev/input.

Each layout below boots the guest once with an xHCI controller and no PS/2
one, so an event can only have come over USB. The guest's init
(tests/conformance/usb_input.c) prints what it reads; this script presses
keys and moves the pointer through QMP and compares.

--hotplug boots once more. The guest (tests/conformance/usb_hotplug.c)
counts the devices and reads what lsusb reads of each; this script plugs
a keyboard, types, unplugs it and plugs it again.

--ps2 boots with the i8042 instead, whose keyboard and mouse share one output
buffer: no key is lost nor doubled, and those typed while the guest starts do
not hide the mouse.
"""

from __future__ import annotations

import argparse
import json
import re
import signal
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import Callable

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import ir0_conformance as conf  # noqa: E402
import ktm_host_safety as safety  # noqa: E402

EV_KEY, EV_REL, EV_ABS = 1, 2, 3
KEY_A, KEY_LEFTSHIFT, KEY_B, KEY_F12, BTN_LEFT = 30, 42, 48, 88, 0x110
REL_X, REL_Y, REL_WHEEL = 0, 1, 8
ABS_X, ABS_Y = 0, 1
ALL = ["usb-kbd", "usb-mouse", "usb-tablet"]
# How long the guest may take to read what it was sent.
EVENTS_S = 30
PS2_ROUNDS = 50
# The interrupt lines of a PC; a message has a number above them.
PCI_LINES = 16
# name -> controller, devices: MSI-X at high speed, then MSI and the shared
# line, the last two with full-speed devices (an 8-byte first packet).
LAYOUTS = {
    "msix": ("qemu-xhci", ALL),
    "msi": ("nec-usb-xhci,msix=off", [f"{d},usb_version=1" for d in ALL]),
    "intx": ("nec-usb-xhci,msix=off,msi=off", [f"{d},usb_version=1" for d in ALL]),
}
SPEED = {"msix": "480 Mb/s", "msi": "12 Mb/s", "intx": "12 Mb/s"}
IRQ_RE = re.compile(r"USBIN irq (\d+)")
DEV_RE = re.compile(r"USBIN dev (\d+) (.+?)\s*$", re.M)
# A line of the kernel's log may follow in place of the end of the line.
EV_RE = re.compile(r"USBIN ev (\d+) (\d+) (\d+) (-?\d+)(?=\s*$|\[#)", re.M)
TYPED = [(KEY_LEFTSHIFT, 1), (KEY_A, 1), (KEY_A, 0), (KEY_LEFTSHIFT, 0)]
LAST = [(KEY_F12, 1), (KEY_F12, 0)]
HP_DEV_RE = re.compile(r"USBHP devices (\d+)\s*$", re.M)
HP_DESC_RE = re.compile(r"USBHP desc (\d+) (\d+) (\d+)\s*$", re.M)
HP_EV_RE = re.compile(r"USBHP ev (\d+) (\d+) (\d+) (-?\d+)\s*$", re.M)
HP_GONE_RE = re.compile(r"USBHP gone (\d+)\s*$", re.M)
HP_NODE_RE = re.compile(r"USBHP dev (\d+)\s*$", re.M)


class Qmp:
    def __init__(self, path: Path, deadline: float):
        while True:
            self.sock = socket.socket(socket.AF_UNIX)
            self.sock.settimeout(10)
            try:
                self.sock.connect(str(path))
                break
            except OSError:
                self.sock.close()
                if time.monotonic() > deadline:
                    raise
                time.sleep(0.1)
        self.file = self.sock.makefile("rw")
        self.file.readline()
        self.cmd("qmp_capabilities")

    def cmd(self, name: str, **arguments):
        self.file.write(json.dumps({"execute": name, "arguments": arguments}) + "\n")
        self.file.flush()
        while True:
            reply = json.loads(self.file.readline())
            if "error" in reply:
                raise RuntimeError(f"{name}: {reply['error']}")
            if "return" in reply:
                return reply["return"]

    def events(self, *events: tuple[str, dict]) -> None:
        self.cmd("input-send-event",
                 events=[{"type": kind, "data": data} for kind, data in events])
        # QEMU's HID devices queue few reports: let the guest poll each one.
        time.sleep(0.05)

    def key(self, code: str, down: bool) -> None:
        self.events(("key", {"down": down, "key": {"type": "qcode", "data": code}}))


def wait_for(log: Path, done: Callable[[str], bool], qemu: subprocess.Popen, seconds: float) -> bool:
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        seen = safety.read_log_text(log)
        if done(seen):
            return True
        if qemu.poll() is not None or conf.PANIC_RE.search(seen):
            return False
        time.sleep(0.1)
    return False


def drive(qmp: Qmp) -> None:
    for code in ("shift", "a"):
        qmp.key(code, True)
    for code in ("a", "shift"):
        qmp.key(code, False)
    qmp.events(("rel", {"axis": "x", "value": 7}), ("rel", {"axis": "y", "value": -5}))
    qmp.events(("abs", {"axis": "x", "value": 0x2000}), ("abs", {"axis": "y", "value": 0x6000}))
    for down in (True, False):
        qmp.events(("btn", {"down": down, "button": "left"}))


def judge(text: str, want: list[tuple[int, int]]) -> list[str]:
    """What is missing from the guest's log, which has the keys of `want`."""
    names = {int(n): name for n, name in DEV_RE.findall(text)}
    events = [tuple(int(v) for v in m) for m in EV_RE.findall(text)]
    errors = []

    def node(word: str) -> int:
        found = [n for n, name in names.items() if word in name.lower()]
        if len(found) != 1:
            errors.append(f"{len(found)} event nodes named *{word}*, want 1: {names}")
            return -1
        return found[0]

    # The kernel names an AT keyboard too, also where there is no i8042.
    kbd, mouse, tablet = node("usb keyboard"), node("usb mouse"), node("usb tablet")
    keys = [(c, v) for n, t, c, v in events if n == kbd and t == EV_KEY and v != 2]
    if keys != want:
        errors.append(f"keyboard sent {keys}, want {want}")
    for axis, value in ((REL_X, 7), (REL_Y, -5)):
        got = sum(v for n, t, c, v in events if (n, t, c) == (mouse, EV_REL, axis))
        if got != value:
            errors.append(f"mouse axis {axis} moved {got}, want {value}")
    for axis, value in ((ABS_X, 0x2000), (ABS_Y, 0x6000)):
        got = [v for n, t, c, v in events if (n, t, c) == (tablet, EV_ABS, axis)]
        if got[-1:] != [value]:
            errors.append(f"tablet axis {axis} is {got[-1:]}, want {value}")
    clicks = [v for n, t, c, v in events
              if n in (mouse, tablet) and (t, c) == (EV_KEY, BTN_LEFT)]
    if clicks != [1, 0]:
        errors.append(f"left button sent {clicks}, want [1, 0]")
    if "USBIN read-error" in text:
        errors.append("the guest failed to read an event node")
    return errors


def judge_layout(name: str, text: str, usb: str) -> list[str]:
    """The boot tested the interrupt and the speed the layout is about."""
    errors = []
    irqs = [int(n) for n in IRQ_RE.findall(text)]
    if len(irqs) != 1 or (irqs[0] < PCI_LINES) != (name == "intx"):
        errors.append(f"xhci_hcd is on interrupts {irqs}")
    if usb.count(f"Speed {SPEED[name]}") != len(ALL):
        errors.append(f"not every device is at {SPEED[name]}: {usb!r}")
    return errors


def boot(name: str, args: argparse.Namespace, disk: Path, tmp: Path) -> list[str]:
    controller, devices = LAYOUTS[name]
    log = args.log.with_name(f"{args.log.stem}-{name}{args.log.suffix}")
    log.write_text("")
    sock = tmp / f"{name}.qmp"
    argv = ["qemu-system-x86_64", "-machine", "pc,i8042=off", "-m", "256M",
            "-cdrom", str(args.iso), "-no-reboot", "-display", "none",
            "-nic", "none", "-serial", f"file:{log}",
            "-drive", f"file={disk},format=raw,if=ide,index=0,snapshot=on",
            "-qmp", f"unix:{sock},server=on,wait=off",
            "-smp", str(args.smp), "-device", f"{controller},id=xhci"]
    if args.accel:
        argv += ["-accel", args.accel]
    for device in devices:
        argv += ["-device", f"{device},bus=xhci.0"]
    qemu = subprocess.Popen(argv, stdin=subprocess.DEVNULL)
    try:
        qmp = Qmp(sock, time.monotonic() + 10)
        if not wait_for(log, lambda seen: "USBIN ready" in seen, qemu, args.timeout):
            return [f"the guest never got ready (log {log})"]
        usb = qmp.cmd("human-monitor-command", **{"command-line": "info usb"})
        drive(qmp)
        # The guest stops at F12, whatever the other devices still have: it
        # has to have read all of it by then, however slow it is.
        wait_for(log, lambda seen: not judge(seen, TYPED), qemu, EVENTS_S)
        for down in (True, False):
            qmp.key("f12", down)
        done = wait_for(log, lambda seen: "USBIN done" in seen, qemu, EVENTS_S)
        text = safety.read_log_text(log)
        errors = judge_layout(name, text, usb) + judge(text, TYPED + LAST)
        return errors if done else errors + ["the guest never saw F12 go up"]
    finally:
        qemu.kill()
        qemu.wait()


def devices_seen(text: str) -> list[int]:
    return [int(n) for n in HP_DEV_RE.findall(text)]


def keys_pressed(text: str) -> int:
    return sum(1 for _n, kind, _code, value in HP_EV_RE.findall(text)
               if int(kind) == EV_KEY and int(value) == 1)


def boot_hotplug(args: argparse.Namespace, disk: Path, tmp: Path) -> list[str]:
    """Plug, type, unplug, plug again: the guest has to follow each step."""
    log = args.log.with_name(f"{args.log.stem}-hotplug{args.log.suffix}")
    log.write_text("")
    sock = tmp / "hotplug.qmp"
    argv = ["qemu-system-x86_64", "-machine", "pc,i8042=off", "-m", "256M",
            "-cdrom", str(args.iso), "-no-reboot", "-display", "none",
            "-nic", "none", "-serial", f"file:{log}",
            "-drive", f"file={disk},format=raw,if=ide,index=0,snapshot=on",
            "-qmp", f"unix:{sock},server=on,wait=off",
            "-smp", str(args.smp), "-device", "qemu-xhci,id=xhci"]
    if args.accel:
        argv += ["-accel", args.accel]
    qemu = subprocess.Popen(argv, stdin=subprocess.DEVNULL)
    try:
        qmp = Qmp(sock, time.monotonic() + 10)
        if not wait_for(log, lambda seen: "USBHP ready" in seen, qemu, args.timeout):
            return [f"the guest never got ready (log {log})"]
        if not wait_for(log, lambda seen: devices_seen(seen)[-1:] == [0], qemu, EVENTS_S):
            return ["the empty controller never showed 0 devices"]
        seen = len(devices_seen(safety.read_log_text(log)))
        qmp.cmd("device_add", driver="usb-kbd", id="kbd", bus="xhci.0")
        if not wait_for(log, lambda text: 1 in devices_seen(text)[seen:], qemu, EVENTS_S):
            return ["the keyboard never appeared"]
        if not HP_DESC_RE.search(safety.read_log_text(log)):
            return ["the keyboard has no sysfs descriptors"]
        before = keys_pressed(safety.read_log_text(log))
        for code in ("a",):
            qmp.key(code, True)
            qmp.key(code, False)
        if not wait_for(log, lambda seen: keys_pressed(seen) > before, qemu, EVENTS_S):
            return ["the keyboard sent no key"]
        seen = len(devices_seen(safety.read_log_text(log)))
        qmp.cmd("device_del", id="kbd")
        if not wait_for(log, lambda text: 0 in devices_seen(text)[seen:], qemu, EVENTS_S):
            return ["the keyboard never left"]
        # The close is printed while the kernel logs the unplug: the line
        # may be cut, and the node opened again below is the proof.
        nodes = len(HP_NODE_RE.findall(safety.read_log_text(log)))
        seen = len(devices_seen(safety.read_log_text(log)))
        qmp.cmd("device_add", driver="usb-kbd", id="kbd", bus="xhci.0")
        if not wait_for(log, lambda text: 1 in devices_seen(text)[seen:], qemu, EVENTS_S):
            return ["the keyboard never came back"]
        if not wait_for(log, lambda text: len(HP_NODE_RE.findall(text)) > nodes, qemu, EVENTS_S):
            return ["the keyboard that came back opened no event node"]
        before = keys_pressed(safety.read_log_text(log))
        qmp.key("a", True)
        qmp.key("a", False)
        if not wait_for(log, lambda seen: keys_pressed(seen) > before, qemu, EVENTS_S):
            return ["the keyboard sent no key after it came back"]
        text = safety.read_log_text(log)
        errors = []
        if "USBHP bad-node" in text or "USBHP read-error" in text:
            errors.append("the guest failed to read a USB node")
        if not HP_DESC_RE.search(text):
            errors.append("no device published the descriptors lsusb reads")
        return errors
    finally:
        qemu.kill()
        qemu.wait()


def boot_ps2(args: argparse.Namespace, disk: Path, tmp: Path) -> list[str]:
    log = args.log.with_name(f"{args.log.stem}-ps2{args.log.suffix}")
    log.write_text("")
    sock = tmp / "ps2.qmp"
    argv = ["qemu-system-x86_64", "-m", "256M", "-cdrom", str(args.iso),
            "-no-reboot", "-display", "none", "-nic", "none", "-serial", f"file:{log}",
            "-drive", f"file={disk},format=raw,if=ide,index=0,snapshot=on",
            "-qmp", f"unix:{sock},server=on,wait=off", "-smp", str(args.smp)]
    if args.accel:
        argv += ["-accel", args.accel]
    want = [(code, value) for _ in range(PS2_ROUNDS) for code, value in TYPED]
    qemu = subprocess.Popen(argv, stdin=subprocess.DEVNULL)

    def keys(seen: str) -> list[tuple[int, int]]:
        return [(c, v) for _n, t, c, v in (tuple(map(int, m)) for m in EV_RE.findall(seen))
                if t == EV_KEY and v != 2 and c != KEY_B]

    try:
        qmp = Qmp(sock, time.monotonic() + 10)
        early = time.monotonic() + args.timeout
        while "USBIN ready" not in safety.read_log_text(log):
            if time.monotonic() > early or qemu.poll() is not None:
                return [f"the guest never got ready (log {log})"]
            # Not in the menu of GRUB, where a key stops the countdown.
            if safety.read_log_text(log):
                for down in (True, False):
                    qmp.key("b", down)
            time.sleep(0.05)
        for done in range(1, PS2_ROUNDS + 1):
            for code, down in (("shift", True), ("a", True), ("a", False), ("shift", False)):
                qmp.cmd("input-send-event", events=[
                    {"type": "key", "data": {"down": down, "key": {"type": "qcode", "data": code}}},
                    {"type": "rel", "data": {"axis": "x", "value": 3}}])
                time.sleep(0.01)
            # The queue of an event node holds 21 keys: a reader that falls
            # behind loses them, as in Linux, and that is not the test.
            if not wait_for(log, lambda seen: len(keys(seen)) >= done * len(TYPED),
                            qemu, EVENTS_S):
                return [f"keys missing in round {done}: "
                        f"{keys(safety.read_log_text(log))[-len(TYPED):]}"]
        for down in (True, False):
            qmp.key("f12", down)
        done = wait_for(log, lambda seen: "USBIN done" in seen, qemu, EVENTS_S)
        got = keys(safety.read_log_text(log))
        errors = [] if done else ["the guest never saw F12 go up"]
        names = [name.lower() for _n, name in DEV_RE.findall(safety.read_log_text(log))]
        if [sum(word in name for name in names) for word in ("keyboard", "mouse")] != [1, 1]:
            errors.append(f"the devices are {names}, want a keyboard and a mouse")
        if got != want + LAST:
            errors.append(f"the keyboard sent {len(got)} changes of keys, want {len(want + LAST)}")
        return errors
    finally:
        qemu.kill()
        qemu.wait()


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--iso", type=Path, required=True)
    ap.add_argument("--init", type=Path, required=True)
    ap.add_argument("--log", type=Path, required=True)
    ap.add_argument("--layout", action="append", choices=list(LAYOUTS))
    ap.add_argument("--hotplug", action="store_true")
    ap.add_argument("--ps2", action="store_true")
    ap.add_argument("--smp", type=int, default=2)
    ap.add_argument("--accel", default="")
    ap.add_argument("--timeout", type=float, default=120)
    args = ap.parse_args()

    # Whoever stops the script stops its guest too: boot() has to clean up.
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(1))
    failed = False
    with tempfile.TemporaryDirectory(prefix="ir0-usb.",
                                     dir=safety.SOCKET_ROOT) as name:
        tmp = Path(name)
        disk = tmp / "root.img"
        if conf.root_disk(args.init, disk, None) != 0:
            return 1
        if args.hotplug:
            errors = boot_hotplug(args, disk, tmp)
            print(f"  {'✗' if errors else '✓'} usb-hotplug: plug, type, unplug, plug")
            for error in errors:
                print(f"      {error}")
            return int(bool(errors))
        if args.ps2:
            errors = boot_ps2(args, disk, tmp)
            print(f"  {'✗' if errors else '✓'} ps2: {4 * PS2_ROUNDS} changes of keys, with the mouse moving")
            for error in errors:
                print(f"      {error}")
            return int(bool(errors))
        for layout in args.layout or LAYOUTS:
            errors = boot(layout, args, disk, tmp)
            print(f"  {'✗' if errors else '✓'} usb-hid {layout}: {LAYOUTS[layout][0]}")
            for error in errors:
                print(f"      {error}")
            failed |= bool(errors)
    return int(failed)


if __name__ == "__main__":
    sys.exit(main())
