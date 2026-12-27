#!/usr/bin/env bash
# Como o run.sh, para memória, SP e desvios. Uso: bash tools/cpudiff/run-mem.sh [BUILD_DIR] [COUNT]
B=${1:-build-windows-yupik}; N=${2:-9000}; R=$(cygpath -m "$PWD"); O=run-m52/cpudiff-mem; mkdir -p $O
LIBS=$(grep -A14 '^build dm2q-emu.exe' $B/build.ninja | grep LINK_LIBRARIES | sed 's/.*= *libdm2q-core.a//')
FLAGS=$(grep -m1 ' FLAGS = ' $B/build.ninja | sed 's/.*FLAGS = //'); DEFS=$(grep -m1 'DEFINES = ' $B/build.ninja | sed 's/.*DEFINES = //')
MSYSTEM=UCRT64 /d/msys64/usr/bin/bash.exe -lc "cd '$R' && g++ $DEFS $FLAGS -Isrc/Include tools/cpudiff/runner-mem.cpp $B/libdm2q-core.a $LIBS -o $B/cpudiff-runner-mem.exe" || exit 1
rm -f $O/*.txt
for i in 1 2 3 4; do python tools/cpudiff/cpudiff-mem.py $B/cpudiff-runner-mem.exe --count $N --seed $((RANDOM+i)) > $O/$i.txt 2>&1 & done; wait
head -qn1 $O/*.txt; cat $O/*.txt | grep -oP 'recusadas pelo emulador: \K.*' | tr ' ' '\n' | awk -F= '{c[$1]+=$2} END{printf "recusadas:"; for(k in c) printf " %s=%d",k,c[k]; print ""}'
