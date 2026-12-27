#!/bin/sh
# Builds build-windows-m52/dm2q-emu.exe, the Galaxy M52 5G. For the Galaxy S23+:
#   DM2Q_BUILD_DIR=build-windows sh tools/windows/build.sh -DDM2Q_SOC=kalama
# Run it from an MSYS2 UCRT64 shell after
#   pacman -S --needed mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-cmake mingw-w64-ucrt-x86_64-ninja
# Extra arguments go to cmake, e.g. -DDM2Q_NATIVE_CPU=OFF for an .exe that runs on any x86-64 CPU.
set -eu
cd "$(dirname "$0")/../.."
case "${MSYSTEM:-}" in
    UCRT64|CLANG64|MINGW64) ;;
    *)
        echo 'Run this from an MSYS2 UCRT64 shell (Start menu: "MSYS2 UCRT64"); see README.md, Windows.' >&2
        exit 1
        ;;
esac
for tool in cmake ninja c++; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "$tool is missing; install the toolchain with:" >&2
        echo '  pacman -S --needed mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-cmake mingw-w64-ucrt-x86_64-ninja' >&2
        exit 1
    fi
done
dir=${DM2Q_BUILD_DIR:-build-windows-m52}
cmake -S . -B "$dir" -G Ninja -DCMAKE_BUILD_TYPE=Release "$@"
cmake --build "$dir" --parallel "${NUMBER_OF_PROCESSORS:-4}"
