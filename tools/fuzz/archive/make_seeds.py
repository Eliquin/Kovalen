#!/usr/bin/env python3
"""
make_seeds.py OUTDIR - starting inputs for the archive fuzzers, made by
the host's tools at build time (none are kept in git):

  OUTDIR/zip/      zip (deflate, stored, ZIP64, data descriptors, a link,
                   a CP437 name), from the zip command and Python's zipfile
  OUTDIR/tar/      ustar, pax, GNU (long names, a link, a hard link)
  OUTDIR/gzip/     gzip, two members, and tar.gz
  OUTDIR/inflate/  raw DEFLATE at several levels, a stored block, and an
                   empty stream
"""
import gzip
import io
import os
import random
import shutil
import subprocess
import sys
import tarfile
import tempfile
import zipfile
import zlib


def put(dir, name, data):
    os.makedirs(dir, exist_ok=True)
    with open(os.path.join(dir, name), 'wb') as f:
        f.write(data)


def main():
    out = os.path.abspath(sys.argv[1])
    rnd = random.Random(7)
    text = b''.join(b'line %d: some words to pack\n' % i for i in range(60))
    noise = bytes(rnd.getrandbits(8) for _ in range(700))

    with tempfile.TemporaryDirectory() as tmp:
        src = os.path.join(tmp, 'src')
        os.makedirs(f'{src}/dir/sub')
        put(src, 'a.txt', text)
        put(f'{src}/dir', 'b.bin', noise)
        put(f'{src}/dir/sub', 'empty', b'')
        put(f'{src}/' + 'long-' * 25, 'x.txt', b'long\n')
        os.symlink('a.txt', f'{src}/link')

        def run(*args):
            subprocess.run(args, cwd=src, check=True, stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL)

        z, t, g = f'{out}/zip', f'{out}/tar', f'{out}/gzip'
        for d in (z, t, g):
            os.makedirs(d, exist_ok=True)
        if shutil.which('zip'):
            run('zip', '-q', '-r', '-y', '-X', f'{z}/tool.zip', '.')
            run('zip', '-q', '-r', '-X', '-0', f'{z}/tool-stored.zip', 'a.txt', 'dir')
            run('zip', '-q', '-r', '-X', '-fz', f'{z}/tool-zip64.zip', 'a.txt', 'dir')
        if shutil.which('tar'):
            run('tar', '--format=ustar', '-cf', f'{t}/tool-ustar.tar', 'a.txt', 'dir', 'link')
            run('tar', '--format=pax', '-cf', f'{t}/tool-pax.tar', '.')
            run('tar', '--format=gnu', '-cf', f'{t}/tool-gnu.tar', '.')
            run('tar', '-czf', f'{g}/tool.tar.gz', 'a.txt', 'dir')
        if shutil.which('gzip'):
            with open(f'{g}/tool.gz', 'wb') as f:
                subprocess.run(['gzip', '-c', '-9', 'a.txt'], cwd=src, check=True, stdout=f)

    # Python's own writers: data descriptors, a CP437 name, small tars.
    class Unseekable(io.RawIOBase):
        def __init__(self): self.b = bytearray()
        def writable(self): return True
        def write(self, d): self.b += d; return len(d)
        def tell(self): raise OSError
    u = Unseekable()
    with zipfile.ZipFile(u, 'w', zipfile.ZIP_DEFLATED) as zf:
        zf.writestr('streamed.txt', text)
        zf.writestr('folder/', b'')
    put(f'{out}/zip', 'descriptors.zip', bytes(u.b))
    b = io.BytesIO()
    with zipfile.ZipFile(b, 'w', zipfile.ZIP_STORED) as zf:
        zf.writestr(zipfile.ZipInfo('café.txt'), b'cafe')
        zf.writestr('näme.txt', b'utf8')
    put(f'{out}/zip', 'names.zip', b.getvalue())

    b = io.BytesIO()
    with tarfile.open(fileobj=b, mode='w', format=tarfile.PAX_FORMAT) as tf:
        info = tarfile.TarInfo('p' * 120 + '/file.txt')
        info.size = len(text)
        tf.addfile(info, io.BytesIO(text))
        info = tarfile.TarInfo('hard')
        info.type = tarfile.LNKTYPE
        info.linkname = 'p' * 120 + '/file.txt'
        tf.addfile(info)
    put(f'{out}/tar', 'python-pax.tar', b.getvalue())

    # Names that make far more folders than entries (audit 18 H1, K1870):
    # one entry 300 folders deep, and 10 entries of 40 distinct folders
    # each. Kondensar's window once hung building the tree of these; the
    # fuzzer builds every archive's tree (tools/fuzz/archive/fuzz_archive.c).
    deep = 'a/' * 300 + 'f.txt'
    wide = [''.join(f'{chr(97 + e)}{f:02d}/' for f in range(40)) + 'x' for e in range(10)]
    b = io.BytesIO()
    with zipfile.ZipFile(b, 'w', zipfile.ZIP_STORED) as zf:
        zf.writestr(deep, b'deep')
        for name in wide:
            zf.writestr(name, b'')
    put(f'{out}/zip', 'many-folders.zip', b.getvalue())
    b = io.BytesIO()
    with tarfile.open(fileobj=b, mode='w', format=tarfile.PAX_FORMAT) as tf:
        for name in [deep] + wide:
            info = tarfile.TarInfo(name)
            tf.addfile(info, io.BytesIO(b''))
    put(f'{out}/tar', 'many-folders.tar', b.getvalue())

    put(f'{out}/gzip', 'two-members.gz', gzip.compress(b'one\n') + gzip.compress(b'two\n'))
    b = io.BytesIO()
    with gzip.GzipFile('named.txt', 'wb', fileobj=b, mtime=0) as gf:
        gf.write(text)
    put(f'{out}/gzip', 'named.gz', b.getvalue())

    inf = f'{out}/inflate'
    for level in (0, 1, 6, 9):
        c = zlib.compressobj(level, zlib.DEFLATED, -15)
        put(inf, f'level{level}.bin', c.compress(text + noise) + c.flush())
    c = zlib.compressobj(9, zlib.DEFLATED, -15, 9, zlib.Z_FIXED)
    put(inf, 'fixed.bin', c.compress(text) + c.flush())
    c = zlib.compressobj(9, zlib.DEFLATED, -15)
    put(inf, 'zeros.bin', c.compress(bytes(40000)) + c.flush())
    put(inf, 'empty.bin', zlib.compressobj(6, zlib.DEFLATED, -15).flush())


if __name__ == '__main__':
    main()
