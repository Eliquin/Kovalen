#!/usr/bin/env python3
"""
make_music_tests.py - make the small sound files Music's self-test decodes.

`music --selftest` (user/programs/music/selftest.c) checks its decoders
against files made by OTHER encoders, embedded in the program
(testdata.c). This script makes them, with ffmpeg (libmp3lame for MP3,
ffmpeg's own FLAC encoder), from a signal that both this script and the
self-test can compute exactly:

    test_sample(n, c)   a sawtooth, a little noise from a simple random
                        generator, bursts of loud noise every 0.2 s (so
                        the MP3 encoder switches to short blocks) and a
                        stretch of digital silence at the end (FLAC's
                        "constant" subframes)

FLAC is lossless, so the self-test regenerates the signal and demands
every sample be identical. MP3 is lossy: for each MP3 file we also store
how many samples ffmpeg decodes from it (gapless: without the encoder's
delay and padding) and a window of ffmpeg's decoded output, which ours
must match closely (a decoder with any real bug misses by far).

The results are committed (user/programs/music/testdata/), so building
Kovalen doesn't need this script or ffmpeg:

    python3 tools/make_music_tests.py user/programs/music/testdata/
"""
import os
import struct
import subprocess
import sys
import tempfile

FRAMES = 6000           # samples per channel in every test signal
SILENCE_FROM = 5200     # digital silence from here to the end
WINDOW = 1024           # MP3: samples per channel of reference output


def test_signal(rate, channels, bits):
    """The signal, as a list of frames (lists of ints). Mirrors
    test_sample() in selftest.c exactly."""
    state = [0x1234 + 77 * c for c in range(channels)]
    burst = rate // 5
    frames = []
    for n in range(FRAMES):
        frame = []
        for c in range(channels):
            state[c] = (state[c] * 1103515245 + 12345) & 0xFFFFFFFF
            noise = ((state[c] >> 16) & 1023) - 512
            saw = ((n * (37 + 11 * c)) % 4096) - 2048
            v = saw * 4 + noise
            if n % burst < 300:
                v += noise * 24
            v = max(-32768, min(32767, v))
            if n >= SILENCE_FROM:
                v = 0
            if bits == 24:
                v = v * 256 + (((state[c] >> 8) & 255) - 128 if n < SILENCE_FROM else 0)
            frame.append(v)
        frames.append(frame)
    return frames


def write_wav(path, rate, channels, bits, frames):
    width = bits // 8
    data = bytearray()
    for frame in frames:
        for v in frame:
            data += (v & ((1 << bits) - 1)).to_bytes(width, "little")
    with open(path, "wb") as f:
        f.write(b"RIFF" + struct.pack("<I", 36 + len(data)) + b"WAVE")
        f.write(b"fmt " + struct.pack("<IHHIIHH", 16, 1, channels, rate,
                                      rate * channels * width, channels * width, bits))
        f.write(b"data" + struct.pack("<I", len(data)) + data)


def ffmpeg(*args):
    subprocess.run(["ffmpeg", "-hide_banner", "-loglevel", "error", "-y", *args], check=True)


def main():
    if len(sys.argv) != 2:
        sys.exit("usage: make_music_tests.py OUTPUT_DIRECTORY")
    out = sys.argv[1]
    os.makedirs(out, exist_ok=True)
    tmp = tempfile.mkdtemp()

    # FLAC: 16-bit stereo with LPC, 24-bit mono with the fixed predictors.
    flacs = [("f16s.flac", 44100, 2, 16, ["-compression_level", "8", "-frame_size", "1152"]),
             ("f24m.flac", 48000, 1, 24, ["-lpc_type", "fixed", "-frame_size", "2048"])]
    for name, rate, channels, bits, options in flacs:
        wav = os.path.join(tmp, name + ".wav")
        write_wav(wav, rate, channels, bits, test_signal(rate, channels, bits))
        sample_fmt = "s16" if bits == 16 else "s32"
        ffmpeg("-i", wav, "-c:a", "flac", "-sample_fmt", sample_fmt, *options,
               os.path.join(out, name))

    # MP3: MPEG-1 joint stereo CBR, MPEG-1 VBR, MPEG-2 and MPEG-2.5 mono.
    mp3s = [("m1cbr.mp3", 44100, 2, ["-b:a", "128k"]),
            ("m1vbr.mp3", 44100, 2, ["-q:a", "4"]),
            ("m2mono.mp3", 22050, 1, ["-b:a", "32k"]),
            ("m25mono.mp3", 11025, 1, ["-b:a", "16k"])]
    for name, rate, channels, options in mp3s:
        wav = os.path.join(tmp, name + ".wav")
        write_wav(wav, rate, channels, 16, test_signal(rate, channels, 16))
        mp3 = os.path.join(out, name)
        ffmpeg("-i", wav, "-c:a", "libmp3lame", *options, mp3)
        raw = os.path.join(tmp, name + ".raw")
        ffmpeg("-i", mp3, "-f", "s16le", "-acodec", "pcm_s16le", raw)
        pcm = open(raw, "rb").read()
        total = len(pcm) // (2 * channels)
        start = min(2000, total - WINDOW)
        window = pcm[start * 2 * channels:(start + WINDOW) * 2 * channels]
        with open(mp3 + ".ref", "wb") as f:
            f.write(struct.pack("<IIII", total, start, WINDOW, channels) + window)
    for name in sorted(os.listdir(out)):
        print("%-16s %6d bytes" % (name, os.path.getsize(os.path.join(out, name))))


if __name__ == "__main__":
    main()
