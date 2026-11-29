#!/usr/bin/env python3
"""Compare the board's CPU_SELFTEST output with the host C core.

    python tools/capture.py live --reset --seconds 90     (CPU_SELFTEST 1 build)
    python tools/cpu_verify.py [capture/live.bin]

The board prints the self-test summary ("ST done cases N bad M") and then one
line per frame, "V <frame> ram=<fnv> cs=<fnv>", for SMB run with the host
test's scripted input. This script builds and runs tools/host_test/harness.c
(-DNEW, the C core) for the same frames and compares RAM and CPU+PPU state
hashes frame by frame.
"""
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HT = os.path.join(ROOT, "tools", "host_test")


def main():
    path = sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, "capture", "live.bin")
    text = open(path, "rb").read().decode("latin-1")
    st = re.findall(r"ST done cases ([0-9A-F]+) bad ([0-9A-F]+)", text)
    for bad in re.findall(r"^(?:[0-9a-f]{8} )?([0-9A-F]{2} [0-9A-F]{2} C .*)$", text, re.M):
        print("self-test mismatch:", bad.strip())
    if st:
        print(f"self-test: {int(st[0][0], 16)} cases, {int(st[0][1], 16)} bad")
    else:
        print("self-test: no summary line found")
    board = {int(f): (r, c) for f, r, c in re.findall(r"^V (\d+) ram=([0-9a-f]{8}) cs=([0-9a-f]{8})", text, re.M)}
    end = re.search(r"V end cyc/op (\d+) instrs (\d+)", text)
    if not board:
        sys.exit("no frame lines found")
    n = max(board) + 1
    exe = os.path.join(HT, "h_verify.exe")
    subprocess.run(["gcc", "-O2", "-w", "-DNEW", "-Istub", "-I../..", "-I.", "harness.c", "ppu_host.c", "-o", exe],
                   cwd=HT, check=True)
    out = subprocess.run([exe, str(n)], cwd=HT, capture_output=True, text=True, check=True).stdout
    host = {int(f): (r, c) for f, r, c in re.findall(r"^(\d+) fb=\w+ ram=([0-9a-f]{8}) nt=\w+ sh=\w+ cs=([0-9a-f]{8})", out, re.M)}
    os.remove(exe)
    bad = [f for f in sorted(board) if host.get(f) != board[f]]
    print(f"frames: board {len(board)} (0..{n - 1}), mismatches {len(bad)}" + (f", first at frame {bad[0]}" if bad else ""))
    for f in bad[:5]:
        print(f"  frame {f}: board ram={board[f][0]} cs={board[f][1]}  host ram={host.get(f, ('?', '?'))[0]} cs={host.get(f, ('?', '?'))[1]}")
    if end:
        print(f"board emulation: {end.group(1)} MCLK cycles per 6502 instruction, {end.group(2)} instructions")
    sys.exit(1 if bad or not st or int(st[0][1], 16) else 0)


if __name__ == "__main__":
    main()
