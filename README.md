# Samsung-Phone-Emulator

This fork adds the **Samsung Galaxy M52 5G** (SM-M526B, Snapdragon 778G / SM7325 "Yupik") on
Windows to [Reveny's Samsung-Phone-Emulator](https://github.com/reveny/Samsung-Phone-Emulator).
Start at [Galaxy M52 5G on Windows](#galaxy-m52-5g-on-windows). The rest of this file is about the
original Galaxy S23 target.

This project is an emulator for the Samsung Galaxy S23 (SM-S916B, codename `dm2q`)
which has a Qualcomm Snapdragon 8 Gen 2 (SM8550, "Kalama").

This emulator runs on Apple silicon Macs (arm64) and runs the unmodified stock firmware.
It specifically does not modify the rom and rather emulates every needed hardware device.
An experimental Windows build runs without it; see
[Galaxy S23+ on Windows (experimental)](#galaxy-s23-on-windows-experimental).

## Galaxy M52 5G on Windows

The emulator runs the phone's stock firmware unmodified. You bring the firmware; everything else is
built from it. No Samsung or Qualcomm file is in this repository.

You need:

- Windows 10 version 1803 or later, 64-bit, with 16 GB of RAM. The phone has 8 GiB of its own.
- A graphics card with OpenGL 4.6. Without one the GPU is drawn by the processor, far slower.
- Python 3.8 or later: `winget install -e --id Python.Python.3.12`.
- About 45 GB free while the firmware is unpacked, and about 25 GB afterwards.
- The stock firmware of the **SM-M526B**, as a zip or as a folder with its `AP_`, `BL_`, `CP_` and
  `CSC_` `.tar.md5` files. It was built and tested with `M526BXXS7CYD2` (Android 13, ZTO). Other
  Android 13 versions of the same phone have not been tried.

Get `dm2q-emu.exe` from the `dm2q-emu-m52-windows-x64` artifact of the latest **Build** run in the
Actions tab and put it in `build-windows-m52\`. Then, in PowerShell, from the repository root:

```powershell
powershell -ExecutionPolicy Bypass -File tools\windows\setup.ps1
py tools\build-firmware.py PATH\TO\FIRMWARE boot-inputs\M52
powershell -ExecutionPolicy Bypass -File tools\windows\run-m52.ps1 -Firmware boot-inputs\M52
```

The first boot is the long one: Android compiles its apps, as a new phone does. Closing the window
saves the phone, and the next launch opens it where it was. `-ColdBoot` restarts it instead. The mouse
is the touchscreen, `P` is the power key, and Page Up and Page Down are the volume keys.

What works: boot to the setup wizard, display, touch, GPU through the PC's graphics card, sound on the
PC's speakers, encrypted storage, keymaster, battery and charger, save and resume.

What does not work yet, or has not been confirmed:

- Wi-Fi: the driver starts and stops cleanly. Joining a network has not been tried since that was fixed.
- Bluetooth: its service crashes when it starts. A fix waits for a test in the `bluetooth-nfc` branch.
- Hardware video decoding.
- Sound breaks up while the phone is busy, above all right after the first boot.

Left out on purpose, since this runs on a PC: the cameras take no pictures. There is no modem either (calls, SIM, mobile
data), fingerprint reader, NFC or GPS.

[docs/M52-pendencias.md](docs/M52-pendencias.md) lists what is left and how to go on, and
[docs/M52-notas-tecnicas.md](docs/M52-notas-tecnicas.md) what is known about the hardware (both in Portuguese).

To build the .exe yourself, use an MSYS2 UCRT64 shell with the packages listed under
[Get dm2q-emu.exe](#get-dm2q-emuexe):

```sh
sh tools/windows/build.sh
```

`tools/windows/build-pgo.sh` makes one about 3% faster, trained on the M52's own boot.

## Highlights

- Arm64 emulation runs natively through hypervisor.framework. 32 bit parts of the os
  run through an interpreter. Another software interpreter handles EL3/secure code
  for the boot chain. (only for testing)
- Runs the stock firmware without any modifications.
- MDSS/DSI command-mode pipeline with the S6E3FAC panel
  (1080×2340, 120 Hz), UBWC scanout, partial updates and tear-check timing.
- Adreno 740 model (PM4/CP, ir3 shaders, GMEM/sysmem, MSAA, UBWC,
  ASTC) with a software reference rasteriser and a Metal backend. Vulkan and
  GLES both work in the guest.
- UFS with inline crypto engine (ICE) and file based encryption.
- Emulated QTEE with Samsung KeyMint, the `keymaster64`
  StrongBox app on the secure processor (SPU), Weaver on the eSE, key
  attestation, device-ID attestation, and a verified-boot root of trust.
  `--lock-state locked` (default) boots green/locked with the real vbmeta
  digest.
- GLINK, FastRPC and remote processor lifecycle for ADSP/CDSP/SLPI,
  enough for the Samsung camera provider to enumerate all four cameras.
- Touchscreen, buttons, and a sensor hub
  (accelerometer, gyroscope, magnetometer, pressure, light/proximity, hall,
  grip) controlled through a control socket.
- DWC3 controller, MAX77705 Type-C and an emulated USB host, so
  Android's own "Allow USB debugging?" flow works and `adb` connects from the
  Mac.
- Snapshots to save and resume a running machine.

## Requirements

- A Mac with Apple silicon 16 GB RAM or more
- Xcode command-line tools, CMake 3.20+ and Ninja
- Python 3 (for the firmware builder and control tool)
- A stock firmware package for the SM-S916B (not included, see below)

## Build

```sh
sh tools/macos/build.sh
```

This configures `build-macos/`, builds `dm2q-emu` and signs it with the
Hypervisor entitlement.

## Firmware

No Samsung or Qualcomm firmware is distributed with this project. Build the
boot inputs from your own copy of a stock firmware package (the `BL_`, `AP_`,
`CP_` and `CSC_` archives):

```sh
python3 tools/build-firmware.py PATH/TO/FIRMWARE.zip boot-inputs/MYFIRMWARE
```

This extracts `Image`, `dtb-dm2q.dtb`, `ramdisk.cpio`, `cmdline` and a GPT
`disk.img` into the directory. The inputs are never written to afterwards.

## Run

```sh
sh tools/macos/run-stock.sh --firmware boot-inputs/MYFIRMWARE
```

The launcher makes an APFS copy-on-write working disk in `run-macos/` on first
launch and reuses it afterwards. Extra arguments are passed to the emulator,
for example `--display headless --run-seconds 120` or
`--lock-state unlocked`.

Environment variables:

| Variable | Effect |
| --- | --- |
| `DM2Q_GPU_BACKEND` | `metal` (default) or `software` |
| `DM2Q_KEYBOX` | attestation keybox XML (default `tools/macos/aosp-keybox.xml`) |
| `DM2Q_CAPTURE=1` | also write frames as PNG to `run-macos/` |

The working disk keeps sidecar files next to it (`.efs-overlay`, `.k250a`,
`.hwvault`) that hold the factory efs data and secure-element state. Copy them
together with the disk image.

### Controlling a running emulator

```sh
python3 tools/dm2q-ctl.py --pwbtn --sleep 1000 --swipe 540 2000 540 600
python3 tools/dm2q-ctl.py --screenshot
python3 tools/dm2q-ctl.py --sensor accel 0 9.81 0
python3 tools/dm2q-ctl.py --snapshot run-macos/my.snap
python3 tools/dm2q-ctl.py --stats
```

Touch screen and keyboard controls also work. `--control-socket tcp:PORT` listens on
`127.0.0.1:PORT` instead of a unix socket; pass the same `tcp:PORT` to `dm2q-ctl.py --socket`.

### adb

Enable USB debugging in Developer options, then from the Mac:

```sh
adb connect 127.0.0.1:5555
```

Accept the "Allow USB debugging?" prompt on the emulated screen.

## Galaxy S23+ on Windows (experimental)

For the Galaxy M52 5G see [above](#galaxy-m52-5g-on-windows).

The Windows build runs the same emulator without Apple's Hypervisor.framework. Windows has no
hypervisor for ARM64 guests, so the guest's code is translated to x86-64, with an interpreter for
the rest, and the GPU model draws through OpenGL. `DM2Q_PARALLEL=1` gives each guest core its own
thread. It is slower than the Mac build.

The launchers boot the stock firmware with Samsung RKP and ARM32 userspace, as on the Mac. On
the interpreter, `--samsung-rkp` starts the kernel at EL1 and the emulator answers its HVC calls
in place of Samsung's hypervisor; the pages RKP protects are recorded but not write-protected,
since the interpreter has no stage-2 translation. ARM32 user mode runs on every core while the
kernel runs at EL1, which on the interpreter means with `--samsung-rkp`.
`tools/test-cpu-modes.py` checks both with a small test kernel. A full boot of the stock firmware
on the interpreter has not been tried yet; [docs/WindowsPort.md](docs/WindowsPort.md) records where
the port stands and what comes next.

Not available on Windows yet:

- Hardware video decoding (VideoToolbox) and the Metal GPU backend.
- `--control FIFO` and `--console-input FIFO`: Windows has no FIFOs. Use
  `--control-socket tcp:PORT` for control.

### Requirements

- Windows 10 version 1803 or later, 64-bit, with 16 GB RAM or more. The 8 GiB of guest RAM is
  committed up front, so RAM plus page file must cover it.
- Python 3.8 or later, for example `winget install -e --id Python.Python.3.12`.
- Free disk space for the unpacked firmware, `disk.img` and the emulator's working copy of it.
  Both disk images are sparse on NTFS, so they take about the space of the data in them rather
  than their full size.

### Get dm2q-emu.exe

GitHub Actions builds the .exe on every push (`.github/workflows/build.yml`) and smoke-tests it
with `tools/smoke-test.py`, which boots a stub kernel and needs no firmware. Open the latest run
of the **Build** workflow in the repository's Actions tab (signed in to GitHub), download the
`dm2q-emu-windows-x64` artifact, and put `dm2q-emu.exe` in `build-windows\`.

To build it yourself instead, install [MSYS2](https://www.msys2.org) and, in its **UCRT64** shell:

```sh
pacman -S --needed mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-cmake mingw-w64-ucrt-x86_64-ninja
DM2Q_BUILD_DIR=build-windows sh tools/windows/build.sh -DDM2Q_SOC=kalama
```

MSVC is not supported. To cross-compile from Linux, use
`-DCMAKE_TOOLCHAIN_FILE=tools/windows/mingw-w64-cross.cmake`.

### Set up and run from PowerShell

Windows blocks PowerShell scripts by default, so start them with `-ExecutionPolicy Bypass`. From
the repository root:

```powershell
powershell -ExecutionPolicy Bypass -File tools\windows\setup.ps1
py tools\build-firmware.py PATH\TO\FIRMWARE.zip boot-inputs\MYFIRMWARE
powershell -ExecutionPolicy Bypass -File tools\windows\run-stock.ps1 -Firmware boot-inputs\MYFIRMWARE
```

`setup.ps1` checks Python and memory, installs the `lz4` package the firmware builder uses, and
looks for `build-windows\dm2q-emu.exe`. It ends by printing the commands to run next: use the
Python command it shows (`py` on most installs, otherwise `python`), since that is the Python it
installed `lz4` into. On Windows the firmware builder reads the archives with Python's own modules,
so it needs no `unzip`, `tar` or `lz4` programs.

`run-stock.ps1` copies `disk.img` to `run-windows\` on the first launch. Arguments after
`-Firmware` go to the emulator, for example `--display headless --run-seconds 600`. In the window,
the mouse is the touchscreen, `P` is the power key, and Page Up and Page Down are the volume keys.
The emulator listens for control commands on `127.0.0.1:5600`, which `dm2q-ctl.py` uses by default
on Windows:

```powershell
py tools\dm2q-ctl.py --pwbtn --sleep 1000 --swipe 540 2000 540 600
```

Any program on the PC can reach that port. `DM2Q_CONTROL_PORT` changes it and `DM2Q_CORES`
sets the number of guest cores (default 8); `DM2Q_KEYBOX` and `DM2Q_CAPTURE` work as on the Mac.

### From MSYS2 instead

The same steps work in the MSYS2 UCRT64 shell with MSYS2's own tools
(`pacman -S --needed python unzip lz4`), `python3 tools/build-firmware.py ...` and
`sh tools/windows/run-stock.sh --firmware boot-inputs/MYFIRMWARE`. Its working disk is a full
copy of `disk.img`.

## Status

Working: boot to home screen, setup wizard, display and touch, GPU (Vulkan and
GLES), video decode, audio output path, storage encryption, lockscreen
credentials, KeyMint/StrongBox key attestation, USB adb, camera enumeration,
sensors, vibrator, thermal, snapshots.

Not yet emulated or incomplete:

- Cellular modem (no SIM, IMEI, calls or data)
- NFC, GNSS, fingerprint sensor
- Camera capture pipeline and preview
- Widevine L1 (playback is L3)
- Hexagon code on the DSPs (DSP skeleton libraries are not executed)
- Some Samsung-specific sensors (step counter, etc.)

The bundled keybox is the public AOSP software attestation key, so attestation
chains end at the AOSP test root. Any keybox works.

## Disclaimer

This project is not affiliated with Samsung, Qualcomm or Google. Trademarks
belong to their owners. You need your own legally obtained firmware to use it.

## Contact

- [GitHub Issues](https://github.com/reveny/Samsung-Phone-Emulator/issues)
- Email: contact@reveny.me
- Telegram Contact: https://t.me/revenyy
- Telegram Group: https://t.me/reveny1
- Twitter/X: https://x.com/whereisreveny