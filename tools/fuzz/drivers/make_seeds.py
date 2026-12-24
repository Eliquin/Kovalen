#!/usr/bin/env python3
"""make_seeds.py OUT [FIRMWARE_DIR] - seed inputs for the driver fuzzers
(tools/fuzz/drivers/fuzz.mk), one folder per target. Made here, never
kept in git: small valid inputs a fuzzer starts from, so its mutations
reach the code past the first checks. The real Intel Wi-Fi firmware
files are copied in when FIRMWARE_DIR has them (tools/fetch_firmware.sh).
"""
import os
import shutil
import struct
import sys

out = sys.argv[1]
fw_dir = sys.argv[2] if len(sys.argv) > 2 else "firmware"


def put(target, name, data):
    d = os.path.join(out, target)
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, name), "wb") as f:
        f.write(data)


def le32(*v):
    return struct.pack("<%dI" % len(v), *v)


# --- iwl_fw: a header and TLVs (iwl_fw.c) ---------------------------------
def tlv(t, value):
    pad = (-len(value)) % 4
    return le32(t, len(value)) + value + b"\0" * pad


header = le32(0, 0x0A4C5749) + b"release/core77::fuzz".ljust(64, b"\0") + le32(77, 1) + b"\0" * 8
sections = (tlv(19, le32(0x00404000) + b"\x11" * 64) + tlv(19, le32(0xFFFFCCCC)) +
            tlv(19, le32(0x00800000) + b"\x22" * 32) + tlv(19, le32(0xAAAABBBB)) +
            tlv(19, le32(0x01000000) + b"\x33" * 16))
extras = (tlv(36, le32(77, 2, 3)) + tlv(30, le32(2, 1 << 25)) + tlv(29, le32(0, 5)) +
          tlv(23, le32(0x1C)) + tlv(27, le32(2)) + tlv(31, le32(51)) +
          tlv(48, bytes([0x1e, 0x01, 2, 0, 0x0c, 0x00, 1, 0])))
put("iwl_fw", "small", header + sections + extras)
put("iwl_fw", "one_kind", header + tlv(19, le32(0x404000) + b"\x01" * 8))
if os.path.isdir(fw_dir):
    for name in sorted(os.listdir(fw_dir)):
        if name.startswith("iwlwifi-") and name.endswith(".ucode"):
            shutil.copyfile(os.path.join(fw_dir, name), os.path.join(out, "iwl_fw", name))


# --- iwl_rx: byte 0 the target (fuzz_iwl_rx.c) ------------------------------
def packet(group, cmd, seq, payload):
    body = le32(4 + len(payload)) + bytes([cmd, group]) + struct.pack("<H", seq) + payload
    return body + b"\0" * ((-len(body)) % 64)


head = bytes([5, 9, 3, 0, 4, 1]) + struct.pack("<HH", 6, 0) + bytes([3, 0]) + b"\0" * 12
mpdu = bytearray(48)
struct.pack_into("<H", mpdu, 0, 30)
struct.pack_into("<I", mpdu, 12, 3)
mpdu[3] = 0x20
mpdu[32], mpdu[33], mpdu[34] = 40, 45, 6
frame = bytes([0x88, 0x02]) + b"\0" * 22 + b"\0\0" + b"\xAA\xAA\x03\0\0\0\x88\x8e" + b"\0" * 4
txresp = bytearray(52)
txresp[0] = 1
struct.pack_into("<H", txresp, 36, 3)
struct.pack_into("<H", txresp, 40, 1)
struct.pack_into("<I", txresp, 44, 2)
buffer = (packet(0, 0x88, 6, b"\x01" * 12) + packet(0, 0xc1, 0x8000, bytes(mpdu) + frame) +
          packet(0, 0x1c, 0x8000, bytes(txresp)) + packet(1, 0x0d, 0x8000, b"\0" * 6 + b"\x01") +
          packet(1, 0xa5, 0x8000, le32(0, 3, 20)) + le32(0x55550000))
put("iwl_rx", "buffer", bytes([0]) + head + buffer)
nvm = bytearray(28 + 4 * 51)
struct.pack_into("<HHIIIIII", nvm, 0, 0, 4, 0, 3, 3, 3, 1, 51)
for i in range(51):
    struct.pack_into("<I", nvm, 28 + 4 * i, 0xF)
put("iwl_rx", "nvm", bytes([1]) + bytes(nvm))
mcc = bytearray(20 + 4 * 51)
struct.pack_into("<IHHIII", mcc, 0, 0, 0x4445, 0, 0, 0, 51)
put("iwl_rx", "mcc", bytes([2, 0]) + bytes(mcc))
queue = bytes([3, 4, 4]) + struct.pack("<HHHH", 1, 2, 3, 4) + buffer[:256]
put("iwl_rx", "queue", queue)

# --- mouse: kind, then (byte, gap) pairs (fuzz_mouse.c) ----------------------
for kind, size in ((0, 3), (1, 4), (2, 4)):
    s = bytearray([kind])
    for k in range(8):
        pkt = [0x08 | (k & 7), (k * 7) & 0xFF, (256 - k) & 0xFF, 1][:size]
        for i, b in enumerate(pkt):
            s += bytes([b, 1 if i else 10])
    s += bytes([0xAA, 10, 0x00, 1, 0x00, 60])
    put("mouse", "kind%d" % kind, bytes(s))

