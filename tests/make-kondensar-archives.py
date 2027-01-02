#!/usr/bin/env python3
"""
make-kondensar-archives.py OUTDIR - the archives Kondensar is tested on,
made at test time (nothing binary is committed):

  src/                  a small tree of files and folders (ASCII names, so
                        mcopy puts it on the FAT test disk as it is)
  made by the host's own tools, from src/:
    good.zip            zip -r (deflate)          stored.zip   zip -0
    zip64.zip           zip -fz (ZIP64 records)   stream.zip   data descriptors
    symlink.zip         zip -y with a link in it
    good.tar            ustar                     pax.tar      pax, a long name
    gnu.tar             GNU, a long name          special.tar  link, hard link, FIFO
    good.tar.gz         tar czf                   good.tgz     the same, .tgz
    hello.txt.gz        gzip                      multi.gz     two gzip members
  made here, byte by byte (what no honest tool makes):
    slip.zip  abs.zip  drive.zip  backslash.zip  slip.tar  abs.tar
                        unsafe names, each with a harmless "ok.txt" too
    encrypted.zip       an entry with the encryption flag
    bomb.zip            64 MiB of zeros, deflated: a ratio past 1000
    liar.zip            2 MiB inflated from an entry that says 1000 bytes
    many.zip            2000 entries
    big4g.zip           one file of 4 GiB + 1 MiB (ZIP64, 4 MiB on disk)
    nospace.zip         one file of 1024 MiB (more than the 768 MiB test disk holds)
    fatnames.zip        names FAT can't hold: what?.txt, CON.txt, "trail."
    cp437.zip           a CP437 name (caf\\x82.txt is "cafe" with an e-acute)
    utf8.zip            a UTF-8 name (flag bit 11)
    ctlnames.zip        names with terminal controls: ESC sequences, a C1
                        CSI (UTF-8), a newline (audit 18 M5)
    names.txt           the list of src/ (sorted), for the checks

The 4 GiB and 100 MiB entries are cheap: one megabyte of zeros deflated
with a FULL FLUSH is a piece of deflate that stands alone, so the piece
repeated is the deflate of many megabytes.
"""
import gzip
import os
import random
import struct
import subprocess
import sys
import zipfile
import zlib

MTIME = 1767225600          # 2026-01-01 00:00 UTC, for every file of src/


def write(path, data):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, 'wb') as f:
        f.write(data)


def make_tree(root):
    rnd = random.Random(1234)
    write(f'{root}/hello.txt', b'Hello, Kovalen!\n')
    write(f'{root}/empty.txt', b'')
    write(f'{root}/docs/readme.md', b''.join(
        b'Line %d of the readme: Kondensar packs and unpacks.\n' % i for i in range(400)))
    write(f'{root}/docs/deep/er/still/notes.txt', b'deep inside\n' * 10)
    write(f'{root}/data/random.bin', bytes(rnd.getrandbits(8) for _ in range(256 * 1024)))
    write(f'{root}/data/zeros.bin', bytes(1 << 20))
    write(f'{root}/data/mixed.bin', b''.join(
        bytes(rnd.getrandbits(8) for _ in range(64)) + bytes(960) for _ in range(512)))
    os.makedirs(f'{root}/emptydir', exist_ok=True)
    names = []
    for dirpath, dirnames, filenames in os.walk(root):
        for n in dirnames + filenames:
            p = os.path.join(dirpath, n)
            os.utime(p, (MTIME, MTIME))
            rel = os.path.relpath(p, root)
            names.append(rel + ('/' if os.path.isdir(p) else ''))
    os.utime(root, (MTIME, MTIME))
    return sorted(names)


def run(args, cwd):
    subprocess.run(args, cwd=cwd, check=True, stdout=subprocess.DEVNULL)


# --- zips made by hand ------------------------------------------------------

