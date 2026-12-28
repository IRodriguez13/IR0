#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Talk to KTM through the socket of a hosted kernel (ktm=SOCKET).

  ktm_link.py SOCKET caps
  ktm_link.py SOCKET run SCENARIO [SEED]
  ktm_link.py SOCKET invariants
  ktm_link.py SOCKET snapshot
  ktm_link.py SOCKET events

The kernel waits for the client before init, serves it, and goes on with the
boot when it leaves. Several commands go in one session after "--":

  ktm_link.py SOCKET snapshot -- run mm.vma -- snapshot -- events

The messages are the structures of includes/ir0/ktm/uapi.h.
"""

import os
import socket
import struct
import sys
import time

READ_EVENTS = 0x0000
RUN_SCENARIO = 0x4B01
RUN_INVARIANTS = 0x4B02
TAKE_SNAPSHOT = 0x4B03
GET_CAPS = 0x4B06

SCENARIO = struct.Struct("<64sQIi")
INVARIANTS = struct.Struct("<Ii")
SNAPSHOT = struct.Struct("<II7Q")
CAPS = struct.Struct("<II")
EVENT = struct.Struct("<QQIiHH4x4Q")
CONNECT_S = 10.0


class KtmError(Exception):
    pass


class KtmLink:
    def __init__(self, path: str) -> None:
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        end = time.monotonic() + CONNECT_S
        while True:
            try:
                self.sock.connect(path)
                return
            except (FileNotFoundError, ConnectionRefusedError):
                if time.monotonic() > end:
                    raise
                time.sleep(0.01)

    def close(self) -> None:
        self.sock.close()

    def _receive(self, size: int) -> bytes:
        data = b""
        while len(data) < size:
            part = self.sock.recv(size - len(data))
            if not part:
                raise KtmError("the kernel closed the link")
            data += part
        return data

    def request(self, number: int, payload: bytes = b"") -> tuple[int, bytes]:
        self.sock.sendall(struct.pack("<II", number, len(payload)) + payload)
        result, length = struct.unpack("<iI", self._receive(8))
        return result, self._receive(length)

    def caps(self) -> tuple[int, int]:
        return CAPS.unpack(self.request(GET_CAPS, bytes(CAPS.size))[1])

    def run(self, name: str, seed: int = 0) -> int:
        return self.request(RUN_SCENARIO,
                            SCENARIO.pack(name.encode(), seed, 0, 0))[0]

    def invariants(self) -> int:
        return self.request(RUN_INVARIANTS, INVARIANTS.pack(0, 0))[0]

    def snapshot(self) -> dict[str, int]:
        result, data = self.request(TAKE_SNAPSHOT, bytes(SNAPSHOT.size))
        if result != 0:
            raise KtmError(f"snapshot: {os.strerror(-result)}")
        names = ("total_frames", "used_frames", "free_frames", "processes",
                 "zombies", "open_fds", "pipes")
        return dict(zip(names, SNAPSHOT.unpack(data)[2:]))

    def events(self) -> list[tuple]:
        """Every event of the ring, taken from it."""
        out = []
        while True:
            count, data = self.request(READ_EVENTS)
            if count <= 0:
                return out
            out += EVENT.iter_unpack(data)


def command(link: KtmLink, args: list[str]) -> int:
    match args:
        case ["caps"]:
            version, caps = link.caps()
            print(f"version {version} caps {caps:#x}")
        case ["run", name, *seed] if len(seed) < 2:
            result = link.run(name, int(seed[0], 0) if seed else 0)
            print(f"{name}: {'PASS' if result == 0 else f'FAIL ({result})'}")
            return result != 0
        case ["invariants"]:
            result = link.invariants()
            print(f"invariants: {'PASS' if result == 0 else 'FAIL'}")
            return result != 0
        case ["snapshot"]:
            print(" ".join(f"{k}={v}" for k, v in link.snapshot().items()))
        case ["events"]:
            for seq, ns, cpu, pid, kind, subsys, *rest in link.events():
                print(f"{seq} {ns / 1e9:.6f} cpu{cpu} pid={pid} type={kind} "
                      f"subsys={subsys} " + " ".join(f"{a:#x}" for a in rest))
        case _:
            print(__doc__, file=sys.stderr)
            return 2
    return 0


def main() -> int:
    if len(sys.argv) < 3:
        print(__doc__, file=sys.stderr)
        return 2
    commands: list[list[str]] = [[]]
    for arg in sys.argv[2:]:
        if arg == "--":
            commands.append([])
        else:
            commands[-1].append(arg)
    link = KtmLink(sys.argv[1])
    try:
        return max(command(link, args) for args in commands)
    finally:
        link.close()


if __name__ == "__main__":
    sys.exit(main())
