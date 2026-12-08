/*
 * ext4_htree.c - hashed folder indexes ("htree", the dir_index feature):
 * finding a name through the index, and keeping the index right as names
 * come and go. See ext4_internal.h for how the driver is split up.
 *
 * Written from the public description of the on-disk format (the Linux
 * kernel's "ext4 Data Structures and Algorithms" documentation); no code
 * was taken from Linux or e2fsprogs.
 *
 * AN HTREE FOLDER (INDEX_FL on its inode) is still a file of blocks of
 * entries, but its first block is the ROOT of an index, and a few other
 * blocks are inner index NODES. Every name has a HASH (a 32-bit number
 * worked out from the name: half MD4, TEA or the old "legacy" hash, with
 * the volume's seed; chars taken signed or unsigned as the superblock's
 * flags say). The index is sorted by hash: each index entry is (lowest
 * hash, block), and the block below holds the names with hashes from its
 * hash up to the next entry's. So a lookup reads the root, at most two
 * nodes, and one LEAF block of entries, instead of the whole folder.
 *
 *   root (block 0)   "." and ".." (spanning the block, so a reader that
 *                    knows nothing of the index sees nothing more), then
 *                    the hash kind and depth, then (limit, count, block)
 *                    and the entries (hash, block)
 *   node             one empty entry spanning the block, then (limit,
 *                    count, block) and the entries
 *   leaf             ordinary entries (with their checksum tail)
 * With metadata_csum the root and nodes end in a "dx tail" right after
 * their last possible entry: a CRC-32C over the entries in use and the
 * tail.
 *
 * A name goes into the leaf its hash picks. A FULL LEAF IS SPLIT: its
 * entries are sorted by hash, the upper half (by size) moves to a new
 * block at the folder's end, and an index entry (the first moved hash,
 * the new block) goes in after the old one. If the moved half starts with
 * the same hash the old half ends with (two names, one hash), the new
 * entry's lowest bit is set: "continued from the block before", and a
 * lookup for that hash reads on into the next leaf. A full node is split
 * the same way (half its entries to a new node, an entry for it in the
 * node above); a full root GROWS the index a level: its entries move into
 * a new node, and the root points at that one node. Linux allows two
 * levels below the root without the largedir feature and three with it;
 * past that a folder is full (-ENOSPC, with a line in the log), as on
 * Linux. Names that go never shrink the index (Linux doesn't either).
 *
 * A FOLDER THAT OUTGROWS ONE BLOCK becomes indexed, as Linux does it,
 * when the volume has dir_index: its entries move to a new block 1, and
 * block 0 becomes the root. A folder that is already bigger without an
 * index stays as it is (read and written in order).
 *
 * Every change here is part of the operation's transaction (ext4_meta_*),
 * so a power cut leaves the index as it was or as it became, never half.
 *
 * Anything wrong found in an index (an unknown hash, a limit or count
 * that doesn't fit, a block out of the folder) is EXT4_BAD_INDEX: a reader
 * then reads the folder in order (every name is in a leaf anyway), and a
 * writer drops the index first (ext4_write.c), as before this file.
 */
#include <stdint.h>
#include <stdbool.h>
#include "fs/ext4_internal.h"
#include "block/block.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/crc32.h"
#include "lib/klog.h"

#define DX_ROOT_INFO        0x18        /* after "." and ".." */
#define DX_ROOT_ENTRIES     0x20
#define DX_NODE_ENTRIES     8           /* after the empty entry */
#define DX_TAIL_SIZE        8
#define DX_INFO_LENGTH      8
#define DX_BLOCK_MASK       0x0FFFFFFFu /* the top bits of a block are not its number */
#define DX_HASH_LEGACY      0
#define DX_HASH_HALF_MD4    1
#define DX_HASH_TEA         2
#define DX_HASH_UNSIGNED    3           /* added to the three above */
#define DX_HASH_LAST        5
#define SB_FLAGS_UNSIGNED_HASH 0x0002
#define HTREE_EOF           0x7FFFFFFFu

/* -------------------------------------------------------------- hashes -- */

static int name_char(const char *name, size_t i, bool unsigned_chars)
{
    return unsigned_chars ? (int)(unsigned char)name[i] : (int)(signed char)name[i];
}

static uint32_t legacy_hash(const char *name, size_t length, bool unsigned_chars)
{
    uint32_t h0 = 0x12A3FE2Du, h1 = 0x37ABE8F9u;
    for (size_t i = 0; i < length; i++) {
        uint32_t h = h1 + (h0 ^ (uint32_t)(name_char(name, i, unsigned_chars) * 7152373));
        if (h & 0x80000000u)
            h -= 0x7FFFFFFFu;
        h1 = h0;
        h0 = h;
    }
    return h0 << 1;
}

/* Up to `words` 32-bit words of the name, padded with its length. */
static void name_words(const char *name, size_t length, uint32_t *out, int words,
                       bool unsigned_chars)
{
    uint32_t pad = (uint32_t)length | ((uint32_t)length << 8);
    pad |= pad << 16;
    uint32_t value = pad;
    if (length > (size_t)words * 4)
        length = (size_t)words * 4;
    for (size_t i = 0; i < length; i++) {
        value = (uint32_t)name_char(name, i, unsigned_chars) + (value << 8);
        if (i % 4 == 3) {
            *out++ = value;
            value = pad;
            words--;
        }
    }
    if (--words >= 0)
        *out++ = value;
    while (--words >= 0)
        *out++ = pad;
}

static uint32_t rol(uint32_t x, int s)
{
    return x << s | x >> (32 - s);
}

