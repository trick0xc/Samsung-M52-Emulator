#!/usr/bin/env bash
# Compila o runner contra a libdm2q-core.a do build e roda o cpudiff com várias sementes em paralelo.
# Uso (Git Bash, na raiz do repo): bash tools/cpudiff/run.sh [BUILD_DIR] [COUNT]
B=${1:-build-windows-yupik}; N=${2:-30000}; R=$(cygpath -m "$PWD"); O=run-m52/cpudiff; mkdir -p $O
LIBS=$(grep -A14 '^build dm2q-emu.exe' $B/build.ninja | grep LINK_LIBRARIES | sed 's/.*= *libdm2q-core.a//')
FLAGS=$(grep -m1 ' FLAGS = ' $B/build.ninja | sed 's/.*FLAGS = //'); DEFS=$(grep -m1 'DEFINES = ' $B/build.ninja | sed 's/.*DEFINES = //')
MSYSTEM=UCRT64 /d/msys64/usr/bin/bash.exe -lc "cd '$R' && g++ $DEFS $FLAGS -Isrc/Include tools/cpudiff/runner.cpp $B/libdm2q-core.a $LIBS -o $B/cpudiff-runner.exe" || exit 1
rm -f $O/*.txt; i=0
for spec in "fp 0 --nan" "fp 40" "int 0 --nan" "int 60" "fp 0" "all 25 --nan"; do
  set -- $spec; i=$((i+1)); cap=$2; k=$1; shift 2
  python tools/cpudiff/cpudiff.py $B/cpudiff-runner.exe --count $N --class $k --cap $cap --seed $((RANDOM+i)) $* > $O/$i-$k.txt 2>&1 &
done; wait
head -qn1 $O/*.txt; cat $O/*.txt | grep -oP 'recusadas pelo emulador: \K.*' | tr ' ' '\n' | awk -F= '{c[$1]+=$2} END{printf "recusadas:"; for(k in c) printf " %s=%d",k,c[k]; print ""}'
