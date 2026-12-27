#!/usr/bin/env python3
"""Smoke-tests a dm2q-emu build without any firmware.

Boots a stub arm64 kernel (an Image header and a counting loop) on the interpreter backend,
drives the control socket with dm2q-ctl.py, and checks the run summary and the RAM dump. CI runs
it on every Windows build; it works on a macOS build too. From the repository root:

    python3 tools/smoke-test.py build-windows/dm2q-emu.exe --window --launcher
    python3 tools/smoke-test.py build-macos/dm2q-emu

--launcher (Windows only) also boots a stub firmware folder through tools/windows/run-stock.ps1.
"""
import argparse
import os
import re
import shutil
import socket
import struct
import subprocess
import sys
import time

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CTL = os.path.join(REPO, "tools", "dm2q-ctl.py")
RAM = "256M"
RAM_BYTES = 256 * 1024 * 1024
IMAGE_BYTES = 0x10000
IMAGE_MAGIC = 0x644D5241
IMAGE_FLAGS = 0xA
BRANCH_PAST_HEADER = 0x14000010
COUNT_LOOP = (0x91000400, 0x17FFFFFF)  # add x0, x0, #1 ; b .-4
CONTROL_RUN_SECONDS = 20
LISTEN_TIMEOUT_SECONDS = 90
EXIT_TIMEOUT_SECONDS = 180
SHORT_RUN_SECONDS = 4
LAUNCHER_TIMEOUT_SECONDS = 300
STUB_DISK_BYTES = 64 << 20
STUB_CMDLINE = "console=ttyMSM0,115200 androidboot.hardware=qcom"
FDT_MAGIC = 0xD00DFEED
FDT_HEADER_BYTES = 40
FDT_RESERVE_BYTES = 16
FDT_BEGIN_NODE = 1
FDT_END_NODE = 2
FDT_END = 9
CPIO_TRAILER = b"TRAILER!!!\0"

failures = []


def check(condition, message, log=None):
    if condition:
        print("pass: " + message, flush=True)
        return
    print("FAIL: " + message, flush=True)
    if log:
        print("----- output -----\n" + log.rstrip() + "\n------------------", flush=True)
    failures.append(message)


def write_stub_kernel(path):
    header = struct.pack("<IIQQQQQQII", BRANCH_PAST_HEADER, 0, 0, IMAGE_BYTES, IMAGE_FLAGS, 0, 0, 0, IMAGE_MAGIC, 0)
    code = struct.pack("<II", *COUNT_LOOP)
    with open(path, "wb") as handle:
        handle.write(header + code + bytes(IMAGE_BYTES - len(header) - len(code)))


def write_stub_firmware(directory, image):
    """The five boot inputs run-stock.ps1 expects: the stub kernel, an empty devicetree, an empty
    initramfs, a blank disk and a command line."""
    os.makedirs(directory)
    shutil.copyfile(image, os.path.join(directory, "Image"))
    structure = struct.pack(">I", FDT_BEGIN_NODE) + bytes(4) + struct.pack(">II", FDT_END_NODE, FDT_END)
    offset = FDT_HEADER_BYTES + FDT_RESERVE_BYTES
    header = struct.pack(">10I", FDT_MAGIC, offset + len(structure), offset, offset + len(structure), FDT_HEADER_BYTES,
                         17, 16, 0, 0, len(structure))
    with open(os.path.join(directory, "dtb-dm2q.dtb"), "wb") as handle:
        handle.write(header + bytes(FDT_RESERVE_BYTES) + structure)
    fields = (0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, len(CPIO_TRAILER), 0)
    entry = b"070701" + b"".join(b"%08X" % value for value in fields) + CPIO_TRAILER
    with open(os.path.join(directory, "ramdisk.cpio"), "wb") as handle:
        handle.write(entry.ljust(512, b"\0"))
    with open(os.path.join(directory, "disk.img"), "wb") as handle:
        handle.truncate(STUB_DISK_BYTES)
    with open(os.path.join(directory, "cmdline"), "wb") as handle:
        handle.write(STUB_CMDLINE.encode() + b"\n")


def free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as probe:
        probe.bind(("127.0.0.1", 0))
        return probe.getsockname()[1]


def wait_listening(port, process):
    deadline = time.time() + LISTEN_TIMEOUT_SECONDS
    while time.time() < deadline:
        if process.poll() is not None:
            return False
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=1):
                return True
        except OSError:
            time.sleep(0.25)
    return False


def ctl(port, *steps):
    result = subprocess.run([sys.executable, CTL, "--socket", "tcp:%d" % port] + list(steps), capture_output=True, text=True)
    return result.returncode, result.stdout + result.stderr


