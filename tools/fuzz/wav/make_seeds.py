#!/usr/bin/env python3
"""make_seeds.py - seeds for the WAV reader's fuzzer (fuzz_wav.c): good
files of every kind it plays (PCM, float and EXTENSIBLE with either
sub-format, 8/16/24/32 bits and 32/64-bit float, mono and stereo, 8 kHz
to 192 kHz, with LIST chunks and pad bytes) and near misses of each
rule."""
import os
import struct
import sys

out = sys.argv[1]
os.makedirs(out, exist_ok=True)
PCM_GUID = bytes([1, 0, 0, 0, 0, 0, 0x10, 0, 0x80, 0, 0, 0xAA, 0, 0x38, 0x9B, 0x71])

FLOAT_GUID = bytes([3]) + PCM_GUID[1:]

def wav(tag=1, ch=2, rate=48000, bits=16, frames=32, junk=0, extensible_bits=None,
        guid=PCM_GUID):
    align = ch * bits // 8
    body = b"WAVE"
    if junk:
        body += b"LIST" + struct.pack("<I", junk) + b"x" * junk + (b"\0" if junk & 1 else b"")
    fmt = struct.pack("<HHIIHH", tag, ch, rate, rate * align, align, bits)
    if tag == 0xFFFE:
        fmt += struct.pack("<HHI", 22, extensible_bits or bits, 3) + guid
    body += b"fmt " + struct.pack("<I", len(fmt)) + fmt
    data = bytes((i * 37) & 0xFF for i in range(frames * align))
    body += b"data" + struct.pack("<I", len(data)) + data
    return b"RIFF" + struct.pack("<I", len(body)) + body

seeds = [
    wav(), wav(ch=1), wav(bits=8), wav(bits=24), wav(tag=0xFFFE), wav(tag=0xFFFE, bits=24),
    wav(junk=5), wav(junk=64), wav(rate=8000, ch=1, bits=8), wav(frames=0),
    wav(tag=3, bits=32), wav(ch=6), wav(rate=96000), wav(bits=12),
    wav(tag=0xFFFE, extensible_bits=20, bits=24), wav()[:-7], wav()[:30],
    b"RIFF\xff\xff\xff\xffWAVE", b"RIFF\x04\0\0\0WAVE", b"",
    wav(tag=3, bits=64, ch=1), wav(tag=0xFFFE, bits=32, guid=FLOAT_GUID),
    wav(tag=0xFFFE, bits=32, extensible_bits=24), wav(bits=32), wav(rate=192000, frames=300),
    wav(rate=88200, ch=1, frames=200), wav(rate=176400, tag=3, bits=32, frames=300),
    wav(rate=100002), wav(ch=9), wav(junk=5000, frames=4),
]
for i, s in enumerate(seeds):
    with open(os.path.join(out, "seed-%03d" % i), "wb") as f:
        f.write(s)
