#!/bin/sh
# ANSI renderer test: decodes the byte stream and compares with the framebuffer. Usage: ansi.sh [frames]
cd "$(dirname "$0")"; P=../..
gcc -O2 -w -DPPU_PROF_OFF -Istub -I$P -I. ansi_test.c ppu_host.c -o ansi_test.exe || exit 1
for s in 1 2 3; do ./ansi_test.exe ${1:-3000} $s || exit 1; done
