#!/bin/sh
# ANSI renderer test: decodes the byte stream and compares with the framebuffer. Usage: ansi.sh [frames]
cd "$(dirname "$0")"; P=../..
# every width: 64 (exact fit) and wider terminals (nothing may be left past column 64)
for w in 64 100; do
  gcc -O2 -w -DPPU_PROF_OFF -DTERM_W=$w -Istub -I$P -I. ansi_test.c ppu_host.c -Wl,--stack,268435456 -o ansi_test.exe || exit 1
  echo "terminal width $w"
  for s in 1 2 3; do ./ansi_test.exe ${1:-3000} $s || exit 1; done
done
