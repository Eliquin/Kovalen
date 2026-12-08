#!/usr/bin/env python3
# =============================================================================
# exfat-read.py - read a file out of an exFAT image, for run-tests.sh.
#
# After the kernel tests write to an exFAT stick, the host checks the result
# with someone else's code: fsck.exfat (exfatprogs) for the volume, and this
# small reader for the files - it needs no FUSE, no loop device and no root.
# It is written from the exFAT specification, not from Kovalen's driver, and
# checks on its way what a reader has to trust: the boot region checksum,
# every entry set's checksum and name hash (over the volume's upcase table)
# in the folders it walks, and that a chain is exactly as long as its size.
#
# Usage:
#   exfat-read.py IMAGE PATH           the file's contents to stdout
#   exfat-read.py --info IMAGE PATH    "size valid nofatchain head" where
#                                      head is the first 16 bytes in hex
#   exfat-read.py --bitmap IMAGE       walk every folder and compare the
#                                      clusters the files own with the
#                                      allocation bitmap: "files N, clusters
#                                      N" if they agree exactly (fsck.exfat
#                                      -n reports a file on free clusters,
#                                      but not clusters marked used that no
#                                      file owns)
#   exfat-read.py --damage IMAGE       leave the volume as a power cut in the
#                                      middle of a change would: VolumeDirty
#                                      set, and 7 free clusters near the end
#                                      marked used ("lost"), for the kernel's
#                                      fsck to repair
# Exit status 0, or 1 with a message on stderr.
# =============================================================================
import struct
import sys


class Bad(Exception):
    pass


def checksum16(data, skip=(2, 3)):
    s = 0
    for i, b in enumerate(data):
        if i in skip:
            continue
        s = (((s & 1) << 15) | (s >> 1)) + b
        s &= 0xFFFF
    return s


def checksum32(data, skip=()):
    s = 0
    for i, b in enumerate(data):
        if i in skip:
            continue
        s = (((s & 1) << 31) | (s >> 1)) + b
        s &= 0xFFFFFFFF
    return s


