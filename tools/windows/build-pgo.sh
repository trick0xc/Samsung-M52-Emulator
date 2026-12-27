#!/bin/bash
# Profile-guided build of the M52 (yupik) emulator: instrument, train on the M52 kernel boot, rebuild with the profile.
# Run from the MSYS2 UCRT64 shell at the repository root:
#   bash tools/windows/build-pgo.sh
# PGO_INPUTS is the folder tools/build-firmware.py made from the M52 firmware, PGO_DIR the build folder. PGO_NATIVE=OFF makes
# an exe that also runs on other processors than this computer's.
#
# Since the A64 translator does most of the work, this gains about 3% (2026-12-27, 4e8 instructions of the running phone).
# With the interpreter alone it was much more. Measured on 2026-12-19 (fixed 1.5e9-instruction M52 boot, same guest nanoseconds in every build): original 149.7 s,
# LTO + native 93.3 s, this PGO build 80.0 s (1.87x). PGO together with LTO builds but the exe crashes at start (a host
# pointer that equals the guest address in Mmu::Read), so this script keeps LTO off. Rerun it after code changes: a stale
# profile still builds (-fprofile-correction) but helps less.
set -euo pipefail

DIR=${PGO_DIR:-build-windows-yupik-pgo}
INSTRUCTIONS=${PGO_TRAIN_INSTRUCTIONS:-1500000000}
INPUTS=${PGO_INPUTS:-boot-inputs/M52}
JOBS=${PGO_JOBS:-$(nproc)}
NATIVE=${PGO_NATIVE:-ON}

for file in Image dtb-m52.dtb ramdisk.cpio cmdline; do
    [ -f "$INPUTS/$file" ] || { echo "build-pgo: missing $INPUTS/$file (the M52 boot inputs train the profile)"; exit 1; }
done

configure() {
    cmake -S . -B "$DIR" -G Ninja -DDM2Q_SOC=yupik -DDM2Q_NATIVE_CPU="$NATIVE" -DDM2Q_LTO=OFF \
        -DCMAKE_CXX_FLAGS="$1" -DCMAKE_EXE_LINKER_FLAGS="$2" > /dev/null
}

boot() {
    MSYS_NO_PATHCONV=1 "./$DIR/dm2q-emu.exe" --backend interpreter --display headless --samsung-rkp --arm32 --cores 8 \
        --kernel "$INPUTS/Image" --dtb "$INPUTS/dtb-m52.dtb" --initrd "$INPUTS/ramdisk.cpio" \
        --append "$(cat "$INPUTS/cmdline") initcall_debug" --keybox tools/macos/aosp-keybox.xml --log error --max "$1"
}

echo "build-pgo: 1/3 instrumented build in $DIR"
find "$DIR" -name '*.gcda' -delete 2>/dev/null || true
configure "-fprofile-generate -fprofile-update=single" "-fprofile-generate"
cmake --build "$DIR" -j "$JOBS"

echo "build-pgo: 2/3 training on $INSTRUCTIONS instructions of the M52 boot"
boot "$INSTRUCTIONS" | grep -E '^(retired|guest|reason)'

# Optional second workload, eight cores running user code: PGO_TRAIN_SNAPSHOT (with PGO_TRAIN_INITRD and PGO_TRAIN_DISK).
if [ -n "${PGO_TRAIN_SNAPSHOT:-}" ]; then
    MSYS_NO_PATHCONV=1 "./$DIR/dm2q-emu.exe" --backend interpreter --display headless --samsung-rkp --arm32 --cores 8 --ram "${PGO_TRAIN_RAM:-4G}" \
        --kernel "$INPUTS/Image" --dtb "$INPUTS/dtb-m52.dtb" --initrd "$PGO_TRAIN_INITRD" --append "$(cat "$INPUTS/cmdline")" \
        --keybox tools/macos/aosp-keybox.xml --disk "$PGO_TRAIN_DISK" --disk-read-only --snapshot-load "$PGO_TRAIN_SNAPSHOT" \
        --snapshot-ignore-disk --log error --max "${PGO_TRAIN_SNAPSHOT_INSTRUCTIONS:-900000000}" | grep -E '^(retired|guest|reason)'
fi

echo "build-pgo: 3/3 optimised build from the profile"
configure "-fprofile-use -fprofile-correction -Wno-missing-profile -Wno-error=coverage-mismatch" "-fprofile-use"
cmake --build "$DIR" -j "$JOBS"

echo "build-pgo: check"
boot 3000000 | grep -q 'instruction budget exhausted' && echo "build-pgo: ok, $DIR/dm2q-emu.exe" || { echo "build-pgo: the optimised exe did not finish a short run"; exit 1; }
