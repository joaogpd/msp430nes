#!/bin/sh
# ANSI renderer test: decodes the byte stream and compares with the framebuffer. Usage: ansi.sh [frames]
# Both picture modes: 128x120 octants (64x30 cells) and native 256x240 (128x60 cells).
cd "$(dirname "$0")"; P=../..
# every width: exact fit and wider terminals (nothing may be left past the picture)
for w in 64 100; do
  gcc -O2 -w -DPPU_PROF_OFF -DTERM_W=$w -Istub -I$P -I. ansi_test.c ppu_host.c -Wl,--stack,268435456 -o ansi_test.exe || exit 1
  echo "octants, terminal width $w"
  for s in 1 2 3; do ./ansi_test.exe ${1:-3000} $s || exit 1; done
done
for w in 128 160; do
  gcc -O2 -w -DPPU_PROF_OFF -DNATIVE_TEST -DTERM_W=$w -Istub -I$P -I. ansi_test.c ppu_host.c -Wl,--stack,268435456 -o ansi_test_n.exe || exit 1
  echo "native, terminal width $w"
  for s in 1 2 3; do ./ansi_test_n.exe ${1:-3000} $s || exit 1; done
done