/* MD4's rounds, cut down (8 words in, 4 out). */
static void half_md4(uint32_t buf[4], const uint32_t in[8])
{
#define F(x, y, z) ((z) ^ ((x) & ((y) ^ (z))))
#define G(x, y, z) (((x) & (y)) + (((x) ^ (y)) & (z)))
#define H(x, y, z) ((x) ^ (y) ^ (z))
#define STEP(f, a, b, c, d, x, s) (a += f(b, c, d) + (x), a = rol(a, s))
    const uint32_t k2 = 0x5A827999u, k3 = 0x6ED9EBA1u;
    uint32_t a = buf[0], b = buf[1], c = buf[2], d = buf[3];
    STEP(F, a, b, c, d, in[0], 3);
    STEP(F, d, a, b, c, in[1], 7);
    STEP(F, c, d, a, b, in[2], 11);
    STEP(F, b, c, d, a, in[3], 19);
    STEP(F, a, b, c, d, in[4], 3);
    STEP(F, d, a, b, c, in[5], 7);
    STEP(F, c, d, a, b, in[6], 11);
    STEP(F, b, c, d, a, in[7], 19);
    STEP(G, a, b, c, d, in[1] + k2, 3);
    STEP(G, d, a, b, c, in[3] + k2, 5);
    STEP(G, c, d, a, b, in[5] + k2, 9);
    STEP(G, b, c, d, a, in[7] + k2, 13);
    STEP(G, a, b, c, d, in[0] + k2, 3);
    STEP(G, d, a, b, c, in[2] + k2, 5);
    STEP(G, c, d, a, b, in[4] + k2, 9);
    STEP(G, b, c, d, a, in[6] + k2, 13);
    STEP(H, a, b, c, d, in[3] + k3, 3);
    STEP(H, d, a, b, c, in[7] + k3, 9);
    STEP(H, c, d, a, b, in[2] + k3, 11);
    STEP(H, b, c, d, a, in[6] + k3, 15);
    STEP(H, a, b, c, d, in[1] + k3, 3);
    STEP(H, d, a, b, c, in[5] + k3, 9);
    STEP(H, c, d, a, b, in[0] + k3, 11);
    STEP(H, b, c, d, a, in[4] + k3, 15);
    buf[0] += a;
    buf[1] += b;
    buf[2] += c;
    buf[3] += d;
#undef F
#undef G
#undef H
#undef STEP
}

/* The Tiny Encryption Algorithm's mixing, 16 rounds. */
static void tea(uint32_t buf[4], const uint32_t in[4])
{
    uint32_t sum = 0, b0 = buf[0], b1 = buf[1];
    uint32_t a = in[0], b = in[1], c = in[2], d = in[3];
    for (int n = 0; n < 16; n++) {
        sum += 0x9E3779B9u;
        b0 += ((b1 << 4) + a) ^ (b1 + sum) ^ ((b1 >> 5) + b);
        b1 += ((b0 << 4) + c) ^ (b0 + sum) ^ ((b0 >> 5) + d);
    }
    buf[0] += b0;
    buf[1] += b1;
}

uint32_t ext4_dx_hash(const struct volume *v, uint32_t version, const char *name, size_t length)
{
    uint32_t buf[4] = { 0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u };
    if (v->hash_seed[0] | v->hash_seed[1] | v->hash_seed[2] | v->hash_seed[3])
        memcpy(buf, v->hash_seed, sizeof buf);
    bool unsigned_chars = version >= DX_HASH_UNSIGNED;
    uint32_t in[8], hash = 0;
    const char *p = name;
    long left = (long)length;
    switch (version % DX_HASH_UNSIGNED) {
    case DX_HASH_LEGACY:
        hash = legacy_hash(name, length, unsigned_chars);
        break;
    case DX_HASH_HALF_MD4:
        for (; left > 0; left -= 32, p += 32) {
            name_words(p, (size_t)left, in, 8, unsigned_chars);
            half_md4(buf, in);
        }
        hash = buf[1];
        break;
    case DX_HASH_TEA:
        for (; left > 0; left -= 16, p += 16) {
            name_words(p, (size_t)left, in, 4, unsigned_chars);
            tea(buf, in);
        }
        hash = buf[0];
        break;
    }
    hash &= ~1u;
    if (hash == HTREE_EOF << 1)
        hash = (HTREE_EOF - 1) << 1;
    return hash;
}

/* --------------------------------------------------- index blocks -- */

static uint32_t tail_bytes(const struct volume *v)
{
    return v->csum ? DX_TAIL_SIZE : 0;
}

static uint32_t root_limit(const struct volume *v)
{
    return (v->block_size - DX_ROOT_ENTRIES - tail_bytes(v)) / 8;
}

static uint32_t node_limit(const struct volume *v)
{
    return (v->block_size - DX_NODE_ENTRIES - tail_bytes(v)) / 8;
}

static uint32_t max_levels(const struct volume *v)
{
    return (v->incompat & INCOMPAT_LARGEDIR) ? 3 : 2;
}

/* Entry i of an index whose (limit, count) is at byte `at`: entry 0 has
 * no hash (it is below every other). */
static uint32_t dx_count(const uint8_t *b, uint32_t at) { return get16(b + at + 2); }
static uint32_t dx_limit(const uint8_t *b, uint32_t at) { return get16(b + at); }
static uint32_t dx_hash_of(const uint8_t *b, uint32_t at, uint32_t i)
{
    return i == 0 ? 0 : get32(b + at + 8 * i);
}
static uint32_t dx_block_of(const uint8_t *b, uint32_t at, uint32_t i)
{
    return get32(b + at + 8 * i + 4) & DX_BLOCK_MASK;
}