def retired(output):
    match = re.search(r"^retired\s+(\d+) instructions", output, re.M)
    return int(match.group(1)) if match else 0


def emulator(exe, *arguments, timeout=EXIT_TIMEOUT_SECONDS):
    result = subprocess.run([exe] + list(arguments), capture_output=True, text=True, timeout=timeout)
    return result.returncode, result.stdout + result.stderr


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("exe", help="the dm2q-emu binary to test")
    parser.add_argument("--window", action="store_true", help="also open the desktop window for a few seconds")
    parser.add_argument("--launcher", action="store_true", help="also boot a stub firmware through tools/windows/run-stock.ps1")
    arguments = parser.parse_args()
    exe = arguments.exe
    work = os.path.join(os.path.dirname(exe) or ".", "smoke")
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    image = os.path.join(work, "Image")
    dump = os.path.join(work, "ram.bin")
    log_path = os.path.join(work, "control-run.log")
    write_stub_kernel(image)

    code, output = emulator(exe, "--help", timeout=60)
    check(code == 0 and "usage: dm2q-emu" in output, "--help prints the usage", output)

    port = free_port()
    with open(log_path, "w") as log:
        process = subprocess.Popen([exe, "--backend", "interpreter", "--display", "headless", "--kernel", image, "--ram", RAM,
                                    "--run-seconds", str(CONTROL_RUN_SECONDS), "--control-socket", "tcp:%d" % port,
                                    "--ram-dump", dump], stdout=log, stderr=subprocess.STDOUT)
        listening = wait_listening(port, process)
        check(listening, "the control socket listens on tcp:%d" % port)
        if listening:
            code, output = ctl(port, "--raw", "ping", "--panel", "--tap", "540", "1200", "--pwbtn", "--stats")
            check(code == 0 and "ok: tap" in output and "ok: pwbtn" in output, "dm2q-ctl.py drives the control socket", output)
            code, output = ctl(port, "--raw", "no-such-command")
            check(code != 0 and "unknown command" in output, "an unknown control command is refused", output)
        try:
            process.wait(timeout=EXIT_TIMEOUT_SECONDS)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()
    with open(log_path) as handle:
        output = handle.read()
    check(process.returncode == 0, "the headless run exits cleanly", output)
    check("backend   interpreter" in output, "the interpreter backend runs the guest", output)
    check(retired(output) > 0, "the guest retired %d instructions" % retired(output), output)
    check(os.path.isfile(dump) and os.path.getsize(dump) == RAM_BYTES, "--ram-dump wrote all %s of guest RAM" % RAM, output)

    code, output = emulator(exe, "--backend", "interpreter", "--display", "headless", "--kernel", image, "--ram", RAM,
                            "--run-seconds", str(SHORT_RUN_SECONDS), "--ram-dump", dump)
    check(code != 0 and "could not write RAM dump" in output and os.path.getsize(dump) == RAM_BYTES,
          "--ram-dump refuses to overwrite an existing file", output)

    if arguments.window:
        code, output = emulator(exe, "--backend", "interpreter", "--display", "window", "--kernel", image, "--ram", RAM,
                                "--run-seconds", str(SHORT_RUN_SECONDS))
        check(code == 0 and "backend   interpreter" in output, "the desktop window opens and closes", output)

    if arguments.launcher:
        firmware = os.path.abspath(os.path.join(work, "stub-firmware"))
        write_stub_firmware(firmware, image)
        working_disk = os.path.join(REPO, "run-windows", "stub-firmware-disk.img")
        if os.path.exists(working_disk): os.remove(working_disk)
        launcher = os.path.join(REPO, "tools", "windows", "run-stock.ps1")
        result = subprocess.run(["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", launcher, "-Firmware", firmware,
                                 "--display", "headless", "--ram", RAM, "--run-seconds", str(SHORT_RUN_SECONDS)],
                                capture_output=True, text=True, timeout=LAUNCHER_TIMEOUT_SECONDS)
        output = result.stdout + result.stderr
        check(result.returncode == 0 and "backend   interpreter" in output and retired(output) > 0,
              "run-stock.ps1 boots a stub firmware folder", output)
        check("cmdline   " + STUB_CMDLINE in output, "run-stock.ps1 passes the firmware command line", output)
        check(os.path.isfile(working_disk) and os.path.getsize(working_disk) == STUB_DISK_BYTES,
              "run-stock.ps1 makes the working disk copy in run-windows", output)
        if os.path.exists(working_disk): os.remove(working_disk)

    if failures:
        print("\n%d check(s) failed: %s" % (len(failures), "; ".join(failures)))
        return 1
    print("\nall checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
