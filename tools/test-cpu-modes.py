#!/usr/bin/env python3
"""Checks the interpreter's Samsung RKP mode and AArch32 user mode without firmware.

Boots tools/tests/cpu-modes.img with --samsung-rkp. Its A64 half checks that the kernel starts at
EL1 and that HVC reaches the host's PSCI and RKP services, then runs its AArch32 half in user mode
and records each exception taken from it: an SVC, an undefined instruction, an instruction abort
and a timer interrupt, then a run of 5000 system calls, which must not count as a fault loop.
Last, it checks that HVC and SMC are undefined in AArch64 user mode. This script reads the records
from a RAM dump:

    python3 tools/test-cpu-modes.py build-windows/dm2q-emu.exe

tools/tests/build-cpu-modes.sh rebuilds the image from its assembly sources.
"""
import argparse
import importlib.util
import os
import shutil
import struct
import subprocess
import sys

TOOLS = os.path.dirname(os.path.abspath(__file__))
IMAGE = os.path.join(TOOLS, "tests", "cpu-modes.img")
RAM = "256M"
RUN_SECONDS = 60
TIMEOUT_SECONDS = 240

# Addresses and result offsets, as in tools/tests/cpu-modes-a64.S.
RAM_BASE = 0x64000000
A32_ENTRY = RAM_BASE + 0x2000
RESULTS = RAM_BASE + 0x3000
DATA32 = RESULTS + 0x800
R = {"current_el": 0x000, "hvc_psci": 0x008, "smc_psci": 0x010, "hvc_rkp": 0x018,
     "svc_esr": 0x020, "svc_elr": 0x028, "svc_spsr": 0x030, "svc_regs": 0x040, "svc_d4": 0x0b8,
     "udf_esr": 0x0c0, "udf_elr": 0x0c8, "udf_spsr": 0x0d0,
     "iabt_esr": 0x0d8, "iabt_far": 0x0e0, "iabt_elr": 0x0e8, "iabt_spsr": 0x0f0,
     "irq_id": 0x100, "irq_elr": 0x108, "irq_spsr": 0x110,
     "end_esr": 0x118, "end_regs": 0x120, "svc_count": 0x160,
     "el0_hvc_esr": 0x168, "el0_hvc_elr": 0x170, "el0_smc_esr": 0x178, "el0_smc_elr": 0x180,
     "bad_esr": 0x1e0, "bad_elr": 0x1e8, "done": 0x1f8}
SYSTEM_CALLS = 5000
UNDEFINED = 1 << 25
DONE_MARKER = 0x600d
EL1 = 1 << 2
PSCI_NOT_SUPPORTED = 0xFFFFFFFFFFFFFFFF
EINVAL = (1 << 64) - 22
USER_MODE = 0x10
THUMB = 0x20
SVC_ADDRESS = A32_ENTRY + 0x2c                 # Thumb svc #0x42
UDF_ADDRESS = A32_ENTRY + 0x30
NO_RAM = 0x08000000
TIMER_PPI = 27


