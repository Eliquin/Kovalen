#!/usr/bin/env python3
"""make_seeds.py - seeds for the picture decoders' fuzzer (fuzz_images.c).

    python3 tools/fuzz/images/make_seeds.py OUT_DIR

- the small PNG, GIF and JPEG files of `imgview --selftest`
  (user/programs/imgview/testdata.c: baseline and progressive JPEGs,
  every PNG colour type, interlaced, animated GIFs), read from that file
  so no binary is kept in git;
- BMPs of each layout the decoder reads (24 and 32 bits, bit fields, a
  palette, RLE8 and RLE4, top-down);
- the hostile files audit 15 found costly: the progressive and baseline
  JPEG "bombs" (65535 x 8192, 400 scans without data), a PNG with 64
  bytes of data claiming 8192 x 4096 of 16-bit RGBA, and a GIF whose
  1 x 1 frames each ask for disposal 3 on a 8192 x 4096 canvas;
- JPEGs with an EXIF preview in IFD1 (audit 18 M7): a whole one, and one
  whose IFD1 points past the block and loops back to IFD0.
"""
import os
import re
import struct
import sys
import zlib

out = sys.argv[1]
os.makedirs(out, exist_ok=True)
root = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
seeds = []

# --- the self-test's pictures ---------------------------------------------
text = open(os.path.join(root, 'user', 'programs', 'imgview', 'testdata.c')).read()
for m in re.finditer(r'static const uint8_t file\d+\[\d+\] = \{([^}]*)\}', text):
    seeds.append(bytes(int(v, 16) for v in re.findall(r'0x([0-9A-Fa-f]{2})', m.group(1))))


# --- BMPs -----------------------------------------------------------------
def bmp(w, h, bpp, pixels, palette=b'', compression=0, header=40, masks=b''):
    info = struct.pack('<IiiHHIIiiII', header, w, h, 1, bpp, compression, len(pixels),
                       2835, 2835, len(palette) // 4, 0)
    info += masks
    info += b'\0' * (header - len(info))
    off = 14 + len(info) + len(palette)
    return b'BM' + struct.pack('<IHHI', off + len(pixels), 0, 0, off) + info + palette + pixels


row24 = bytes((x * 40) & 255 for x in range(3 * 5)) + b'\0'
seeds.append(bmp(5, 3, 24, row24 * 3))
seeds.append(bmp(5, -3, 24, row24 * 3))                       # top-down
seeds.append(bmp(4, 2, 32, bytes(range(32))))
seeds.append(bmp(4, 2, 32, bytes(range(32)), compression=3, header=56,
                 masks=struct.pack('<IIII', 0xFF0000, 0xFF00, 0xFF, 0xFF000000)))
pal = b''.join(struct.pack('<BBBB', i * 60, 255 - i * 60, i * 20, 0) for i in range(4))
seeds.append(bmp(4, 2, 8, bytes([0, 1, 2, 3, 3, 2, 1, 0]), palette=pal))
seeds.append(bmp(8, 2, 8, bytes([4, 1, 0, 2, 2, 3, 0, 0, 3, 2, 0, 1]), palette=pal,
                 compression=1))                              # RLE8
seeds.append(bmp(8, 2, 4, bytes([4, 0x12, 0, 0, 4, 0x30, 0, 1]), palette=pal,
                 compression=2))                              # RLE4


# --- the costly hostile files (audit 15) ----------------------------------
def segment(marker, body):
    return b'\xff' + bytes([marker]) + struct.pack('>H', len(body) + 2) + body


def jpeg_bomb(progressive):
    d = b'\xff\xd8' + segment(0xDB, bytes([0]) + bytes([1] * 64))
    sof = bytes([8]) + struct.pack('>HH', 8192, 65535) + bytes([3])
    for i in range(3):
        sof += bytes([i + 1, 0x11, 0])
    d += segment(0xC2 if progressive else 0xC0, sof)
    one = bytes([1] + [0] * 15)
    d += segment(0xC4, bytes([0x00]) + one + bytes([0]))
    d += segment(0xC4, bytes([0x10]) + one + bytes([0]))
    for s in range(400):
        band = bytes([0, 0, 0 if s == 0 else 0x10]) if progressive else bytes([0, 63, 0])
        d += segment(0xDA, bytes([3, 1, 0, 2, 0, 3, 0]) + band)
    return d + b'\xff\xd9'


def chunk(kind, body):
    return struct.pack('>I', len(body)) + kind + body + struct.pack('>I', zlib.crc32(kind + body))


seeds.append(jpeg_bomb(True))
seeds.append(jpeg_bomb(False))
seeds.append(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', 8192, 4096, 16, 6, 0, 0, 0)) +
             chunk(b'IDAT', bytes([0x78, 0x01, 0x01, 64, 0, 0xBF, 0xFF]) + bytes(64)) +
             chunk(b'IEND', b''))
gif = b'GIF89a' + struct.pack('<HH', 8192, 4096) + bytes([0x80, 0, 0]) + b'\0\0\0\xff\xff\xff'
for i in range(64):
    gif += b'\x21\xF9\x04\x0C\x02\x00\x00\x00' + b'\x2C' + struct.pack('<HHHH', i, 0, 1, 1) + b'\0'
    gif += b'\x02\x02\x4C\x01\x00'
seeds.append(gif + b'\x3B')

# --- EXIF previews (audit 18 M7) ------------------------------------------
def exif_jpeg(main, small, ifd1=26, at=56, length=None):
    length = len(small) if length is None else length
    tiff = b'II*\0' + struct.pack('<I', 8)
    tiff += struct.pack('<HHHII', 1, 0x0112, 3, 1, 6) + struct.pack('<I', ifd1)
    tiff += struct.pack('<HHHII', 2, 0x0201, 4, 1, at) + struct.pack('<HHII', 0x0202, 4, 1, length)
    tiff += struct.pack('<I', 0)
    return b'\xff\xd8' + segment(0xE1, b'Exif\0\0' + tiff + small) + main[2:]


jpegs = [s for s in seeds if s[:2] == b'\xff\xd8' and len(s) < 4096]
if len(jpegs) >= 2:
    seeds.append(exif_jpeg(jpegs[0], jpegs[1]))
    seeds.append(exif_jpeg(jpegs[0], jpegs[1], ifd1=8, at=0xFFFFFFF0, length=0x20))

for i, s in enumerate(seeds):
    with open(os.path.join(out, 'seed-%03d' % i), 'wb') as f:
        f.write(s)
