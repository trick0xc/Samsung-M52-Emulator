#!/bin/sh
# Runs the emulator on Windows from an MSYS2 UCRT64 shell. Windows has no hypervisor for ARM64
# guests, so the guest runs on the software interpreter and the GPU on the software rasteriser.
set -eu
cd "$(dirname "$0")/../.."
firmware=boot-inputs/stock
if [ "${1:-}" = "--firmware" ]; then
    firmware="${2:?--firmware needs a directory}"
    shift 2
fi
for input in Image dtb-dm2q.dtb ramdisk.cpio disk.img cmdline; do
    if [ ! -f "$firmware/$input" ]; then
        echo "Missing $firmware/$input (build it with python3 tools/build-firmware.py ZIP $firmware)" >&2
        exit 1
    fi
done
if [ ! -x build-windows/dm2q-emu.exe ]; then
    echo 'Build first with sh tools/windows/build.sh' >&2
    exit 1
fi
mkdir -p run-windows
disk="run-windows/$(basename "$firmware")-disk.img"
if [ ! -f "$disk" ]; then
    # NTFS has no copy-on-write clones, so the working disk is a full copy of disk.img.
    echo "Copying $firmware/disk.img to $disk (first launch only; needs as much free space as disk.img)"
    cp "$firmware/disk.img" "$disk.partial"
    mv "$disk.partial" "$disk"
fi
capture=""
if [ "${DM2Q_CAPTURE:-0}" = 1 ]; then
    capture="--display-out $(cygpath -m "run-windows/$(basename "$firmware")-frames")"
fi
keybox="${DM2Q_KEYBOX:-tools/macos/aosp-keybox.xml}"
control="tcp:${DM2Q_CONTROL_PORT:-5600}"
echo "Control socket: $control (python3 tools/dm2q-ctl.py --socket $control ...)"
# MSYS2 rewrites arguments that look like POSIX paths when it starts a Windows program, which
# would mangle the kernel command line. Turn that off and hand the emulator Windows paths.
winpath() { cygpath -m "$1"; }
MSYS2_ARG_CONV_EXCL='*'
export MSYS2_ARG_CONV_EXCL
exec build-windows/dm2q-emu.exe --backend interpreter --display window --samsung-rkp --arm32 --cores "${DM2Q_CORES:-8}" \
    --kernel "$(winpath "$firmware/Image")" --dtb "$(winpath "$firmware/dtb-dm2q.dtb")" \
    --initrd "$(winpath "$firmware/ramdisk.cpio")" --disk "$(winpath "$disk")" --keybox "$(winpath "$keybox")" \
    --append "$(cat "$firmware/cmdline")" \
    --control-socket "$control" \
    $capture "$@"
