#!/usr/bin/env python3
"""
make-video-clips.py OUTDIR HOST_AVTEST - the clips FFmpeg and dav1d are
tested on in Kovalen (avtest, user/musl/tests/avtest.c; docs/MUSL.md
section 8.5), made at build time by the build machine's own ffmpeg (any
version with the encoders below; nothing binary is committed):

  clips/NAME            320x240, 25 pictures/s, 2 s, with sound (48 kHz,
                        two different tones; 5.1 for the cinema codecs),
                        some with subtitle tracks - one per container and
                        codec Kovalen's FFmpeg decodes, as far as the
                        build machine's ffmpeg can encode them; the
                        picture ones (PGS, DVD) from a PGS stream this
                        script builds by hand (pgs_sup)
  clips/NAME.ref        what HOST_AVTEST - avtest built for this machine
                        against the SAME FFmpeg and dav1d versions, not
                        the system's - prints for it: every frame's MD5.
                        Kovalen's avtest --verify must print the same
  clips/NAME.cref       the same in plain C, for clips with float sound
  clips/list.txt        the clips' names
  bad/NAME              hostile copies of each clip up to 200 KB: cut
                        short (at 40% of its length), and with bits
                        flipped (about 0.5% of the bytes after the first
                        64, a fixed random choice); avtest --hostile must
                        end on each by itself
  removed/NAME          files in the formats K1164 removed (RealMedia,
                        H.261, Cinepak, MS-MPEG-4 v2, Sorenson): no
                        reference; each must be refused with a sentence
                        that names its format
  bench.mp4             H.264 1920x1080, 25 pictures/s, 2 s, with grain
                        (a realistic bit rate) for avtest --bench
  report.txt            what was made, what the build machine's ffmpeg
                        could not encode, and the determinism check below

Every reference is made four times on this machine: with all of its
processor features (AVX2, AVX-512 here), with the Legion's (AVX2), with
those of QEMU's default processor (SSE3 at most) and with none (plain
C). Pictures, subtitles and integer sound must agree to the bit, float
sound within rounding (same frames, sums within one per sample); a clip
whose listings differ more makes this script fail, so a reference can't
depend on the processor it was made on.

Each clip is one ffmpeg command; one the build machine's ffmpeg can't
make (its encoder missing) is left out and named in report.txt.
"""
import os
import random
import re
import shutil
import subprocess
import sys

FFMPEG = os.environ.get('FFMPEG', 'ffmpeg')
SIZE = '320x240'
SECONDS = 2
VIDEO = ['-f', 'lavfi', '-i', f'testsrc2=s={SIZE}:r=25:d={SECONDS}']
STEREO = ['-f', 'lavfi', '-i',
          '|'.join(['0.3*sin(2*PI*440*t)+0.1*sin(2*PI*1234*t)', '0.3*sin(2*PI*550*t)'])
          .join(['aevalsrc=', f':s=48000:d={SECONDS}'])]
SURROUND = ['-f', 'lavfi', '-i',
            'aevalsrc=' + '|'.join(f'0.2*sin(2*PI*{f}*t)' for f in (220, 330, 440, 70, 550, 660))
            + f':s=48000:c=5.1:d={SECONDS}']

SRT = """1
00:00:00,200 --> 00:00:00,900
Hello from Kovalen.

2
00:00:01,000 --> 00:00:01,800
<i>Second</i> line, with ünïcödé.
"""


