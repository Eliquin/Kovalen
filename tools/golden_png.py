#!/usr/bin/env python3
"""
golden_png.py - the apps' reference pictures (user/include/golden.h) as
PNG files, for a person to look at.

The self-tests write each hashed picture as a 24-bit BMP (--golden-out);
tests/run-tests.sh copies them off the host disk into build/golden/ and
runs this: every NAME.bmp there gets a NAME.png beside it. Only Python's
standard library (zlib) is used. The hash in the app's source, not this
file, is the reference.

Usage: tools/golden_png.py FOLDER
"""
import os
import struct
import sys
import zlib


def bmp_rows(data):
    """(width, height, rows of RGB bytes, top first) of a 24-bit BI_RGB BMP."""
    if data[:2] != b"BM" or len(data) < 54:
        raise ValueError("not a BMP")
    offset, = struct.unpack_from("<I", data, 10)
    width, height, planes, bits, compression = struct.unpack_from("<iiHHI", data, 18)
    if bits != 24 or compression != 0 or width <= 0 or height == 0 or width > 16384:
        raise ValueError("not a 24-bit uncompressed BMP")
    top_down = height < 0
    height = abs(height)
    stride = (width * 3 + 3) & ~3
    if offset + stride * height > len(data):
        raise ValueError("cut short")
    rows = []
    for y in range(height):
        src = y if top_down else height - 1 - y
        row = data[offset + src * stride: offset + src * stride + width * 3]
        rgb = bytearray(width * 3)
        rgb[0::3], rgb[1::3], rgb[2::3] = row[2::3], row[1::3], row[0::3]
        rows.append(bytes(rgb))
    return width, height, rows


def png(width, height, rows):
    def chunk(kind, body):
        return (struct.pack(">I", len(body)) + kind + body +
                struct.pack(">I", zlib.crc32(kind + body) & 0xFFFFFFFF))
    raw = b"".join(b"\x00" + r for r in rows)
    return (b"\x89PNG\r\n\x1a\n" +
            chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)) +
            chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b""))


def main():
    if len(sys.argv) != 2:
        print(__doc__.strip().splitlines()[-1])
        return 2
    folder, made = sys.argv[1], 0
    for name in sorted(os.listdir(folder)):
        if not name.lower().endswith(".bmp"):
            continue
        path = os.path.join(folder, name)
        try:
            with open(path, "rb") as f:
                w, h, rows = bmp_rows(f.read())
        except (OSError, ValueError) as e:
            print("golden_png: %s: %s" % (name, e))
            return 1
        with open(path[:-4] + ".png", "wb") as f:
            f.write(png(w, h, rows))
        made += 1
    print("golden_png: %d pictures in %s" % (made, folder))
    return 0


if __name__ == "__main__":
    sys.exit(main())