bool ext4_dx_csum_ok(const struct volume *v, const struct node *n, const uint8_t *b, uint32_t at)
{
    static const uint8_t zeros[4];
    if (at + 4 > v->block_size)
        return false;
    uint32_t limit = dx_limit(b, at), count = dx_count(b, at);
    uint32_t tail = at + limit * 8;
    if (count > limit || tail + DX_TAIL_SIZE > v->block_size)
        return false;
    uint32_t c = crc32c_raw(n->csum_seed, b, at + count * 8);
    c = crc32c_raw(c, b + tail, 4);
    c = crc32c_raw(c, zeros, 4);
    return c == get32(b + tail + 4);
}

/* An index block's checksum tail, after a change. */
static void dx_seal(const struct volume *v, const struct node *dir, uint8_t *b, uint32_t at)
{
    static const uint8_t zeros[4];
    if (!v->csum)
        return;
    uint32_t tail = at + dx_limit(b, at) * 8;
    put32(b + tail, 0);
    uint32_t c = crc32c_raw(dir->csum_seed, b, at + dx_count(b, at) * 8);
    c = crc32c_raw(c, b + tail, 4);
    c = crc32c_raw(c, zeros, 4);
    put32(b + tail + 4, c);
}

/* Is `b` (folder block 0 of an indexed folder) a root we can use? Sets
 * *levels (index blocks on the way down) and *version (the hash, signed
 * or unsigned as the volume says). */
static int root_check(const struct volume *v, const struct node *dir, const uint8_t *b,
                      uint32_t *levels, uint32_t *version)
{
    uint32_t bs = v->block_size;
    if (get32(b) != dir->ino || ext4_record_length(v, b) != 12 || b[6] != 1 || b[8] != '.' ||
        ext4_record_length(v, b + 12) != bs - 12 || b[12 + 6] != 2 ||
        memcmp(b + 12 + DIRENT_HEADER, "..", 2) != 0)
        return EXT4_BAD_INDEX;
    const uint8_t *info = b + DX_ROOT_INFO;
    uint32_t hash = info[4], length = info[5], depth = info[6], flags = info[7];
    if (get32(info) != 0 || length != DX_INFO_LENGTH || depth >= max_levels(v) || (flags & 1) ||
        hash > DX_HASH_LAST)
        return EXT4_BAD_INDEX;
    if (dx_limit(b, DX_ROOT_ENTRIES) != root_limit(v) || dx_count(b, DX_ROOT_ENTRIES) == 0 ||
        dx_count(b, DX_ROOT_ENTRIES) > root_limit(v))
        return EXT4_BAD_INDEX;
    if (v->csum && csum_wrong(ext4_dx_csum_ok(v, dir, b, DX_ROOT_ENTRIES))) {
        klog_warn("ext4: %s: folder inode %u: its index root has a wrong checksum",
                  v->dev->name, dir->ino);
        return -EIO;
    }
    if (hash < DX_HASH_UNSIGNED && v->hash_unsigned)
        hash += DX_HASH_UNSIGNED;
    *levels = depth + 1;
    *version = hash;
    return 0;
}

static int node_check(const struct volume *v, const struct node *dir, const uint8_t *b)
{
    if (get32(b) != 0 || ext4_record_length(v, b) != v->block_size || b[6] != 0 ||
        dx_limit(b, DX_NODE_ENTRIES) != node_limit(v) || dx_count(b, DX_NODE_ENTRIES) == 0 ||
        dx_count(b, DX_NODE_ENTRIES) > node_limit(v))
        return EXT4_BAD_INDEX;
    if (v->csum && csum_wrong(ext4_dx_csum_ok(v, dir, b, DX_NODE_ENTRIES))) {
        klog_warn("ext4: %s: folder inode %u: an index block has a wrong checksum",
                  v->dev->name, dir->ino);
        return -EIO;
    }
    return 0;
}

/* Folder block `lblk` into `out` (through the transaction). A hole, or a
 * block past the folder's end, is a broken index. */
static int folder_block(struct volume *v, struct node *dir, uint64_t lblk, uint8_t *out,
                        uint64_t *physical)
{
    if (lblk >= dir->size / v->block_size)
        return EXT4_BAD_INDEX;
    struct mapping m;
    int err = ext4_map_block(v, dir, lblk, &m);
    if (err < 0)
        return err;
    if (m.zero)
        return EXT4_BAD_INDEX;
    if (physical != NULL)
        *physical = m.physical;
    return ext4_meta_read(v, m.physical, out);
}

/* --------------------------------------------------------- the path -- */

/* The way down the index to the leaf for one hash. */
struct dx_path {
    uint32_t hash, version;
    uint32_t levels;                    /* index blocks: the root, nodes   */
    uint64_t lblk[3];                   /* each one's folder block          */
    uint32_t at[3];                     /* where its (limit, count) are     */
    uint32_t pos[3];                    /* the entry followed               */
    uint8_t *b[3];                      /* copies of them                   */
};

static void path_free(struct dx_path *p)
{
    for (int i = 0; i < 3; i++) {
        kfree(p->b[i]);
        p->b[i] = NULL;
    }
}

/* The entry of an index block for `hash`: the last whose hash is not
 * above it (entry 0 if none). */
static uint32_t dx_search(const uint8_t *b, uint32_t at, uint32_t hash)
{
    uint32_t lo = 1, hi = dx_count(b, at);
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (dx_hash_of(b, at, mid) > hash)
            hi = mid;
        else
            lo = mid + 1;
    }
    return lo - 1;
}

/* Read the index from the root down for `name` (its hash computed with
 * the root's hash kind); *leaf is the folder block the name belongs in. */
