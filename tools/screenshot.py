"""Grab a pixel-exact screenshot from the frame over USB serial.

Usage:  python tools/screenshot.py out.png [--port COM3] [--send CMDS] [--wait SECONDS]
  --send   debug commands to send first, e.g. "c0" (force clock, style 0) or "i" (info strip)
  --wait   seconds to wait after --send before capturing (default 1.5)

Needs pyserial (installed with PlatformIO). Opening the port does not reset the board.
"""
import argparse
import struct
import sys
import time
import zlib

import serial


def write_png(path, w, h, rgb565):
    rows = bytearray()
    for y in range(h):
        rows.append(0)  # filter: none
        for x in range(w):
            i = (y * w + x) * 2
            c = rgb565[i] | (rgb565[i + 1] << 8)
            r, g, b = (c >> 11) & 0x1F, (c >> 5) & 0x3F, c & 0x1F
            rows += bytes(((r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2)))

    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF)

    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n")
        f.write(chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)))
        f.write(chunk(b"IDAT", zlib.compress(bytes(rows), 9)))
        f.write(chunk(b"IEND", b""))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("out")
    ap.add_argument("--port", default="COM3")
    ap.add_argument("--send", default="")
    ap.add_argument("--wait", type=float, default=1.5)
    a = ap.parse_args()

    s = serial.Serial()
    s.port, s.baudrate, s.timeout = a.port, 115200, 2
    s.dtr = False
    s.rts = False          # keep EN/IO0 released so the board isn't reset
    s.open()
    time.sleep(0.3)
    s.reset_input_buffer()
    if a.send:
        s.write(a.send.encode())
        time.sleep(a.wait)
        s.reset_input_buffer()
    s.write(b"s")

    deadline = time.time() + 10
    line = b""
    while not line.startswith(b"DUMP "):
        if time.time() > deadline:
            sys.exit("No DUMP header from the board (is the debug firmware flashed?)")
        line = s.readline().strip()
    w, h = map(int, line.split()[1:3])
    need = w * h * 2
    data = bytearray()
    s.timeout = 5
    while len(data) < need:
        chunk = s.read(min(65536, need - len(data)))
        if not chunk:
            sys.exit(f"Timed out after {len(data)} of {need} bytes")
        data += chunk
        print(f"\r{len(data) * 100 // need}%", end="", flush=True)
    s.close()
    write_png(a.out, w, h, data)
    print(f"\nSaved {a.out} ({w}x{h})")


if __name__ == "__main__":
    main()