# --- scancode: (byte, gap) pairs (fuzz_scancode.c) ---------------------------
keys = [0x1E, 0x9E, 0xE0, 0x48, 0xE0, 0xC8, 0xE1, 0x1D, 0x45, 0xE1, 0x9D, 0xC5,
        0xE0, 0x2A, 0xE0, 0x37, 0xE0, 0xB7, 0xE0, 0xAA, 0x00, 0xFF, 0x2A, 0xAA]
put("scancode", "keys", bytes(b for k in keys for b in (k, 1)))
put("scancode", "slow", bytes(b for k in keys for b in (k, 30)))

# --- screen: size byte, then text and commands (fuzz_screen.c) ---------------
text = (b"hello \x1b[31mred\x1b[0m world\n\ttab\b\bx\r\xc3\xa9t\xc3\xa9 \xe2\x82\xac\n" +
        b"\x1b[2;5Hpos\x1b[K\x1b[1K\x1b[2K\x1b[J\x1b[s\x1b[3A\x1b[u\x1b[99;99H\x1b[3J" +
        b"\x1b[38;5;1m\x1b[?25l\f" + b"line\n" * 30)
put("screen", "text", bytes([8]) + text)
put("screen", "window", bytes([1]) + b"\xf8\x02\x08\x03\x20" + text + b"\xfa\x05\xfa\xfe" +
    b"\xfb\x01\x02\x10\x10\xfc\x00\x00AB\xfd\xff\x00" + text)
put("screen", "tiny", bytes([3]) + text + b"\xfe" + text)

# --- hda_codec: limit byte, then answer words (fuzz_hda_codec.c) -------------
words = [0x10EC0257, 0x00010001, 0x00000001, 0x00020020, 0x80000000, 0x80000000]
for n in range(2, 40):
    words.append((0x00400000 if n % 3 == 0 else 0x00000101) | (n << 8))
put("hda_codec", "graph", bytes([0]) + b"".join(le32(w) for w in words))
put("hda_codec", "dies", bytes([3]) + b"".join(le32(w) for w in words))

# --- uvc: 0 + a camera's configuration descriptor, or 1 + slot byte +
# (length, payload) pairs (fuzz_uvc.c). The camera is uvc_test_config.h's.
def le16(v):
    return bytes([v & 0xFF, (v >> 8) & 0xFF])

def frame(subtype, index, w, h, intervals):
    d = bytes([26 + 4 * len(intervals), 0x24, subtype, index, 0]) + le16(w) + le16(h)
    d += le32(w * h * 160, w * h * 480, w * h * 2, intervals[0]) + bytes([len(intervals)])
    return d + le32(*intervals)

def camera_config():
    vc = (bytes([13, 0x24, 1]) + le16(0x0110) + le16(51) + le32(48000000) + bytes([1, 1]) +
          bytes([18, 0x24, 2, 1]) + le16(0x0201) + bytes([0, 0]) + le16(0) * 3 +
          bytes([3, 0x0E, 0x00, 0x04]) +
          bytes([11, 0x24, 5, 2, 1, 0, 0, 2, 0x7F, 0x15, 0]) +
          bytes([9, 0x24, 3, 3]) + le16(0x0101) + bytes([0, 2, 0]))
    guid = b"YUY2" + bytes([0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71])
    vs = (bytes([27, 0x24, 4, 1, 3]) + guid + bytes([16, 1, 0, 0, 0, 0]) +
          frame(5, 1, 640, 480, [333333, 666666]) + frame(5, 2, 1280, 720, [1000000]) +
          frame(5, 3, 320, 240, [333333]) +
          bytes([11, 0x24, 6, 2, 2, 1, 1, 0, 0, 0, 0]) +
          frame(7, 1, 1280, 720, [333333]) + frame(7, 2, 640, 480, [333333]))
    header = bytes([15, 0x24, 1, 2]) + le16(15 + len(vs)) + bytes([0x81, 0, 3, 0, 0, 0, 1, 0, 0])
    body = (bytes([8, 0x0B, 0, 2, 0x0E, 3, 0, 0]) + bytes([9, 4, 0, 0, 1, 0x0E, 1, 0, 0]) + vc +
            bytes([7, 5, 0x83, 3]) + le16(16) + bytes([6]) +
            bytes([9, 4, 1, 0, 0, 0x0E, 2, 0, 0]) + header + vs)
    for alt, mps in ((1, 128), (2, 1024), (3, 0x13FC)):
        body += bytes([9, 4, 1, alt, 1, 0x0E, 2, 0, 0, 7, 5, 0x81, 5]) + le16(mps) + bytes([1])
    total = 9 + len(body)
    return bytes([9, 2]) + le16(total) + bytes([2, 1, 0, 0x80, 250]) + body

put("uvc", "config", bytes([0]) + camera_config())
put("uvc", "config-cut", bytes([0]) + camera_config()[:200])
def payloads(fid_flip, jpeg):
    s = bytearray([1, (0x80 if jpeg else 0) | 3])
    first = bytes([0xFF, 0xD8]) if jpeg else bytes([1, 2])
    for k in range(6):
        fid = (k // 3) & 1 if fid_flip else 0
        eof = 0x02 if k % 3 == 2 and not fid_flip else 0
        data = (first if k % 3 == 0 else bytes()) + bytes(range(k, k + 30))
        p = bytes([2, 0x80 | fid | eof]) + data
        s += bytes([len(p)]) + p
        if k == 4:
            s += bytes([255])                               # a lost packet
    return bytes(s)
put("uvc", "payloads-eof", payloads(False, False))
put("uvc", "payloads-fid", payloads(True, False))
put("uvc", "payloads-jpeg", payloads(False, True))