static int dx_probe(struct volume *v, struct node *dir, const char *name, size_t length,
                    struct dx_path *p, uint64_t *leaf)
{
    memset(p, 0, sizeof *p);
    uint32_t bs = v->block_size;
    uint64_t lblk = 0;
    for (uint32_t d = 0; d < 3; d++) {
        p->b[d] = kmalloc(bs);
        if (p->b[d] == NULL)
            return -ENOMEM;
        int err = folder_block(v, dir, lblk, p->b[d], NULL);
        if (err == 0 && d == 0) {
            err = root_check(v, dir, p->b[0], &p->levels, &p->version);
            if (err == 0)
                p->hash = ext4_dx_hash(v, p->version, name, length);
        } else if (err == 0) {
            err = node_check(v, dir, p->b[d]);
        }
        if (err != 0)
            return err;
        uint32_t at = d == 0 ? DX_ROOT_ENTRIES : DX_NODE_ENTRIES;
        p->lblk[d] = lblk;
        p->at[d] = at;
        p->pos[d] = dx_search(p->b[d], at, p->hash);
        lblk = dx_block_of(p->b[d], at, p->pos[d]);
        if (lblk == 0 || lblk >= dir->size / bs)
            return EXT4_BAD_INDEX;
        if (d + 1 == p->levels) {
            *leaf = lblk;
            return 0;
        }
    }
    return EXT4_BAD_INDEX;
}

/*
 * After a leaf without the name: is there a next leaf to read? Only if
 * the next index entry holds the same hash ("continued": two names of one
 * hash split over two leaves). Moves the path there. 1, 0, or an error.
 */
static int dx_next_leaf(struct volume *v, struct node *dir, struct dx_path *p, uint64_t *leaf)
{
    int d = (int)p->levels - 1;
    while (d >= 0 && p->pos[d] + 1 >= dx_count(p->b[d], p->at[d]))
        d--;
    if (d < 0)
        return 0;
    p->pos[d]++;
    if ((dx_hash_of(p->b[d], p->at[d], p->pos[d]) & ~1u) != p->hash)
        return 0;
    uint32_t bs = v->block_size;
    for (uint32_t k = (uint32_t)d; k + 1 < p->levels; k++) {
        uint64_t lblk = dx_block_of(p->b[k], p->at[k], p->pos[k]);
        int err = folder_block(v, dir, lblk, p->b[k + 1], NULL);
        if (err == 0)
            err = node_check(v, dir, p->b[k + 1]);
        if (err != 0)
            return err;
        p->lblk[k + 1] = lblk;
        p->at[k + 1] = DX_NODE_ENTRIES;
        p->pos[k + 1] = 0;
    }
    uint32_t last = p->levels - 1;
    *leaf = dx_block_of(p->b[last], p->at[last], p->pos[last]);
    if (*leaf == 0 || *leaf >= dir->size / bs)
        return EXT4_BAD_INDEX;
    return 1;
}

/* ------------------------------------------------------------ leaves -- */

/* A leaf's checksum tail. */
static int leaf_check(const struct volume *v, const struct node *dir, const uint8_t *b)
{
    if (!v->csum)
        return 0;
    const uint8_t *t = b + v->block_size - DIRENT_TAIL_SIZE;
    if (get32(t) != 0 || get16(t + 4) != DIRENT_TAIL_SIZE || t[6] != 0 ||
        t[7] != DIRENT_TAIL_TYPE)
        return EXT4_BAD_INDEX;           /* not a leaf: the index points wrong */
    if (csum_wrong(crc32c_raw(dir->csum_seed, b, v->block_size - DIRENT_TAIL_SIZE) ==
                   get32(t + 8))) {
        klog_warn("ext4: %s: folder inode %u: a block has a wrong checksum", v->dev->name,
                  dir->ino);
        return -EIO;
    }
    return 0;
}

/* Find `name` in a leaf: 1 with its place and the entry before it
 * (UINT32_MAX: none), 0 if it isn't there, -EIO for a broken chain. */
static int leaf_search(const struct volume *v, const uint8_t *b, const char *name,
                       size_t length, uint32_t *at_out, uint32_t *before_out)
{
    uint32_t end = ext4_dir_end(v), before = UINT32_MAX;
    for (uint32_t at = 0; at < end;) {
        const uint8_t *e = b + at;
        if (!ext4_dir_entry_ok(v, e, at, end))
            return -EIO;
        if (get32(e) != 0 && e[6] == length && memcmp(e + DIRENT_HEADER, name, length) == 0) {
            *at_out = at;
            *before_out = before;
            return 1;
        }
        before = at;
        at += ext4_record_length(v, e);
    }
    return 0;
}

/* Search the leaves for the name; *leaf and the place in it. */
static int dx_search_leaves(struct volume *v, struct node *dir, const char *name, size_t length,
                            struct dx_path *p, uint64_t *leaf, uint8_t *lb, uint32_t *at,
                            uint32_t *before)
{
    int err = dx_probe(v, dir, name, length, p, leaf);
    uint64_t blocks = dir->size / v->block_size;
    for (uint64_t guard = 0; err == 0 && guard <= blocks; guard++) {
        err = folder_block(v, dir, *leaf, lb, NULL);
        if (err == 0)
            err = leaf_check(v, dir, lb);
        if (err != 0)
            break;
        int r = leaf_search(v, lb, name, length, at, before);
        if (r != 0)
            return r < 0 ? r : 0;
        r = dx_next_leaf(v, dir, p, leaf);
        if (r == 0)
            return -ENOENT;
        err = r < 0 ? r : 0;
    }
    return err != 0 ? err : EXT4_BAD_INDEX;
}

bool ext4_dx_usable(const struct volume *v, const struct node *dir)
{
    return (dir->flags & FL_INDEX) && (v->compat & COMPAT_DIR_INDEX) &&
           dir->inline_data == NULL && dir->size >= 2ull * v->block_size;
}

int ext4_dx_lookup(struct volume *v, struct node *dir, const char *name, size_t length,
                   uint32_t *ino)
{
    struct dx_path p;
    uint8_t *lb = kmalloc(v->block_size);
    if (lb == NULL)
        return -ENOMEM;
    uint64_t leaf;
    uint32_t at, before;
    int err = dx_search_leaves(v, dir, name, length, &p, &leaf, lb, &at, &before);
    if (err == 0)
        *ino = get32(lb + at);
    path_free(&p);
    kfree(lb);
    return err;
}

