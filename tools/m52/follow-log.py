"""Follow a dm2q-emu run log live, readable: the guest console plus the emulator's INFO/WARN/ERROR lines.

The raw log interleaves the emulator's own lines ("[host-time] T00 LEVEL Category | ...") with the guest
console, whose bytes come out spaced and with NULs. This strips the NULs, undoes the spacing, drops the
emulator's DEBUG lines and the idle-timer chatter, and keeps following the file as it grows.

Usage: python -I tools/m52/follow-log.py LOG [--from-start] [--tail N]
"""
import argparse
import os
import re
import sys
import time

EMULATOR = re.compile(r"^\[\s*\d+\.\d+\] T\d+ (\w+)\s+(\w+)\s+\| (.*)$")
SPACED = re.compile(r"(?<=\S)   (?=\S)")
NOISE = ("machine: idle", "ufs: read", "ufs: write", "kdp: command", "rkp: allocated")


def clean(line):
    line = line.replace("\x00", "").rstrip("\r\n")
    match = EMULATOR.match(line)

    if match:
        level, category, message = match.groups()
        if level == "DEBUG" or any(word in message for word in NOISE): return None
        return "  [emu %s %s] %s" % (level, category, message)

    if not line.strip(): return None

    line = SPACED.sub("", line)
    return re.sub(r"\s{2,}", " ", line)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("log")
    parser.add_argument("--from-start", action="store_true", help="print the whole log first")
    parser.add_argument("--tail", type=int, default=40, help="lines of history to show first (default 40)")
    arguments = parser.parse_args()

    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    except AttributeError:
        pass

    while not os.path.exists(arguments.log): time.sleep(1)

    with open(arguments.log, "rb") as handle:
        history = [text for text in (clean(raw.decode("utf-8", "replace")) for raw in handle.read().split(b"\n")) if text]
        for text in (history if arguments.from_start else history[-arguments.tail:]): print(text)
        sys.stdout.flush()

        pending = b""

        while True:
            chunk = handle.read()

            if not chunk:
                time.sleep(0.5)
                continue

            pending += chunk
            lines = pending.split(b"\n")
            pending = lines.pop()

            for raw in lines:
                text = clean(raw.decode("utf-8", "replace"))
                if text: print(text)

            sys.stdout.flush()


if __name__ == "__main__":
    main()
