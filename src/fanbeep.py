#!/usr/bin/env python3
"""fanbeep - drive the PC speaker (pcspkr) through evdev.

The kernel's pcspkr driver exposes an input device with ``EV_SND`` /
``SND_TONE`` events; writing such events to the corresponding ``/dev/input``
node produces a tone without any extra dependency.

Usage: fanbeep SECONDS [FREQUENCY_HZ] [ON_MS] [OFF_MS]

Exit status is 1 when no PC speaker is present, which lets the caller fall
back to another alarm channel.

SPDX-License-Identifier: GPL-3.0-or-later
"""

from __future__ import annotations

import glob
import os
import signal
import struct
import sys
import time

EV_SND = 0x12
SND_TONE = 0x02

_stop = False


def find_pcspkr() -> str | None:
    """Locate the evdev node of the PC speaker."""
    for node in sorted(glob.glob("/dev/input/event*")):
        name_file = "/sys/class/input/%s/device/name" % os.path.basename(node)
        try:
            with open(name_file) as handle:
                if handle.read().strip() == "PC Speaker":
                    return node
        except OSError:
            continue
    for path in glob.glob("/dev/input/by-path/*pcspkr*"):
        return os.path.realpath(path)
    return None


def play_tone(fd: int, frequency: int) -> None:
    """Send one SND_TONE event; frequency 0 stops the tone."""
    os.write(fd, struct.pack("@llHHi", 0, 0, EV_SND, SND_TONE, int(frequency)))


def on_signal(signum, frame):  # noqa: ANN001, ARG001
    global _stop
    _stop = True


def main() -> int:
    argv = sys.argv[1:]
    seconds = float(argv[0]) if len(argv) > 0 else 3.0
    frequency = int(argv[1]) if len(argv) > 1 else 1200
    on_time = float(argv[2]) / 1000.0 if len(argv) > 2 else 0.4
    off_time = float(argv[3]) / 1000.0 if len(argv) > 3 else 0.25

    node = find_pcspkr()
    if node is None:
        sys.stderr.write("fanbeep: no PC speaker found\n")
        return 1
    try:
        fd = os.open(node, os.O_WRONLY)
    except OSError as error:
        sys.stderr.write("fanbeep: %s: %s\n" % (node, error))
        return 1

    signal.signal(signal.SIGTERM, on_signal)
    signal.signal(signal.SIGINT, on_signal)
    try:
        deadline = time.time() + seconds
        while time.time() < deadline and not _stop:
            play_tone(fd, frequency)
            time.sleep(on_time)
            play_tone(fd, 0)
            time.sleep(off_time)
    finally:
        try:
            play_tone(fd, 0)
        except OSError:
            pass
        os.close(fd)
    return 0


if __name__ == "__main__":
    sys.exit(main())
