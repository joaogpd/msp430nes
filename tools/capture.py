#!/usr/bin/env python3
"""Read the emulator's terminal output without a human in the loop.

  python tools/capture.py log  [--file capture/terminal.log]
      Decode what PuTTY (or play.bat's inline terminal) logged. Works while someone is playing.

  python tools/capture.py live [--reset] [--seconds 6] [--keys "wait:2,tap:enter,wait:3,hold:d:4"] [--port COM4]
      Open the LaunchPad's UART directly (PuTTY must be closed), send Ctrl+L so the board repaints
      the whole screen, optionally play a key script, and capture.

Both print the window-title stats lines seen (newest last) and write capture/screen.png (the decoded
64x60 picture, scaled up), capture/stats.txt, and for live mode capture/live.bin (raw bytes).

Key script: comma-separated steps run in order:
  wait:S        pause S seconds
  tap:K         send key K once
  hold:K:S      send K every 30 ms for S seconds (the firmware treats repeats as held)
Keys: a single character (d, j, k, ...), or enter, space, up, down, left, right, ctrl-l.
"""
import argparse
import os
import re
import struct
import sys
import threading
import time
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "capture")
W, H = 64, 30

# PuTTY's default 16-colour palette; 16..255 are the standard xterm cube and grey ramp
PALETTE = [
    (0, 0, 0), (187, 0, 0), (0, 187, 0), (187, 187, 0), (0, 0, 187), (187, 0, 187), (0, 187, 187), (187, 187, 187),
    (85, 85, 85), (255, 85, 85), (85, 255, 85), (255, 255, 85), (85, 85, 255), (255, 85, 255), (85, 255, 255), (255, 255, 255),
]

