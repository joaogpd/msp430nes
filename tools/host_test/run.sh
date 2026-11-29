#!/bin/sh
# Host differential test (gcc, e.g. MSYS2 ucrt64). Needs nes/rom_data.h.
# OLD = original switch core, NEW_NOIDLE = table core without idle skip, NEW = table core.
# Prints per-frame hashes of the framebuffer, RAM and nametables; OLD vs NEW_NOIDLE must match
# including registers, OLD vs NEW must match on fb/ram/nt.
cd "$(dirname "$0")"
P=../..
for m in OLD NEW_NOIDLE NEW; do
  gcc -O2 -w -D$m -Istub -I$P -I. harness.c ppu_host.c -o h_$m.exe || exit 1
  ./h_$m.exe ${1:-1500} | tr -d '\r' > out_$m.txt
done
cmp out_OLD.txt out_NEW_NOIDLE.txt && echo "NEW_NOIDLE == OLD"
cut -d' ' -f1-4 out_OLD.txt > a.tmp; cut -d' ' -f1-4 out_NEW.txt > b.tmp
cmp a.tmp b.tmp && echo "NEW == OLD (fb, ram, nt)"
rm -f a.tmp b.tmp