/* ---------------------------------------------------------- changing -- */

int ext4_dx_check(struct volume *v, struct node *dir)
{
    if (!(v->compat & COMPAT_DIR_INDEX) || dir->inline_data != NULL ||
        dir->size < 2ull * v->block_size || !(dir->flags & FL_EXTENTS))
        return EXT4_BAD_INDEX;
    uint8_t *b = kmalloc(v->block_size);
    if (b == NULL)
        return -ENOMEM;
    uint32_t levels, version;
    int err = folder_block(v, dir, 0, b, NULL);
    if (err == 0)
        err = root_check(v, dir, b, &levels, &version);
    kfree(b);
    return err;
}

int ext4_dx_room(struct volume *v, struct node *dir, const char *name, size_t length)
{
    struct dx_path p;
    uint64_t leaf;
    uint8_t *lb = kmalloc(v->block_size);
    int err = lb == NULL ? -ENOMEM : dx_probe(v, dir, name, length, &p, &leaf);
    if (err == 0 && p.levels >= max_levels(v)) {
        bool full = true;
        for (uint32_t d = 0; d < p.levels; d++)
            if (dx_count(p.b[d], p.at[d]) < dx_limit(p.b[d], p.at[d]))
                full = false;
        if (full)
            err = folder_block(v, dir, leaf, lb, NULL);
        if (full && err == 0) {
            /* Room in the leaf? (An entry with room after it, or unused.) */
            uint32_t end = ext4_dir_end(v), need = ext4_dirent_size((uint32_t)length);
            bool room = false;
            for (uint32_t at = 0; at < end && !room;) {
                const uint8_t *e = lb + at;
                if (!ext4_dir_entry_ok(v, e, at, end))
                    break;
                uint32_t record = ext4_record_length(v, e);
                uint32_t used = get32(e) != 0 ? ext4_dirent_size(e[6]) : 0;
                room = record - used >= need;
                at += record;
            }
            if (!room) {
                klog_warn("ext4: %s: folder inode %u: its index is full (%u levels%s)",
                          v->dev->name, dir->ino, p.levels,
                          (v->incompat & INCOMPAT_LARGEDIR) ? "" :
                          "; Linux's largedir feature allows 3");
                err = -ENOSPC;
            }
        }
    }
    if (lb != NULL)
        path_free(&p);
    kfree(lb);
    return err == EXT4_BAD_INDEX ? -EIO : err;
}

int ext4_dx_find(struct volume *v, struct node *dir, const char *name, size_t length,
                 struct dir_place *out)
{
    struct dx_path p;
    uint8_t *lb = kmalloc(v->block_size);
    if (lb == NULL)
        return -ENOMEM;
    uint64_t leaf;
    uint32_t at, before;
    int err = dx_search_leaves(v, dir, name, length, &p, &leaf, lb, &at, &before);
    path_free(&p);
    kfree(lb);
    if (err == EXT4_BAD_INDEX)
        err = -EIO;                     /* checked before the change began */
    if (err < 0)
        return err;
    uint8_t *b;
    err = ext4_dir_leaf_write(v, dir, leaf, &b);
    if (err == 0 && b == NULL)
        err = -EIO;
    if (err == 0)
        *out = (struct dir_place){ b, leaf, at, before };
    return err;
}

/* An index block to change, in the transaction. */
static int index_write(struct volume *v, struct node *dir, uint64_t lblk, uint8_t **b)
{
    struct mapping m;
    int err = ext4_map_block(v, dir, lblk, &m);
    if (err == 0 && m.zero)
        err = -EIO;
    if (err == 0)
        err = ext4_meta_write(v, m.physical, b);
    return err;
}

/* Insert entry (hash, block) at position `pos` of an index with room. */
static void dx_insert(uint8_t *b, uint32_t at, uint32_t pos, uint32_t hash, uint32_t block)
{
    uint32_t count = dx_count(b, at);
    uint8_t *e = b + at + 8 * pos;
    memmove(e + 8, e, 8 * (count - pos));
    put32(e, hash);
    put32(e + 4, block);
    put16(b + at + 2, (uint16_t)(count + 1));
}

/* A new, empty index node at the folder's end: its block in *lblk. */
static int new_node(struct volume *v, struct node *dir, uint64_t *lblk, uint8_t **b)
{
    int err = ext4_dir_append(v, dir, lblk, b);
    if (err < 0)
        return err;
    memset(*b, 0, v->block_size);
    ext4_set_record_length(v, *b, v->block_size);
    put16(*b + DX_NODE_ENTRIES, (uint16_t)node_limit(v));
    put16(*b + DX_NODE_ENTRIES + 2, 0);
    return 0;
}

/*
 * Make room in the lowest index level of the path for one more entry:
 * split full nodes, or grow the index a level. One step at a time; the
 * caller probes again after each (1: a step was taken, 0: there is room).
 */
