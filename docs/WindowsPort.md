# Windows port: status and where it stands

This page is about the Galaxy S23+ target as of 2026-12-18. The Galaxy M52 5G boots on Windows since
then: see the README.

Last updated 2026-12-18.

## Where we left off

The emulator builds and runs on Windows 10. The `.exe` from GitHub Actions has run on the
target PC (Windows 10 22H2, build 19045). It set up all devices, committed guest RAM and started
the interpreter. Started with no arguments, it stopped as expected because it had no kernel.

**The stock firmware has not been booted on Windows yet.** The next step is to get SM-S916B
firmware, build the boot inputs and run a full boot. Then fix whatever stops it.

1. Download an SM-S916B firmware zip, for example from samfw.com, the format
   `tools/build-firmware.py` was written for. Any region works; ZTO (Brazil) is fine. Do not
   use SM-M526B (Galaxy M52) firmware here: it is a different phone, with its own .exe and launcher.
   Keep about 50 GB free.
2. From PowerShell, in the repository root:

   ```powershell
   powershell -ExecutionPolicy Bypass -File tools\windows\setup.ps1
   py tools\build-firmware.py PATH\TO\SAMFW.COM_SM-S916B_....zip boot-inputs\S916B
   powershell -ExecutionPolicy Bypass -File tools\windows\run-stock.ps1 -Firmware boot-inputs\S916B
   ```

3. Keep the console output, above all its last lines. They say where and why the boot stopped.

Expect it to be slow. The interpreter runs about 50 million guest instructions per second on one
host thread. On a trivial loop, guest time ran at about 2% of real time, and real code is
heavier.

## What changed, by area

**Windows build** (`CMakeLists.txt`, `tools/windows/`)
- MinGW-w64 only (MSYS2 UCRT64, or the cross toolchain file `tools/windows/mingw-w64-cross.cmake`);
  MSVC cannot build the code.
- The `.exe` is static and needs only DLLs that ship with Windows.
- The main thread gets an 8 MiB stack, as on macOS.

**Host layer** (`src/HostOs.*`, `src/HostNet.*`, `src/Lz4.*`)
- `HostOs` covers threads, clocks, positioned file I/O, sparse files, file identity, guest RAM
  (`VirtualAlloc` with write watching, which stands in for `mincore`), file mapping and random
  bytes.
- `HostNet` wraps sockets: Winsock, `WSAPoll`, and a loopback socket pair for the network
  thread's wake-ups.
- `Lz4` replaces Apple's compression library outside macOS.
- The macOS branches make the same calls as before.

**Windows platform files** (`src/Platform/`)
- `WinDisplay.cpp`: the window. The mouse is the touchscreen, `P` the power key, and Page Up and
  Page Down the volume keys.
- `HvfDisabled`, `HostVideoDisabled`, `MetalDisabled`: stand-ins that report the hypervisor,
  hardware video decoding and Metal as unavailable.

**Control and scripts**
- `--control-socket tcp:PORT` listens on 127.0.0.1. On Windows, `dm2q-ctl.py` uses `tcp:5600`
  by default.
- `tools/windows/setup.ps1` and `run-stock.ps1` run everything from PowerShell, without MSYS2.
- On Windows, `build-firmware.py` uses Python's `zipfile` and `tarfile` and the `lz4` package.
  It marks `disk.img` sparse and checks the firmware model before unpacking.

**Interpreter: Samsung RKP** (`Exception`, `Interpreter`, `Machine`)
- With `--samsung-rkp`, cores start at EL1, as on the phone, and the emulator services the
  kernel's HVC calls in place of Samsung's hypervisor. That covers PSCI, RKP and KDP.
- RKP's protected pages are recorded but not write-protected, because the interpreter has no
  stage-2 translation.

**Interpreter: AArch32 user mode** (`src/Aarch32.*`)
- An ERET to AArch32 user mode runs the existing ARM32 interpreter.
- SVCs, aborts, undefined instructions, FP traps and interrupts return to EL1 through the
  lower-EL AArch32 vectors.
- This needs the kernel at EL1, so on the interpreter it needs `--samsung-rkp`.

