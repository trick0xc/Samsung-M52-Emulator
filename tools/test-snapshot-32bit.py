#!/usr/bin/env python3
"""Checks that a snapshot taken inside a 32-bit program goes on where it was.

Boots a tiny kernel that enters AArch32 user mode and counts there for ever, so every core state
that gets saved is an AArch32 one. It saves a snapshot, opens it in a new process and compares the
two RAM dumps: the count must have moved on, with the program's registers intact.

    python3 tools/test-snapshot-32bit.py build-windows/dm2q-emu.exe
"""
import argparse
import importlib.util
import os
import shutil
import struct
import subprocess
import sys

TOOLS = os.path.dirname(os.path.abspath(__file__))
RAM = "256M"
RUN_MILLIS = 1500
EXIT_TIMEOUT_SECONDS = 60
MARKER = 0xCAFEF00D
VECTORS = 0x800
PROGRAM = 0x200
COUNTERS = 0x2214
IMAGE_BYTES = 0x4000

KERNEL = (
    0x10003E01,  # adr   x1, VECTORS
    0xD518C001,  # msr   vbar_el1, x1
    0xD2A00601,  # mov   x1, #0x300000      no FP traps
    0xD5181041,  # msr   cpacr_el1, x1
    0xD5033FDF,  # isb
    0xD2803A01,  # mov   x1, #0x1d0         AArch32 user mode, interrupts masked
    0xD5184001,  # msr   spsr_el1, x1
    0x10000D21,  # adr   x1, PROGRAM
    0xD5184021,  # msr   elr_el1, x1
    0xD69F03E0,  # eret
)
VECTOR = 0x14000000  # b .                  an exception stops the count

PROGRAM32 = (
    0xE30F700D,  # movw  r7, #0xf00d
    0xE34C7AFE,  # movt  r7, #0xcafe
    0xEE087A10,  # vmov  s16, r7
    0xE24F5000,  # sub   r5, pc, #0
    0xE2855A02,  # add   r5, r5, #0x2000    COUNTERS
    0xE3A04000,  # mov   r4, #0
    0xE2844001,  # add   r4, r4, #1         loop:
    0xE0246007,  # eor   r6, r4, r7
    0xE5854000,  # str   r4, [r5]
    0xE5856004,  # str   r6, [r5, #4]
    0xED858A02,  # vstr  s16, [r5, #8]
    0xE585700C,  # str   r7, [r5, #12]
    0xEAFFFFF8,  # b     loop
)


def load_smoke_test():
    spec = importlib.util.spec_from_file_location("smoke_test", os.path.join(TOOLS, "smoke-test.py"))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def write_kernel(smoke, path):
    image = bytearray(IMAGE_BYTES)
    struct.pack_into("<IIQQQQQQII", image, 0, smoke.BRANCH_PAST_HEADER, 0, 0, IMAGE_BYTES, smoke.IMAGE_FLAGS, 0, 0, 0,
                     smoke.IMAGE_MAGIC, 0)
    struct.pack_into("<%dI" % len(KERNEL), image, 0x40, *KERNEL)
    struct.pack_into("<%dI" % len(PROGRAM32), image, PROGRAM, *PROGRAM32)
    for vector in range(16):
        struct.pack_into("<I", image, VECTORS + vector * 0x80, VECTOR)
    with open(path, "wb") as handle:
        handle.write(image)
    return bytes(image[:0x100])


def counters(path, start):
    with open(path, "rb") as handle:
        ram = handle.read()
    base = ram.find(start)
    return struct.unpack_from("<4I", ram, base + COUNTERS) if base >= 0 else (0, 0, 0, 0)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("exe", help="the dm2q-emu binary to test")
    exe = parser.parse_args().exe
    smoke = load_smoke_test()
    work = os.path.abspath(os.path.join(os.path.dirname(exe) or ".", "snapshot-32bit"))
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    image = os.path.join(work, "Image.bin")
    start = write_kernel(smoke, image)
    firmware = os.path.join(work, "firmware")
    smoke.write_stub_firmware(firmware, image)
    snapshot = os.path.join(work, "state.bin")
    before = os.path.join(work, "before.bin")
    after = os.path.join(work, "after.bin")
    port = smoke.free_port()
    command = [exe, "--backend", "interpreter", "--display", "headless", "--samsung-rkp", "--arm32", "--kernel", image,
               "--dtb", os.path.join(firmware, "dtb-dm2q.dtb"), "--ram", RAM, "--run-seconds", "50",
               "--control-socket", "tcp:%d" % port]
    environment = dict(os.environ, DM2Q_SNAPSHOT_EXIT="1")

    def run(extra, *steps):
        with open(os.path.join(work, "output.txt"), "w+") as log:
            process = subprocess.Popen(command + extra, stdout=log, stderr=subprocess.STDOUT, env=environment)
            try:
                smoke.check(smoke.wait_listening(port, process), "the control socket answers")
                smoke.ctl(port, "--sleep", str(RUN_MILLIS), *steps)
                process.wait(timeout=EXIT_TIMEOUT_SECONDS)
            finally:
                if process.poll() is None:
                    process.kill()
                    process.wait()
            log.seek(0)
            return log.read()

    output = run([], "--ram-dump", before, "--snapshot", snapshot)
    smoke.check(os.path.isfile(snapshot), "a snapshot is saved while the 32-bit program runs", output)
    if smoke.failures:
        return 1
    first = counters(before, start)
    smoke.check(first[0] > 0, "the 32-bit program counts (%d)" % first[0], output)

    # The second snapshot only ends the run.
    output = run(["--snapshot-load", snapshot], "--ram-dump", after, "--snapshot", snapshot + ".end")
    count, mixed, single, marker = counters(after, start) if os.path.isfile(after) else (0, 0, 0, 0)
    smoke.check(count > first[0], "it goes on after the snapshot is opened (%d)" % count, output)
    smoke.check(mixed == count ^ MARKER or mixed == (count - 1) ^ MARKER, "its registers are the same (0x%x)" % mixed)
    smoke.check(marker == MARKER and single == MARKER, "so are its constants, in r7 and s16 (0x%x, 0x%x)" % (marker, single))

    if smoke.failures:
        print("\n%d check(s) failed; the files are in %s" % (len(smoke.failures), work))
        return 1
    shutil.rmtree(work, ignore_errors=True)
    print("\nall checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
