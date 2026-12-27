#!/usr/bin/env bash
# Sorteia instruções A64 e compara o tradutor com o intérprete. Uso (Git Bash, na raiz): bash tools/cpudiff/run-translator.sh [BUILD_DIR] [COUNT]
B=${1:-build-windows-yupik}; N=${2:-4000000}; R=$(cygpath -m "$PWD"); O=run-m52/cpudiff; mkdir -p $O
LIBS=$(grep -A14 '^build dm2q-emu.exe' $B/build.ninja | grep LINK_LIBRARIES | sed 's/.*= *libdm2q-core.a//')
FLAGS=$(grep -m1 ' FLAGS = ' $B/build.ninja | sed 's/.*FLAGS = //'); DEFS=$(grep -m1 'DEFINES = ' $B/build.ninja | sed 's/.*DEFINES = //')
MSYSTEM=UCRT64 /d/msys64/usr/bin/bash.exe -lc "cd '$R' && g++ $DEFS $FLAGS -Isrc/Include tools/cpudiff/translator-fuzz.cpp $B/libdm2q-core.a $LIBS -o $B/translator-fuzz.exe" || exit 1
for i in 1 2 3 4 5 6; do $B/translator-fuzz.exe $N $((RANDOM*7+i)) > $O/tradutor-$i.txt 2>&1 & done; wait
grep -h comparadas $O/tradutor-?.txt; grep -h -A4 DIFERE $O/tradutor-?.txt | head -${LINHAS:-60}
