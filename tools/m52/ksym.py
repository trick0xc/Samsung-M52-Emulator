"""Symbolize kernel addresses of the M52 Image (nokaslr: _text = 0xffffffc010080000).

The table comes from the Image's own kallsyms, extracted once with
    python -m vmlinux_to_elf.scripts.kallsyms_finder boot-inputs/M526B/Image > KALLSYMS
Usage:
    python -I tools/m52/ksym.py KALLSYMS ADDR [ADDR ...]      -> symbol+offset for each address
    python -I tools/m52/ksym.py KALLSYMS --name NAME           -> address(es) of a symbol
    python -I tools/m52/ksym.py KALLSYMS --log LOGFILE         -> symbolize every 0xffffffc0... in a log
"""
import bisect
import re
import sys


def load(path):
    entries = []
    with open(path, encoding="utf-8", errors="replace") as handle:
        for line in handle:
            parts = line.split()
            if len(parts) < 3:
                continue
            try:
                entries.append((int(parts[0], 16), parts[2], parts[1]))
            except ValueError:
                continue
    entries.sort()
    return entries


def lookup(entries, keys, address):
    index = bisect.bisect_right(keys, address) - 1
    if index < 0:
        return "?"
    base, name, _ = entries[index]
    return "%s+0x%x" % (name, address - base)


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 2

    entries = load(sys.argv[1])
    keys = [entry[0] for entry in entries]

    if sys.argv[2] == "--name":
        for address, name, kind in entries:
            if name == sys.argv[3]:
                print("0x%016x %s %s" % (address, kind, name))
        return 0

    if sys.argv[2] == "--log":
        seen = set()
        with open(sys.argv[3], "rb") as handle:
            text = handle.read().replace(b"\x00", b"").decode("utf-8", "replace")
        for match in re.finditer(r"0x(ffffffc0[0-9a-f]{8})", text):
            address = int(match.group(1), 16)
            if address in seen:
                continue
            seen.add(address)
            print("0x%016x %s" % (address, lookup(entries, keys, address)))
        return 0

    for argument in sys.argv[2:]:
        address = int(argument, 16)
        print("0x%016x %s" % (address, lookup(entries, keys, address)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