def dos_time(t=MTIME):
    import time
    tm = time.gmtime(t)
    return ((tm.tm_hour << 11) | (tm.tm_min << 5) | (tm.tm_sec // 2),
            ((tm.tm_year - 1980) << 9) | (tm.tm_mon << 5) | tm.tm_mday)


def raw_zip(path, entries):
    """entries: dicts with name (bytes), data (stored bytes), method, crc,
    size (uncompressed), flags, zip64 (bool: sizes in a ZIP64 extra)."""
    out = bytearray()
    central = bytearray()
    t, d = dos_time()
    for e in entries:
        name, data = e['name'], e['data']
        method, flags = e.get('method', 0), e.get('flags', 0)
        size = e.get('size', len(data))
        crc = e.get('crc', zlib.crc32(data) if method == 0 else 0)
        z64 = e.get('zip64', False)
        offset = len(out)
        if z64:
            extra = struct.pack('<HHQQ', 1, 16, size, len(data))
            csize32 = usize32 = 0xFFFFFFFF
            version = 45
        else:
            extra = b''
            csize32, usize32 = len(data), size
            version = 20
        out += struct.pack('<IHHHHHIIIHH', 0x04034b50, version, flags, method, t, d, crc,
                           csize32, usize32, len(name), len(extra)) + name + extra + data
        cextra = extra
        central += struct.pack('<IHHHHHHIIIHHHHHII', 0x02014b50, (3 << 8) | version, version,
                               flags, method, t, d, crc, csize32, usize32, len(name),
                               len(cextra), 0, 0, 0, 0o100644 << 16, offset) + name + cextra
    cd_offset = len(out)
    out += central
    out += struct.pack('<IHHHHIIH', 0x06054b50, 0, 0, len(entries), len(entries),
                       len(central), cd_offset, 0)
    write(path, bytes(out))


def stored(name, data, **kw):
    e = {'name': name if isinstance(name, bytes) else name.encode(), 'data': data}
    e.update(kw)
    return e


def deflated(name, data, level=9):
    c = zlib.compressobj(level, zlib.DEFLATED, -15)
    packed = c.compress(data) + c.flush()
    return {'name': name.encode(), 'data': packed, 'method': 8, 'size': len(data),
            'crc': zlib.crc32(data)}


def zeros_entry(name, megabytes):
    """`megabytes` MiB of zeros, deflated by repeating one stand-alone piece."""
    c = zlib.compressobj(9, zlib.DEFLATED, -15)
    piece = c.compress(bytes(1 << 20)) + c.flush(zlib.Z_FULL_FLUSH)
    end = zlib.compressobj(9, zlib.DEFLATED, -15).flush(zlib.Z_FINISH)
    crc = 0
    mib = bytes(1 << 20)
    for _ in range(megabytes):
        crc = zlib.crc32(mib, crc)
    size = megabytes << 20
    return {'name': name.encode(), 'data': piece * megabytes + end, 'method': 8,
            'size': size, 'crc': crc, 'zip64': size >= 0xFFFFFFFF}


def tar_header(name, size=0, kind=b'0', link=b''):
    h = bytearray(512)
    name = name.encode() if isinstance(name, str) else name
    h[0:len(name)] = name
    h[100:108] = b'0000644\0'
    h[108:116] = b'0000000\0'
    h[116:124] = b'0000000\0'
    h[124:136] = b'%011o\0' % size
    h[136:148] = b'%011o\0' % MTIME
    h[148:156] = b' ' * 8
    h[156:157] = kind
    h[157:157 + len(link)] = link
    h[257:265] = b'ustar\x0000'
    h[148:156] = b'%06o\0 ' % sum(h)
    return bytes(h)


def raw_tar(path, entries):
    out = bytearray()
    for name, data in entries:
        out += tar_header(name, len(data))
        out += data + bytes(-len(data) % 512)
    out += bytes(1024)
    out += bytes(-len(out) % 10240)
    write(path, bytes(out))


def main():
    out = sys.argv[1]
    os.makedirs(out, exist_ok=True)
    src = f'{out}/src'
    names = make_tree(src)
    with open(f'{out}/names.txt', 'w') as f:
        f.write(''.join(n + '\n' for n in names))

    # The host's tools, from inside src/ (names relative to it).
    run(['zip', '-q', '-r', '-X', '../good.zip', '.'], src)
    run(['zip', '-q', '-r', '-X', '-0', '../stored.zip', '.'], src)
    run(['zip', '-q', '-r', '-X', '-fz', '../zip64.zip', '.'], src)
    run(['tar', '--format=ustar', '-cf', '../good.tar', '.'], src)
    run(['tar', '-czf', '../good.tar.gz', '.'], src)
    run(['tar', '-czf', '../good.tgz', '.'], src)
    subprocess.run(['gzip', '-c', '-9', 'hello.txt'], cwd=src, check=True,
                   stdout=open(f'{out}/hello.txt.gz', 'wb'))
    a = zlib.compressobj(9, zlib.DEFLATED, 31)
    b = zlib.compressobj(9, zlib.DEFLATED, 31)
    write(f'{out}/multi.gz', a.compress(b'first member\n') + a.flush() +
          b.compress(b'second member\n') + b.flush())

    # Data descriptors: Python's zipfile writing to a pipe-like file.
    class Unseekable:
        def __init__(self, f): self.f = f
        def write(self, b): return self.f.write(b)
        def flush(self): self.f.flush()
        def tell(self): raise OSError('unseekable')
    with open(f'{out}/stream.zip', 'wb') as raw:
        with zipfile.ZipFile(Unseekable(raw), 'w', zipfile.ZIP_DEFLATED) as z:
            for n in names:
                if not n.endswith('/'):
                    with open(f'{src}/{n}', 'rb') as f:
                        z.writestr(n, f.read())

    # Long names, links and a FIFO, in a tree of their own.
    side = f'{out}/side'
    long_dir = 'a-folder-with-a-rather-long-name/' * 3
    write(f'{side}/{long_dir}the-file-at-the-end-of-a-long-path.txt', b'long path\n')
    write(f'{side}/real.txt', b'real\n')
    if not os.path.lexists(f'{side}/link'):
        os.symlink('real.txt', f'{side}/link')
    if not os.path.exists(f'{side}/hard.txt'):
        os.link(f'{side}/real.txt', f'{side}/hard.txt')
    if not os.path.exists(f'{side}/fifo'):
        os.mkfifo(f'{side}/fifo')
    run(['tar', '--format=pax', '-cf', '../pax.tar', long_dir, 'real.txt'], side)
    run(['tar', '--format=gnu', '-cf', '../gnu.tar', long_dir, 'real.txt'], side)
    run(['tar', '--format=pax', '-cf', '../special.tar', 'real.txt', 'link', 'hard.txt',
         'fifo'], side)
    run(['zip', '-q', '-y', '-X', '../symlink.zip', 'real.txt', 'link'], side)
    # For kz_add (audit 14 M5): links, a FIFO and a script's mode kept or
    # reported when the archive is written again.
    write(f'{side}/run.sh', b'#!/bin/sh\necho run\n')
    os.chmod(f'{side}/run.sh', 0o755)
    run(['tar', '--format=pax', '-cf', '../addmodes.tar', 'real.txt', 'link', 'hard.txt',
         'fifo', 'run.sh'], side)

    # The list's names in all (audit 14 M4): 40 GNU long names of 60000
    # bytes each, 2.3 MiB of names, plain and gzipped (where it matters:
    # a few KB unpack to megabytes of names).
    longnames = bytearray()
    for i in range(40):
        name = (b'%02d-' % i) + b'n' * 59996 + b'\0'
        longnames += tar_header('././@LongLink', len(name), kind=b'L')
        longnames += name + bytes(-len(name) % 512)
        longnames += tar_header('x%d' % i, 0)
    longnames += bytes(1024)
    write(f'{out}/longnames.tar', bytes(longnames))
    write(f'{out}/longnames.tar.gz', gzip.compress(bytes(longnames), 9))

    ok = stored('ok.txt', b'harmless\n')
    raw_zip(f'{out}/slip.zip', [ok, stored('../evil.txt', b'evil\n')])
    raw_zip(f'{out}/abs.zip', [ok, stored('/tmp/evil.txt', b'evil\n')])
    raw_zip(f'{out}/drive.zip', [ok, stored('C:/evil.txt', b'evil\n')])
    raw_zip(f'{out}/backslash.zip', [ok, stored('a\\..\\..\\evil.txt', b'evil\n')])
    raw_tar(f'{out}/slip.tar', [('ok.txt', b'harmless\n'), ('sub/../../evil.txt', b'evil\n')])
    raw_tar(f'{out}/abs.tar', [('ok.txt', b'harmless\n'), ('/evil.txt', b'evil\n')])
    raw_zip(f'{out}/encrypted.zip', [ok, stored('secret.txt', bytes(range(12)) + b'xxxx',
                                                flags=1, crc=0)])
    raw_zip(f'{out}/bomb.zip', [zeros_entry('bomb.bin', 64)])
    liar = deflated('liar.bin', bytes(2 << 20))
    liar['size'] = 1000
    raw_zip(f'{out}/liar.zip', [liar])
    raw_zip(f'{out}/many.zip', [stored(f'many/{i:04d}.txt', b'%d\n' % i) for i in range(2000)])
    raw_zip(f'{out}/big4g.zip', [ok, zeros_entry('huge.bin', 4097)])
    raw_zip(f'{out}/nospace.zip', [zeros_entry('large.bin', 1024)])
    raw_zip(f'{out}/fatnames.zip', [stored('what?.txt', b'what\n'), stored('CON.txt', b'con\n'),
                                    stored('trail.', b'trail\n'), ok])
    raw_zip(f'{out}/cp437.zip', [stored(b'caf\x82.txt', b'cafe\n')])
    raw_zip(f'{out}/ctlnames.zip', [stored(b'hide\x1b[2K\x1b[1Aevil.txt', b'esc\n'),
                                    stored(b'c1-\xc2\x9b2J.txt', b'c1\n', flags=1 << 11),
                                    stored(b'two\nlines.txt', b'nl\n')])
    raw_zip(f'{out}/utf8.zip', [stored('caf\u00e9-\u540d\u524d.txt'.encode(), b'utf8\n',
                                       flags=1 << 11)])


if __name__ == '__main__':
    main()
