#!/usr/bin/env bash
# Mede o tradutor de 32 bits contra o Arm32::Step em código compilado pelo clang do NDK (bench32/kernels.c), em Thumb-2 e em ARM.
# Uso (Git Bash, na raiz): bash tools/cpudiff/run-bench32.sh [BUILD_DIR]
B=${1:-build-windows-yupik}; R=$(cygpath -m "$PWD")
bash tools/cpudiff/bench32/build.sh $B/bench32 2> $B/bench32.log || { cat $B/bench32.log; exit 1; }
LIBS=$(grep -A14 '^build dm2q-emu.exe' $B/build.ninja | grep LINK_LIBRARIES | sed 's/.*= *libdm2q-core.a//')
FLAGS=$(grep -m1 ' FLAGS = ' $B/build.ninja | sed 's/.*FLAGS = //'); DEFS=$(grep -m1 'DEFINES = ' $B/build.ninja | sed 's/.*DEFINES = //')
MSYSTEM=UCRT64 /d/msys64/usr/bin/bash.exe -lc "cd '$R' && g++ $DEFS $FLAGS -Isrc/Include tools/cpudiff/translator32-bench.cpp $B/libdm2q-core.a $LIBS -o $B/translator32-bench.exe" || exit 1
for m in thumb arm; do echo "== $m"; $B/translator32-bench.exe $B/bench32/kernels-$m.bin; done
