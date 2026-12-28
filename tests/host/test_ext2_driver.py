#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""The ext2 driver on images of mke2fs, with e2fsck as the judge.

Builds fs/ext2 for the host with ext2_shim.c and ext2_stress.c, then:
  stress   random changes in an image and in a host directory stay the same
  foreign  the driver reads what mke2fs -d wrote, up to triple indirect
  damaged  no image makes the driver touch memory that is not its own
"""

from __future__ import annotations

import os
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
HERE = ROOT / "tests" / "host"
SAN = ["-g", "-O1", "-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
KERNEL = [f"-I{ROOT}", f"-I{ROOT}/ktm/include", f"-I{ROOT}/arch/x86-64/include",
          f"-I{ROOT}/includes/uapi", "-idirafter", f"{ROOT}/includes"]
WARN = ["-Wall", "-Wextra", "-Werror", "-DTEST_HOST", f"-I{HERE}"]
JOBS = min(4, os.cpu_count() or 1)


def tool(name: str) -> str | None:
    return shutil.which(name) or shutil.which(name, path="/usr/sbin:/sbin")


def run(argv: list[str], timeout: int = 120) -> subprocess.CompletedProcess[str]:
    return subprocess.run(argv, capture_output=True, text=True, timeout=timeout,
                          check=False, errors="replace")


def build(tmp: Path) -> Path:
    cc = os.environ.get("CC", "gcc")
    sources = [(HERE / "ext2_stress.c", []), (HERE / "ext2_shim.c", KERNEL),
               (HERE / "host_kmem_stub.c", KERNEL),
               (HERE / "host_klog_stub.c", KERNEL),
               (ROOT / "mm/swap/swap_extents.c", KERNEL),
               (ROOT / "fs/permissions.c", KERNEL),
               (ROOT / "fs/posix_acl.c", KERNEL),
               (ROOT / "lib/rbtree.c", KERNEL)]
    sources += [(src, KERNEL) for src in sorted((ROOT / "fs/ext2").glob("*.c"))]

    def one(item: tuple[Path, list[str]]) -> str:
        src, flags = item
        obj = tmp / f"{src.stem}.o"
        res = run([cc, *SAN, *WARN, *flags, "-c", "-o", str(obj), str(src)])
        if res.returncode != 0:
            raise SystemExit(f"ext2: {src}: {res.stderr}")
        return str(obj)

    with ThreadPoolExecutor(JOBS) as pool:
        objs = list(pool.map(one, sources))
    out = tmp / "ext2_stress"
    res = run([cc, *SAN, "-o", str(out), *objs])
    if res.returncode != 0:
        raise SystemExit(f"ext2: link: {res.stderr}")
    return out


def image(path: Path, megabytes: int, block: int, *extra: str) -> None:
    with path.open("wb") as fp:
        fp.truncate(megabytes << 20)
    res = run([tool("mke2fs"), "-q", "-F", "-t", "ext2", "-b", str(block), *extra,
               str(path)])
    if res.returncode != 0:
        raise SystemExit(f"ext2: mke2fs: {res.stderr}")


def stress(prog: Path, tmp: Path, block: int, seed: int) -> str | None:
    img = tmp / f"stress{seed}.img"
    host = tmp / f"stress{seed}"
    host.mkdir()
    image(img, 48, block, "-g", "8192", "-N", "2048")
    for argv in ([str(prog), "run", str(img), str(host), str(seed), "600"],
                 [tool("e2fsck"), "-fn", str(img)],
                 [str(prog), "tree", str(img), str(host)]):
        res = run(argv)
        if res.returncode != 0:
            return (f"stress block={block} seed={seed} {Path(argv[0]).name} "
                    f"{argv[1]}: {(res.stderr + res.stdout)[-1500:]}")
    return None


def foreign_image(tmp: Path) -> tuple[Path, Path]:
    host = tmp / "foreign"
    (host / "dir").mkdir(parents=True)
    rng = random.Random(1)
    with (host / "big").open("wb") as fp:
        # Direct, the edges of each level, and past 4 GiB: triple indirect.
        for at in (0, 11 << 10, 268 << 10, 70 << 20, (5 << 30) + 123):
            fp.seek(at)
            fp.write(rng.randbytes(5000))
    for i in range(300):
        (host / "dir" / f"{'n' * (i % 200)}{i}").write_text(str(i) * i)
    (host / "slow").symlink_to("x" * 300)
    (host / "fast").symlink_to("dir")
    os.link(host / "dir" / "0", host / "hard")
    img = tmp / "foreign.img"
    image(img, 32, 1024, "-d", str(host))
    return img, host


def reserved(prog: Path, tmp: Path) -> str | None:
    img = tmp / "reserved.img"
    # 1 MiB of 1 KiB blocks. The test fills it down to the 40 reserved ones.
    image(img, 1, 1024, "-m", "0")
    res = run([tool("tune2fs"), "-r", "40", "-u", "7", "-g", "8", str(img)])
    if res.returncode != 0:
        return f"reserved: tune2fs: {res.stderr}"
    res = run([str(prog), "reserved", str(img)], 60)
    if res.returncode != 0:
        return f"reserved: {(res.stderr + res.stdout)[-1500:]}"
    return None


def replace(prog: Path, tmp: Path) -> str | None:
    img = tmp / "replace.img"
    image(img, 1, 1024)
    res = run([str(prog), "replace", str(img)], 60)
    if res.returncode != 0:
        return f"replace: {(res.stderr + res.stdout)[-1500:]}"
    return None


def damaged(prog: Path, tmp: Path, img: Path, seed: int) -> str | None:
    rng = random.Random(seed)
    bad = tmp / f"bad{seed}.img"
    for _ in range(15):
        with img.open("rb") as fp:
            head = bytearray(fp.read(3 << 20))
        # Directory entries, from their length on.
        entries = [m.start() for m in re.finditer(rb"[\s\S]{3}\x01n{4}", head)]
        for _ in range(rng.choice((3, 30, 400))):
            at = rng.choice((rng.randrange(1024, 1200), rng.randrange(2048, 4096),
                             rng.randrange(len(head))))
            head[at] = rng.choice((0, 255, rng.randrange(256)))
            at = rng.choice(entries)
            head[at:at + 3] = struct.pack("<HB", rng.randrange(0, 1 << 16, 4),
                                          rng.randrange(256))
        with bad.open("wb") as fp:
            fp.write(head)
            fp.truncate(img.stat().st_size)
        res = run([str(prog), "walk", str(bad)], 30)
        if res.returncode != 0:
            return f"damaged seed={seed}: {res.stderr[:1500]}"
    return None


def main() -> int:
    if not tool("mke2fs") or not tool("e2fsck") or not tool("tune2fs"):
        print("ext2: SKIP, no e2fsprogs")
        return 0
    with tempfile.TemporaryDirectory(prefix="ir0-ext2.") as name:
        tmp = Path(name)
        prog = build(tmp)
        img, host = foreign_image(tmp)
        res = run([str(prog), "tree", str(img), str(host)])
        failures = [f"foreign: {res.stderr[:1500]}"] if res.returncode else []
        failures += [why for why in (reserved(prog, tmp), replace(prog, tmp))
                     if why]
        with ThreadPoolExecutor(JOBS) as pool:
            jobs = [pool.submit(stress, prog, tmp, block, seed)
                    for seed, block in enumerate((1024, 2048, 4096, 1024))]
            jobs += [pool.submit(damaged, prog, tmp, img, seed)
                     for seed in range(4)]
            failures += [job.result() for job in jobs if job.result()]
    for failure in failures:
        print(f"ext2: FAIL {failure}")
    if not failures:
        print("ext2: OK")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
