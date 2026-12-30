#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""The kernel's vfat (fs/fat) on the host, judged by the tools of Linux.

rust_fat.c calls it as the VFS does, over images that mkfs.fat and mcopy make.
What it writes goes to fsck.fat and mcopy; damaged images must neither stop it
nor make it panic. test_rust_drivers.py builds the library.
"""

import concurrent.futures
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

from test_rust_drivers import OUT, ROOT, build, run

TOOLS = ("mkfs.fat", "fsck.fat", "mcopy")
SEEDS = range(1, 5)
MIB = 1 << 20
# name, size, options of mkfs.fat: each width, and one that gets full.
IMAGES = (
    ("fat12", 4 * MIB, ("-F", "12")),
    ("small", MIB, ("-F", "12", "-s", "1")),
    ("fat16", 16 * MIB, ("-F", "16")),
    ("fat32", 40 * MIB, ("-F", "32", "-s", "1")),
    ("sector4k", 32 * MIB, ("-F", "16", "-S", "4096", "-s", "1")),
)
ENV = dict(os.environ, LC_ALL="C.UTF-8", MTOOLS_SKIP_CHECK="1",
           PATH=os.environ["PATH"] + ":/usr/sbin:/sbin")


def tool(*command):
    run(*map(str, command), env=ENV)


def make_tree(top: Path):
    """Names and sizes that a FAT writes in different ways."""
    (top / "Una carpeta con nombre largo" / "dentro").mkdir(parents=True)
    (top / "UPPER").mkdir()
    for name, size in (("README.TXT", 10), ("lower.txt", 511), ("Mixed.Case", 513),
                       ("\u00f1and\u00fa \u65e5\u672c.dat", 70000), ("empty", 0),
                       ("Una carpeta con nombre largo/dentro/un archivo.tar.gz", 5000),
                       ("UPPER/thirteen.unit", 4096), (".hidden", 1)):
        (top / name).write_bytes(bytes(i * 7 % 251 for i in range(size)))
    for i in range(80):
        (top / "UPPER" / f"the same start {i}").write_text(str(i))


def same(one: Path, other: Path):
    run("diff", "-r", str(one), str(other))


def check(binary: Path, work: Path, tree: Path, image):
    name, size, options = image
    disk = work / f"{name}.img"
    with disk.open("wb") as fp:
        fp.truncate(size)
    tool("mkfs.fat", *options, disk)
    empty = work / f"{name}.empty"
    shutil.copy(disk, empty)
    tool("mcopy", "-s", "-i", disk, *tree.iterdir(), "::/")
    # What Linux wrote.
    seen = work / f"{name}.seen"
    seen.mkdir()
    run(str(binary), "list", str(disk), str(seen))
    same(tree, seen)
    for seed in SEEDS:
        # What we write.
        changed = work / f"{name}.{seed}"
        shutil.copy(empty, changed)
        ours, theirs = work / f"{name}.{seed}.ours", work / f"{name}.{seed}.theirs"
        ours.mkdir()
        theirs.mkdir()
        run(str(binary), "work", str(changed), str(ours), str(seed))
        tool("fsck.fat", "-n", changed)
        tool("mcopy", "-s", "-n", "-i", changed, "::/*", theirs)
        same(ours, theirs)
        run(str(binary), "damage", str(disk), str(seed))
        for path in (ours, theirs):
            shutil.rmtree(path)
        changed.unlink()


def main():
    missing = [name for name in TOOLS if not shutil.which(name, path=ENV["PATH"])]
    if missing:
        print(f"test_rust_fat: SKIP (no {', '.join(missing)})")
        return
    build()
    binary = OUT / "rust_fat"
    # Of the library only what fs/fat calls is here.
    run("gcc", "-O1", "-g", "-no-pie", "-Wall", "-Wextra", "-Werror", "-fno-builtin",
        "-idirafter", str(ROOT), "-idirafter", str(ROOT / "includes"),
        "-idirafter", str(ROOT / "arch" / "x86-64" / "include"),
        str(ROOT / "tests" / "host" / "rust_fat.c"), str(OUT / "libir0_kernel.a"),
        "-Wl,--unresolved-symbols=ignore-all", "-o", str(binary))
    with tempfile.TemporaryDirectory(prefix="ir0-fat.") as tmp:
        work = Path(tmp)
        tree = work / "tree"
        tree.mkdir()
        make_tree(tree)
        with concurrent.futures.ThreadPoolExecutor(4) as pool:
            list(pool.map(lambda image: check(binary, work, tree, image), IMAGES))
    print(f"test_rust_fat: OK ({len(IMAGES)} volumes, {len(SEEDS)} seeds)")


if __name__ == "__main__":
    sys.exit(main())
