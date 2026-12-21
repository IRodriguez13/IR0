# SPDX-License-Identifier: GPL-3.0-only
"""MINIX v1 images, for scripts/rootfs/image.py."""

import subprocess
import sys
from pathlib import Path

SCRIPTS = Path(__file__).resolve().parents[1]
TOOL = SCRIPTS / "inject_init_minix.py"
MAGIC_AT = 1024 + 16
MAGIC = b"\x7f\x13"


def _run(script, *args):
    done = subprocess.run([sys.executable, str(script), *map(str, args)],
                          check=False)
    if done.returncode != 0:
        sys.exit(done.returncode)


def probe(disk):
    with open(disk, "rb") as f:
        f.seek(MAGIC_AT)
        return f.read(2) == MAGIC


def format(disk, large):
    _run(TOOL, "--format-large" if large else "--format", disk)


def put(disk, source, dest, mode, owner):
    extra = ["--owner", "%d:%d" % owner] if owner else []
    _run(TOOL, *extra, "--mode", oct(mode)[2:], disk, source, dest)


def hardlink(disk, existing, new):
    _run(TOOL, "--hardlink", disk, existing, new)


def chown(disk, path, owner, mode):
    extra = ["--mode", oct(mode)[2:]] if mode is not None else []
    _run(TOOL, "--owner", "%d:%d" % owner, *extra, "--chown", disk, path)


def verify(disk, paths):
    _run(SCRIPTS / "verify_minix_rootfs.py", disk, *paths)
