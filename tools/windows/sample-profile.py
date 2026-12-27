"""Sampling profiler for a running dm2q-emu.exe on Windows: where the host CPU time goes, by function.

Suspends the busiest thread of the process a few hundred times a second, reads its RIP, resumes it, and maps the
addresses to the exe's symbols (nm). The emulator runs unmodified: no rebuild, no instrumentation, so the numbers are
those of the real -O3 build.

Usage: python -I tools/windows/sample-profile.py [--pid PID | --title SUBSTRING] [--seconds 30] [--hz 500] [--top 40]
                                                 [--exe build-windows-yupik/dm2q-emu.exe]
"""
import argparse
import bisect
import ctypes
import ctypes.wintypes as wt
import subprocess
import sys
import time
from collections import Counter

kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
psapi = ctypes.WinDLL("psapi", use_last_error=True)
user32 = ctypes.WinDLL("user32", use_last_error=True)

TH32CS_SNAPTHREAD = 0x4
THREAD_ALL = 0x0002 | 0x0008 | 0x0010 | 0x0040  # suspend/resume, get context, query information
PROCESS_QUERY = 0x0400 | 0x0010
CONTEXT_CONTROL = 0x00100001
CONTEXT_SIZE = 1232
CONTEXT_FLAGS_OFFSET = 0x30
CONTEXT_RIP_OFFSET = 0xF8


class THREADENTRY32(ctypes.Structure):
    _fields_ = [("dwSize", wt.DWORD), ("cntUsage", wt.DWORD), ("th32ThreadID", wt.DWORD), ("th32OwnerProcessID", wt.DWORD),
                ("tpBasePri", wt.LONG), ("tpDeltaPri", wt.LONG), ("dwFlags", wt.DWORD)]


def threads_of(pid):
    snapshot = kernel32.CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0)
    entry = THREADENTRY32()
    entry.dwSize = ctypes.sizeof(entry)
    found = []
    more = kernel32.Thread32First(snapshot, ctypes.byref(entry))
    while more:
        if entry.th32OwnerProcessID == pid:
            found.append(entry.th32ThreadID)
        more = kernel32.Thread32Next(snapshot, ctypes.byref(entry))
    kernel32.CloseHandle(snapshot)
    return found


def thread_cpu(handle):
    times = [wt.FILETIME() for _ in range(4)]
    kernel32.GetThreadTimes(handle, *[ctypes.byref(t) for t in times])
    return sum((t.dwHighDateTime << 32 | t.dwLowDateTime) for t in times[2:])


def module_base(pid):
    process = kernel32.OpenProcess(PROCESS_QUERY, False, pid)
    modules = (wt.HMODULE * 1)()
    needed = wt.DWORD()
    psapi.EnumProcessModulesEx(process, modules, ctypes.sizeof(modules), ctypes.byref(needed), 0x3)
    kernel32.CloseHandle(process)
    return modules[0]


def find_pid(title):
    out = subprocess.run(["tasklist", "/FI", "IMAGENAME eq dm2q-emu.exe", "/FO", "CSV", "/NH", "/V"], capture_output=True, text=True).stdout
    for line in out.splitlines():
        fields = [field.strip('"') for field in line.split('","')]
        if len(fields) > 2 and (title is None or title in line):
            return int(fields[1])
    raise SystemExit("no dm2q-emu.exe matching %r" % title)


def load_symbols(exe):
    nm = "D:/msys64/ucrt64/bin/nm.exe"
    out = subprocess.run([nm, "--defined-only", "-C", exe], capture_output=True, text=True, errors="replace").stdout
    symbols = []
    for line in out.splitlines():
        parts = line.split(" ", 2)
        if len(parts) == 3 and parts[1] in ("t", "T"):
            symbols.append((int(parts[0], 16), parts[2]))
    symbols.sort()
    image_base = 0x140000000
    header = subprocess.run(["D:/msys64/ucrt64/bin/objdump.exe", "-p", exe], capture_output=True, text=True).stdout
    for line in header.splitlines():
        if line.startswith("ImageBase"):
            image_base = int(line.split()[1], 16)
    return symbols, image_base


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--pid", type=int)
    parser.add_argument("--title")
    parser.add_argument("--seconds", type=float, default=30.0)
    parser.add_argument("--hz", type=float, default=500.0)
    parser.add_argument("--top", type=int, default=40)
    parser.add_argument("--exe", default="build-windows-yupik/dm2q-emu.exe")
    arguments = parser.parse_args()

    pid = arguments.pid or find_pid(arguments.title)
    symbols, image_base = load_symbols(arguments.exe)
    addresses = [address for address, _ in symbols]
    base = module_base(pid)

    handles = {tid: kernel32.OpenThread(THREAD_ALL, False, tid) for tid in threads_of(pid)}
    before = {tid: thread_cpu(handle) for tid, handle in handles.items()}
    time.sleep(0.5)
    busiest = max(handles, key=lambda tid: thread_cpu(handles[tid]) - before[tid])
    handle = handles[busiest]

    raw = ctypes.create_string_buffer(CONTEXT_SIZE + 16)
    aligned = (ctypes.addressof(raw) + 15) & ~15
    counts = Counter()
    samples = 0
    deadline = time.perf_counter() + arguments.seconds
    period = 1.0 / arguments.hz

    while time.perf_counter() < deadline:
        if kernel32.SuspendThread(handle) != 0xFFFFFFFF:
            ctypes.memset(aligned, 0, CONTEXT_SIZE)
            ctypes.c_uint32.from_address(aligned + CONTEXT_FLAGS_OFFSET).value = CONTEXT_CONTROL
            if kernel32.GetThreadContext(handle, ctypes.c_void_p(aligned)):
                rip = ctypes.c_uint64.from_address(aligned + CONTEXT_RIP_OFFSET).value
                address = rip - base + image_base
                index = bisect.bisect_right(addresses, address) - 1
                counts[symbols[index][1] if index >= 0 and address - addresses[index] < 0x100000 else "?outside exe"] += 1
                samples += 1
            kernel32.ResumeThread(handle)
        time.sleep(period)

    print("pid %d thread %d: %d samples in %.0f s" % (pid, busiest, samples, arguments.seconds))
    for name, count in counts.most_common(arguments.top):
        print("%6.2f%%  %6d  %s" % (100.0 * count / samples, count, name[:150]))


if __name__ == "__main__":
    main()
