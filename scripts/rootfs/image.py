#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Make and fill root filesystem images without mounting them.

  image.py --format [--fs NAME] DISK        a new filesystem on DISK
  image.py --format-large [--fs NAME] DISK  the same, for a whole system
  image.py [--mode OCTAL|--setuid] [--owner UID:GID] DISK FILE [DEST]
  image.py --hardlink DISK EXISTING NEW
  image.py [--mode OCTAL] --owner UID:GID --chown DISK PATH
  image.py --verify [--fs NAME] DISK PATH...

Each filesystem is a module of this directory with the same functions; its
name is the one of mount(2). A disk that has a filesystem says which one. A
new one has the root filesystem of .config, so that the kernel built here
finds what it expects.
"""

import argparse
import importlib
import re
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
DEFAULT_FS = "ext2"


def backends():
    """Every filesystem there is, by name."""
    names = sorted(p.stem for p in HERE.glob("*.py")
                   if p.stem not in ("image", "__init__"))
    return {name: importlib.import_module(name) for name in names}


def configured_fs(known):
    try:
        text = (ROOT / ".config").read_text(encoding="utf-8")
    except OSError:
        return DEFAULT_FS
    found = re.search(r'^CONFIG_ROOT_FILESYSTEM="?(\w+)"?$', text, re.M)
    return found.group(1) if found and found.group(1) in known else DEFAULT_FS


def detect(known, disk):
    for backend in known.values():
        if backend.probe(disk):
            return backend
    sys.exit(f"image.py: {disk}: no known filesystem (--format makes one)")


def owner(spec):
    uid, sep, gid = spec.partition(":")
    if not sep or not uid.isdigit() or not gid.isdigit():
        raise argparse.ArgumentTypeError("expected UID:GID")
    return int(uid), int(gid)


def absolute(path):
    parts = [p for p in path.split("/") if p]
    if not parts or ".." in parts:
        sys.exit(f"image.py: bad path {path!r}")
    return "/" + "/".join(parts)


def main():
    known = backends()
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    action = parser.add_mutually_exclusive_group()
    for name in ("format", "format-large", "hardlink", "chown", "verify"):
        action.add_argument(f"--{name}", dest="action", action="store_const",
                            const=name)
    parser.add_argument("--fs", choices=known)
    parser.add_argument("--mode", type=lambda text: int(text, 8))
    parser.add_argument("--setuid", dest="mode", action="store_const",
                        const=0o4755)
    parser.add_argument("--owner", type=owner)
    parser.add_argument("disk")
    parser.add_argument("paths", nargs="*")
    args = parser.parse_args()
    disk, paths = args.disk, args.paths
    count = len(paths)

    if not Path(disk).is_file():
        sys.exit(f"image.py: missing disk {disk}")
    if args.action in ("format", "format-large"):
        if count:
            parser.error("--format takes a disk only")
        known[args.fs or configured_fs(known)].format(
            disk, large=args.action == "format-large")
        return
    backend = detect(known, disk)
    if args.fs and known[args.fs] is not backend:
        sys.exit(f"image.py: {disk} is {backend.__name__}, not {args.fs}")
    if args.action == "verify":
        backend.verify(disk, [absolute(p) for p in paths])
    elif args.action == "hardlink":
        if count != 2:
            parser.error("--hardlink takes DISK EXISTING NEW")
        backend.hardlink(disk, absolute(paths[0]), absolute(paths[1]))
    elif args.action == "chown":
        if count != 1 or not args.owner:
            parser.error("--chown takes --owner UID:GID, DISK and PATH")
        backend.chown(disk, absolute(paths[0]), args.owner, args.mode)
    else:
        if count not in (1, 2):
            parser.error("expected DISK FILE [DEST]")
        source = Path(paths[0])
        if source.is_symlink() or not source.is_file():
            sys.exit(f"image.py: {source} is not a regular file")
        dest = absolute(paths[1] if count == 2 else "sbin/init")
        mode = 0o755 if args.mode is None else args.mode
        backend.put(disk, source, dest, mode, args.owner)
        backend.verify(disk, [dest])


if __name__ == "__main__":
    main()