def pgs_sup():
    """A PGS subtitle stream (.sup: each segment behind "PG", its PTS and
    DTS at 90 kHz) built by hand, as no ffmpeg makes picture subtitles
    from text (K340): on a 320 x 240 canvas, from 0.2 s to 0.9 s, a
    96 x 24 white box at (112, 190) with a 2-pixel black frame and 8
    half-transparent columns. The Video Player's self-test looks for it;
    the same box is built in its own code to test without clips."""
    def seg(pts, kind, payload):
        return (b'PG' + (pts * 90).to_bytes(4, 'big') + bytes(4) + bytes([kind])
                + len(payload).to_bytes(2, 'big') + payload)

    def be16(v):
        return v.to_bytes(2, 'big')

    def display_set(ms, objects):
        pcs = be16(320) + be16(240) + bytes([0x10]) + be16(1 if objects else 2)
        pcs += bytes([0x80 if objects else 0x00, 0, 0, objects])
        if objects:
            pcs += be16(0) + bytes([0, 0]) + be16(112) + be16(190)
        out = seg(ms, 0x16, pcs)
        out += seg(ms, 0x17, bytes([1, 0]) + be16(112) + be16(190) + be16(96) + be16(24))
        if objects:
            out += seg(ms, 0x14, bytes([0, 0, 1, 235, 128, 128, 255, 2, 16, 128, 128, 255,
                                        3, 235, 128, 128, 128]))
            rle = b''
            for y in range(24):
                if y < 2 or y >= 22:
                    rle += bytes([0, 0xC0, 96, 2])
                else:
                    rle += bytes([2, 2, 0, 0xC0, 84, 1, 0, 0x88, 3, 2, 2])
                rle += bytes([0, 0])
            data = be16(96) + be16(24) + rle
            out += seg(ms, 0x15, be16(0) + bytes([0, 0xC0]) + len(data).to_bytes(3, 'big') + data)
        return out + seg(ms, 0x80, b'')

    return display_set(200, 1) + display_set(900, 0)


# name, inputs, encoding options. Inputs: 'v' video, 'a' stereo, '5' 5.1,
# 's' the SRT file, 'S' the ASS file (made from it), 'P' the PGS stream
# (pgs_sup). Every input is mapped.
CLIPS = [
    ('h264-aac-movtext.mp4', 'vas', ['-c:v', 'libx264', '-preset', 'fast', '-c:a', 'aac',
                                     '-c:s', 'mov_text']),
    ('h264-ac3-srt-ass.mkv', 'vasS', ['-c:v', 'libx264', '-c:a', 'ac3', '-c:s:0', 'srt',
                                      '-c:s:1', 'ass']),
    # -copyts: the subtitles keep their times (0.2 s, 0.9 s), not moved to 0.
    ('h264-aac-pgs.mkv', 'vaP', ['-copyts', '-c:v', 'libx264', '-c:a', 'aac', '-c:s', 'copy']),
    ('h264-aac-dvdsub.mkv', 'vaP', ['-copyts', '-c:v', 'libx264', '-c:a', 'aac',
                                    '-c:s', 'dvdsub']),
    ('h264-aac.flv', 'va', ['-c:v', 'libx264', '-c:a', 'aac']),
    # Sorenson H.263 in FLV: kept when K1164 removed the other old codecs.
    ('flv1-mp3.flv', 'va', ['-c:v', 'flv', '-c:a', 'libmp3lame']),
    ('h264-aaclatm.ts', 'va', ['-c:v', 'libx264', '-c:a', 'aac', '-mpegts_flags', 'latm']),
    ('h264-high10.mkv', 'va', ['-c:v', 'libx264', '-pix_fmt', 'yuv420p10le', '-c:a', 'flac']),
    ('hevc-eac3.mkv', 'v5', ['-c:v', 'libx265', '-x265-params', 'log-level=error',
                             '-c:a', 'eac3']),
    ('hevc10-aac.mp4', 'va', ['-c:v', 'libx265', '-x265-params', 'log-level=error',
                              '-pix_fmt', 'yuv420p10le', '-tag:v', 'hvc1', '-c:a', 'aac']),
    ('vp8-vorbis-webvtt.webm', 'vas', ['-c:v', 'libvpx', '-b:v', '300k', '-c:a', 'libvorbis',
                                       '-c:s', 'webvtt']),
    ('vp9-opus.webm', 'va', ['-c:v', 'libvpx-vp9', '-b:v', '300k', '-cpu-used', '8',
                             '-c:a', 'libopus']),
    ('av1-opus.mkv', 'va', ['-c:v', 'libaom-av1', '-cpu-used', '8', '-b:v', '200k',
                            '-c:a', 'libopus']),
    ('av1-10bit-aac.mp4', 'va', ['-c:v', 'libsvtav1', '-preset', '12',
                                 '-pix_fmt', 'yuv420p10le', '-c:a', 'aac']),
    ('mpeg4-mp3.avi', 'va', ['-c:v', 'mpeg4', '-q:v', '5', '-c:a', 'libmp3lame']),
    ('msmpeg4v3-mp3.avi', 'va', ['-c:v', 'msmpeg4', '-q:v', '5', '-c:a', 'libmp3lame']),
    ('mpeg2-mp2.ts', 'va', ['-c:v', 'mpeg2video', '-q:v', '5', '-c:a', 'mp2']),
    ('mpeg1-mp2.mpg', 'va', ['-c:v', 'mpeg1video', '-q:v', '5', '-c:a', 'mp2', '-f', 'mpeg']),
    ('theora-vorbis.ogg', 'va', ['-c:v', 'libtheora', '-q:v', '5', '-c:a', 'libvorbis']),
    ('mjpeg-pcm.avi', 'va', ['-c:v', 'mjpeg', '-q:v', '20', '-c:a', 'pcm_s16le']),
    ('mjpeg-pcm24.mov', 'va', ['-c:v', 'mjpeg', '-q:v', '20', '-c:a', 'pcm_s24le']),
    ('dts-5.1.mkv', '5', ['-c:a', 'dca', '-strict', '-2']),
    ('truehd-5.1.mkv', '5', ['-c:a', 'truehd', '-strict', '-2']),
    ('alac.m4a', 'a', ['-c:a', 'alac']),
    ('wmav2.wma', 'a', ['-c:a', 'wmav2']),
    ('flac.flac', 'a', ['-c:a', 'flac']),
    ('pcm-s16.wav', 'a', ['-c:a', 'pcm_s16le']),
    ('pcm-f32.wav', 'a', ['-c:a', 'pcm_f32le']),
    ('mp3.mp3', 'a', ['-c:a', 'libmp3lame']),
    ('mp2.mp2', 'a', ['-c:a', 'mp2', '-f', 'mp2']),
    ('aac-adts.aac', 'a', ['-c:a', 'aac']),
    ('opus.ogg', 'a', ['-c:a', 'libopus']),
    ('vorbis.ogg', 'a', ['-c:a', 'libvorbis']),
    ('subs.srt', 's', []),
    ('subs.ass', 'S', []),
]

