#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Boot an IR0 conformance or fuzz guest and judge its serial log.

The guest program (tests/conformance) runs as /sbin/init under the bounded
QEMU runner (tests/tools/smoke_qemu_run.sh: capped memory, hard timeout, stale
window, process-group kill). This script never reads a whole log into memory.

  run       boot one guest and judge it (conformance against a baseline, or
            the fuzzer's health verdict)
  judge     judge an existing log only (no QEMU)
  ltp-build build listed LTP testcases from an existing LTP checkout into a
            private directory (never modifies LTP_SRC)
"""

from __future__ import annotations

import argparse
import concurrent.futures
import fnmatch
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import ktm_host_safety as safety  # noqa: E402

ROOT = Path(__file__).resolve().parents[2]
# x86 root disk bus -> the kernel-x64-<variant>.iso whose GRUB config names it.
X64_ROOT_ISO = {"ide": "userspace", "nvme": "nvme", "sata": "sata"}
# A sound card without hardware, for the cases of ALSA. On x86 it is in the
# GRUB config of kernel-x64-conformance.iso.
TEST_CARD = "snd_dummy.enable=1"
# Slots of the virt machine by address: the disks get their names in this order.
VIRTIO_BUS = [f"virtio-mmio-bus.{slot}" for slot in range(9)]
STATUSES = ("PASS", "FAIL", "TCONF", "BROK")
PLAN_RE = re.compile(r"^1\.\.(\d+)\s*$")
MS_RE = re.compile(r"^# ms (\d+)\s*$")
# What a case missing from case-ms-<arch>.txt is taken to need.
DEFAULT_CASE_MS = 200
RESULT_RE = re.compile(
    r"^(ok|not ok) (\d+) ([A-Za-z0-9_.+-]+)(?: # (SKIP TCONF|ERROR BROK)(.*))?\s*$"
)
# devfs refused a node whose device_id another node holds: a device is gone.
DUP_DEVICE_ID = r"DEVFS_DUP_DEVICE_ID"
PANIC_RE = re.compile(r"KERNEL PANIC|DOUBLE PANIC|panicex\(|\bpanic\(")
CONF_DONE = "IR0_CONFORMANCE_DONE"
# The guest took a selection (--only): its first lines say so.
CONF_FILTERED = "IR0_CONFORMANCE_FILTERED"
FUZZ_DONE = "IR0_FUZZ_DONE"
WL_DONE = "IR0_WORKLOAD_DONE"
FUZZ_LOST = "IR0_FUZZ_HEALTH_LOST"
FUZZ_SETUP = "IR0_FUZZ_SETUP_BROKEN"
TAIL_LINES = 30


def smp_args(args) -> list[str]:
    """QEMU -smp for --smp N above one CPU."""
    accel = ["-accel", args.accel] if getattr(args, "accel", "") else []
    return accel + (["-smp", str(args.smp)] if args.smp > 1 else [])


def smp_bringup_failed(log: Path, cpus: int) -> bool:
    """With --smp N, every CPU came online and the APs' timers ticked
    (smp-scheduler-design.md S2); the cases alone cannot tell N."""
    if cpus <= 1:
        return False
    text = safety.read_log_text(log)
    for want in (f"Brought up {cpus} CPUs", "SMP_IPI_OK", "SMP_AP_TIMER_OK"):
        if want not in text:
            print(f"ir0-conformance: --smp {cpus}: {want!r} not in {log}",
                  file=sys.stderr)
            return True
    return False


# A kernel line (a klog record or a KTM protocol line) with a record inside.
KLOG_RECORD_MID_LINE = re.compile(r"^(\[#\d{6}\] |KTM\|).*?.\[#\d{6}\] ")


def klog_records_split(log: Path) -> bool:
    """Each kernel line is written whole: a record that starts inside a
    record or a KTM line was logged by an interrupt or another CPU in the
    middle of it. Userspace tty output may interleave with records, as on
    Linux, so a record after a partial user line is not a split."""
    for line in safety.iter_log_lines(log):
        if KLOG_RECORD_MID_LINE.search(line):
            print(f"ir0-conformance: klog record split in {log}: {line.strip()[:120]}",
                  file=sys.stderr)
            return True
    return False


def run_cmd(argv: list[str], timeout: int) -> int:
    return subprocess.run(argv, cwd=str(ROOT), check=False, timeout=timeout).returncode


# --- guest images ----------------------------------------------------------


def ext2_disk(out: Path) -> bool:
    """An empty 4 MiB ext2 scratch disk for the ext2 cases, if mke2fs exists."""
    mke2fs = shutil.which("mke2fs") or shutil.which("/sbin/mke2fs") or \
        shutil.which("/usr/sbin/mke2fs")
    if not mke2fs:
        return False
    with out.open("wb") as fp:
        fp.truncate(4 * 1024 * 1024)
    res = subprocess.run([mke2fs, "-q", "-F", "-t", "ext2", "-b", "1024",
                          str(out)], stdout=subprocess.DEVNULL,
                         stderr=subprocess.DEVNULL, timeout=60, check=False)
    return res.returncode == 0


def fat16_disk(out: Path) -> bool:
    """An empty 16 MiB FAT16 scratch disk for the FAT cases, if mkfs.fat exists."""
    mkfs = shutil.which("mkfs.fat") or shutil.which("/sbin/mkfs.fat") or \
        shutil.which("/usr/sbin/mkfs.fat")
    if not mkfs:
        return False
    with out.open("wb") as fp:
        fp.truncate(16 * 1024 * 1024)
    res = subprocess.run([mkfs, "-F", "16", str(out)], stdout=subprocess.DEVNULL,
                         stderr=subprocess.DEVNULL, timeout=60, check=False)
    return res.returncode == 0


def swap_disk(out: Path) -> Path:
    """A blank 128 MiB disk for the swap pressure case (sparse on the host)."""
    with out.open("wb") as fp:
        fp.truncate(128 * 1024 * 1024)
    return out


def port_disk(out: Path) -> Path:
    """8 MiB whose first partition is vda1: same (major, minor) as vport0p1.

    virtio-blk and virtio-serial both take dynamic major 254, and the first
    disk's partitions start at minor 1. The swap disk stays blank and second,
    so the pressure case still finds it.
    """
    data = bytearray(8 * 1024 * 1024)
    data[450] = 0x83
    data[454:458] = (2048).to_bytes(4, "little")
    data[458:462] = (len(data) // 512 - 2048).to_bytes(4, "little")
    data[510:512] = b"\x55\xaa"
    out.write_bytes(data)
    return out


KSFT_LIST = ROOT / "tests" / "selftests" / "suite.txt"
HEART_README = ROOT / "README.md"


def root_disk(init: Path, out: Path, ltp_dir: Path | None,
              fs: str | None = None, ksft_dir: Path | None = None,
              only: Path | None = None) -> int:
    with out.open("wb") as fp:
        fp.truncate(64 * 1024 * 1024)
    inject = [sys.executable, str(ROOT / "scripts" / "rootfs" / "image.py")]
    if run_cmd([*inject, "--format-large", *(["--fs", fs] if fs else []),
                str(out)], 60) != 0:
        return 1
    if run_cmd([*inject, str(out), str(init), "sbin/init"], 60) != 0:
        return 1
    # /heart/dennis is the disk's, under the /heart of the kernel.
    if run_cmd([*inject, str(out), str(HEART_README), "heart/dennis/README"], 60) != 0:
        return 1
    if only is not None and run_cmd([*inject, str(out), str(only), "conf-only"], 60) != 0:
        return 1
    if ksft_dir is not None and ksft_disk(inject, out, ksft_dir) != 0:
        return 1
    if ltp_dir is None:
        return 0
    manifest = ltp_dir / "manifest"
    if run_cmd([*inject, str(out), str(manifest), "ltp/manifest"], 60) != 0:
        return 1
    for name in read_manifest(manifest):
        binary = ltp_dir / "bin" / name
        if run_cmd([*inject, "--mode", "755", str(out), str(binary), f"ltp/bin/{name}"], 60) != 0:
            return 1
    return 0


def ksft_names() -> list[str]:
    """The kselftests of tests/selftests/suite.txt."""
    names = [line.split("#", 1)[0].strip()
             for line in safety.iter_log_lines(KSFT_LIST, max_bytes=64 * 1024)]
    return [n for n in names if n]


def ksft_disk(inject: list[str], out: Path, ksft_dir: Path) -> int:
    """/ksft/manifest and /ksft/bin: the kselftests of suite.txt, built in
    ksft_dir, that the runner runs after LTP."""
    names = ksft_names()
    manifest = out.with_suffix(".ksft")
    manifest.write_text("".join(f"{n}\n" for n in names))
    try:
        if run_cmd([*inject, str(out), str(manifest), "ksft/manifest"], 60) != 0:
            return 1
        for name in names:
            binary = ksft_dir / name
            if not binary.is_file():
                raise SystemExit(f"ir0-conformance: missing kselftest {binary}")
            if run_cmd([*inject, "--mode", "755", str(out), str(binary),
                        f"ksft/bin/{name}"], 60) != 0:
                return 1
    finally:
        manifest.unlink(missing_ok=True)
    return 0


def read_manifest(path: Path) -> list[str]:
    names = []
    for line in safety.iter_log_lines(path, max_bytes=1024 * 1024):
        name = line.split("#", 1)[0].strip()
        if not name:
            continue
        if "/" in name or name.startswith(".") or len(name) > 14:
            raise SystemExit(f"ir0-conformance: bad LTP case name {name!r} in {path}")
        names.append(name)
    return names


def boot_hosted(args: argparse.Namespace, binary: Path, smoke: list[str],
                done: str, tmpdir: str | None) -> int:
    """The suite as init of IR0 hosted; its disks are vda (root), vdb and vdc."""
    ir0 = Path(args.hosted_ir0) if args.hosted_ir0 else ROOT / "build" / "hosted" / "ir0"
    if not ir0.is_file():
        raise SystemExit(f"ir0-conformance: missing {ir0} (make hosted)")
    fd, name = tempfile.mkstemp(prefix="ir0-conf-hosted.", suffix=".img", dir=tmpdir)
    os.close(fd)
    disk = Path(name)
    scratch = disk.with_suffix(".ext2")
    fat = disk.with_suffix(".fat16")
    try:
        ltp = Path(args.ltp_dir) if args.ltp_dir else None
        ksft = Path(args.ksft_dir) if args.ksft_dir else None
        if root_disk(binary, disk, ltp, args.root_fs, ksft, args.only_file) != 0:
            return 1
        argv = [*smoke, "--done", done, "--", str(ir0), "mem=512M",
                f"smp={args.smp}", f"disk={disk}"]
        # vdb and vdc: the ext2 and FAT16 scratch disks, as on arm64.
        for made, image in ((ext2_disk(scratch), scratch),
                            (fat16_disk(fat), fat)):
            if made:
                argv.append(f"disk={image}")
        argv += ["root=/dev/vda", TEST_CARD]
        return run_cmd(argv, args.timeout + 30)
    finally:
        disk.unlink(missing_ok=True)
        scratch.unlink(missing_ok=True)
        fat.unlink(missing_ok=True)


def x64_root_drive(bus: str, disk: Path, opts: str) -> list[str]:
    """QEMU arguments attaching the x86 root disk on the given bus."""
    if bus == "nvme":
        return ["-drive", f"file={disk},format=raw,if=none,id=root{opts}",
                "-device", "nvme,drive=root,serial=ir0root"]
    if bus == "sata":
        return ["-device", "ahci,id=sata",
                "-drive", f"file={disk},format=raw,if=none,id=root{opts}",
                "-device", "ide-hd,drive=root,bus=sata.0"]
    return ["-drive", f"file={disk},format=raw,if=ide,index=0{opts}"]


# One card of each PCI kind with a driver. vectors=0: no MSI-X, as QEMU's -nic
# makes it, so it interrupts on a line that it shares with others.
X64_NICS = ("rtl8139", "e1000", "e1000e",
            "virtio-net-pci,disable-legacy=on,vectors=0")


def x64_nic_args() -> list[str]:
    """X64_NICS, each on a closed user network where 10.0.2.100 port 7
    echoes: whichever is eth0 talks."""
    argv = []
    for i, nic in enumerate(X64_NICS):
        argv += ["-netdev", f"user,id=conf{i},restrict=on,"
                 "guestfwd=tcp:10.0.2.100:7-cmd:cat",
                 "-device", f"{nic},netdev=conf{i}"]
    return argv


def vport_args(ports: Path, device: str) -> list[str]:
    """A virtio-serial device for the virtio_port cases: ports 1 and 2 are
    the two ends of one host socket, nobody is connected to port 3's. Port 4
    is a viewer of the virtio-gpu "gpu0" over QEMU's VNC server, for the
    case that resizes its window; the server is up after the ports, hence
    reconnect."""
    pair, alone, vnc = ports / "pair", ports / "alone", ports / "vnc"
    argv = ["-device", f"{device},id=vports",
            "-chardev", f"socket,id=vport1,path={pair},server=on,wait=off",
            "-chardev", f"socket,id=vport2,path={pair}",
            "-chardev", f"socket,id=vport3,path={alone},server=on,wait=off",
            "-chardev", f"socket,id=vport4,path={vnc},reconnect=1",
            "-vnc", f"unix:{vnc},display=gpu0"]
    for nr in (1, 2, 3, 4):
        argv += ["-device", f"virtserialport,bus=vports.0,nr={nr},"
                 f"chardev=vport{nr},name=org.ir0.conf.{nr}"]
    return argv


def boot(args: argparse.Namespace, done: str, fail_tags: list[str]) -> int:
    binary = Path(args.binary).resolve()
    log = Path(args.log)
    if not binary.is_file():
        raise SystemExit(f"ir0-conformance: missing {binary} (build it first)")
    log.parent.mkdir(parents=True, exist_ok=True)
    if log.exists():
        log.unlink()
    smoke = [str(ROOT / "tests" / "tools" / "smoke_qemu_run.sh"), "--log", str(log),
             "--timeout", str(args.timeout), "--stale-sec", str(args.stale_sec),
             "--mem", "256M"]
    for tag in fail_tags:
        smoke += ["--fail-regex", tag]
    tmpdir = os.environ.get("TMPDIR") or None
    if args.platform == "hosted":
        return boot_hosted(args, binary, smoke, done, tmpdir)
    if args.arch == "x86_64":
        # The ISO variant's GRUB config names the root disk (root=).
        variant = X64_ROOT_ISO[args.root_bus]
        if args.mode == "conformance" and args.root_bus == "ide":
            variant = "conformance"
        iso = ROOT / f"kernel-x64-{variant}.iso"
        if not iso.exists():
            raise SystemExit(f"ir0-conformance: missing {iso.name} (make {iso.name})")
        fd, name = tempfile.mkstemp(prefix="ir0-conf-x86.", suffix=".img", dir=tmpdir)
        os.close(fd)
        disk = Path(name)
        scratch = disk.with_suffix(".ext2")
        fat = disk.with_suffix(".fat16")
        swap = disk.with_suffix(".swap")
        port = disk.with_suffix(".port")
        share = Path(tempfile.mkdtemp(prefix="ir0-conf-9p.", dir=tmpdir))
        # Not in tmpdir: a socket path has 107 bytes at most.
        ports = safety.make_socket_dir("ir0-vport.")
        try:
            ltp = Path(args.ltp_dir) if args.ltp_dir else None
            ksft = Path(args.ksft_dir) if args.ksft_dir else None
            if root_disk(binary, disk, ltp, args.root_fs, ksft, args.only_file) != 0:
                return 1
            argv = [*smoke, "--done", done, "--",
                    "qemu-system-x86_64", "-cdrom", str(iso),
                    *x64_root_drive(args.root_bus, disk, args.drive_opts),
                    "-serial", "stdio",
                    "-display", "egl-headless" if getattr(args, "gpu_3d", False)
                    else "none",
                    "-no-reboot",
                    *x64_nic_args(),
                    *smp_args(args),
                    *(["-cpu", args.cpu] if args.cpu else [])]
            # Second IDE disk (hdb): ext2 scratch for the ext2 cases.
            if ext2_disk(scratch):
                argv += ["-drive", f"file={scratch},format=raw,if=ide,index=1"]
            # IDE slot 3 (2 is the CD-ROM): FAT16 scratch for the FAT cases.
            if fat16_disk(fat):
                argv += ["-drive", f"file={fat},format=raw,if=ide,index=3"]
            # An empty host directory over virtio-9p for the 9p cases.
            argv += ["-fsdev", f"local,id=conf9p,path={share},security_model=none",
                     "-device", "virtio-9p-pci,fsdev=conf9p,mount_tag=conf9p,"
                     "disable-legacy=on"]
            # A GPU for the DRM cases, a tablet for the absolute pointer one.
            # --gpu-3d: virtio-vga-gl offers VIRTIO_GPU_F_VIRGL; 2D stays
            # virtio-gpu-pci so the rest of the suite is unchanged.
            gpu = ("virtio-vga-gl,id=gpu0" if getattr(args, "gpu_3d", False)
                   else "virtio-gpu-pci,id=gpu0")
            argv += ["-device", gpu,
                     "-device", "virtio-tablet-pci,disable-legacy=on"]
            # First virtio disk: a partition whose numbers are also vport0p1's.
            # Then the blank swap disk, which the pressure case looks for.
            argv += ["-drive", f"file={port_disk(port)},format=raw,if=none,id=port",
                     "-device", "virtio-blk-pci,drive=port,disable-legacy=on"]
            argv += ["-drive", f"file={swap_disk(swap)},format=raw,if=none,id=swap",
                     "-device", "virtio-blk-pci,drive=swap,disable-legacy=on,vectors=0"]
            argv += vport_args(ports, "virtio-serial-pci,disable-legacy=on")
            return run_cmd(argv, args.timeout + 30)
        finally:
            disk.unlink(missing_ok=True)
            # IR0_CONF_EXT2_KEEP=<file>: keep the ext2 scratch for e2fsck.
            keep = os.environ.get("IR0_CONF_EXT2_KEEP")
            if keep and scratch.exists():
                shutil.copyfile(scratch, keep)
            scratch.unlink(missing_ok=True)
            fat.unlink(missing_ok=True)
            swap.unlink(missing_ok=True)
            port.unlink(missing_ok=True)
            shutil.rmtree(share, ignore_errors=True)
            shutil.rmtree(ports, ignore_errors=True)
    product = ROOT / "kernel-arm64-product.img"
    if not product.is_file():
        product = ROOT / "kernel-arm64-product.bin"
    if not product.is_file():
        raise SystemExit("ir0-conformance: missing kernel-arm64-product.bin "
                         "(make kernel-arm64-product.bin)")
    fd, name = tempfile.mkstemp(prefix="ir0-conf-arm64.", suffix=".img", dir=tmpdir)
    os.close(fd)
    disk = Path(name)
    scratch = disk.with_suffix(".ext2")
    fat = disk.with_suffix(".fat16")
    swap = disk.with_suffix(".swap")
    share = Path(tempfile.mkdtemp(prefix="ir0-conf-9p.", dir=tmpdir))
    ports = safety.make_socket_dir("ir0-vport.")
    try:
        ltp = Path(args.ltp_dir) if args.ltp_dir else None
        ksft = Path(args.ksft_dir) if args.ksft_dir else None
        if root_disk(binary, disk, ltp, args.root_fs, ksft, args.only_file) != 0:
            return 1
        # The ELF (not the flat .img) resolves the stall dump addresses.
        symbols = ROOT / "kernel-arm64-product.bin"
        if symbols.is_file():
            smoke += ["--symbols", str(symbols)]
        argv = [*smoke, "--expected-panic", "--success-mode", "all",
                "--done", "INIT_EXEC_LOADED_OK", "--done", done, "--",
                "qemu-system-aarch64", "-M", "virt,gic-version=2",
                "-cpu", "cortex-a57", "-global", "virtio-mmio.force-legacy=false",
                "-kernel", str(product), "-append", f"root=/dev/vda {TEST_CARD}",
                "-nographic", "-serial", "mon:stdio",
                "-drive", f"file={disk},format=raw,if=none,id=conf{args.drive_opts}",
                "-device", f"virtio-blk-device,drive=conf,bus={VIRTIO_BUS[0]}",
                "-display", "none", "-no-reboot", *smp_args(args)]
        # vdb and vdc: the ext2 and FAT16 scratch disks.
        for bus, made, image in ((VIRTIO_BUS[1], ext2_disk(scratch), scratch),
                                 (VIRTIO_BUS[2], fat16_disk(fat), fat)):
            if made:
                argv += ["-drive", f"file={image},format=raw,if=none,id={bus}",
                         "-device", f"virtio-blk-device,drive={bus},bus={bus}"]
        # The 9p share and a GPU, after the disks so they keep vda..vdc.
        argv += ["-fsdev", f"local,id=conf9p,path={share},security_model=none",
                 "-device", f"virtio-9p-device,fsdev=conf9p,mount_tag=conf9p,bus={VIRTIO_BUS[3]}",
                 "-device", f"virtio-gpu-device,id=gpu0,bus={VIRTIO_BUS[4]}"]
        # A blank disk for the swap pressure case, after the rest.
        argv += ["-drive", f"file={swap_disk(swap)},format=raw,if=none,id=swap",
                 "-device", f"virtio-blk-device,drive=swap,bus={VIRTIO_BUS[5]}"]
        # A virtio-net NIC on a closed user network: 10.0.2.100 port 7 echoes.
        argv += ["-netdev", "user,id=conf,restrict=on,"
                 "guestfwd=tcp:10.0.2.100:7-cmd:cat",
                 "-device", f"virtio-net-device,netdev=conf,bus={VIRTIO_BUS[6]}"]
        # A tablet for the absolute pointer case.
        argv += ["-device", f"virtio-tablet-device,bus={VIRTIO_BUS[7]}"]
        argv += vport_args(ports, f"virtio-serial-device,bus={VIRTIO_BUS[8]}")
        return run_cmd(argv, args.timeout + 30)
    finally:
        disk.unlink(missing_ok=True)
        scratch.unlink(missing_ok=True)
        fat.unlink(missing_ok=True)
        swap.unlink(missing_ok=True)
        shutil.rmtree(share, ignore_errors=True)
        shutil.rmtree(ports, ignore_errors=True)


# --- judging ---------------------------------------------------------------


def parse_conformance(log: Path) -> dict:
    planned = None
    cases: dict[str, dict] = {}
    order: list[str] = []
    panic: list[str] = []
    post_done: list[str] = []
    tail: list[str] = []
    done = False
    summary = ""
    for raw in safety.iter_log_lines(log):
        line = raw.strip()
        tail.append(line)
        if len(tail) > TAIL_LINES:
            tail.pop(0)
        # After the done tag the verdict is in; a later panic (for example
        # when PID 1 exits) is reported but does not change it.
        if PANIC_RE.search(line) and len(panic) < 5:
            (post_done if done else panic).append(line)
        if line == CONF_DONE:
            done = True
            continue
        # The next guest of a sharded run: its panics count again.
        if line == "KTAP version 1":
            done = False
            continue
        if line.startswith("# IR0_CONFORMANCE_SUMMARY"):
            summary = line[2:]
            continue
        m = PLAN_RE.match(line)
        if m and planned is None:
            planned = int(m.group(1))
            continue
        m = MS_RE.match(line)
        if m and order:
            cases[order[-1]]["ms"] = int(m.group(1))
            continue
        m = RESULT_RE.match(line)
        if not m:
            continue
        ok, _num, name, directive, detail = m.groups()
        if directive == "SKIP TCONF":
            status = "TCONF"
        elif directive == "ERROR BROK":
            status = "BROK"
        else:
            status = "PASS" if ok == "ok" else "FAIL"
        if name not in cases:
            order.append(name)
        cases[name] = {"status": status, "detail": (detail or "").strip()}
    return {"planned": planned, "cases": cases, "order": order, "done": done,
            "panic": panic, "panic_after_done": post_done, "tail": tail,
            "summary": summary}


def read_baseline(path: Path | None, cpus: int = 1) -> dict[str, str]:
    """Lines: '<case> <STATUS> [1cpu] [# why]'. Unlisted cases are expected to
    PASS, and so is one marked 1cpu when the guest has more CPUs."""
    expected: dict[str, str] = {}
    if path is None or not path.is_file():
        return expected
    for line in safety.iter_log_lines(path, max_bytes=1024 * 1024):
        body = line.split("#", 1)[0].split()
        if not body:
            continue
        if (len(body) not in (2, 3) or body[1] not in STATUSES or
                body[2:] not in ([], ["1cpu"])):
            raise SystemExit(f"ir0-conformance: bad baseline line {line!r} in {path}")
        if body[2:] and cpus > 1:
            continue
        expected[body[0]] = body[1]
    return expected


DEFAULT_CASES = ROOT / "tests" / "conformance" / "suite.h"
# Where a case list's #include "x.h" lines are found (the runner's -I).
CASE_DIRS = (ROOT / "tests" / "conformance", ROOT / "tests" / "selftests" / "kernel")


def known_cases(cases_h: Path = DEFAULT_CASES) -> list[str]:
    names = []
    for line in safety.iter_log_lines(cases_h, max_bytes=1024 * 1024):
        m = re.match(r"^CONF_CASE\(([a-z0-9_]+)\)", line)
        if m:
            names.append(m.group(1))
            continue
        m = re.match(r'^#include "([a-z0-9_]+\.h)"', line)
        if m:
            found = [d / m.group(1) for d in CASE_DIRS if (d / m.group(1)).is_file()]
            if not found:
                raise SystemExit(f"ir0-conformance: {cases_h} includes a missing {m.group(1)}")
            names += known_cases(found[0])
    return names


def select_cases(patterns: str, cases_h: Path, ltp_dir: Path | None) -> list[str]:
    """The cases of a filtered run: every known name (conformance cases,
    ksft_<suite.txt>, ltp_<manifest>) one of the comma-separated shell
    patterns matches. None matching is an error, never an empty run."""
    names = known_cases(cases_h) + [f"ksft_{n}" for n in ksft_names()]
    if ltp_dir is not None and (ltp_dir / "manifest").is_file():
        names += [f"ltp_{n}" for n in read_manifest(ltp_dir / "manifest")]
    pats = [p.strip() for p in patterns.split(",") if p.strip()]
    chosen = [n for n in names if any(fnmatch.fnmatchcase(n, p) for p in pats)]
    if not chosen:
        raise SystemExit(f"ir0-conformance: --only {patterns!r} names no case")
    return chosen


def judge_conformance(log: Path, baseline: Path | None, arch: str,
                      summary_path: Path | None, strict: bool,
                      cases_h: Path = DEFAULT_CASES, cpus: int = 1,
                      only: list[str] | None = None, timing: str = "all") -> int:
    parsed = parse_conformance(log)
    expected = read_baseline(baseline, cpus)
    cases = parsed["cases"]
    # A filtered run answers for its selection only, and says so (@timing: a half
    # of the gate, not a selection by hand).
    ignored = [n for n in parsed["order"] if only is not None and n not in only]
    unmarked = only is not None and not log_says(log, CONF_FILTERED)
    wanted = only if only is not None else known_cases(cases_h)
    # Cases the guest never reported (it died or hung) are BROK.
    for name in wanted:
        if name not in cases:
            why = "guest stopped before this case"
            if parsed["panic"]:
                why += " (kernel panic)"
            cases[name] = {"status": "BROK", "detail": why}
            parsed["order"].append(name)
    totals = {s: 0 for s in STATUSES}
    regressions = []
    fixed = []
    changed = []
    for name in parsed["order"]:
        got = cases[name]["status"]
        want = expected.get(name, "PASS")
        cases[name]["expected"] = want
        totals[got] += 1
        if got == want:
            continue
        if got == "PASS":
            fixed.append(name)
        elif want == "PASS" or got == "BROK":
            regressions.append(name)
        else:
            changed.append(name)
    # A baseline line is stale when its case exists nowhere: a run of a subset
    # (--cases) leaves the others out without making them stale.
    universe = set(cases) | set(known_cases()) | {f"ksft_{n}" for n in ksft_names()}
    stale = sorted(n for n in expected if n not in universe)
    result = {
        "arch": arch,
        "log": str(log),
        "baseline": str(baseline) if baseline else None,
        "guest_done": parsed["done"],
        "kernel_panic": parsed["panic"],
        "panic_after_done": parsed["panic_after_done"],
        "totals": totals,
        "regressions": regressions,
        "fixed": fixed,
        "changed": changed,
        "stale_baseline": stale,
        "filtered": only,
        "cases": cases,
    }
    if summary_path:
        summary_path.parent.mkdir(parents=True, exist_ok=True)
        summary_path.write_text(json.dumps(result, indent=2, sort_keys=True) + "\n")
    print(f"ir0-conformance[{arch}]: pass={totals['PASS']} fail={totals['FAIL']} "
          f"tconf={totals['TCONF']} brok={totals['BROK']} "
          f"(known non-pass in baseline: {len(expected)})")
    slow = sorted((c.get("ms", 0), n) for n, c in cases.items())[-8:]
    total_ms = sum(c.get("ms", 0) for c in cases.values())
    print(f"  cases took {total_ms / 1000:.0f} s; slowest: " +
          ", ".join(f"{n} {ms / 1000:.1f}s" for ms, n in reversed(slow) if ms))
    for name in regressions:
        print(f"  REGRESSION {name}: {cases[name]['status']} "
              f"(baseline {cases[name]['expected']}) {cases[name]['detail']}")
    for name in changed:
        print(f"  CHANGED {name}: {cases[name]['status']} (baseline {cases[name]['expected']})")
    for name in fixed:
        print(f"  FIXED {name}: now PASS; drop it from {baseline}")
    for name in stale:
        print(f"  STALE baseline entry {name}: no such case")
    if not parsed["done"]:
        print("ir0-conformance: guest never printed " + CONF_DONE, file=sys.stderr)
        for line in parsed["panic"]:
            print(f"  panic: {line}", file=sys.stderr)
        for line in parsed["tail"][-10:]:
            print(f"  tail: {line}", file=sys.stderr)
    for name in ignored:
        print(f"  OUTSIDE FILTER {name}: the guest ran a case it was not given")
    if unmarked:
        print("ir0-conformance: the guest did not take the filter", file=sys.stderr)
    if timing != "all":
        print(f"ir0-conformance: timing cases: {timing} ({len(only)} cases)")
    elif only is not None:
        print(f"ir0-conformance: FILTERED run, {len(only)} of {len(known_cases(cases_h))} "
              "cases: not a gate result")
    if summary_path:
        print(f"ir0-conformance: summary {summary_path}")
    bad = bool(regressions or stale or not parsed["done"] or ignored or unmarked)
    if strict and (fixed or changed):
        bad = True
    if lock_order_reported(log):
        bad = True
    return 1 if bad else 0


TIMING_CASES = ROOT / "tests" / "conformance" / "timing-cases.txt"


def read_timing_cases() -> set[str]:
    """Cases that measure time against a bound: one name per line, '#' starts
    a comment."""
    if not TIMING_CASES.is_file():
        return set()
    names = set()
    for line in TIMING_CASES.read_text().splitlines():
        body = line.split("#", 1)[0].strip()
        if body:
            names.add(body)
    return names


def split_timing_cases(names: list[str], which: str) -> list[str]:
    """What of @names is left with --timing @which."""
    timing = read_timing_cases()
    unknown = sorted(timing - set(names))
    if unknown:
        raise SystemExit(f"ir0-conformance: {TIMING_CASES.name}: no such case: "
                         f"{', '.join(unknown)}")
    return [n for n in names if (n in timing) == (which == "only")]


def retry_timing_cases(args, log: Path, baseline: Path | None,
                       summary: Path) -> int:
    """A full run whose only regressions are timing cases that FAILed (a bound
    missed while the host was busy) runs those cases once more, alone on a
    fresh guest. They pass the run only if they pass there; anything else
    (a BROK, another case, a stale baseline, a lock-order report) stands."""
    result = json.loads(summary.read_text())
    regressions = result["regressions"]
    timing = read_timing_cases()
    if (not regressions or result["stale_baseline"] or not result["guest_done"]
            or (args.strict and (result["fixed"] or result["changed"]))
            or lock_order_reported(log)
            or any(n not in timing or result["cases"][n]["status"] != "FAIL"
                   for n in regressions)):
        return 1
    print(f"ir0-conformance: timing cases missed their bound in the full run, "
          f"once more alone: {', '.join(regressions)}")
    fd, name = tempfile.mkstemp(prefix="ir0-conf-retry.", dir=os.environ.get("TMPDIR"))
    with os.fdopen(fd, "w") as fp:
        fp.write("".join(f"{n}\n" for n in regressions))
    retry_log = log.with_name(log.stem + ".retry" + log.suffix)
    saved = (args.log, args.only_file)
    args.log, args.only_file = str(retry_log), Path(name)
    try:
        rc = boot(args, CONF_DONE, [DUP_DEVICE_ID])
    finally:
        args.log, args.only_file = saved
        os.unlink(name)
    if rc != 0 or not retry_log.is_file():
        return 1
    rc = judge_conformance(retry_log, baseline, args.arch, None, args.strict,
                           Path(args.cases), args.smp, regressions)
    if rc == 0:
        result["retried_timing"] = regressions
        summary.write_text(json.dumps(result, indent=2, sort_keys=True) + "\n")
        print(f"ir0-conformance[{args.arch}]: PASS after the timing retry "
              f"({', '.join(regressions)} passed alone)")
    return rc


def log_says(log: Path, marker: str) -> bool:
    """Does a line of the guest log hold @marker?"""
    return any(marker in line for line in safety.iter_log_lines(log))


def lock_order_reported(log: Path) -> bool:
    """The checker reports once and the kernel runs on: the cases can all
    pass, so the report alone fails the run."""
    for raw in safety.iter_log_lines(log):
        if safety.LOCK_ORDER_REPORT_RE.search(raw):
            print(f"ir0-conformance: lock order report: {raw.strip()}",
                  file=sys.stderr)
            return True
    return False


def judge_fuzz(log: Path, arch: str, summary_path: Path | None) -> int:
    done = False
    lost = ""
    panic: list[str] = []
    summary = ""
    oracles: list[str] = []
    crashes: list[str] = []
    last_batch = ""
    tail: list[str] = []
    for raw in safety.iter_log_lines(log):
        line = raw.strip()
        tail.append(line)
        if len(tail) > TAIL_LINES:
            tail.pop(0)
        if line == FUZZ_DONE:
            done = True
        elif line.startswith(FUZZ_LOST) or line.startswith(FUZZ_SETUP):
            lost = line
        elif line.startswith("# IR0_FUZZ_SUMMARY"):
            summary = line[2:]
        elif line.startswith("# oracle") and len(oracles) < 50:
            oracles.append(line[2:])
        elif line.startswith("# batch "):
            last_batch = line[2:]
            if ("child=signal" in line or "child=hung" in line) and len(crashes) < 50:
                crashes.append(line[2:])
        if PANIC_RE.search(line) and len(panic) < 5 and not done:
            panic.append(line)
    healthy = done and not lost and not panic and not lock_order_reported(log)
    result = {"arch": arch, "log": str(log), "healthy": healthy, "done": done,
              "health_lost": lost, "kernel_panic": panic, "summary": summary,
              "last_batch": last_batch, "oracle_findings": oracles,
              "child_crashes": crashes}
    if summary_path:
        summary_path.parent.mkdir(parents=True, exist_ok=True)
        summary_path.write_text(json.dumps(result, indent=2, sort_keys=True) + "\n")
    print(f"ir0-fuzz[{arch}]: {'HEALTHY' if healthy else 'KERNEL UNHEALTHY'} {summary}")
    for line in oracles:
        print(f"  ORACLE {line}")
    if not healthy:
        print(f"  last batch: {last_batch or '(none)'}", file=sys.stderr)
        if lost:
            print(f"  {lost}", file=sys.stderr)
        for line in panic:
            print(f"  panic: {line}", file=sys.stderr)
        for line in tail[-12:]:
            print(f"  tail: {line}", file=sys.stderr)
        print("  replay one batch: make ir0-fuzz-<isa> SEED=<n> COUNT=<n> "
              "BATCH=<b> TRACE=1", file=sys.stderr)
    return 0 if healthy and not oracles else 1


def judge_workload(log: Path, arch: str, summary_path: Path | None) -> int:
    """The workload's verdict line, its metrics, and no panic before it."""
    verdict = ""
    metrics: list[str] = []
    findings: list[str] = []
    panic: list[str] = []
    tail: list[str] = []
    for raw in safety.iter_log_lines(log):
        line = raw.strip()
        tail.append(line)
        if len(tail) > TAIL_LINES:
            tail.pop(0)
        if line.startswith(WL_DONE):
            verdict = line
        elif line.startswith(("# IR0_WORKLOAD", "# setup ", "# metrics ", "# spike=")):
            metrics.append(line[2:])
        elif line.startswith("# verify") and len(findings) < 50:
            findings.append(line[2:])
        if PANIC_RE.search(line) and len(panic) < 5 and not verdict:
            panic.append(line)
    passed = verdict.endswith("result=PASS") and not panic \
        and not lock_order_reported(log)
    if summary_path:
        summary_path.parent.mkdir(parents=True, exist_ok=True)
        summary_path.write_text(json.dumps(
            {"arch": arch, "log": str(log), "passed": passed, "verdict": verdict,
             "metrics": metrics, "findings": findings, "kernel_panic": panic},
            indent=2, sort_keys=True) + "\n")
    print(f"ir0-workload[{arch}]: {'PASS' if passed else 'FAIL'} {verdict}")
    for line in metrics:
        print(f"  {line}")
    if not passed:
        for line in findings + panic:
            print(f"  {line}", file=sys.stderr)
        for line in tail[-12:]:
            print(f"  tail: {line}", file=sys.stderr)
    return 0 if passed else 1


# --- LTP -------------------------------------------------------------------


def ltp_build(args: argparse.Namespace) -> int:
    """Copy LTP_SRC to a private tree, build lib + the listed cases statically."""
    src = Path(args.ltp_src).resolve()
    if not (src / "lib" / "tst_test.c").is_file():
        raise SystemExit(f"ir0-conformance: {src} is not an LTP checkout (lib/tst_test.c)")
    out = Path(args.out).resolve()
    names = []
    for line in safety.iter_log_lines(Path(args.cases), max_bytes=1024 * 1024):
        body = line.split("#", 1)[0].split()
        if body:
            names.append((body[0], body[1]))
    work = Path(tempfile.mkdtemp(prefix="ir0-ltp-build.", dir=os.environ.get("TMPDIR") or None))
    try:
        tree = work / "ltp"
        shutil.copytree(src, tree, symlinks=True, ignore=shutil.ignore_patterns(".git"))
        env = dict(os.environ, CC=args.cc, CFLAGS="-static -O2", LDFLAGS="-static",
                   LC_ALL="C")
        steps = []
        if not (tree / "configure").is_file():
            steps.append(["make", "autotools"])
        steps.append(["./configure", f"--host={args.host}", "--without-numa",
                      "--without-tirpc"])
        steps.append(["make", "-C", "lib", f"-j{args.jobs}"])
        for _name, rel in names:
            steps.append(["make", "-C", f"testcases/kernel/syscalls/{rel}", f"-j{args.jobs}"])
        for step in steps:
            print("ir0-ltp:", " ".join(step))
            if subprocess.run(step, cwd=str(tree), env=env, check=False,
                              timeout=1800).returncode != 0:
                print(f"ir0-ltp: step failed: {' '.join(step)}", file=sys.stderr)
                return 1
        (out / "bin").mkdir(parents=True, exist_ok=True)
        built = []
        for name, rel in names:
            binary = tree / "testcases" / "kernel" / "syscalls" / rel / name
            if binary.is_file():
                shutil.copy2(binary, out / "bin" / name)
                built.append(name)
            else:
                print(f"ir0-ltp: {name} was not built", file=sys.stderr)
        (out / "manifest").write_text("".join(f"{n}\n" for n in built))
        print(f"ir0-ltp: {len(built)} testcases in {out}")
        return 0
    finally:
        shutil.rmtree(work, ignore_errors=True)


def shard_cases(names: list[str], arch: str, shards: int) -> list[list[str]]:
    """@names split in @shards lists of about the same time, by what each
    case took in a gate (case-ms-<arch>.txt; a case not there counts as
    DEFAULT_CASE_MS), each list in run order."""
    weight: dict[str, int] = {}
    table = ROOT / "tests" / "conformance" / f"case-ms-{arch}.txt"
    if table.is_file():
        for line in table.read_text().splitlines():
            parts = line.split()
            if len(parts) == 2 and not line.startswith("#") and parts[1].isdigit():
                weight[parts[0]] = int(parts[1])
    load = [0] * shards
    owner: dict[str, int] = {}
    # Longest first, each to the least loaded shard.
    for name in sorted(names, key=lambda n: -weight.get(n, DEFAULT_CASE_MS)):
        k = load.index(min(load))
        owner[name] = k
        load[k] += weight.get(name, DEFAULT_CASE_MS)
    return [[n for n in names if owner[n] == k] for k in range(shards)]


def run_shards(args: argparse.Namespace, log: Path,
               names: list[str] | None) -> int:
    """The whole suite, or @names of it, in args.shards guests at once, one
    shard each, its log log.shard<k>; the logs end up one after the other in
    @log."""
    if names is None:
        ltp = Path(args.ltp_dir) if args.ltp_dir else None
        names = select_cases("*", Path(args.cases), ltp)
    jobs = []
    for k, part in enumerate(shard_cases(names, args.arch, args.shards)):
        fd, name = tempfile.mkstemp(prefix="ir0-conf-shard.", dir=os.environ.get("TMPDIR"))
        with os.fdopen(fd, "w") as fp:
            fp.write("".join(f"{n}\n" for n in part))
        sub = argparse.Namespace(**vars(args))
        sub.log = f"{log}.shard{k}"
        sub.only_file = Path(name)
        jobs.append(sub)
    with concurrent.futures.ThreadPoolExecutor(len(jobs)) as pool:
        rcs = list(pool.map(lambda sub: boot(sub, CONF_DONE, [DUP_DEVICE_ID]), jobs))
    with log.open("wb") as out:
        for sub in jobs:
            sub.only_file.unlink(missing_ok=True)
            part = Path(sub.log)
            if part.is_file():
                out.write(part.read_bytes())
    for sub, rc in zip(jobs, rcs):
        if rc != 0:
            print(f"ir0-conformance: QEMU runner rc={rc} log={sub.log}", file=sys.stderr)
        part = Path(sub.log)
        if not part.is_file() or smp_bringup_failed(part, args.smp) or klog_records_split(part):
            return 1
    return max(rcs)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="cmd", required=True)
    for name in ("run", "judge"):
        p = sub.add_parser(name)
        p.add_argument("--arch", choices=("x86_64", "arm64"), required=True)
        p.add_argument("--mode", choices=("conformance", "fuzz", "workload"),
                       required=True)
        p.add_argument("--log", required=True)
        p.add_argument("--baseline")
        p.add_argument("--summary")
        p.add_argument("--cases", default=str(DEFAULT_CASES),
                       help="case list header (CONF_CASE lines)")
        p.add_argument("--strict", action="store_true",
                       help="also fail when a known failure now passes or changes")
        # QEMU CPUs (-smp N): the baseline's 1cpu lines apply only to one.
        p.add_argument("--smp", type=int, default=1)
        # Development runs only: gate_check.sh never passes it.
        p.add_argument("--only", default="",
                       help="comma-separated shell patterns of the cases to run")
        if name == "run":
            p.add_argument("--binary", required=True)
            p.add_argument("--timeout", type=int, default=900)
            p.add_argument("--stale-sec", type=int, default=40)
            p.add_argument("--root-fs",
                           help="filesystem of the root disk "
                                "(default: the one of .config)")
            p.add_argument("--ltp-dir", default="")
            p.add_argument("--ksft-dir", default="",
                           help="build/selftests/<arch>: run tests/selftests/suite.txt too")
            p.add_argument("--drive-opts", default="")
            p.add_argument("--root-bus", choices=tuple(X64_ROOT_ISO), default="ide",
                           help="x86 root disk controller (IDE, NVMe or SATA)")
            # QEMU -accel (kvm for real timing); empty: QEMU's default.
            p.add_argument("--accel", default="")
            # QEMU -cpu model (x86 guests); empty: QEMU's default.
            p.add_argument("--cpu", default="")
            # virtio-vga-gl + egl-headless: VIRTIO_GPU_F_VIRGL for the virgl
            # cases. The default guest keeps the 2D virtio-gpu-pci.
            p.add_argument("--gpu-3d", action="store_true")
            # hosted: IR0 as a program of this machine (build/hosted/ir0)
            # instead of QEMU; x86_64 hosts only, one CPU.
            p.add_argument("--hosted-ir0", default="",
                           help="hosted: the ir0 program (a sanitizer build)")
            p.add_argument("--platform", choices=("qemu", "hosted"),
                           default="qemu")
            # Smoke mode: pass once REGEX is logged, fail on the first
            # 'not ok' case or kernel panic before it; no baseline judging.
            p.add_argument("--done", default="",
                           help="stop at this regex instead of the full run")
            # The whole suite on N guests at once (a run without --only or
            # --done); the verdict is the one of a single run.
            p.add_argument("--shards", type=int, default=1)
            # The cases of timing-cases.txt: with the rest, left out, or alone.
            p.add_argument("--timing", choices=("all", "skip", "only"),
                           default="all")
    p = sub.add_parser("ltp-build")
    p.add_argument("--ltp-src", required=True)
    p.add_argument("--cases", required=True)
    p.add_argument("--out", required=True)
    p.add_argument("--cc", required=True)
    p.add_argument("--host", default="x86_64-linux-musl")
    p.add_argument("--jobs", type=int, default=4)
    args = parser.parse_args()

    if args.cmd == "ltp-build":
        return ltp_build(args)
    log = Path(args.log)
    summary = Path(args.summary) if args.summary else None
    only = None
    args.only_file = None
    timing = getattr(args, "timing", "all")
    if args.only and timing != "all":
        raise SystemExit("ir0-conformance: --only or --timing, not both")
    if args.only or timing != "all":
        ltp = Path(args.ltp_dir) if getattr(args, "ltp_dir", "") else None
        only = select_cases(args.only or "*", Path(args.cases), ltp)
        if timing != "all":
            only = split_timing_cases(only, timing)
            if not getattr(args, "ksft_dir", ""):
                only = [n for n in only if not n.startswith("ksft_")]
        if args.cmd == "run":
            fd, name = tempfile.mkstemp(prefix="ir0-conf-only.", dir=os.environ.get("TMPDIR"))
            with os.fdopen(fd, "w") as fp:
                fp.write("".join(f"{n}\n" for n in only))
            args.only_file = Path(name)
    if args.cmd == "run" and args.done:
        rc = boot(args, args.done, [r"not ok [0-9]", r"KERNEL PANIC"])
        print(f"ir0-conformance: smoke until {args.done!r} rc={rc} log={log}")
        return rc
    if (args.cmd == "run" and args.mode == "conformance" and args.shards > 1 and
            not args.only and timing != "only"):
        rc = run_shards(args, log, only)
        if rc != 0 or not log.is_file():
            return 1
    elif args.cmd == "run":
        if args.mode == "conformance":
            rc = boot(args, CONF_DONE, [DUP_DEVICE_ID])
        elif args.mode == "workload":
            rc = boot(args, WL_DONE, [DUP_DEVICE_ID])
        else:
            rc = boot(args, FUZZ_DONE, [FUZZ_LOST, FUZZ_SETUP, DUP_DEVICE_ID])
        if rc != 0:
            print(f"ir0-conformance: QEMU runner rc={rc} log={log}", file=sys.stderr)
        if not log.is_file():
            return 1
        if smp_bringup_failed(log, args.smp) or klog_records_split(log):
            return 1
    if args.mode == "fuzz":
        return judge_fuzz(log, args.arch, summary)
    if args.mode == "workload":
        return judge_workload(log, args.arch, summary)
    baseline = Path(args.baseline) if args.baseline else None
    rc = judge_conformance(log, baseline, args.arch, summary, args.strict,
                           Path(args.cases), args.smp, only, timing)
    if rc != 0 and args.cmd == "run" and only is None and summary:
        rc = retry_timing_cases(args, log, baseline, summary)
    return rc


if __name__ == "__main__":
    raise SystemExit(main())