_LV = [0, 95, 135, 175, 215, 255]
PALETTE += [(_LV[i // 36], _LV[i // 6 % 6], _LV[i % 6]) for i in range(216)]
PALETTE += [(8 + 10 * i,) * 3 for i in range(24)]

KEYS = {"enter": b"\r", "space": b" ", "up": b"\x1b[A", "down": b"\x1b[B", "right": b"\x1b[C", "left": b"\x1b[D",
        "ctrl-l": b"\x0c"}


class Screen:
    """The subset of a VT terminal the firmware's encoder emits (see tools/host_test/ansi_test.c)."""

    def __init__(self):
        self.reset()
        self.titles = []
        self.warnings = 0

    def reset(self):
        self.ch = [[" "] * W for _ in range(H)]
        self.fg = [[7] * W for _ in range(H)]
        self.bg = [[0] * W for _ in range(H)]
        self.dots = [[0] * W for _ in range(H)]
        self.r = self.c = 0
        self.wrap = False
        self.sfg, self.sbg = 7, 0

    def _blank(self, r, c):
        self.ch[r][c], self.fg[r][c], self.bg[r][c], self.dots[r][c] = " ", self.sfg, self.sbg, 0

    def _put(self, ch, dots=0):
        if self.wrap:
            self.c, self.r, self.wrap = 0, self.r + 1, False
        if self.r >= H:          # would scroll the picture: ignore, but count it
            self.warnings += 1
            return
        self.ch[self.r][self.c], self.fg[self.r][self.c], self.bg[self.r][self.c] = ch, self.sfg, self.sbg
        self.dots[self.r][self.c] = dots
        if self.c == W - 1:
            self.wrap = True
        else:
            self.c += 1

    def _csi(self, params, final):
        p = [int(x) if x else 0 for x in params.split(";")] if params else [0]
        p0 = p[0] or 1
        if final == "H":
            self.r = min((p[0] or 1) - 1, H - 1)
            self.c = min(((p[1] if len(p) > 1 else 0) or 1) - 1, W - 1)
            self.wrap = False
        elif final == "C":
            self.c = min(self.c + p0, W - 1)
            self.wrap = False
        elif final in "P@" and self.r < H:
            row = (self.ch[self.r], self.fg[self.r], self.bg[self.r], self.dots[self.r])
            self.wrap = False
            for arr, fill in zip(row, (" ", self.sfg, self.sbg, 0)):
                if final == "P":
                    arr[self.c:] = arr[self.c + p0:] + [fill] * min(p0, W - self.c)
                else:
                    arr[self.c:] = ([fill] * min(p0, W - self.c) + arr[self.c:])[:W - self.c]
        elif final == "J":
            for r in range(H):
                for c in range(W):
                    self._blank(r, c)
        elif final == "m":
            i = 0
            while i < len(p):
                v = p[i]
                if v in (38, 48) and i + 2 < len(p) and p[i + 1] == 5:
                    if v == 38:
                        self.sfg = p[i + 2]
                    else:
                        self.sbg = p[i + 2]
                    i += 3
                    continue
                if v == 0:
                    self.sfg, self.sbg = 7, 0
                elif 30 <= v <= 37:
                    self.sfg = v - 30
                elif 90 <= v <= 97:
                    self.sfg = v - 82
                elif 40 <= v <= 47:
                    self.sbg = v - 40
                elif 100 <= v <= 107:
                    self.sbg = v - 92
                i += 1
        else:
            self.warnings += 1

    def feed(self, data):
        i, n = 0, len(data)
        while i < n:
            b = data[i]
            if b == 0x1B:
                if i + 1 >= n:
                    break
                nxt = data[i + 1]
                if nxt == 0x5B:  # CSI
                    m = re.compile(rb"\x1b\[([?0-9;]*)([@-~])").match(data, i)
                    if not m:
                        break
                    params, final = m.group(1).decode(), chr(m.group(2)[0])
                    if not params.startswith("?"):
                        self._csi(params, final)
                    i = m.end()
                elif nxt == 0x5D:  # OSC ... BEL or ST
                    end = data.find(b"\x07", i)
                    st = data.find(b"\x1b\\", i)
                    if end < 0 or (0 <= st < end):
                        end = st
                    if end < 0:
                        break
                    text = data[i + 2:end].decode("utf-8", "replace")
                    if text.startswith("0;") or text.startswith("2;"):
                        self.titles.append(text[2:])
                    i = end + (1 if data[end] == 0x07 else 2)
                else:
                    i += 2
            elif b == 0x0D:
                self.c, self.wrap = 0, False
                i += 1
            elif b == 0x0A:
                self.r += 1
                i += 1
            elif b == 0x20:
                self._put(" ")
                i += 1
            elif b == 0xE2 and i + 2 < n:
                if data[i + 1] == 0x96:
                    self._put("U" if data[i + 2] == 0x80 else "L")
                else:   # Braille U+2800..28FF: 2x4 dots
                    self._put("B", ((data[i + 1] - 0xA0) << 6) | (data[i + 2] - 0x80))
                i += 3
            else:
                i += 1

    def pixels(self):
        """64x60 grid of palette indices."""
        px = [[0] * W for _ in range(H * 2)]
        for r in range(H):
            for c in range(W):
                ch, f, b = self.ch[r][c], self.fg[r][c], self.bg[r][c]
                top, bot = (f, b) if ch == "U" else (b, f) if ch == "L" else (b, b)
                px[2 * r][c], px[2 * r + 1][c] = top, bot
        return px


    def pixels_hi(self):
        """128x120 grid of palette indices (2 columns and 4 rows per cell; Braille dots at full detail)."""
        px = [[0] * (2 * W) for _ in range(H * 4)]
        # Braille dot bit -> (column, row)
        pos = {0: (0, 0), 1: (0, 1), 2: (0, 2), 3: (1, 0), 4: (1, 1), 5: (1, 2), 6: (0, 3), 7: (1, 3)}
        for r in range(H):
            for c in range(W):
                ch, f, b = self.ch[r][c], self.fg[r][c], self.bg[r][c]
                cell = [[b] * 2 for _ in range(4)]
                if ch == "B":
                    for bit, (dx, dy) in pos.items():
                        if self.dots[r][c] >> bit & 1:
                            cell[dy][dx] = f
                elif ch in "UL":
                    top, bot = (f, b) if ch == "U" else (b, f)
                    cell = [[top] * 2, [top] * 2, [bot] * 2, [bot] * 2]
                for dy in range(4):
                    for dx in range(2):
                        px[4 * r + dy][2 * c + dx] = cell[dy][dx]
        return px


def write_png(path, px, scale=8):
    h, w = len(px), len(px[0])
    raw = bytearray()
    for row in px:
        line = bytearray()
        for v in row:
            line += bytes(PALETTE[v & 255]) * scale
        for _ in range(scale):
            raw += b"\x00" + line
    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)
    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w * scale, h * scale, 8, 2, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(bytes(raw), 6)) + chunk(b"IEND", b"")
    with open(path, "wb") as f:
        f.write(png)


def decode_and_report(data, label):
    # Decode from the last full clear (ESC[2J) so the picture is complete without the whole history
    start = data.rfind(b"\x1b[2J")
    scr = Screen()
    scr.feed(data[max(start, 0):])
    titles = [m.decode("utf-8", "replace") for m in re.findall(rb"\x1b\][02];([^\x07\x1b]*)", data)]
    os.makedirs(OUT, exist_ok=True)
    png = os.path.join(OUT, "screen.png")
    write_png(png, scr.pixels_hi(), 4)
    with open(os.path.join(OUT, "stats.txt"), "w", encoding="utf-8") as f:
        f.write("\n".join(titles) + "\n")
    print(f"{label}: {len(data)} bytes, {len(titles)} title updates"
          + ("" if start >= 0 else " (no full repaint seen: picture may be incomplete)")
          + (f", {scr.warnings} decoder warnings" if scr.warnings else ""))
    for t in titles[-8:]:
        print("  " + t)
    print(f"picture: {png}")


def find_port():
    from serial.tools import list_ports
    ports = list(list_ports.comports())
    for p in ports:
        if "MSP Application UART" in (p.description or ""):
            return p.device
    for p in ports:
        if "2047:0013" in (p.hwid or "") and "x.2" in (p.hwid or ""):
            return p.device
    return None


def run_script(ser, script, stop):
    for step in [s.strip() for s in script.split(",") if s.strip()]:
        if stop.is_set():
            return
        parts = step.split(":")
        kind = parts[0]
        if kind == "wait":
            time.sleep(float(parts[1]))
            continue
        key = KEYS.get(parts[1].lower(), parts[1].encode())
        if kind == "tap":
            ser.write(key)
        elif kind == "hold":
            end = time.time() + float(parts[2])
            while time.time() < end and not stop.is_set():
                ser.write(key)
                time.sleep(0.03)
        else:
            print(f"unknown step: {step}", file=sys.stderr)


def live(args):
    import serial
    port = args.port or find_port()
    if not port:
        sys.exit("LaunchPad UART not found (is it plugged in?)")
    if args.reset:
        # Reload the firmware so the game starts from power-on (otherwise a scripted Enter may pause a running game)
        import subprocess
        dslite = r"C:\ti\ccs1250\ccs\ccs_base\DebugServer\bin\DSLite.exe"
        r = subprocess.run([dslite, "load", "-c", os.path.join(ROOT, "targetConfigs", "MSP430FR5994.ccxml"),
                            "-f", os.path.join(ROOT, "Debug", "nes.out")], capture_output=True, text=True)
        if r.returncode != 0:
            sys.exit("DSLite load failed:\n" + r.stdout[-2000:] + r.stderr[-2000:])
    try:
        ser = serial.Serial(port, args.baud, timeout=0.05)
    except serial.SerialException as e:
        sys.exit(f"cannot open {port}: {e}\nIf PuTTY is open, use: python tools/capture.py log")
    data = bytearray()
    stop = threading.Event()
    with ser:
        ser.reset_input_buffer()
        ser.write(b"\x0c")                      # Ctrl+L: board clears the terminal and resends every cell
        worker = threading.Thread(target=run_script, args=(ser, args.keys or "", stop), daemon=True)
        worker.start()
        end = time.time() + args.seconds
        while time.time() < end:
            data += ser.read(4096)
        stop.set()
        worker.join(1)
    os.makedirs(OUT, exist_ok=True)
    with open(os.path.join(OUT, "live.bin"), "wb") as f:
        f.write(data)
    decode_and_report(bytes(data), f"live {port} @ {args.baud}, {args.seconds}s")


def from_log(args):
    path = args.file or os.path.join(OUT, "terminal.log")
    if not os.path.exists(path):
        sys.exit(f"{path} not found: start the terminal with play.bat (it turns logging on)")
    with open(path, "rb") as f:
        data = f.read()
    decode_and_report(data, path)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="mode", required=True)
    lv = sub.add_parser("live")
    lv.add_argument("--seconds", type=float, default=6.0)
    lv.add_argument("--keys", default="")
    lv.add_argument("--port")
    lv.add_argument("--baud", type=int, default=115200)
    lv.add_argument("--reset", action="store_true", help="reload Debug/nes.out with DSLite first (starts from power-on)")
    lg = sub.add_parser("log")
    lg.add_argument("--file")
    args = ap.parse_args()
    live(args) if args.mode == "live" else from_log(args)


if __name__ == "__main__":
    main()
