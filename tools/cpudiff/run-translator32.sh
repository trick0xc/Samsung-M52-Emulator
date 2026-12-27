#!/usr/bin/env bash
# Sorteia programas A32 e T32 e compara o tradutor de 32 bits com o Arm32::Step (estado inteiro e memória).
# Uso (Git Bash, na raiz): bash tools/cpudiff/run-translator32.sh [BUILD_DIR] [PROGRAMAS] [PROCESSOS]
B=${1:-build-windows-yupik}; N=${2:-400000}; P=${3:-6}; R=$(cygpath -m "$PWD"); O=run-m52/cpudiff; mkdir -p $O
LIBS=$(grep -A14 '^build dm2q-emu.exe' $B/build.ninja | grep LINK_LIBRARIES | sed 's/.*= *libdm2q-core.a//')
FLAGS=$(grep -m1 ' FLAGS = ' $B/build.ninja | sed 's/.*FLAGS = //'); DEFS=$(grep -m1 'DEFINES = ' $B/build.ninja | sed 's/.*DEFINES = //')
MSYSTEM=UCRT64 /d/msys64/usr/bin/bash.exe -lc "cd '$R' && g++ $DEFS $FLAGS -Isrc/Include tools/cpudiff/translator32-fuzz.cpp $B/libdm2q-core.a $LIBS -o $B/translator32-fuzz.exe" || exit 1
for i in $(seq $P); do $B/translator32-fuzz.exe $N $((RANDOM*7+i)) > $O/tradutor32-$i.txt 2>&1 & done; wait
grep -h comparadas $O/tradutor32-?.txt; grep -h -A12 DIFERE $O/tradutor32-?.txt | cut -c1-600 | head -${LINHAS:-60}
