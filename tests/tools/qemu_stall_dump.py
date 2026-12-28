#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""
Post-mortem of a stalled QEMU guest, read from outside over QMP.

A guest that stops printing with interrupts masked (one CPU spinning on a
lock, a loop in an exception handler) cannot report anything itself. When
the smoke runner (tests/tools/smoke_autokill.py) declares stale_no_progress or a
timeout, it calls dump() before killing QEMU: every vCPU's registers, the
frame-pointer chain from its frame pointer (the kernel builds with
-fno-omit-frame-pointer; a frame record is {previous fp, return address} on
both x86_64 and arm64), each address resolved against the kernel ELF symbols.

The dump is best effort and bounded: a missing socket, an unknown register
layout or an unreadable frame ends it with a note, never with an exception.
"""

from __future__ import annotations

import bisect
import json
import re
import shutil
import socket
import subprocess
from pathlib import Path
from typing import Callable

MAX_FRAMES = 24
IO_TIMEOUT_SEC = 3.0
MAX_REPLY_BYTES = 1 << 20
MAX_SOCK_PATH = 100  # sun_path is 108 bytes on Linux, 104 on macOS
# includes/ir0/ktm/deferred.h: ring size and the page fault row kind.
KTM_DEFERRED_CAP = 256
KTM_DEFERRED_PAGE_FAULT = 2
RING_ROWS = 24

# Program counter, frame pointer and link register names per QEMU target.
PC_RE = re.compile(r"\b(?:PC|RIP)=([0-9a-fA-F]+)")
FP_RE = re.compile(r"\b(?:X29|RBP)=([0-9a-fA-F]+)")
LR_RE = re.compile(r"\bX30=([0-9a-fA-F]+)")
CPU_RE = re.compile(r"^CPU#(\d+)", re.MULTILINE)
WORD_RE = re.compile(r"0x([0-9a-fA-F]{16})")


def qmp_argv(sock: Path) -> list[str]:
    """QEMU arguments that open the QMP socket dump() talks to."""
    return ["-qmp", f"unix:{sock},server=on,wait=off"]


class Qmp:
    def __init__(self, sock: Path) -> None:
        self.conn = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.conn.settimeout(IO_TIMEOUT_SEC)
        self.conn.connect(str(sock))
        self.buf = b""
        self._reply()  # greeting
        self._execute({"execute": "qmp_capabilities"})

    def _reply(self) -> dict:
        while True:
            line, sep, rest = self.buf.partition(b"\n")
            if sep:
                self.buf = rest
                msg = json.loads(line)
                if "event" in msg:
                    continue
                return msg
            if len(self.buf) > MAX_REPLY_BYTES:
                raise OSError("QMP reply too large")
            chunk = self.conn.recv(65536)
            if not chunk:
                raise OSError("QMP socket closed")
            self.buf += chunk

    def _execute(self, cmd: dict) -> dict:
        self.conn.sendall(json.dumps(cmd).encode() + b"\n")
        return self._reply()

    def hmp(self, line: str) -> str:
        reply = self._execute({"execute": "human-monitor-command",
                               "arguments": {"command-line": line}})
        if "error" in reply:
            raise OSError(reply["error"].get("desc", "QMP error"))
        return str(reply.get("return", ""))

    def close(self) -> None:
        self.conn.close()


class Symbols:
    """Kernel ELF symbols (nm -n): text for resolve(), any for addr()."""

    def __init__(self, elf: Path | None) -> None:
        self.text_addrs: list[int] = []
        self.text_names: list[str] = []
        self.by_name: dict[str, int] = {}
        nm = shutil.which("nm")
        if not (elf and elf.is_file() and nm):
            return
        try:
            out = subprocess.run([nm, "-n", "--defined-only", str(elf)],
                                 capture_output=True, text=True, timeout=30,
                                 check=False).stdout
        except (OSError, subprocess.SubprocessError):
            out = ""
        for line in out.splitlines():
            parts = line.split()
            # "$x"/"$d" are AArch64 mapping symbols, not objects.
            if len(parts) != 3 or parts[2].startswith("$"):
                continue
            addr = int(parts[0], 16)
            self.by_name.setdefault(parts[2], addr)
            if parts[1] in "TtWw":
                self.text_addrs.append(addr)
                self.text_names.append(parts[2])

    def resolve(self, addr: int) -> str:
        i = bisect.bisect_right(self.text_addrs, addr) - 1
        if i < 0:
            return "?"
        return f"{self.text_names[i]}+{addr - self.text_addrs[i]:#x}"

    def addr(self, name: str) -> int | None:
        return self.by_name.get(name)


def decode_deferred_ring(head: int, stored: int, words: list[int],
                         last: int = RING_ROWS) -> list[str]:
    """Format the newest @last rows of the KTM deferred ring, oldest first.

    @words is the whole ring (ktm/deferred.c ktm_deferred_rows): a row is
    {u32 kind, u32 pid, u64 a0, u64 a1, u64 a2}, four words. A page fault
    row (kind 2) holds the address, the flags (1 not present, 2 write,
    4 user, 8 exec) and the faulting PC.
    """
    cap = len(words) // 4
    if cap == 0:
        return []
    n = min(stored, last, cap)
    out = []
    for k in range(n):
        i = (head - n + k) % cap
        w = words[4 * i:4 * i + 4]
        kind, pid = w[0] & 0xFFFFFFFF, w[0] >> 32
        if kind == 0:
            continue
        if kind == KTM_DEFERRED_PAGE_FAULT:
            flags = "".join(c for bit, c in ((1, "n"), (2, "w"), (4, "u"), (8, "x"))
                            if w[2] & bit)
            out.append(f"fault pid={pid} addr={w[1]:#x} flags={flags or '-'} "
                       f"pc={w[3]:#x}")
        else:
            out.append(f"kind={kind} pid={pid} {w[1]:#x} {w[2]:#x} {w[3]:#x}")
    return out


def split_cpus(text: str) -> list[tuple[int, str]]:
    """Split 'info registers -a' into (cpu index, register block)."""
    marks = list(CPU_RE.finditer(text))
    if not marks:
        return [(0, text)]
    out = []
    for n, m in enumerate(marks):
        end = marks[n + 1].start() if n + 1 < len(marks) else len(text)
        out.append((int(m.group(1)), text[m.start():end]))
    return out


def frame_chain(read_pair: Callable[[int], tuple[int, int] | None],
                fp: int) -> list[int]:
    """Return addresses along {prev fp, ret} records, stopping on a bad link."""
    rets = []
    seen = set()
    while fp and fp not in seen and len(rets) < MAX_FRAMES:
        if fp & 0x7:
            break
        seen.add(fp)
        pair = read_pair(fp)
        if pair is None:
            break
        prev, ret = pair
        if ret == 0:
            break
        rets.append(ret)
        fp = prev
    return rets


def read_words(qmp: Qmp, addr: int, count: int) -> list[int]:
    return [int(w, 16) for w in WORD_RE.findall(qmp.hmp(f"x /{count}gx {addr:#x}"))]


def read_deferred_ring(qmp: Qmp, syms: Symbols) -> list[str]:
    """The newest KTM deferred rows: the page faults before the stall."""
    rows = syms.addr("ktm_deferred_rows")
    head = syms.addr("ktm_deferred_head")
    stored = syms.addr("ktm_deferred_stored")
    if rows is None or head is None or stored is None:
        return []
    words = read_words(qmp, rows, 4 * KTM_DEFERRED_CAP)
    h = read_words(qmp, head & ~7, 1)
    s = read_words(qmp, stored & ~7, 1)
    if len(words) != 4 * KTM_DEFERRED_CAP or not h or not s:
        return ["deferred ring: unreadable"]
    # u32 fields: pick the half of the aligned word they sit in.
    head_v = (h[0] >> (8 * (head & 7))) & 0xFFFFFFFF
    stored_v = (s[0] >> (8 * (stored & 7))) & 0xFFFFFFFF
    return [f"--- KTM deferred ring (newest {RING_ROWS}, oldest first) ---",
            *decode_deferred_ring(head_v, stored_v, words)]


def read_time_state(qmp: Qmp, syms: Symbols) -> list[str]:
    """Is the tick alive, and is the timer queue holding an expired timer?"""
    jiffies = syms.addr("jiffies_64")
    queue = syms.addr("timer_queue")
    if jiffies is None or queue is None:
        return []
    j = read_words(qmp, jiffies, 1)
    q = read_words(qmp, queue, 1)
    if not j or not q:
        return ["time: unreadable"]
    line = f"time: jiffies={j[0]} timer_queue={q[0]:#x}"
    if q[0]:
        # struct timer_list: next, pprev, expires (ns), function.
        head = read_words(qmp, q[0], 4)
        if len(head) == 4:
            line += (f" first.expires_ns={head[2]} first.fn="
                     f"{syms.resolve(head[3])}")
    return [line]


def read_gic_state(qmp: Qmp, syms: Symbols) -> list[str]:
    """QEMU virt GICv2: is the timer PPI stuck active or pending?"""
    if syms.addr("arch_timer_periodic_arm") is None:
        return []
    out = []
    for name, addr in (("GICD_ISPENDR0", 0x08000200), ("GICD_ISACTIVER0", 0x08000300),
                       ("GICC_RPR", 0x08010014), ("GICC_HPPIR", 0x08010018)):
        words = re.findall(r":\s*0x([0-9a-fA-F]{8})", qmp.hmp(f"xp /1wx {addr:#x}"))
        out.append(f"{name}={words[-1] if words else '?'}")
    return ["gic: " + " ".join(out)]


def dump(sock: Path, elf: Path | None) -> list[str]:
    """Return the post-mortem lines; never raises."""
    lines = ["=== QEMU STALL DUMP ==="]
    try:
        qmp = Qmp(sock)
    except (OSError, ValueError) as exc:
        return lines + [f"stall-dump: no QMP ({exc})", "=== END QEMU STALL DUMP ==="]
    syms = Symbols(elf)
    resolve = syms.resolve
    try:
        regs = qmp.hmp("info registers -a")
        for cpu, block in split_cpus(regs):
            lines.append(f"--- cpu {cpu} ---")
            lines.extend(l.rstrip() for l in block.splitlines() if l.strip())
            pc = PC_RE.search(block)
            fp = FP_RE.search(block)
            lr = LR_RE.search(block)
            if pc:
                lines.append(f"pc {pc.group(1)} {resolve(int(pc.group(1), 16))}")
            if lr:
                lines.append(f"lr {lr.group(1)} {resolve(int(lr.group(1), 16))}")
            if not fp:
                continue
            qmp.hmp(f"cpu {cpu}")

            def read_pair(addr: int) -> tuple[int, int] | None:
                words = WORD_RE.findall(qmp.hmp(f"x /2gx {addr:#x}"))
                if len(words) < 2:
                    return None
                return int(words[0], 16), int(words[1], 16)

            for n, ret in enumerate(frame_chain(read_pair, int(fp.group(1), 16))):
                lines.append(f"#{n} {ret:016x} {resolve(ret)}")
        lines.extend(read_time_state(qmp, syms))
        lines.extend(read_gic_state(qmp, syms))
        lines.extend(read_deferred_ring(qmp, syms))
    except (OSError, ValueError) as exc:
        lines.append(f"stall-dump: stopped ({exc})")
    finally:
        qmp.close()
    lines.append("=== END QEMU STALL DUMP ===")
    return lines
