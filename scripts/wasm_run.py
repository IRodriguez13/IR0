#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Boot build/wasm/ir0.wasm in a worker of a headless Chrome.

The console goes to stdout and to --log. The exit status is 0 when --expect
appeared (without it, when the machine turned itself off), 1 when it did not,
and 2 when the browser is missing or the arguments are wrong. The machine is
tests/wasm/, served from here; the page needs JSPI and 64-bit memory.
"""

import argparse
import http.server
import json
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
PAGES = ROOT / "tests" / "wasm"
BROWSERS = ("google-chrome", "google-chrome-stable", "chromium",
            "chromium-browser",
            "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome")
TYPES = {".html": "text/html; charset=utf-8", ".js": "text/javascript"}
MAX_MEM_MIB = 2048
MAX_LOG_BYTES = 64 << 20
# What the end of --expect may need of the text before it.
TAIL_CHARS = 1 << 16


class Machine:
    """What the page has said so far."""

    def __init__(self, expect, fail, log):
        self.expect = re.compile(expect) if expect else None
        self.fail = re.compile(fail) if fail else None
        self.log = log
        self.tail = ""
        self.logged = 0
        self.verdict = None
        self.done = threading.Event()

    def end(self, ok, why):
        if not self.done.is_set():
            self.verdict = (ok, why)
            self.done.set()

    def event(self, event):
        if self.done.is_set():
            return
        if "console" in event:
            text = event["console"]
            self.logged += len(text)
            if self.logged > MAX_LOG_BYTES:
                self.end(False, "the console said more than 64 MiB")
                return
            sys.stdout.write(text)
            sys.stdout.flush()
            if self.log:
                self.log.write(text)
            self.tail = (self.tail + text)[-TAIL_CHARS:]
            if self.fail and self.fail.search(self.tail):
                self.end(False, f"found /{self.fail.pattern}/")
            if self.expect and self.expect.search(self.tail):
                self.end(True, f"found /{self.expect.pattern}/")
        elif "exit" in event:
            self.end(event["exit"] == 0 and not self.expect,
                     f"the machine stopped with status {event['exit']}")
        else:
            self.end(False, event.get("error", "unknown event"))


def handler(machine, files, config):
    class Handler(http.server.BaseHTTPRequestHandler):
        def reply(self, body, kind):
            self.send_response(200)
            # Shared memory asks for an isolated page.
            self.send_header("Cross-Origin-Opener-Policy", "same-origin")
            self.send_header("Cross-Origin-Embedder-Policy", "require-corp")
            self.send_header("Cache-Control", "no-store")
            self.send_header("Content-Type", kind)
            self.send_header("Content-Length", str(body[1]))
            self.end_headers()
            shutil.copyfileobj(body[0], self.wfile)

        def do_GET(self):
            name = self.path.lstrip("/") or "index.html"
            if name == "config":
                with tempfile.TemporaryFile() as f:
                    f.write(json.dumps(config).encode())
                    size = f.tell()
                    f.seek(0)
                    self.reply((f, size), "application/json")
                return
            path = files.get(name)
            if path is None:
                self.send_error(404)
                return
            with open(path, "rb") as f:
                kind = ("application/wasm" if name == "kernel.wasm" else
                        TYPES.get(path.suffix, "application/octet-stream"))
                self.reply((f, path.stat().st_size), kind)

        def do_POST(self):
            size = int(self.headers.get("Content-Length", 0))
            for event in json.loads(self.rfile.read(size)):
                machine.event(event)
            self.send_response(204)
            self.end_headers()

        def log_message(self, *args):
            pass

    return Handler


def find_browser():
    for name in filter(None, (os.environ.get("CHROME"),) + BROWSERS):
        path = shutil.which(name)
        if path:
            return path
    return None


def run(args, log):
    browser = find_browser()
    if not browser:
        print("✗ wasm_run: no Chrome or Chromium; install one or set CHROME=",
              file=sys.stderr)
        return 2
    files = {p.name: p for p in PAGES.iterdir() if p.suffix in TYPES}
    files["kernel.wasm"] = args.kernel
    files.update({f"disk{i}": d for i, d in enumerate(args.disk)})
    machine = Machine(args.expect, args.fail, log)
    config = {"mem_mib": args.mem, "cmdline": args.cmdline,
              "disks": len(args.disk), "empty_disk_mib": args.empty_disk}
    server = http.server.ThreadingHTTPServer(
        ("127.0.0.1", 0), handler(machine, files, config))
    server.daemon_threads = True
    threading.Thread(target=server.serve_forever, daemon=True).start()
    # Chrome binds a socket below its TMPDIR and hangs when that name does not
    # fit in a sockaddr_un (108 bytes): a short one, whatever the caller's is.
    profile = tempfile.mkdtemp(prefix="ir0-wasm.", dir="/tmp")
    start = time.monotonic()
    proc = subprocess.Popen(
        [browser, "--headless=new", "--disable-gpu", "--no-first-run",
         "--no-default-browser-check", f"--user-data-dir={profile}",
         f"http://127.0.0.1:{server.server_port}/"],
        stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL, start_new_session=True,
        env={**os.environ, "TMPDIR": profile})
    try:
        if not machine.done.wait(args.timeout):
            machine.end(False, f"nothing more in {args.timeout:g} s")
    finally:
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        proc.wait()
        server.shutdown()
        shutil.rmtree(profile, ignore_errors=True)
    ok, why = machine.verdict
    print(f"\n{'✓' if ok else '✗'} wasm_run: {why} "
          f"({time.monotonic() - start:.1f} s)")
    return 0 if ok else 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kernel", type=Path,
                        default=ROOT / "build" / "wasm" / "ir0.wasm")
    parser.add_argument("--mem", type=int, default=256, help="RAM, in MiB")
    parser.add_argument("--cmdline", default="")
    parser.add_argument("--disk", type=Path, action="append", default=[],
                        help="an image, never written to; may be repeated")
    parser.add_argument("--empty-disk", type=int, default=0, metavar="MIB",
                        help="one more disk, of zeros, after those")
    parser.add_argument("--fail", help="one that ends the run as failed")
    parser.add_argument("--expect", help="a regular expression to wait for")
    parser.add_argument("--timeout", type=float, default=60)
    parser.add_argument("--log", type=Path)
    args = parser.parse_args()
    if not 64 <= args.mem <= MAX_MEM_MIB:
        parser.error(f"--mem is from 64 to {MAX_MEM_MIB}")
    if not 0 <= args.empty_disk <= args.mem:
        parser.error("--empty-disk is at most --mem")
    for path in [args.kernel] + args.disk:
        if not path.is_file():
            parser.error(f"no such file: {path} (the kernel is `make wasm`'s)")
    if not args.log:
        return run(args, None)
    with open(args.log, "w", encoding="utf-8") as log:
        return run(args, log)


if __name__ == "__main__":
    sys.exit(main())
