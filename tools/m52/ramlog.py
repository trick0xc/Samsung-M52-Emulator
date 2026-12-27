#!/usr/bin/env python3
"""Recovers the guest kernel log from a dm2q-emu RAM dump: python ramlog.py DUMP [--ram-base ADDR]

For runs where the console prints nothing. dm2q-emu --ram-dump writes guest RAM linearly from
--ram-base (default 0x64000000, the emulator's RAM base). Three sources, each printed if found:
  1. the printk ring of a 5.4 kernel (struct printk_log records), found from the
     "Booting Linux on physical CPU" record and walked forward;
  2. the pstore/ramoops console zone the M52 devicetree reserves at 0xF0B00000 (1 MiB, console
     zone 0x40000 after the dump, record, ftrace and pmsg zones are laid out by the kernel);
  3. the Samsung ss_plog region at 0x1B0900000 (CONFIG_SEC_LOG_BUF), printed as text.
"""
import argparse
import struct

RAMOOPS_BASE = 0xF0B00000
RAMOOPS_SIZE = 0x100000
SS_PLOG_BASE = 0x1B0900000
SS_PLOG_SIZE = 0x200000
PSTORE_SIG = b"DBGC"


def read_window(dump, ram_base, address, size):
    offset = address - ram_base
    if offset < 0: return b""
    dump.seek(offset)
    return dump.read(size)


def printable(text):
    return all(32 <= byte < 127 or byte in (9, 10) for byte in text)


# struct printk_log layouts: (header bytes, offset of the u16 len). Upstream 5.4 is 16 bytes. The
# M52's Samsung kernel is 44: ts_nsec, len, text_len, dict_len, facility, flags:5/level:3, then
# comm[16] and 12 more bytes (process name, pid, cpu). Records are padded to 8 bytes.
LAYOUTS = ((44, 8), (16, 8))


def padded(size):
    return (size + 7) & ~7


def printk_ring(data, anchor=None):
    """Walks printk_log records forward from the boot banner record at anchor."""
    if anchor is None: anchor = data.find(b"Booting Linux on physical CPU")
    if anchor < 0: return []
    for header, len_offset in LAYOUTS:
        start = anchor - header
        if start < 0: continue
        length, text_len, dict_len = struct.unpack_from("<HHH", data, start + len_offset)
        if length != padded(header + text_len + dict_len) or text_len < 29: continue
        lines = []
        position = start
        while position + header <= len(data):
            ts_nsec = struct.unpack_from("<Q", data, position)[0]
            length, text_len, dict_len, _, flags_level = struct.unpack_from("<HHHBB", data, position + len_offset)
            if length == 0 or length % 4 or length < header + text_len + dict_len or length > 4096: break
            text = data[position + header:position + header + text_len]
            if not printable(text): break
            lines.append("[%5d.%06d] <%d> %s" % (ts_nsec // 1000000000, (ts_nsec // 1000) % 1000000,
                                                 flags_level >> 5, text.decode("ascii", "replace")))
            position += length
        return lines
    return []


def ramoops_zones(window):
    zones = []
    index = window.find(PSTORE_SIG)
    while index >= 0:
        start, size = struct.unpack_from("<II", window, index + 4)
        body = window[index + 12:index + 12 + min(size, len(window) - index - 12)]
        if size and printable(body[:min(len(body), 256)].rstrip(b"\0")):
            zones.append((index, body[start:] + body[:start] if start < len(body) else body))
        index = window.find(PSTORE_SIG, index + 4)
    return zones


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("dump")
    parser.add_argument("--ram-base", type=lambda text: int(text, 0), default=0x64000000)
    arguments = parser.parse_args()

    with open(arguments.dump, "rb") as dump:
        print("== printk ring")
        ring = []
        chunk, overlap, offset = 64 << 20, 4096, 0
        while not ring:
            dump.seek(offset)
            block = dump.read(chunk + overlap)
            if not block: break
            # The banner's format string in the kernel's .rodata matches too; try every hit.
            anchor = block.find(b"Booting Linux on physical CPU")
            while anchor >= 0 and not ring:
                window_start = max(0, offset + anchor - 64)
                dump.seek(window_start)
                ring = printk_ring(dump.read(2 << 20), offset + anchor - window_start)
                anchor = block.find(b"Booting Linux on physical CPU", anchor + 1)
            offset += chunk
        print("\n".join(ring) if ring else "  (no 'Booting Linux' record in RAM)")

        print("== ramoops (0x%x)" % RAMOOPS_BASE)
        zones = ramoops_zones(read_window(dump, arguments.ram_base, RAMOOPS_BASE, RAMOOPS_SIZE))
        for offset, body in zones:
            print("  zone at +0x%x:" % offset)
            print(body.rstrip(b"\0").decode("ascii", "replace"))
        if not zones: print("  (no pstore zone with text)")

        print("== ss_plog (0x%x)" % SS_PLOG_BASE)
        window = read_window(dump, arguments.ram_base, SS_PLOG_BASE, SS_PLOG_SIZE)
        text = bytes(byte if 32 <= byte < 127 or byte in (9, 10) else 0 for byte in window)
        runs = [run for run in text.split(b"\0") if len(run) >= 16]
        print("\n".join(run.decode("ascii") for run in runs) if runs else "  (empty)")


if __name__ == "__main__":
    main()