# Files in formats Kovalen's FFmpeg leaves out on purpose (K1164,
# user/include/av_removed.h): kept as files only, no reference. Each must
# be refused with the sentence naming its format (src/proc/avtest_test.c,
# the Video Player's self-test). One per way of being refused: a removed
# container (RealMedia, raw H.261: FFmpeg can't open them, the first
# bytes are read), a removed decoder in a kept container (Cinepak and
# MS-MPEG-4 v2 in AVI), and one beside a stream that still plays (SVQ1
# with PCM sound in MOV). A short piece of the test picture is enough.
REMOVED_VIDEO = ['-f', 'lavfi', '-i', f'testsrc2=s={SIZE}:r=25:d=0.4']
REMOVED = [
    ('rv20-ra144.rm', ['-f', 'lavfi', '-i', 'sine=f=440:r=8000:d=0.4'],
     ['-c:v', 'rv20', '-c:a', 'real_144', '-ac', '1', '-ar', '8000']),
    ('h261.h261', [], ['-c:v', 'h261', '-s', '352x288']),
    ('cinepak.avi', [], ['-c:v', 'cinepak']),
    ('msmpeg4v2.avi', [], ['-c:v', 'msmpeg4v2']),
    ('svq1-pcm.mov', ['-f', 'lavfi', '-i', 'sine=f=440:r=48000:d=0.4'],
     ['-c:v', 'svq1', '-c:a', 'pcm_s16le']),
]

