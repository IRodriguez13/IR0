#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""What a program plays is what the machine's sound card puts out.

The guest (tests/conformance/sound_tone.c) plays a second of 1000 Hz on the
left and 2000 Hz on the right. QEMU writes what its Intel HDA card plays to a
WAV file, where each channel has to have its tone, whole, and only that one.
"""

from __future__ import annotations

import argparse
import math
import struct
import subprocess
import sys
import tempfile
import wave
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import ir0_conformance as conf  # noqa: E402
import ktm_host_safety as safety  # noqa: E402

RATE = 48000
TONES = (1000, 2000)
AMPLITUDE = 16000
# Frames in which the phase of a tone is looked at: 5 ms.
WINDOW = 240
CARD = ["-device", "intel-hda", "-device", "hda-duplex,audiodev=snd"]


def tone(samples: list[int], hertz: int) -> tuple[float, float]:
    """The amplitude and the phase (in turns) of `hertz` in samples."""
    step = 2 * math.pi * hertz / RATE
    x = sum(s * math.cos(step * n) for n, s in enumerate(samples))
    y = sum(s * math.sin(step * n) for n, s in enumerate(samples))
    return 2 * math.hypot(x, y) / len(samples), math.atan2(y, x) / (2 * math.pi)


def check_wav(path: Path) -> list[str]:
    errors = []
    with wave.open(str(path)) as recorded:
        if (recorded.getnchannels(), recorded.getsampwidth(),
                recorded.getframerate()) != (2, 2, RATE):
            return ["the recording has another format"]
        raw = recorded.readframes(recorded.getnframes())
    raw = raw[:len(raw) // 4 * 4]
    frames = list(struct.iter_unpack("<hh", raw))
    loud = [n for n, frame in enumerate(frames) if any(abs(s) > 500 for s in frame)]
    if not loud:
        return ["silence"]
    played = frames[loud[0]:loud[-1] + 1]
    if abs(len(played) - RATE) > RATE // 100:
        errors.append(f"{len(played)} frames were heard, not {RATE}")
    for channel, name in enumerate(("left", "right")):
        samples = [frame[channel] for frame in played]
        own, other = (tone(samples, hz)[0] for hz in
                      (TONES[channel], TONES[1 - channel]))
        if own < AMPLITUDE * 0.9 or other > AMPLITUDE * 0.02:
            errors.append(f"{name}: {TONES[channel]} Hz has amplitude {own:.0f}, "
                          f"{TONES[1 - channel]} Hz {other:.0f}")
        # A frame lost or played twice turns the phase from there on.
        phases = [tone(samples[at:at + WINDOW], TONES[channel])[1]
                  for at in range(0, len(samples) - WINDOW, WINDOW)]
        jumps = sum(1 for a, b in zip(phases, phases[1:])
                    if abs((b - a + 0.5) % 1 - 0.5) > 0.01)
        if jumps:
            errors.append(f"{name}: the tone breaks {jumps} times")
    return errors


def run(args: argparse.Namespace, tmp: Path) -> list[str]:
    disk = tmp / "root.img"
    if conf.root_disk(args.init, disk, None) != 0:
        return ["no disk"]
    args.log.write_text("")
    recorded = args.log.with_suffix(".wav")
    argv = ["qemu-system-x86_64", "-m", "256M", "-cdrom", str(args.iso),
            "-boot", "d", "-no-reboot", "-display", "none", "-nic", "none",
            "-serial", f"file:{args.log}", "-smp", str(args.smp),
            "-drive", f"file={disk},format=raw,if=ide,index=0",
            "-audiodev", f"wav,id=snd,path={recorded},out.frequency={RATE}",
            *CARD]
    if args.accel:
        argv += ["-accel", args.accel]
    errors = []
    try:
        subprocess.run(argv, stdin=subprocess.DEVNULL, timeout=args.timeout,
                       check=True)
    except subprocess.TimeoutExpired:
        errors.append("the machine is still on")
    except subprocess.CalledProcessError as failure:
        errors.append(f"QEMU ended with {failure.returncode}")
    text = safety.read_log_text(args.log)
    if "SOUND_DONE" not in text:
        errors.append("the guest did not get to the end")
    if conf.PANIC_RE.search(text):
        errors.append("the kernel panicked")
    errors += [f"guest: {line.strip()}" for line in text.splitlines()
               if line.startswith("SOUND ")]
    return errors + (check_wav(recorded) if recorded.is_file() else ["no recording"])


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--iso", type=Path, required=True)
    parser.add_argument("--init", type=Path, required=True)
    parser.add_argument("--log", type=Path, required=True)
    parser.add_argument("--smp", type=int, default=4)
    parser.add_argument("--accel")
    parser.add_argument("--timeout", type=float, default=60)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="ir0-sound-") as tmp:
        errors = run(args, Path(tmp))
    print(f"sound: {'OK' if not errors else 'FAIL'}")
    for error in errors:
        print(f"  {error}")
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
