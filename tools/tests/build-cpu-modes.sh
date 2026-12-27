#!/bin/sh
# Rebuilds cpu-modes.img from cpu-modes-a64.S and cpu-modes-a32.S. Needs the aarch64 and
# arm-linux-gnueabihf binutils (Debian/Ubuntu: binutils-aarch64-linux-gnu binutils-arm-linux-gnueabihf).
# The image is an arm64 Image: A64 code from offset 0, AArch32 code from 0x2000.
set -eu
cd "$(dirname "$0")"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
aarch64-linux-gnu-as cpu-modes-a64.S -o "$work/a64.o"
aarch64-linux-gnu-ld -Ttext=0x64000000 -e _head "$work/a64.o" -o "$work/a64.elf"
aarch64-linux-gnu-objcopy -O binary "$work/a64.elf" "$work/a64.bin"
arm-linux-gnueabihf-as cpu-modes-a32.S -o "$work/a32.o"
arm-linux-gnueabihf-ld -Ttext=0x64002000 -e a32_entry "$work/a32.o" -o "$work/a32.elf"
arm-linux-gnueabihf-objcopy -O binary "$work/a32.elf" "$work/a32.bin"
python3 - "$work/a64.bin" "$work/a32.bin" cpu-modes.img <<'PYTHON'
import sys
a64 = open(sys.argv[1], "rb").read()
a32 = open(sys.argv[2], "rb").read()
if len(a64) > 0x2000 or len(a32) > 0x1000: sys.exit("cpu-modes: code outgrew its slot (%d, %d bytes)" % (len(a64), len(a32)))
open(sys.argv[3], "wb").write(a64.ljust(0x2000, b"\0") + a32)
PYTHON
echo "cpu-modes.img: $(wc -c < cpu-modes.img) bytes"
