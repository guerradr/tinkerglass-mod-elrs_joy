#!/usr/bin/env python3
"""Convert a binary P6 PPM (what tg_ui_present writes under TG_HOST) to PNG using only the
standard library. Usage: ppm_to_png.py in.ppm out.png"""
import struct
import sys
import zlib


def read_ppm(path):
    data = open(path, "rb").read()
    if not data.startswith(b"P6"):
        raise ValueError("not a P6 PPM")
    pos = 2
    fields = []
    while len(fields) < 3:
        while pos < len(data) and data[pos:pos + 1].isspace():
            pos += 1
        if data[pos:pos + 1] == b"#":
            while pos < len(data) and data[pos:pos + 1] != b"\n":
                pos += 1
            continue
        start = pos
        while pos < len(data) and not data[pos:pos + 1].isspace():
            pos += 1
        fields.append(int(data[start:pos]))
    if data[pos:pos + 1] != b" " and not data[pos:pos + 1].isspace():
        raise ValueError("bad header terminator")
    # exactly one whitespace byte follows maxval per PPM spec; tolerate CRLF
    if data[pos:pos + 2] == b"\r\n":
        pos += 2
    else:
        pos += 1
    w, h, maxval = fields
    if maxval != 255:
        raise ValueError("only 8-bit PPM supported")
    pixels = data[pos:pos + w * h * 3]
    if len(pixels) != w * h * 3:
        raise ValueError(f"truncated pixels: {len(pixels)} != {w * h * 3}")
    return w, h, pixels


def chunk(kind, payload):
    return struct.pack(">I", len(payload)) + kind + payload + struct.pack(">I", zlib.crc32(kind + payload) & 0xffffffff)


def write_png(path, w, h, rgb):
    strides = bytearray()
    for y in range(h):
        strides.append(0)  # filter type 0
        strides.extend(rgb[y * w * 3:(y + 1) * w * 3])
    png = b"\x89PNG\r\n\x1a\n"
    png += chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(bytes(strides), 6))
    png += chunk(b"IEND", b"")
    open(path, "wb").write(png)


def main(argv):
    if len(argv) != 3:
        print(__doc__)
        return 2
    w, h, rgb = read_ppm(argv[1])
    write_png(argv[2], w, h, rgb)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