# The Legion's (AVX2, no AVX-512); QEMU's default processor's (qemu64:
# SSE3 at most); and none at all.
CPU_FLAG_SETS = [('all', None),
                 ('avx2', 'mmx+mmxext+sse+sse2+sse3+ssse3+sse4.1+sse4.2+avx+avx2+fma3+bmi1+bmi2+cmov'),
                 ('qemu64', 'mmx+mmxext+sse+sse2+sse3+cmov'), ('C', '0')]

# Damaged copies of every clip up to this size (the big PCM, ALAC and
# FLAC files would only fill the test disk with more of the same).
HOSTILE_MAX_SIZE = 200 * 1024


def run(cmd, **kw):
    return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, **kw)


def make_clip(out, name, inputs, options, subs):
    args = [FFMPEG, '-hide_banner', '-loglevel', 'error', '-y', '-bitexact']
    sources = {'v': VIDEO, 'a': STEREO, '5': SURROUND, 's': ['-i', subs['srt']],
               'S': ['-i', subs['ass']],
               # Each subtitle ends where the next begins (the DVD encoder
               # needs an end; PGS has none).
               'P': ['-fix_sub_duration', '-i', subs['pgs']]}
    for kind in inputs:
        args += sources[kind]
    for i in range(len(inputs)):
        args += ['-map', str(i)]
    args += ['-fflags', '+bitexact', '-flags:v', '+bitexact', '-flags:a', '+bitexact']
    args += options + [os.path.join(out, name)]
    r = run(args)
    if r.returncode != 0:
        try:
            os.unlink(os.path.join(out, name))
        except FileNotFoundError:
            pass
        return r.stderr.decode(errors='replace').strip().splitlines()[-1:] or ['failed']
    return None


def listing(avtest, path, flags):
    cmd = [avtest] + (['--cpuflags', flags] if flags else []) + [path]
    r = run(cmd)
    if r.returncode != 0:
        raise SystemExit(f'make-video-clips: {" ".join(cmd)} failed: {r.stderr.decode()}')
    return r.stdout


LINE = re.compile(r'(\d+), (-?\d+), (\d+) x (\d+) at (\d+), ([0-9a-f]{32}), sum (\d+)$')


def compare(got, want):
    """avtest's compare(): the same listing, or - on a float sound
    decoder's lines - the same but for the MD5, the sums of the samples'
    sizes within one per sample. (None or why not, lines within rounding)."""
    floats, close = set(), 0
    g_lines, w_lines = got.splitlines(), want.splitlines()
    if len(g_lines) != len(w_lines):
        return f'{len(g_lines)} lines, not {len(w_lines)}', 0
    for n, (g, w) in enumerate(zip(g_lines, w_lines), 1):
        m = re.match(r'#stream (\d+) .* \(float\)', w)
        if m:
            floats.add(int(m.group(1)))
        if g == w:
            continue
        gm, wm = LINE.match(g), LINE.match(w)
        if (not gm or not wm or int(gm.group(1)) not in floats
                or gm.groups()[:5] != wm.groups()[:5]
                or abs(int(gm.group(7)) - int(wm.group(7))) > int(gm.group(3)) * int(gm.group(4))):
            return f'line {n}: {g!r}, not {w!r}', 0
        close += 1
    return None, close


