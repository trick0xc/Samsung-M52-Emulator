#!/usr/bin/env bash
# Dois núcleos em paralelo com STL e LDA de 32 bits: algum tem de ver o store do outro. Uso: bash tools/cpudiff/run-ordem32.sh [BUILD_DIR] [RODADAS]
B=${1:-build-windows-yupik}; R=$(cygpath -m "$PWD")
LIBS=$(grep -A14 '^build dm2q-emu.exe' $B/build.ninja | grep LINK_LIBRARIES | sed 's/.*= *libdm2q-core.a//')
FLAGS=$(grep -m1 ' FLAGS = ' $B/build.ninja | sed 's/.*FLAGS = //'); DEFS=$(grep -m1 'DEFINES = ' $B/build.ninja | sed 's/.*DEFINES = //')
MSYSTEM=UCRT64 /d/msys64/usr/bin/bash.exe -lc "cd '$R' && g++ $DEFS $FLAGS -Isrc/Include tools/cpudiff/ordem32.cpp $B/libdm2q-core.a $LIBS -o $B/ordem32.exe" || exit 1
$B/ordem32.exe ${2:-2000000}