static int dx_make_room(struct volume *v, struct node *dir, struct dx_path *p)
{
    int d = (int)p->levels - 1;
    while (d >= 0 && dx_count(p->b[d], p->at[d]) >= dx_limit(p->b[d], p->at[d]))
        d--;
    if (d == (int)p->levels - 1)
        return 0;
    uint8_t *b;
    uint64_t lblk;
    int err;
    if (d < 0) {
        /* Every level is full, the root too: a level more. */
        if (p->levels >= max_levels(v)) {
            klog_warn("ext4: %s: folder inode %u: its index is full (%u levels%s)",
                      v->dev->name, dir->ino, p->levels,
                      (v->incompat & INCOMPAT_LARGEDIR) ? "" : "; Linux's largedir allows 3");
            return -ENOSPC;
        }
        err = new_node(v, dir, &lblk, &b);
        if (err < 0)
            return err;
        uint32_t count = dx_count(p->b[0], DX_ROOT_ENTRIES);
        /* Entry 0's slot is (limit, count) in both: copy the rest. */
        put32(b + DX_NODE_ENTRIES + 4, get32(p->b[0] + DX_ROOT_ENTRIES + 4));
        memcpy(b + DX_NODE_ENTRIES + 8, p->b[0] + DX_ROOT_ENTRIES + 8, 8 * (count - 1));
        put16(b + DX_NODE_ENTRIES + 2, (uint16_t)count);
        dx_seal(v, dir, b, DX_NODE_ENTRIES);
        uint8_t *root;
        err = index_write(v, dir, 0, &root);
        if (err < 0)
            return err;
        memset(root + DX_ROOT_ENTRIES + 8, 0, 8 * (count - 1));
        put16(root + DX_ROOT_ENTRIES + 2, 1);
        put32(root + DX_ROOT_ENTRIES + 4, (uint32_t)lblk);
        root[DX_ROOT_INFO + 6]++;
        dx_seal(v, dir, root, DX_ROOT_ENTRIES);
        return 1;
    }
    /* Level d has room; the one below it (a node) is full: split it. */
    uint32_t k = (uint32_t)d + 1;
    const uint8_t *full = p->b[k];
    uint32_t count = dx_count(full, DX_NODE_ENTRIES), half = count / 2;
    uint32_t hash2 = dx_hash_of(full, DX_NODE_ENTRIES, half);
    err = new_node(v, dir, &lblk, &b);
    if (err < 0)
        return err;
    put32(b + DX_NODE_ENTRIES + 4, get32(full + DX_NODE_ENTRIES + 8 * half + 4));
    memcpy(b + DX_NODE_ENTRIES + 8, full + DX_NODE_ENTRIES + 8 * (half + 1),
           8 * (count - half - 1));
    put16(b + DX_NODE_ENTRIES + 2, (uint16_t)(count - half));
    dx_seal(v, dir, b, DX_NODE_ENTRIES);
    uint8_t *old;
    err = index_write(v, dir, p->lblk[k], &old);
    if (err < 0)
        return err;
    put16(old + DX_NODE_ENTRIES + 2, (uint16_t)half);
    memset(old + DX_NODE_ENTRIES + 8 * half, 0, 8 * (count - half));
    dx_seal(v, dir, old, DX_NODE_ENTRIES);
    uint8_t *parent;
    err = index_write(v, dir, p->lblk[d], &parent);
    if (err < 0)
        return err;
    dx_insert(parent, p->at[d], p->pos[d] + 1, hash2, (uint32_t)lblk);
    dx_seal(v, dir, parent, p->at[d]);
    return 1;
}

/* Put an entry into a leaf block if it has room: 0, -ENOSPC (full) or
 * -EIO (a broken chain). */
static int leaf_insert(struct volume *v, struct node *dir, uint8_t *b, const char *name,
                       size_t length, uint32_t ino, uint8_t type)
{
    uint32_t end = ext4_dir_end(v), need = ext4_dirent_size((uint32_t)length);
    for (uint32_t at = 0; at < end;) {
        uint8_t *e = b + at;
        if (!ext4_dir_entry_ok(v, e, at, end))
            return -EIO;
        uint32_t record = ext4_record_length(v, e);
        uint32_t used = get32(e) != 0 ? ext4_dirent_size(e[6]) : 0;
        if (record - used >= need) {
            if (used > 0) {
                ext4_set_record_length(v, e, used);
                e += used;
            }
            memset(e, 0, record - used);
            ext4_dir_put_entry(v, e, ino, record - used, name, length, type);
            ext4_dir_seal(v, dir, b);
            return 0;
        }
        at += record;
    }
    return -ENOSPC;
}

struct leaf_entry {
    uint32_t hash, at, size;
};

/* Sort by hash, then place (Shell's sort: no recursion, no extra room). */
static void sort_entries(struct leaf_entry *e, uint32_t n)
{
    static const uint32_t gaps[] = { 701, 301, 132, 57, 23, 10, 4, 1 };
    for (uint32_t g = 0; g < sizeof gaps / sizeof *gaps; g++) {
        uint32_t gap = gaps[g];
        for (uint32_t i = gap; i < n; i++) {
            struct leaf_entry x = e[i];
            uint32_t j = i;
            while (j >= gap && (e[j - gap].hash > x.hash ||
                                (e[j - gap].hash == x.hash && e[j - gap].at > x.at))) {
                e[j] = e[j - gap];
                j -= gap;
            }
            e[j] = x;
        }
    }
}

/* Write entries `from`..`to` of the sorted list (their bytes in `src`)
 * packed into block `b`, the last one stretched to the end. */
static void pack_entries(struct volume *v, struct node *dir, uint8_t *b, const uint8_t *src,
                         const struct leaf_entry *list, uint32_t from, uint32_t to)
{
    uint32_t end = ext4_dir_end(v), at = 0;
    memset(b, 0, v->block_size);
    for (uint32_t i = from; i < to; i++) {
        const uint8_t *e = src + list[i].at;
        uint32_t size = i + 1 == to ? end - at : list[i].size;
        ext4_dir_put_entry(v, b + at, get32(e), size, (const char *)e + DIRENT_HEADER, e[6], e[7]);
        at += list[i].size;
    }
    if (from == to)
        ext4_set_record_length(v, b, end);  /* empty: one unused entry */
    ext4_dir_seal(v, dir, b);
}

/*
 * Split a full leaf (`b`, folder block `leaf`): the upper half of its
 * entries by hash moves to a new block, which gets an entry in the
 * lowest index level (which has room). *target: the block where a name
 * of hash `hash` now goes.
 */