**Interpreter: fixes found in review**
- Exceptions are counted exactly, per core.
- The fault-loop guard counts only the same fault repeating. Before, ordinary page faults and
  system calls would have stopped a real boot.
- HVC and SMC at EL0 are undefined instructions.
- ARM32 stores break AArch64 exclusive reservations.

## How it is tested

GitHub Actions (`.github/workflows/build.yml`) builds and tests on a Windows runner on every push:

| Test | What it checks |
| --- | --- |
| `tools/smoke-test.py` | Boots a stub kernel, drives the control socket, checks the RAM dump and its refusal to overwrite, opens the window. With `--launcher`, also boots a stub firmware folder through `run-stock.ps1`. |
| `tools/test-cpu-modes.py` | 20 checks on `tools/tests/cpu-modes.img`: EL1 boot, HVC to PSCI and RKP, the AArch32 register, FP and TLS handover, ARM and Thumb, SVC, undefined instruction, instruction abort, a timer interrupt from Thumb code, 5000 system calls in a row, and HVC/SMC at AArch64 EL0. |
| `tools/test-snapshot-32bit.py` | Saves a snapshot while a 32-bit program runs, opens it in a new process, and checks that the program goes on with its registers intact. |
| `tools/test-build-firmware.py` | The builder's zip, `.tar.md5` and lz4 handling (frames, legacy, skippable) and sparse disk copies, on synthetic Samsung-style archives. |

The workflow repeats the setup as a user would: `setup.ps1`, Windows PowerShell 5.1 and plain
Windows Python. The `.exe` is uploaded as the `dm2q-emu-windows-x64` artifact.
`tools/tests/build-cpu-modes.sh` rebuilds the test image; it needs the aarch64 and
arm-linux-gnueabihf binutils.

Two reviews of the Windows-specific code and the interpreter changes found 12 issues. All are
fixed or documented here.

## Known limits and open questions

- **The macOS build is unverified.** The Apple branches of `HostOs.cpp`, `Lz4.cpp` and
  `HostNet.cpp`, and the Apple part of `CMakeLists.txt`, have not been compiled since the port.
  The macOS CI job was removed: GitHub had no Apple silicon runner for it, and the fork targets
  Windows. Build on a Mac before relying on it there.
- **Missing on Windows:** hardware video decoding (VideoToolbox), the Metal GPU backend (the
  software rasteriser is used) and live snapshots (`dm2q-ctl.py --snapshot` needs HVF).
  `--control FIFO` and `--console-input FIFO` are also missing, because Windows has no FIFOs.
- **RKP write protection:** as above, protected pages are recorded but not enforced. A write
  that RKP would refuse goes through instead of stopping the machine.
- **AArch32 limits:** it is refused under the boot chain (`--boot-chain`, `--boot-tz`), because
  exception routing there goes through EL2 and EL3. Without `--samsung-rkp` the kernel runs at
  EL2, and AArch32 user mode is not supported in that mode.
- **Control port access:** any program on the PC can reach the control port on 127.0.0.1.
- **Earlier warnings:** the code has had a few compiler warnings since before the port
  (`SysReg.cpp` unused functions, `Scm.cpp` array bounds under GCC).
- **Speed:** a JIT for x86-64 hosts would be the big speed-up. That is a separate project.
- **Development environment:** Wine does not start in the cloud container used so far, so
  Windows behaviour is tested only through GitHub Actions and on the real PC.

## Commits

| Commit | Change |
| --- | --- |
| `f8ab788` | Windows build on the software interpreter |
| `9356af5` | Windows runtime fixes from the first review |
| `1b00641` | GitHub Actions build and smoke tests |
| `7bd8fd9` | PowerShell setup without MSYS2 |
| `9fef1ae` | CI uses the Python `setup.ps1` picked |
| `7acc881` | Builder refuses firmware for other phones |
| `ac61f94` | CI builds Windows only |
| `58a200f` | Samsung RKP and AArch32 user mode on the interpreter |
| `3e14eaa` | Exception accounting and AArch32 fixes from the second review |