def hostile_copies(path, bad_dir, name):
    data = open(path, 'rb').read()
    stem, ext = os.path.splitext(name)
    with open(os.path.join(bad_dir, f'{stem}-cut{ext}'), 'wb') as f:
        f.write(data[:len(data) * 4 // 10])
    rnd = random.Random(name)
    flipped = bytearray(data)
    for _ in range(max(1, (len(data) - 64) // 200)):
        at = rnd.randrange(64, len(data)) if len(data) > 64 else rnd.randrange(len(data))
        flipped[at] ^= 1 << rnd.randrange(8)
    with open(os.path.join(bad_dir, f'{stem}-flip{ext}'), 'wb') as f:
        f.write(bytes(flipped))


def main():
    if len(sys.argv) != 3:
        raise SystemExit('usage: make-video-clips.py OUTDIR HOST_AVTEST')
    out, avtest = sys.argv[1], os.path.abspath(sys.argv[2])
    clips, bad = os.path.join(out, 'clips'), os.path.join(out, 'bad')
    removed = os.path.join(out, 'removed')
    for d in (clips, bad, removed):
        if os.path.isdir(d):
            shutil.rmtree(d)
        os.makedirs(d)
    report = []
    subs = {'srt': os.path.join(out, 'subs-source.srt'),
            'ass': os.path.join(out, 'subs-source.ass'),
            'pgs': os.path.join(out, 'subs-source.sup')}
    with open(subs['srt'], 'w', encoding='utf-8') as f:
        f.write(SRT)
    with open(subs['pgs'], 'wb') as f:
        f.write(pgs_sup())
    r = run([FFMPEG, '-hide_banner', '-loglevel', 'error', '-y', '-i', subs['srt'], subs['ass']])
    if r.returncode != 0:
        raise SystemExit('make-video-clips: ffmpeg could not make the ASS file')

    made = []
    for name, inputs, options in CLIPS:
        failed = make_clip(clips, name, inputs, options, subs)
        if failed:
            report.append(f'not made: {name} ({failed[0]})')
            continue
        made.append(name)

    # The references, three ways each; all three must agree (float sound
    # within rounding). A clip with float sound keeps its plain C listing
    # too, as NAME.cref: avtest --verify checks it to the bit.
    differ = []
    rounded = 0
    for name in made:
        path = os.path.join(clips, name)
        first = None
        for label, flags in CPU_FLAG_SETS:
            text = listing(avtest, path, flags)
            if first is None:
                first = text
                with open(path + '.ref', 'wb') as f:
                    f.write(text)
                continue
            why, close = compare(text.decode(), first.decode())
            if why:
                differ.append(f'{name}: with processor features "{label}": {why}')
            rounded += close > 0
            if label == 'C' and b' (float)' in first:
                with open(path + '.cref', 'wb') as f:
                    f.write(text)
        if os.path.getsize(path) <= HOSTILE_MAX_SIZE:
            hostile_copies(path, bad, name)
    with open(os.path.join(clips, 'list.txt'), 'w') as f:
        f.write(''.join(n + '\n' for n in made))

    for name, extra, options in REMOVED:
        inputs = REMOVED_VIDEO + extra
        args = [FFMPEG, '-hide_banner', '-loglevel', 'error', '-y', '-bitexact'] + inputs
        for i in range(inputs.count('-i')):
            args += ['-map', str(i)]
        r = run(args + options + [os.path.join(removed, name)])
        if r.returncode != 0:
            last = r.stderr.decode(errors='replace').strip().splitlines()[-1:] or ['failed']
            report.append(f'not made: removed/{name} ({last[0]})')

    bench = os.path.join(out, 'bench.mp4')
    r = run([FFMPEG, '-hide_banner', '-loglevel', 'error', '-y', '-f', 'lavfi', '-i',
             'testsrc2=s=1920x1080:r=25:d=2,noise=alls=6:allf=t', '-c:v', 'libx264',
             '-preset', 'fast', '-crf', '23', '-pix_fmt', 'yuv420p', bench])
    if r.returncode != 0:
        report.append('not made: bench.mp4 (' + r.stderr.decode(errors='replace').strip() + ')')

    report.insert(0, f'{len(made)} clips made, {len(os.listdir(bad))} hostile copies, '
                     f'{len(os.listdir(removed))} files in removed formats')
    report += differ or [f'every listing the same with all, qemu64\'s and no processor features'
                         f' ({rounded} of them with float sound within rounding)']
    with open(os.path.join(out, 'report.txt'), 'w') as f:
        f.write(''.join(line + '\n' for line in report))
    if differ:
        raise SystemExit('make-video-clips: decoding is not bit-exact across processors:\n  '
                         + '\n  '.join(differ))


if __name__ == '__main__':
    main()