static int dx_split_leaf(struct volume *v, struct node *dir, struct dx_path *p, uint8_t *b,
                         uint8_t **target)
{
    uint32_t bs = v->block_size, end = ext4_dir_end(v);
    uint32_t most = bs / DIRENT_MIN + 1;
    struct leaf_entry *list = kmalloc(most * sizeof *list);
    uint8_t *copy = kmalloc(bs);
    int err = list != NULL && copy != NULL ? 0 : -ENOMEM;
    uint32_t n = 0;
    for (uint32_t at = 0; err == 0 && at < end;) {
        const uint8_t *e = b + at;
        if (!ext4_dir_entry_ok(v, e, at, end) || n >= most) {
            err = -EIO;
            break;
        }
        if (get32(e) != 0 && e[6] > 0)
            list[n++] = (struct leaf_entry){
                ext4_dx_hash(v, p->version, (const char *)e + DIRENT_HEADER, e[6]), at,
                ext4_dirent_size(e[6]) };
        at += ext4_record_length(v, e);
    }
    if (err == 0 && n < 2)
        err = -EIO;                     /* "full" with one name: damage */
    uint64_t lblk = 0;
    uint8_t *nb = NULL;
    if (err == 0) {
        memcpy(copy, b, bs);
        sort_entries(list, n);
        /* Move entries from the top while they fill under half the block. */
        uint32_t size = 0, move = 0;
        for (uint32_t i = n; i-- > 0;) {
            if (size + list[i].size / 2 > bs / 2)
                break;
            size += list[i].size;
            move++;
        }
        uint32_t split = n - move;
        if (split < 1)
            split = 1;
        if (split > n - 1)
            split = n - 1;
        uint32_t hash2 = list[split].hash;
        uint32_t continued = list[split - 1].hash == hash2 ? 1 : 0;
        err = ext4_dir_append(v, dir, &lblk, &nb);
        uint8_t *index = NULL;
        uint32_t d = p->levels - 1;
        if (err == 0)
            err = index_write(v, dir, p->lblk[d], &index);
        if (err == 0) {
            pack_entries(v, dir, b, copy, list, 0, split);
            pack_entries(v, dir, nb, copy, list, split, n);
            dx_insert(index, p->at[d], p->pos[d] + 1, hash2 | continued, (uint32_t)lblk);
            dx_seal(v, dir, index, p->at[d]);
            *target = p->hash >= hash2 ? nb : b;
        }
    }
    kfree(list);
    kfree(copy);
    return err;
}

int ext4_dx_add(struct volume *v, struct node *dir, const char *name, size_t length,
                uint32_t ino, uint8_t type)
{
    struct dx_path p;
    uint64_t leaf;
    int err = 0;
    for (int step = 0; step < 8; step++) {
        err = dx_probe(v, dir, name, length, &p, &leaf);
        if (err == EXT4_BAD_INDEX)
            err = -EIO;
        uint8_t *b = NULL;
        if (err == 0)
            err = ext4_dir_leaf_write(v, dir, leaf, &b);
        if (err == 0 && b == NULL)
            err = -EIO;
        if (err == 0) {
            err = leaf_insert(v, dir, b, name, length, ino, type);
            if (err == -ENOSPC) {
                err = dx_make_room(v, dir, &p);
                if (err == 1) {
                    path_free(&p);
                    continue;           /* the index changed: down again */
                }
                uint8_t *target = NULL;
                if (err == 0)
                    err = dx_split_leaf(v, dir, &p, b, &target);
                if (err == 0) {
                    err = leaf_insert(v, dir, target, name, length, ino, type);
                    if (err == -ENOSPC)
                        err = -EIO;     /* half a block can always take a name */
                }
            }
        }
        path_free(&p);
        ext4_node_uncache(dir);
        return err;
    }
    return -EIO;
}

int ext4_dx_make_index(struct volume *v, struct node *dir)
{
    uint32_t bs = v->block_size, end = ext4_dir_end(v);
    uint8_t *b0;
    int err = ext4_dir_leaf_write(v, dir, 0, &b0);
    if (err == 0 && b0 == NULL)
        err = -EIO;
    if (err < 0)
        return err;
    /* "." and ".." first, as every folder's block 0 starts. */
    uint32_t dot = ext4_record_length(v, b0);
    if (get32(b0) != dir->ino || dot != 12 || b0[6] != 1 || b0[12 + 6] != 2 ||
        memcmp(b0 + 12 + DIRENT_HEADER, "..", 2) != 0 || !ext4_dir_entry_ok(v, b0 + 12, 12, end))
        return -EIO;
    uint64_t lblk;
    uint8_t *b1;
    err = ext4_dir_append(v, dir, &lblk, &b1);
    if (err == 0 && lblk != 1)
        err = -EIO;
    if (err < 0)
        return err;
    /* Every entry after ".." moves to block 1, packed. */
    memset(b1, 0, bs);
    uint32_t to = 0;
    uint8_t *last = NULL;
    for (uint32_t at = 12 + ext4_record_length(v, b0 + 12); at < end;) {
        uint8_t *e = b0 + at;
        if (!ext4_dir_entry_ok(v, e, at, end))
            return -EIO;
        if (get32(e) != 0 && e[6] > 0) {
            uint32_t size = ext4_dirent_size(e[6]);
            ext4_dir_put_entry(v, b1 + to, get32(e), size, (const char *)e + DIRENT_HEADER, e[6],
                               e[7]);
            last = b1 + to;
            to += size;
        }
        at += ext4_record_length(v, e);
    }
    /* (The ".." entry may have been stretched over entries removed.) */
    if (last != NULL)
        ext4_set_record_length(v, last, end - (uint32_t)(last - b1));
    else
        ext4_set_record_length(v, b1, end);
    ext4_dir_seal(v, dir, b1);
    /* Block 0 becomes the root. */
    uint32_t parent = get32(b0 + 12);
    memset(b0 + 12, 0, bs - 12);
    ext4_dir_put_entry(v, b0 + 12, parent, bs - 12, "..", 2, FT_DIR);
    uint8_t *info = b0 + DX_ROOT_INFO;
    uint32_t version = v->def_hash_version <= DX_HASH_TEA ? v->def_hash_version
                                                          : DX_HASH_HALF_MD4;
    info[4] = (uint8_t)version;
    info[5] = DX_INFO_LENGTH;
    put16(b0 + DX_ROOT_ENTRIES, (uint16_t)root_limit(v));
    put16(b0 + DX_ROOT_ENTRIES + 2, 1);
    put32(b0 + DX_ROOT_ENTRIES + 4, 1);
    dx_seal(v, dir, b0, DX_ROOT_ENTRIES);
    dir->flags |= FL_INDEX;
    put32(dir->raw + I_FLAGS, dir->flags);
    ext4_node_uncache(dir);
    return ext4_inode_store(v, dir);
}