class Volume:
    def __init__(self, path):
        self.f = open(path, 'rb')
        region = self.read(0, 12 * 512)
        if region[3:11] != b'EXFAT   ':
            raise Bad('not an exFAT volume')
        if region[0x6C] != 9:
            raise Bad('only 512-byte sectors')
        expected = checksum32(region[:11 * 512], skip=(0x6A, 0x6B, 0x70))
        for i in range(0, 512, 4):
            if struct.unpack_from('<I', region, 11 * 512 + i)[0] != expected:
                raise Bad('boot region checksum is wrong')
        (self.fat_offset, self.fat_length, self.heap, self.count,
         self.root) = struct.unpack_from('<IIIII', region, 0x50)
        self.flags = struct.unpack_from('<H', region, 0x6A)[0]
        self.cluster = 512 << region[0x6D]
        self.upcase = list(range(65536))
        # The root's special entries: the upcase table.
        root = self.read_extent(self.root, False, None)
        for at in range(0, len(root), 32):
            t = root[at]
            if t == 0:
                break
            if t == 0x82:
                first, size = struct.unpack_from('<IQ', root, at + 20)
                raw = self.read_extent(first, False, size)
                if checksum32(raw) != struct.unpack_from('<I', root, at + 4)[0]:
                    raise Bad('upcase table checksum is wrong')
                units = struct.unpack('<%dH' % (len(raw) // 2), raw)
                c, i = 0, 0
                while i < len(units) and c < 65536:
                    if units[i] == 0xFFFF and i + 1 < len(units):
                        c += units[i + 1]
                        i += 2
                        continue
                    self.upcase[c] = units[i]
                    c += 1
                    i += 1

    def read(self, offset, size):
        self.f.seek(offset)
        data = self.f.read(size)
        if len(data) != size:
            raise Bad('read past the end of the image')
        return data

    def fat(self, cluster):
        return struct.unpack('<I', self.read(self.fat_offset * 512 + cluster * 4, 4))[0]

    def clusters(self, first, contiguous, size):
        """The clusters of an extent: `size` bytes' worth, or (size None) the
        whole chain."""
        need = None if size is None else (size + self.cluster - 1) // self.cluster
        out = []
        if contiguous:
            out = list(range(first, first + need))
        else:
            c = first
            while 2 <= c < self.count + 2:
                if len(out) > self.count:
                    raise Bad('a chain loops')
                out.append(c)
                if need is not None and len(out) == need:
                    if self.fat(c) < 0xFFFFFFF8:
                        raise Bad('a chain goes on past its size')
                    break
                c = self.fat(c)
        if need is not None and len(out) != need:
            raise Bad('a chain is shorter than its size')
        for c in out:
            if not 2 <= c < self.count + 2:
                raise Bad('a cluster outside the volume')
        return out

    def read_extent(self, first, contiguous, size, limit=None):
        data = bytearray()
        want = size if limit is None else min(size, limit)
        for c in self.clusters(first, contiguous, size):
            if want is not None and len(data) >= want:
                break
            data += self.read((self.heap + (c - 2) * (self.cluster // 512)) * 512,
                              self.cluster)
        return bytes(data if want is None else data[:want])

    def name_hash(self, name):
        h = 0
        for ch in name:
            u = self.upcase[ch]
            for b in (u & 0xFF, u >> 8):
                h = ((((h & 1) << 15) | (h >> 1)) + b) & 0xFFFF
        return h

    def entries(self, data):
        """The file entry sets of a directory: (name, attributes, stream)."""
        at = 0
        while at < len(data):
            t = data[at]
            if t == 0:
                return
            if t != 0x85:
                at += 32
                continue
            n = data[at + 1]
            entry_set = data[at:at + 32 * (n + 1)]
            if checksum16(entry_set) != struct.unpack_from('<H', entry_set, 2)[0]:
                raise Bad('an entry set has a wrong checksum')
            stream = entry_set[32:64]
            if stream[0] != 0xC0:
                raise Bad('an entry set without a stream entry')
            length = stream[3]
            units = []
            for k in range(length):
                entry = entry_set[64 + (k // 15) * 32:]
                if entry[0] != 0xC1:
                    raise Bad('a name entry is missing')
                units.append(struct.unpack_from('<H', entry, 2 + (k % 15) * 2)[0])
            if self.name_hash(units) != struct.unpack_from('<H', stream, 4)[0]:
                raise Bad('a name hash is wrong')
            name = struct.pack('<%dH' % length, *units).decode('utf-16-le')
            yield name, struct.unpack_from('<H', entry_set, 4)[0], stream
            at += 32 * (n + 1)

    def check_bitmap(self):
        owned = {}

        def own(clusters, what):
            for c in clusters:
                if c in owned:
                    raise Bad('cluster %d is used by %s and %s' % (c, owned[c], what))
                owned[c] = what

        root = self.read_extent(self.root, False, None)
        own(self.clusters(self.root, False, None), '/')
        bitmap = None
        for at in range(0, len(root), 32):
            t = root[at]
            if t == 0:
                break
            if t in (0x81, 0x82):
                first, size = struct.unpack_from('<IQ', root, at + 20)
                own(self.clusters(first, False, size), 'the bitmap' if t == 0x81 else 'upcase')
                if t == 0x81:
                    bitmap = self.read_extent(first, False, size)
        if bitmap is None:
            raise Bad('no allocation bitmap')
        files = 0
        stack = [('', root)]
        while stack:
            where, data = stack.pop()
            for name, attributes, stream in self.entries(data):
                path = where + '/' + name
                flags = stream[1]
                first, size = struct.unpack_from('<IQ', stream, 20)
                if first == 0:
                    if size != 0:
                        raise Bad(path + ': a size but no clusters')
                    continue
                own(self.clusters(first, bool(flags & 2), size), path)
                if attributes & 0x10:
                    stack.append((path, self.read_extent(first, bool(flags & 2), size)))
                else:
                    files += 1
        for c in range(2, self.count + 2):
            used = bool(bitmap[(c - 2) // 8] & (1 << ((c - 2) % 8)))
            if used and c not in owned:
                raise Bad('cluster %d is marked used but no file owns it' % c)
            if not used and c in owned:
                raise Bad('cluster %d of %s is marked free' % (c, owned[c]))
        return files, len(owned)

    def lookup(self, path):
        data = self.read_extent(self.root, False, None)
        stream = None
        parts = [p for p in path.split('/') if p]
        for i, part in enumerate(parts):
            for name, attributes, s in self.entries(data):
                if name.upper() == part.upper():
                    stream = s
                    break
            else:
                raise Bad('not found: ' + part)
            flags, = struct.unpack_from('<B', stream, 1)
            valid, first, size = (struct.unpack_from('<Q', stream, 8)[0],
                                  struct.unpack_from('<I', stream, 20)[0],
                                  struct.unpack_from('<Q', stream, 24)[0])
            if valid > size:
                raise Bad('ValidDataLength is past DataLength')
            if i + 1 < len(parts):
                if not attributes & 0x10:
                    raise Bad('not a folder: ' + part)
                data = self.read_extent(first, bool(flags & 2), size)
        return flags, valid, first, size


def damage(path, leaked=7):
    """VolumeDirty set, `leaked` free clusters near the end marked used."""
    v = Volume(path)
    root = v.read_extent(v.root, False, None)
    bitmap = None
    for at in range(0, len(root), 32):
        if root[at] == 0:
            break
        if root[at] == 0x81:
            bitmap = struct.unpack_from('<IQ', root, at + 20)
            break
    if bitmap is None:
        raise Bad('no allocation bitmap')
    clusters = v.clusters(bitmap[0], False, bitmap[1])
    with open(path, 'r+b') as f:
        first = v.count + 2 - 20
        for c in range(first, first + leaked):
            byte = (c - 2) // 8
            where = ((v.heap + (clusters[byte // v.cluster] - 2) * (v.cluster // 512)) * 512 +
                     byte % v.cluster)
            f.seek(where)
            value = f.read(1)[0]
            if value & (1 << ((c - 2) % 8)):
                raise Bad('cluster %d is not free' % c)
            f.seek(where)
            f.write(bytes([value | (1 << ((c - 2) % 8))]))
        f.seek(0x6A)
        flags = struct.unpack('<H', f.read(2))[0]
        f.seek(0x6A)
        f.write(struct.pack('<H', flags | 2))


def main(argv):
    if argv[1:2] == ['--damage'] and len(argv) == 3:
        try:
            damage(argv[2])
            return 0
        except (Bad, OSError, struct.error) as e:
            print('exfat-read.py: %s' % e, file=sys.stderr)
            return 1
    if argv[1:2] == ['--bitmap'] and len(argv) == 3:
        try:
            files, clusters = Volume(argv[2]).check_bitmap()
            print('files %d, clusters %d' % (files, clusters))
            return 0
        except (Bad, OSError, struct.error) as e:
            print('exfat-read.py: %s' % e, file=sys.stderr)
            return 1
    info = argv[1:2] == ['--info']
    if info:
        argv = argv[1:]
    if len(argv) != 3:
        print(__doc__ or 'usage: exfat-read.py [--info] IMAGE PATH', file=sys.stderr)
        return 1
    try:
        v = Volume(argv[1])
        flags, valid, first, size = v.lookup(argv[2])
        contiguous = bool(flags & 2)
        if first == 0:
            if size != 0:
                raise Bad('a file with a size but no clusters')
            clusters = []
        else:
            clusters = v.clusters(first, contiguous, size)  # checks the chain
        if info:
            head = v.read_extent(first, contiguous, size, 16)[:min(16, valid)] if first else b''
            print(size, valid, int(contiguous), head.hex())
            return 0
        out = sys.stdout.buffer
        done = 0
        for c in clusters:
            if done >= size:
                break
            piece = min(v.cluster, size - done)
            if done >= valid:
                data = bytes(piece)
            else:
                data = v.read((v.heap + (c - 2) * (v.cluster // 512)) * 512, piece)
                if done + piece > valid:
                    data = data[:valid - done] + bytes(done + piece - valid)
            out.write(data)
            done += piece
        return 0
    except (Bad, OSError, struct.error) as e:
        print('exfat-read.py: %s' % e, file=sys.stderr)
        return 1


if __name__ == '__main__':
    sys.exit(main(sys.argv))
