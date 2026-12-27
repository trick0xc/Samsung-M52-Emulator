#!/usr/bin/env bash
# Como o run.sh, para o interpretador de 32 bits. Uso: bash tools/cpudiff/run-arm32.sh [BUILD_DIR] [COUNT]
B=${1:-build-windows-yupik}; N=${2:-8000}; R=$(cygpath -m "$PWD"); O=run-m52/cpudiff-arm32; mkdir -p $O
LIBS=$(grep -A14 '^build dm2q-emu.exe' $B/build.ninja | grep LINK_LIBRARIES | sed 's/.*= *libdm2q-core.a//')
FLAGS=$(grep -m1 ' FLAGS = ' $B/build.ninja | sed 's/.*FLAGS = //'); DEFS=$(grep -m1 'DEFINES = ' $B/build.ninja | sed 's/.*DEFINES = //')
MSYSTEM=UCRT64 /d/msys64/usr/bin/bash.exe -lc "cd '$R' && g++ $DEFS $FLAGS -Isrc/Include tools/cpudiff/runner-arm32.cpp $B/libdm2q-core.a $LIBS -o $B/cpudiff-runner-arm32.exe" || exit 1
rm -f $O/*.txt
for m in arm thumb; do for k in geral fp; do for s in 1 2; do python tools/cpudiff/cpudiff-arm32.py $B/cpudiff-runner-arm32.exe --mode $m --class $k --count $N --seed $((RANDOM+s)) > $O/$m-$k-$s.txt 2>&1 & done; done; done; wait
head -qn1 $O/*.txt