int ext4_dx_set_parent(struct volume *v, struct node *dir, uint32_t parent)
{
    uint8_t *b;
    int err = index_write(v, dir, 0, &b);
    if (err < 0)
        return err;
    if (b[12 + 6] != 2 || memcmp(b + 12 + DIRENT_HEADER, "..", 2) != 0)
        return -EIO;
    put32(b + 12, parent);
    dx_seal(v, dir, b, DX_ROOT_ENTRIES);
    ext4_node_uncache(dir);
    return 0;
}

/* ---------------------------------------------------------- checking -- */

/*
 * Check a folder's whole index (for ext4_check): every node sound, hashes
 * in order, every block of the folder reached exactly once, every name in
 * the leaf its hash picks. Returns how many problems were found.
 */
uint32_t ext4_dx_verify(struct volume *v, struct node *dir)
{
    uint32_t bs = v->block_size, problems = 0;
    uint64_t blocks = dir->size / bs;
    if (blocks > (1u << 28))
        return 1;
    struct level {
        uint8_t *b;
        uint32_t at, i;
        uint64_t lo, hi;                /* the hashes this block covers */
    } st[3];
    memset(st, 0, sizeof st);
    uint8_t *seen = kzalloc((size_t)(blocks + 7) / 8);
    uint8_t *leaf = kmalloc(bs);
    for (int d = 0; d < 3; d++)
        st[d].b = kmalloc(bs);
    uint32_t levels = 0, version = 0;
    int err = seen && leaf && st[0].b && st[1].b && st[2].b ? 0 : -ENOMEM;
    if (err == 0)
        err = folder_block(v, dir, 0, st[0].b, NULL);
    if (err == 0)
        err = root_check(v, dir, st[0].b, &levels, &version);
    if (err != 0) {
        problems = 1;
        goto out;
    }
    seen[0] |= 1;
    st[0].at = DX_ROOT_ENTRIES;
    st[0].lo = 0;
    st[0].hi = 1ull << 32;
    int d = 0;
    while (d >= 0 && problems < 100) {
        struct level *l = &st[d];
        uint32_t count = dx_count(l->b, l->at);
        if (l->i >= count) {
            d--;
            continue;
        }
        uint32_t i = l->i++;
        uint64_t lo = i == 0 ? l->lo : dx_hash_of(l->b, l->at, i);
        uint64_t hi = i + 1 < count ? dx_hash_of(l->b, l->at, i + 1) : l->hi;
        if (lo > hi || (i > 0 && (lo & ~1ull) < (l->lo & ~1ull))) {
            problems++;                 /* out of order */
            continue;
        }
        uint64_t child = dx_block_of(l->b, l->at, i);
        if (child == 0 || child >= blocks || (seen[child / 8] >> (child % 8)) & 1) {
            problems++;                 /* outside the folder, or reached twice */
            continue;
        }
        seen[child / 8] |= (uint8_t)(1u << (child % 8));
        if ((uint32_t)d + 1 < levels) {
            struct level *n = &st[d + 1];
            if (folder_block(v, dir, child, n->b, NULL) != 0 || node_check(v, dir, n->b) != 0) {
                problems++;
                continue;
            }
            n->at = DX_NODE_ENTRIES;
            n->i = 0;
            n->lo = lo;
            n->hi = hi;
            d++;
            continue;
        }
        if (folder_block(v, dir, child, leaf, NULL) != 0 || leaf_check(v, dir, leaf) != 0) {
            problems++;
            continue;
        }
        uint32_t end = ext4_dir_end(v);
        for (uint32_t at = 0; at < end;) {
            const uint8_t *e = leaf + at;
            if (!ext4_dir_entry_ok(v, e, at, end)) {
                problems++;
                break;
            }
            if (get32(e) != 0 && e[6] > 0) {
                uint64_t h = ext4_dx_hash(v, version, (const char *)e + DIRENT_HEADER, e[6]);
                bool below = h < (lo & ~1ull);
                bool above = (hi & 1) ? h > (hi & ~1ull) : h >= hi;
                if (below || above)
                    problems++;         /* a name in the wrong leaf */
            }
            at += ext4_record_length(v, e);
        }
    }
    /* Every block of the folder belongs to the index. */
    for (uint64_t b = 0; b < blocks && problems < 100; b++) {
        if ((seen[b / 8] >> (b % 8)) & 1)
            continue;
        struct mapping m;
        if (ext4_map_block(v, dir, b, &m) == 0 && !m.zero)
            problems++;
    }
out:
    for (int k = 0; k < 3; k++)
        kfree(st[k].b);
    kfree(leaf);
    kfree(seen);
    return problems;
}
