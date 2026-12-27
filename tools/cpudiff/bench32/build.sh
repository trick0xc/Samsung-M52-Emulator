#!/usr/bin/env bash
# Compila kernels.c com o clang do NDK, em Thumb-2 e em ARM. Uso: bash build.sh DESTINO
N=${NDK:-/d/tools/android-sdk/ndk/27.2.12479018}/toolchains/llvm/prebuilt/windows-x86_64/bin
H=$(cd "$(dirname "$0")" && pwd); D=${1:-.}; mkdir -p "$D"
for m in thumb arm; do
  "$N/clang.exe" --target=armv7a-linux-androideabi30 -m$m -O2 -fno-vectorize -fno-slp-vectorize -ffreestanding -fno-builtin -nostdlib -static -fno-pic -fno-pie -no-pie \
    -fno-unwind-tables -fno-asynchronous-unwind-tables -Wl,-T,"$(cygpath -m "$H/image.ld")" -Wl,--build-id=none -o "$(cygpath -m "$D")/kernels-$m.elf" "$(cygpath -m "$H/kernels.c")" || exit 1
  "$N/llvm-objcopy.exe" -O binary "$(cygpath -m "$D")/kernels-$m.elf" "$(cygpath -m "$D")/kernels-$m.bin"
done