def load_smoke_test():
    spec = importlib.util.spec_from_file_location("smoke_test", os.path.join(TOOLS, "smoke-test.py"))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("exe", help="the dm2q-emu binary to test")
    exe = parser.parse_args().exe
    smoke = load_smoke_test()
    work = os.path.join(os.path.dirname(exe) or ".", "cpu-modes")
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    # RKP needs a devicetree; the smoke test's stub firmware supplies an empty one.
    firmware = os.path.join(work, "firmware")
    smoke.write_stub_firmware(firmware, IMAGE)
    dump = os.path.join(work, "ram.bin")

    result = subprocess.run([exe, "--backend", "interpreter", "--display", "headless", "--samsung-rkp", "--arm32",
                             "--kernel", IMAGE, "--dtb", os.path.join(firmware, "dtb-dm2q.dtb"), "--ram", RAM,
                             "--run-seconds", str(RUN_SECONDS), "--ram-dump", dump],
                            capture_output=True, text=True, timeout=TIMEOUT_SECONDS)
    output = result.stdout + result.stderr
    failures = []

    def check(condition, message):
        print(("pass: " if condition else "FAIL: ") + message, flush=True)
        if not condition: failures.append(message)

    if not os.path.isfile(dump):
        print(output)
        print("FAIL: the emulator wrote no RAM dump (exit code %d)" % result.returncode)
        return 1
    with open(dump, "rb") as handle:
        handle.seek(RESULTS - RAM_BASE)
        results = handle.read(0x200)
        handle.seek(DATA32 - RAM_BASE)
        data32 = handle.read(16)

    def word(name, index=0):
        return struct.unpack_from("<Q", results, R[name] + 8 * index)[0]

    done = word("done") == DONE_MARKER
    check(done, "the test kernel ran to its end (ESR of an unexpected exception: 0x%x at 0x%x)" % (word("bad_esr"), word("bad_elr")))
    check(word("current_el") == EL1, "the kernel starts at EL1 under --samsung-rkp (CurrentEL 0x%x)" % word("current_el"))
    check(word("hvc_psci") == word("smc_psci") and word("hvc_psci") != PSCI_NOT_SUPPORTED,
          "HVC reaches PSCI like SMC does (version 0x%x)" % word("hvc_psci"))
    check(word("hvc_rkp") == EINVAL, "HVC reaches the RKP model, which refuses a start without kernel data (0x%x)" % word("hvc_rkp"))

    check(word("svc_esr") == (0x11 << 26) | 0x42, "a 16-bit Thumb SVC from AArch32 gives ESR 0x44000042 (0x%x)" % word("svc_esr"))
    check(word("svc_elr") == SVC_ADDRESS + 2, "the SVC returns to the next Thumb instruction (ELR 0x%x)" % word("svc_elr"))
    check(word("svc_spsr") & 0x3f == USER_MODE | THUMB, "SPSR holds AArch32 user mode in Thumb state (0x%x)" % word("svc_spsr"))
    registers = [word("svc_regs", index) for index in range(15)]
    expected = [0x201, 0x101, 0x5a5a1234, DATA32, 0xcafef00d, 77, 77 + 0x201, 0x107, 0x108, 0x109, 0x10a, 0x10b,
                A32_ENTRY + 0x28 + 1, 0x10d, 0x10e]
    check(registers == expected, "r0-r14 reach EL1 in x0-x14 with the top halves cleared: %s" %
          ", ".join("x%d=0x%x" % (index, value) for index, value in enumerate(registers) if value != expected[index]) or "all match")
    check(word("svc_d4") == 0x0000000600000004, "a NEON add in AArch32 lands in V2 (D4 = 0x%x)" % word("svc_d4"))
    check(struct.unpack_from("<I", data32, 4)[0] == 0x201, "AArch32 stores reach memory")

    check(word("udf_esr") == 1 << 25, "an undefined instruction gives EC 0 (ESR 0x%x)" % word("udf_esr"))
    check(word("udf_elr") == UDF_ADDRESS, "ELR points at the undefined instruction (0x%x)" % word("udf_elr"))
    check(word("iabt_esr") == (0x20 << 26) | (1 << 25) | 0x10,
          "a branch to an address without RAM gives an instruction abort (ESR 0x%x)" % word("iabt_esr"))
    check(word("iabt_far") == NO_RAM and word("iabt_elr") == NO_RAM,
          "FAR and ELR hold the branch target (0x%x, 0x%x)" % (word("iabt_far"), word("iabt_elr")))
    check(word("iabt_spsr") & 0x3f == USER_MODE | THUMB, "the abort was taken in Thumb state (SPSR 0x%x)" % word("iabt_spsr"))

    check(word("irq_id") == TIMER_PPI, "the virtual timer interrupt arrives while AArch32 runs (INTID %d)" % word("irq_id"))
    check(word("irq_spsr") & 0x3f == USER_MODE | THUMB and word("irq_elr") >= A32_ENTRY + 0x200,
          "the interrupt returns into the Thumb wait loop (ELR 0x%x, SPSR 0x%x)" % (word("irq_elr"), word("irq_spsr")))
    end = [word("end_regs", index) for index in range(8)]
    check(word("end_esr") == (0x11 << 26) | 0x43 and end[7] == 1001 and end[6] == 77 + 0x201 + 1,
          "execution resumes correctly after each exception (r6 0x%x, r7 %d)" % (end[6], end[7]))

    check(word("svc_count") == SYSTEM_CALLS,
          "%d system calls in a row run without tripping the fault loop guard (%d)" % (SYSTEM_CALLS, word("svc_count")))
    check(word("el0_hvc_esr") == UNDEFINED and word("el0_smc_esr") == UNDEFINED and word("el0_smc_elr") == word("el0_hvc_elr") + 4,
          "HVC and SMC from AArch64 EL0 are undefined instructions at EL1 (ESR 0x%x, 0x%x)" % (word("el0_hvc_esr"), word("el0_smc_esr")))

    if failures:
        print("----- emulator output -----\n" + output[-4000:])
        print("\n%d check(s) failed" % len(failures))
        return 1
    print("\nall checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
