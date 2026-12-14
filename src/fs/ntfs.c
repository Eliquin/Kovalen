/*
 * ntfs.c - reading Windows NTFS volumes (read-only). See ntfs.h.
 *
 * NTFS IN A FEW MINUTES
 * Everything on an NTFS volume is a file, including its own bookkeeping.
 * The Master File Table ($MFT) has one RECORD (usually 1 KiB) per file:
 * record 0 is the MFT itself, 3 $Volume (the label), 5 the root
 * directory, 6 $Bitmap (which clusters are used), 10 $UpCase (how to
 * compare names without caring about case). The boot sector says where
 * record 0 is.
 *
 * A record is a list of ATTRIBUTES: $STANDARD_INFORMATION (times, flags),
 * $FILE_NAME, $DATA (the contents), $INDEX_ROOT/$INDEX_ALLOCATION (a
 * directory's entries)... A small attribute is RESIDENT: its value sits in
 * the record. A big one is NON-RESIDENT: the record holds a RUN LIST, a
 * compact list of "N clusters starting at cluster L" pieces (a run without
 * a cluster is a hole of zeros: a SPARSE file). When a file has too many
 * attributes or pieces for one record, an $ATTRIBUTE_LIST says which
 * other records ("extensions") hold the rest.
 *
 * Records and index blocks are protected by FIXUPS: the last two bytes of
 * every 512-byte sector are replaced by a sequence number when written;
 * the real bytes are kept in an array at the start. Reading means putting
 * them back - and a mismatch means a torn write.
 *
 * A directory is an index of $FILE_NAME keys, sorted, in a B-tree: the
 * root node in $INDEX_ROOT, the other nodes in 4 KiB "INDX" blocks of
 * $INDEX_ALLOCATION, with a $BITMAP saying which blocks are in use. We
 * simply visit every node in use (no need to follow the tree), which also
 * gives readdir a simple position: (block, entry).
 *
 * Windows can COMPRESS files (LZNT1, in units of 16 clusters): such a unit
 * is stored in fewer clusters, followed by a hole. See lznt1_decompress().
 *
 * WHAT WE DON'T DO: write (on purpose: these are Windows' disks); EFS-
 * encrypted files (they read as "access denied"); files that Windows 10
 * "CompactOS" stored compressed in a hidden stream (many under C:\Windows)
 * and OneDrive's online-only files: reading those fails ("unsupported").
 * Nor do we follow REPARSE POINTS: a symbolic link or a junction (to
 * C:\Windows, or to another volume) is shown as what its record holds -
 * an empty file, an empty folder - never as a link: this driver has no
 * readlink, so the VFS has nothing to follow, on this volume or off it.
 *
 * A HOSTILE DISK (G5, tests in fs/ntfs_test.c, fuzzed by
 * tools/fuzz/storage): every number read is checked before it is used -
 * fixup arrays (exactly one entry per sector), attribute offsets and
 * lengths against their record, run lists (no run of length 0, clusters
 * inside the volume, pieces in order without overlap, so a looping
 * attribute list is refused), compression units (at most 64 KiB, as
 * Windows writes them), and sizes up to 2^64 - 1 without overflow.
 */
#include <stdint.h>
#include <stdbool.h>
#include "fs/ntfs.h"
#include "fs/vfs.h"
#include "block/block.h"
#include "abi/file.h"
#include "proc/cred.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/unicode.h"
#include "lib/bits.h"
#include "lib/klog.h"

/* Attribute types. */
#define AT_STANDARD_INFORMATION 0x10
#define AT_ATTRIBUTE_LIST       0x20
#define AT_FILE_NAME            0x30
#define AT_VOLUME_NAME          0x60
#define AT_DATA                 0x80
#define AT_INDEX_ROOT           0x90
#define AT_INDEX_ALLOCATION     0xA0
#define AT_BITMAP               0xB0
#define AT_REPARSE_POINT        0xC0
#define AT_END                  0xFFFFFFFFu

#define ATTR_COMPRESSED         0x0001
#define ATTR_ENCRYPTED          0x4000
#define ATTR_SPARSE             0x8000

#define RECORD_IN_USE           0x0001
#define RECORD_DIRECTORY        0x0002

/* Windows file attribute bits ($STANDARD_INFORMATION, $FILE_NAME). */
#define FA_READONLY             0x0001
#define FA_HIDDEN               0x0002
#define FA_SYSTEM               0x0004
#define FA_DIRECTORY            0x10000000u     /* $FILE_NAME only */

#define INDEX_ENTRY_SUBNODE     1
#define INDEX_ENTRY_LAST        2

#define NAMESPACE_DOS           2               /* the 8.3 alias of a long name */

#define RECORD_ROOT             5
#define RECORD_VOLUME           3
#define RECORD_BITMAP           6
#define RECORD_UPCASE           10
#define FIRST_USER_RECORD       24              /* below: NTFS's own files */

#define MAX_RUNS                (1u << 20)      /* sanity limit per attribute */
#define NO_CLUSTER              UINT64_MAX      /* a sparse run */

static const uint16_t I30[4] = { '$', 'I', '3', '0' };

struct run {
    uint64_t vcn, lcn, length;                  /* in clusters */
};

/* Where an attribute's value is, and how big. */
struct attr {
    bool     resident;
    uint8_t *value;                             /* resident: a copy */
    struct run *runs;
    size_t   run_count, run_capacity;
    uint64_t size, initialized;
    uint16_t flags;
    uint32_t unit_clusters;                     /* compression unit, 0 = none */
    /* The last decompressed unit (sequential reads hit it again). */
    uint8_t *unit_buffer;
    uint64_t unit_loaded;                       /* unit number, or UINT64_MAX */
};

struct volume {
    struct block_device *dev;
    uint32_t cluster_size, record_size, index_block_size;
    uint64_t total_clusters, mft_lcn;
    struct attr mft;                            /* $MFT's $DATA */
    uint16_t *upcase;                           /* 65536 entries, or NULL */
    char     label[32];
    uint32_t serial;                /* the low half of the 64-bit serial (boot + 0x48) */
    int64_t  free_clusters;                     /* -1: not counted yet */
    uint8_t *cluster;                           /* one cluster of scratch */
};

struct node {
    uint64_t record;
    bool     dir;
    int      unreadable;                        /* why its data can't be read, or 0 */
    struct file_info info;
    struct attr data;                           /* files: unnamed $DATA */
    /* Directories: */
    uint8_t *root;                              /* $INDEX_ROOT value */
    size_t   root_size;
    struct attr alloc;                          /* $INDEX_ALLOCATION */
    bool     has_alloc;
    uint8_t *bitmap;
    size_t   bitmap_size;
    uint32_t block_size;
    uint8_t *block;                             /* one INDX block */
    uint64_t block_loaded;
};

static uint16_t get16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint32_t get32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t get64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

static struct volume *volume_of(struct filesystem *fs)
{
    return fs->data;
}

/* ------------------------------------------------------------ sectors -- */

static int read_bytes(struct volume *v, uint64_t offset, size_t size, void *buffer)
{
    /* Offsets and sizes here are whole clusters or records: sector-aligned. */
    if (offset % SECTOR_SIZE || size % SECTOR_SIZE)
        return -EIO;
    return block_read(v->dev, offset / SECTOR_SIZE, size / SECTOR_SIZE, buffer);
}

/*
 * Put the fixups back. Every 512-byte sector of `data` has one; `size`
 * is a whole number of sectors. The array (the sequence number, then one
 * saved pair per sector) must be exactly that long - a shorter count
 * would leave sectors unchecked, a torn write unseen - and lie in the
 * first sector before that sector's own last two bytes, at an even
 * offset (as Windows writes it, and Linux's ntfs checks): otherwise
 * putting a sector's bytes back would overwrite the array itself.
 */
static bool apply_fixups(uint8_t *data, size_t size, const char *magic)
{
    if (memcmp(data, magic, 4) != 0)
        return false;
    uint16_t offset = get16(data + 4), count = get16(data + 6);
    if (size % SECTOR_SIZE != 0 || count != size / SECTOR_SIZE + 1 || (offset & 1) ||
        offset < 8 || offset + count * 2u > SECTOR_SIZE - 2)
        return false;
    uint16_t sequence = get16(data + offset);
    for (uint16_t i = 1; i < count; i++) {
        uint8_t *end = data + i * SECTOR_SIZE - 2;
        if (get16(end) != sequence)
            return false;                       /* a torn write */
        memcpy(end, data + offset + i * 2, 2);
    }
    return true;
}

/* ------------------------------------------------------------- runs -- */

static void attr_free(struct attr *a)
{
    kfree(a->value);
    kfree(a->runs);
    kfree(a->unit_buffer);
    memset(a, 0, sizeof *a);
}

static int add_run(struct attr *a, uint64_t vcn, uint64_t lcn, uint64_t length)
{
    if (a->run_count == a->run_capacity) {
        size_t capacity = a->run_capacity ? a->run_capacity * 2 : 8;
        if (capacity > MAX_RUNS)
            return -EIO;
        struct run *bigger = kmalloc(capacity * sizeof *bigger);
        if (bigger == NULL)
            return -ENOMEM;
        if (a->runs != NULL)
            memcpy(bigger, a->runs, a->run_count * sizeof *bigger);
        kfree(a->runs);
        a->runs = bigger;
        a->run_capacity = capacity;
    }
    a->runs[a->run_count++] = (struct run){ vcn, lcn, length };
    return 0;
}

/* Decode a run list: each run is a header byte (low 4 bits: size of the
 * length, high 4 bits: size of the offset), the length, then the offset
 * of its first cluster RELATIVE to the previous run's (signed). An
 * offset size of 0 means a hole. `vcn` is where this piece starts (an
 * attribute in several records comes in several pieces, attribute list):
 * the runs must come in order and never overlap - pieces out of order,
 * twice, or a loop in the list would - or find_run's binary search finds
 * the wrong one. A run of length 0 is never written: damaged. */
static int decode_runs(struct volume *v, struct attr *a, const uint8_t *p, const uint8_t *end,
                       uint64_t vcn)
{
    if (a->run_count > 0) {
        const struct run *last = &a->runs[a->run_count - 1];
        if (vcn < last->vcn + last->length)
            return -EIO;                        /* overlaps what we have */
    }
    int64_t lcn = 0;
    while (p < end && *p != 0) {
        uint8_t length_size = *p & 0xF, offset_size = *p >> 4;
        p++;
        if (length_size == 0 || length_size > 8 || offset_size > 8 ||
            p + length_size + offset_size > end)
            return -EIO;
        uint64_t length = 0;
        for (uint8_t i = 0; i < length_size; i++)
            length |= (uint64_t)p[i] << (8 * i);
        p += length_size;
        if (length == 0)
            return -EIO;
        uint64_t target = NO_CLUSTER;
        if (offset_size != 0) {
            int64_t delta = 0;
            for (uint8_t i = 0; i < offset_size; i++)
                delta |= (int64_t)((uint64_t)p[i] << (8 * i));
            if (p[offset_size - 1] & 0x80)                  /* sign-extend */
                delta |= (int64_t)(~0ull << (8 * offset_size));
            p += offset_size;
            /* Checked arithmetic: the numbers come from the disk, and a
             * run "length" near 2^64 would wrap a plain sum past the check
             * (signed overflow of lcn is even undefined behaviour). */
            if (__builtin_add_overflow(lcn, delta, &lcn) || lcn < 0 ||
                length > v->total_clusters || (uint64_t)lcn > v->total_clusters - length)
                return -EIO;
            target = (uint64_t)lcn;
        }
        /* A hole may be long, but the attribute's clusters still number
         * fewer than 2^64: a wrapping vcn would make runs overlap. */
        if (length > UINT64_MAX - vcn)
            return -EIO;
        int err = add_run(a, vcn, target, length);
        if (err < 0)
            return err;
        vcn += length;
    }
    return 0;
}

/* The run holding cluster `vcn`, or NULL (beyond the list). */
static const struct run *find_run(const struct attr *a, uint64_t vcn)
{
    size_t low = 0, high = a->run_count;
    while (low < high) {
        size_t mid = (low + high) / 2;
        const struct run *r = &a->runs[mid];
        if (vcn < r->vcn)
            high = mid;
        else if (vcn >= r->vcn + r->length)
            low = mid + 1;
        else
            return r;
    }
    return NULL;
}

/* ------------------------------------------------------- compression -- */

/*
 * LZNT1: the data is a series of chunks, each 4 KiB once expanded. A chunk
 * starts with a 16-bit header: bit 15 = compressed, bits 0-11 = its size
 * minus 1 (after the header). A compressed chunk is groups of a flag byte
 * and 8 items: flag bit 0 = a literal byte, 1 = a 2-byte back-reference
 * (copy `length` bytes from `offset` bytes back). How the 16 bits split
 * into offset and length depends on how far into the chunk we are: the
 * further, the more bits for the offset.
 */
static size_t lznt1_decompress(const uint8_t *in, size_t in_size, uint8_t *out, size_t out_size)
{
    size_t i = 0, o = 0;
    while (i + 2 <= in_size && o < out_size) {
        uint16_t header = get16(in + i);
        i += 2;
        if (header == 0)
            break;
        size_t chunk_size = (header & 0x0FFFu) + 1;
        size_t chunk_end = i + chunk_size < in_size ? i + chunk_size : in_size;
        size_t start = o;
        size_t limit = o + 4096 < out_size ? o + 4096 : out_size;
        if (!(header & 0x8000)) {
            size_t n = chunk_end - i;
            if (n > limit - o)
                n = limit - o;
            memcpy(out + o, in + i, n);
            o += n;
        } else {
            while (i < chunk_end && o < limit) {
                uint8_t flags = in[i++];
                for (int bit = 0; bit < 8 && i < chunk_end && o < limit; bit++) {
                    if (!(flags & (1u << bit))) {
                        out[o++] = in[i++];
                        continue;
                    }
                    if (i + 2 > chunk_end)
                        return o;
                    uint16_t token = get16(in + i);
                    i += 2;
                    if (o == start)
                        return o;                           /* nothing to refer back to */
                    unsigned shift = 0;
                    for (size_t p = o - start - 1; p >= 0x10; p >>= 1)
                        shift++;
                    size_t back = (size_t)(token >> (12 - shift)) + 1;
                    size_t length = (size_t)(token & (0xFFFu >> shift)) + 3;
                    if (back > o - start)
                        return o;                           /* corrupt */
                    for (size_t k = 0; k < length && o < limit; k++, o++)
                        out[o] = out[o - back];
                }
            }
        }
        i = chunk_end;
        if (o < limit)
            memset(out + o, 0, limit - o);  /* a short chunk ends in zeros */
        o = start + 4096;
    }
    return o < out_size ? o : out_size;
}

/* ------------------------------------------------------ reading data -- */

static int read_plain(struct volume *v, const struct attr *a, uint64_t offset, size_t size,
                      uint8_t *out, uint64_t limit);

/* Compressed attributes, one compression unit at a time. */
static int read_compressed(struct volume *v, struct attr *a, uint64_t offset, size_t size,
                           uint8_t *out)
{
    uint64_t unit_bytes = (uint64_t)a->unit_clusters * v->cluster_size;
    if (a->unit_buffer == NULL) {
        a->unit_buffer = kmalloc(2 * unit_bytes);   /* expanded + compressed */
        if (a->unit_buffer == NULL)
            return -ENOMEM;
        a->unit_loaded = UINT64_MAX;
    }
    while (size > 0) {
        uint64_t unit = offset / unit_bytes;
        uint64_t within = offset % unit_bytes;
        size_t n = unit_bytes - within < size ? (size_t)(unit_bytes - within) : size;
        if (a->unit_loaded != unit) {
            /* How many of the unit's clusters are really stored? */
            uint64_t first = unit * a->unit_clusters, stored = 0;
            for (uint64_t c = 0; c < a->unit_clusters; c++) {
                const struct run *r = find_run(a, first + c);
                if (r != NULL && r->lcn != NO_CLUSTER)
                    stored++;
            }
            uint8_t *expanded = a->unit_buffer, *packed = a->unit_buffer + unit_bytes;
            if (stored == a->unit_clusters) {
                int err = read_plain(v, a, unit * unit_bytes, unit_bytes, expanded, UINT64_MAX);
                if (err < 0)
                    return err;
            } else {
                memset(expanded, 0, unit_bytes);
                if (stored > 0) {
                    int err = read_plain(v, a, unit * unit_bytes, stored * v->cluster_size,
                                         packed, UINT64_MAX);
                    if (err < 0)
                        return err;
                    lznt1_decompress(packed, stored * v->cluster_size, expanded, unit_bytes);
                }
            }
            /* Past the initialized size: zeros (in the file's terms, which
             * only make sense once expanded). */
            uint64_t start = unit * unit_bytes;
            /* (start + unit_bytes may pass 2^64 for a size near it.) */
            if (a->initialized - start < unit_bytes || a->initialized < start) {
                uint64_t from = a->initialized > start ? a->initialized - start : 0;
                memset(expanded + from, 0, (size_t)(unit_bytes - from));
            }
            a->unit_loaded = unit;
        }
        memcpy(out, a->unit_buffer + within, n);
        out += n;
        offset += n;
        size -= n;
    }
    return 0;
}

/* Read clusters as they are on disk; holes, and everything from byte
 * `limit` on (the uninitialized tail), read as zeros. */
static int read_plain(struct volume *v, const struct attr *a, uint64_t offset, size_t size,
                      uint8_t *out, uint64_t limit)
{
    uint32_t cs = v->cluster_size;
    while (size > 0) {
        uint64_t vcn = offset / cs;
        uint32_t within = (uint32_t)(offset % cs);
        const struct run *r = find_run(a, vcn);
        size_t n;
        if (r == NULL || r->lcn == NO_CLUSTER || offset >= limit) {
            /* A hole: zeros up to the end of the run (or of the request).
             * A hole's run may reach near 2^64 clusters (decode_runs only
             * keeps vcn + length from wrapping): in bytes that wraps, so
             * clusters left in the run are compared, not byte ends. */
            n = size;
            if (r != NULL && r->lcn == NO_CLUSTER) {
                uint64_t left = r->vcn + r->length - vcn;      /* >= 1 */
                if (left <= (size + cs - 1) / cs)
                    n = (size_t)(left * cs - within) < size ? (size_t)(left * cs - within)
                                                            : size;
            }
            memset(out, 0, n);
        } else if (within == 0 && size >= cs) {
            /* Whole clusters straight into the caller's buffer. */
            uint64_t clusters = size / cs, left = r->vcn + r->length - vcn;
            if (clusters > left)
                clusters = left;
            if (clusters > 64)
                clusters = 64;
            n = (size_t)clusters * cs;
            int err = read_bytes(v, (r->lcn + (vcn - r->vcn)) * cs, n, out);
            if (err < 0)
                return err;
        } else {
            int err = read_bytes(v, (r->lcn + (vcn - r->vcn)) * cs, cs, v->cluster);
            if (err < 0)
                return err;
            n = cs - within < size ? cs - within : size;
            memcpy(out, v->cluster + within, n);
        }
        /* Past the initialized size, the disk may hold old data: zero it. */
        if (offset + n > limit) {
            uint64_t from = offset < limit ? limit - offset : 0;
            memset(out + from, 0, n - from);
        }
        out += n;
        offset += n;
        size -= n;
    }
    return 0;
}

/* Read [offset, offset + size) of an attribute's value (clamped to its
 * size). Returns the bytes read, or an error. */
static long attr_read(struct volume *v, struct attr *a, uint64_t offset, size_t size, void *out)
{
    if (offset >= a->size)
        return 0;
    if (size > a->size - offset)
        size = (size_t)(a->size - offset);
    if (a->resident) {
        memcpy(out, a->value + offset, size);
        return (long)size;
    }
    if (a->flags & ATTR_ENCRYPTED)
        return -EACCES;
    int err = a->unit_clusters ? read_compressed(v, a, offset, size, out)
                               : read_plain(v, a, offset, size, out, a->initialized);
    return err < 0 ? err : (long)size;
}

/* ----------------------------------------------------------- records -- */

static int read_record(struct volume *v, uint64_t number, uint8_t *buffer)
{
    long got = attr_read(v, &v->mft, number * v->record_size, v->record_size, buffer);
    if (got != (long)v->record_size)
        return got < 0 ? (int)got : -EIO;
    if (!apply_fixups(buffer, v->record_size, "FILE"))
        return -EIO;
    uint16_t first = get16(buffer + 0x14);
    uint32_t used = get32(buffer + 0x18);
    if (first < 0x30 || first >= v->record_size || used > v->record_size ||
        !(get16(buffer + 0x16) & RECORD_IN_USE))
        return -EIO;
    return 0;
}

/* Visit a record's attributes: calls `fn` for each; stops when it returns
 * true. Returns the attribute found, or NULL. */
static const uint8_t *find_attr(const struct volume *v, const uint8_t *record, uint32_t type,
                                const uint16_t *name, size_t name_length, int id)
{
    uint32_t used = get32(record + 0x18);
    /* read_record checks `used`, but ntfs_mount reads record 0 itself: never
     * trust it past the buffer, or "p + length <= used" would let an
     * attribute reach beyond the record (and take_attr read past it). */
    if (used > v->record_size)
        used = v->record_size;
    size_t p = get16(record + 0x14);
    while (p + 16 <= used) {
        const uint8_t *a = record + p;
        uint32_t t = get32(a), length = get32(a + 4);
        if (t == AT_END || length < 16 || p + length > used)
            break;
        if (t == type && (id < 0 || get16(a + 0xE) == (uint16_t)id)) {
            uint8_t nl = a[9];
            uint16_t no = get16(a + 0xA);
            if (nl == name_length && no + nl * 2u <= length &&
                (nl == 0 || memcmp(a + no, name, nl * 2u) == 0))
                return a;
        }
        p += length;
    }
    return NULL;
}

/* A resident attribute's value, if it really lies inside the attribute
 * (a damaged record could say otherwise). NULL if not resident or bad. */
static const uint8_t *resident_value(const uint8_t *a, uint32_t *size)
{
    if (a == NULL || a[8] != 0)
        return NULL;
    uint32_t length = get32(a + 4), value_size = get32(a + 0x10);
    uint16_t offset = get16(a + 0x14);
    if (length < 0x18 || (uint64_t)offset + value_size > length)
        return NULL;
    *size = value_size;
    return a + offset;
}

/* Take one attribute piece from a record: the value (resident) or the
 * runs it holds (non-resident). `header` says whether to take the sizes. */
static int take_attr(struct volume *v, const uint8_t *a, struct attr *out, bool header)
{
    uint32_t length = get32(a + 4);
    if (a[8] == 0) {                                /* resident */
        if (length < 0x18)                          /* its header (audit 2) */
            return -EIO;
        uint32_t size = get32(a + 0x10);
        uint16_t offset = get16(a + 0x14);
        if ((uint64_t)offset + size > length)
            return -EIO;
        out->resident = true;
        out->value = kmalloc(size ? size : 1);
        if (out->value == NULL)
            return -ENOMEM;
        memcpy(out->value, a + offset, size);
        out->size = out->initialized = size;
        return 0;
    }
    if (length < 0x40)
        return -EIO;
    if (header) {
        out->flags = get16(a + 0xC);
        out->size = get64(a + 0x30);
        out->initialized = get64(a + 0x38);
        /* Windows compresses in units of 16 clusters (unit 4) of at most
         * 4 KiB: 64 KiB. Anything bigger would have us allocate twice the
         * unit (read_compressed) - up to 1 GiB with 2 MiB clusters - on a
         * damaged disk's word: refused. */
        uint16_t unit = get16(a + 0x22);
        if ((out->flags & ATTR_COMPRESSED) && unit != 0) {
            if (unit > 4 || ((uint64_t)v->cluster_size << unit) > 65536)
                return -EIO;
            out->unit_clusters = 1u << unit;
        }
        if (out->initialized > out->size)
            out->initialized = out->size;
    }
    uint16_t runs = get16(a + 0x20);
    if (runs >= length)
        return -EIO;
    return decode_runs(v, out, a + runs, a + length, get64(a + 0x10));
}

/*
 * Load an attribute of a file, following the attribute list if there is
 * one (the attribute may then be in several pieces, in several records).
 * `record` is a scratch buffer, already holding the base record.
 */
static int load_attr(struct volume *v, uint64_t number, uint8_t *record, uint32_t type,
                     const uint16_t *name, size_t name_length, struct attr *out)
{
    memset(out, 0, sizeof *out);
    out->unit_loaded = UINT64_MAX;
    const uint8_t *list = find_attr(v, record, AT_ATTRIBUTE_LIST, NULL, 0, -1);
    if (list == NULL || type == AT_ATTRIBUTE_LIST) {
        const uint8_t *a = find_attr(v, record, type, name, name_length, -1);
        if (a == NULL)
            return -ENOENT;
        int err = take_attr(v, a, out, true);
        if (err < 0)
            attr_free(out);
        return err;
    }

    /* The list itself (resident, or not: then read through its runs). */
    struct attr list_attr;
    memset(&list_attr, 0, sizeof list_attr);
    int err = take_attr(v, list, &list_attr, true);
    uint8_t *entries = NULL;
    if (err == 0 && list_attr.size > (1u << 20))
        err = -EIO;
    if (err == 0) {
        entries = kmalloc(list_attr.size ? (size_t)list_attr.size : 1);
        if (entries == NULL)
            err = -ENOMEM;
    }
    if (err == 0 && attr_read(v, &list_attr, 0, (size_t)list_attr.size, entries) < 0)
        err = -EIO;
    size_t total = (size_t)list_attr.size;
    attr_free(&list_attr);

    uint8_t *other = err == 0 ? kmalloc(v->record_size) : NULL;
    if (err == 0 && other == NULL)
        err = -ENOMEM;
    bool found = false;
    for (size_t p = 0; err == 0 && p + 0x1A <= total;) {
        const uint8_t *e = entries + p;
        uint16_t length = get16(e + 4);
        if (length < 0x1A || p + length > total)
            break;
        uint8_t nl = e[6], no = e[7];
        if (get32(e) == type && nl == name_length && no + nl * 2u <= length &&
            (nl == 0 || memcmp(e + no, name, nl * 2u) == 0)) {
            uint64_t holder = get64(e + 0x10) & 0xFFFFFFFFFFFFull;
            const uint8_t *source = record;
            if (holder != number) {
                err = read_record(v, holder, other);
                source = other;
            }
            const uint8_t *a = err == 0 ? find_attr(v, source, type, name, name_length,
                                                    get16(e + 0x18)) : NULL;
            if (err == 0 && a == NULL)
                err = -EIO;
            if (err == 0)
                err = take_attr(v, a, out, !found || get64(e + 8) == 0);
            found = true;
            if (out->resident)
                break;
        }
        p += length;
    }
    kfree(other);
    kfree(entries);
    if (err == 0 && !found)
        err = -ENOENT;
    if (err < 0)
        attr_free(out);
    return err;
}

/* ------------------------------------------------------------- names -- */

static uint16_t upcase(const struct volume *v, uint16_t c)
{
    if (v->upcase != NULL)
        return v->upcase[c];
    return c >= 'a' && c <= 'z' ? (uint16_t)(c - 32) : c;
}

/* NT time (100 ns since 1601) -> seconds since 1970. */
static int64_t nt_time(uint64_t t)
{
    return t == 0 ? 0 : (int64_t)(t / 10000000ull) - 11644473600ll;
}

static uint32_t attributes_of(uint32_t windows)
{
    return (windows & FA_HIDDEN ? FILE_ATTR_HIDDEN : 0) |
           (windows & FA_SYSTEM ? FILE_ATTR_SYSTEM : 0) | FILE_ATTR_READ_ONLY;
}

/* Fill `out` from a $FILE_NAME value (directory entries carry a copy). */
static void info_from_file_name(const uint8_t *fn, struct file_info *out)
{
    uint32_t flags = get32(fn + 0x38);
    bool dir = (flags & FA_DIRECTORY) != 0;
    *out = (struct file_info){
        .type = dir ? FILE_TYPE_DIR : FILE_TYPE_FILE,
        .attributes = attributes_of(flags),
        .size = dir ? 0 : get64(fn + 0x30),
        .created = nt_time(get64(fn + 0x08)),
        .modified = nt_time(get64(fn + 0x10)),
        .mode = dir ? 0555u : 0444u,
        .uid = UID_ROOT, .gid = GID_ROOT,
    };
}

/* ------------------------------------------------------- directories -- */

static void node_free(struct node *n)
{
    if (n == NULL)
        return;
    attr_free(&n->data);
    attr_free(&n->alloc);
    kfree(n->root);
    kfree(n->bitmap);
    kfree(n->block);
    kfree(n);
}

/* Load a record into a node: its information, and its data or index. */
static int node_load(struct volume *v, uint64_t number, struct node **out)
{
    uint8_t *record = kmalloc(v->record_size);
    struct node *n = kzalloc(sizeof *n);
    int err = record == NULL || n == NULL ? -ENOMEM : read_record(v, number, record);
    if (err < 0)
        goto done;
    n->record = number;
    n->block_loaded = UINT64_MAX;
    n->dir = (get16(record + 0x16) & RECORD_DIRECTORY) != 0;

    /* Files whose real data is elsewhere: their $DATA holds only zeros, so
     * say so instead of showing them. "WOF" (CompactOS: Windows compresses
     * its own files into a hidden stream) and OneDrive's "online-only"
     * files (cloud placeholders). */
    uint32_t value_size;
    const uint8_t *reparse = resident_value(find_attr(v, record, AT_REPARSE_POINT, NULL, 0, -1),
                                            &value_size);
    if (reparse != NULL && value_size >= 4) {
        uint32_t tag = get32(reparse);
        if (tag == 0x80000017u || (tag & 0xFFFF0FFFu) == 0x9000001Au)
            n->unreadable = -ENOSYS;
    }

    const uint8_t *value = resident_value(find_attr(v, record, AT_STANDARD_INFORMATION, NULL,
                                                    0, -1), &value_size);
    uint32_t windows = 0;
    if (value != NULL && value_size >= 0x24) {
        n->info.created = nt_time(get64(value));
        n->info.modified = nt_time(get64(value + 8));
        windows = get32(value + 0x20);
    }
    n->info.type = n->dir ? FILE_TYPE_DIR : FILE_TYPE_FILE;
    n->info.attributes = attributes_of(windows);
    n->info.mode = n->dir ? 0555u : 0444u;
    n->info.uid = UID_ROOT;
    n->info.gid = GID_ROOT;

    if (!n->dir) {
        err = load_attr(v, number, record, AT_DATA, NULL, 0, &n->data);
        if (err == -ENOENT) {                   /* e.g. a reparse point: empty */
            memset(&n->data, 0, sizeof n->data);
            err = 0;
        }
        n->info.size = n->data.size;
        goto done;
    }

    struct attr root;
    err = load_attr(v, number, record, AT_INDEX_ROOT, I30, 4, &root);
    if (err == -ENOENT) {                       /* a junction: no index, shown empty */
        err = 0;
        goto done;
    }
    if (err < 0)
        goto done;
    if (!root.resident || root.size < 0x20) {
        attr_free(&root);
        err = -EIO;
        goto done;
    }
    n->root = root.value;
    n->root_size = (size_t)root.size;
    root.value = NULL;
    attr_free(&root);
    n->block_size = get32(n->root + 8);
    if (load_attr(v, number, record, AT_INDEX_ALLOCATION, I30, 4, &n->alloc) == 0) {
        struct attr bitmap;
        if (n->block_size < SECTOR_SIZE || n->block_size > 65536 ||
            load_attr(v, number, record, AT_BITMAP, I30, 4, &bitmap) < 0) {
            err = -EIO;
            goto done;
        }
        if (bitmap.size > (1u << 20)) {             /* 8 million blocks: damaged */
            attr_free(&bitmap);
            err = -EIO;
            goto done;
        }
        n->bitmap_size = (size_t)bitmap.size;
        n->bitmap = kmalloc(n->bitmap_size ? n->bitmap_size : 1);
        n->block = kmalloc(n->block_size);
        if (n->bitmap == NULL || n->block == NULL ||
            attr_read(v, &bitmap, 0, n->bitmap_size, n->bitmap) < 0)
            err = n->bitmap == NULL || n->block == NULL ? -ENOMEM : -EIO;
        attr_free(&bitmap);
        n->has_alloc = err == 0;
    }

done:
    kfree(record);
    if (err < 0) {
        node_free(n);
        return err;
    }
    *out = n;
    return 0;
}

/* The entries of index node `block` (0 = the root, b = INDX block b-1):
 * sets *start and *end. 0 = ok, 1 = block not in use, or an error. */
static int index_block(struct volume *v, struct node *n, uint64_t block, const uint8_t **start,
                       const uint8_t **end)
{
    const uint8_t *header;
    size_t limit;
    if (block == 0) {
        if (n->root == NULL)
            return 1;
        header = n->root + 0x10;
        limit = n->root_size - 0x10;
    } else {
        uint64_t b = block - 1;
        if (!n->has_alloc || b / 8 >= n->bitmap_size)
            return -ENOENT;                     /* past the last block */
        if (!(n->bitmap[b / 8] & (1u << (b % 8))))
            return 1;
        if (n->block_loaded != b) {
            n->block_loaded = UINT64_MAX;
            long got = attr_read(v, &n->alloc, b * n->block_size, n->block_size, n->block);
            if (got != (long)n->block_size || !apply_fixups(n->block, n->block_size, "INDX"))
                return -EIO;
            n->block_loaded = b;
        }
        header = n->block + 0x18;
        limit = n->block_size - 0x18;
    }
    uint32_t first = get32(header), total = get32(header + 4);
    if (first < 0x10 || first > total || total > limit)
        return -EIO;
    *start = header + first;
    *end = header + total;
    return 0;
}

/* The `ordinal`-th entry of an index node, if it is a real one. */
static const uint8_t *entry_at(const uint8_t *p, const uint8_t *end, uint64_t ordinal,
                               bool *past_end)
{
    *past_end = false;
    for (uint64_t i = 0;; i++) {
        if (p + 0x10 > end) {
            *past_end = true;
            return NULL;
        }
        uint16_t length = get16(p + 8), key = get16(p + 0xA), flags = get16(p + 0xC);
        if (length < 0x10 || p + length > end || (flags & INDEX_ENTRY_LAST)) {
            *past_end = true;
            return NULL;
        }
        if (i == ordinal)
            return key >= 0x42 && 0x10u + key <= length ? p : NULL;
        p += length;
    }
}

/* Should this entry be listed? Not DOS aliases, the "." entry, or NTFS's
 * own files. */
static bool visible(const struct node *dir, const uint8_t *entry)
{
    const uint8_t *fn = entry + 0x10;
    uint64_t ref = get64(entry) & 0xFFFFFFFFFFFFull;
    size_t name_length = fn[0x40];
    if (fn[0x41] == NAMESPACE_DOS || ref == dir->record || name_length == 0 ||
        0x10u + 0x42 + name_length * 2 > get16(entry + 8))
        return false;
    if (ref < FIRST_USER_RECORD && dir->record == RECORD_ROOT && get16(fn + 0x42) == '$')
        return false;
    return true;
}

/* Next entry from position *cookie = block << 20 | ordinal. */
static int next_entry(struct volume *v, struct node *dir, uint64_t *cookie,
                      const uint8_t **entry_out)
{
    for (;;) {
        uint64_t block = *cookie >> 20, ordinal = *cookie & 0xFFFFF;
        const uint8_t *start, *end;
        int err = index_block(v, dir, block, &start, &end);
        if (err == -ENOENT || (err == 1 && block == 0 && !dir->has_alloc))
            return 0;                           /* no more blocks */
        if (err < 0)
            return err;
        if (err == 1) {
            *cookie = (block + 1) << 20;        /* a free block: skip it */
            continue;
        }
        bool past_end;
        const uint8_t *e = entry_at(start, end, ordinal, &past_end);
        if (past_end) {
            if (block == 0 && !dir->has_alloc)
                return 0;
            *cookie = (block + 1) << 20;
            continue;
        }
        (*cookie)++;
        if (e != NULL && visible(dir, e)) {
            *entry_out = e;
            return 1;
        }
    }
}

/* Order two names the way NTFS sorts a directory: by their upper-case
 * UTF-16 values, a shorter name first when one starts the other. */
static int compare_names(const struct volume *v, const uint16_t *a, size_t a_length,
                         const uint8_t *b, size_t b_length)
{
    size_t n = a_length < b_length ? a_length : b_length;
    for (size_t i = 0; i < n; i++) {
        uint16_t x = upcase(v, a[i]), y = upcase(v, get16(b + 2 * i));
        if (x != y)
            return x < y ? -1 : 1;
    }
    return a_length < b_length ? -1 : a_length > b_length ? 1 : 0;
}

/*
 * Find `name` (UTF-8, `length` bytes) in a directory: down its B-tree. In
 * each node the entries are sorted; we stop at the first one not smaller
 * than the name. Equal: found. Bigger (or the end marker): the name, if
 * anywhere, is in the subtree hanging before that entry. A big folder
 * (C:\Windows\System32 has thousands of files) thus costs a few index
 * blocks, not all of them.
 */
static int dir_lookup(struct volume *v, struct node *dir, const char *name, size_t length,
                      uint64_t *record_out)
{
    uint16_t wanted[255];
    size_t units;
    int err = utf8_to_utf16(name, length, wanted, 255, &units);
    if (err < 0)
        return err == -EINVAL ? -ENOENT : err;
    /* Subnode numbers are in clusters, or in 512-byte units when an index
     * block is smaller than a cluster. */
    uint64_t unit = dir->block_size >= v->cluster_size ? v->cluster_size : 512;
    uint64_t block = 0;
    for (int depth = 0; depth < 32; depth++) {
        const uint8_t *p, *end;
        err = index_block(v, dir, block, &p, &end);
        if (err == 1 && block == 0)
            return -ENOENT;                     /* no index: an empty junction */
        if (err != 0)
            return err < 0 && err != -ENOENT ? err : -EIO;
        const uint8_t *down = NULL;
        while (p + 0x10 <= end) {
            uint16_t entry_length = get16(p + 8), key = get16(p + 0xA), flags = get16(p + 0xC);
            if (entry_length < 0x10 || p + entry_length > end)
                return -EIO;
            if (!(flags & INDEX_ENTRY_LAST)) {
                const uint8_t *fn = p + 0x10;
                if (key < 0x42 || 0x10u + key > entry_length ||
                    0x10u + 0x42 + fn[0x40] * 2u > entry_length)
                    return -EIO;
                int order = compare_names(v, wanted, units, fn + 0x42, fn[0x40]);
                if (order == 0) {
                    *record_out = get64(p) & 0xFFFFFFFFFFFFull;
                    return 0;
                }
                if (order > 0) {
                    p += entry_length;
                    continue;
                }
            }
            down = p;                           /* first entry after the name */
            break;
        }
        if (down == NULL || !(get16(down + 0xC) & INDEX_ENTRY_SUBNODE))
            return -ENOENT;
        uint16_t entry_length = get16(down + 8);
        if (entry_length < 0x18)
            return -EIO;
        /* A subnode needs index blocks to point into. Without them
         * (no $INDEX_ALLOCATION) the block size was never checked and may
         * be 0: refuse the damaged tree instead of dividing by it. */
        if (!dir->has_alloc || dir->block_size == 0)
            return -EIO;
        uint64_t vcn = get64(down + entry_length - 8);
        block = vcn * unit / dir->block_size + 1;
    }
    return -EIO;                                /* deeper than any real tree: a loop */
}

/* Path (relative to the volume, "" = root) -> its loaded node. */
static int walk(struct volume *v, const char *path, struct node **out)
{
    struct node *n;
    int err = node_load(v, RECORD_ROOT, &n);
    size_t length = strlen(path), i = 0;
    while (err == 0 && i < length) {
        size_t end = i;
        while (end < length && path[end] != '/')
            end++;
        uint64_t record;
        if (!n->dir)
            err = -ENOTDIR;
        else
            err = dir_lookup(v, n, path + i, end - i, &record);
        node_free(n);
        n = NULL;
        if (err == 0)
            err = node_load(v, record, &n);
        i = end + 1;
    }
    if (err < 0) {
        node_free(n);
        return err;
    }
    *out = n;
    return 0;
}

/* ------------------------------------------------------- VFS glue -- */

static int ntfs_open(struct filesystem *fs, const char *path, unsigned flags,
                     struct vfs_file *file)
{
    if (flags & (FILE_WRITE | FILE_CREATE | FILE_TRUNCATE))
        return -EROFS;
    struct node *n;
    int err = walk(volume_of(fs), path, &n);
    if (err < 0)
        return err;
    file->node = n;
    /* Every open loads its own node: the record number says which file
     * it is, so two opens of one file share their locks (fs/lock.h). */
    file->file_id = n->record + 1;
    file->type = n->dir ? FILE_TYPE_DIR : FILE_TYPE_FILE;
    return 0;
}

static void ntfs_close(struct vfs_file *file)
{
    node_free(file->node);
    file->node = NULL;
}

static long ntfs_read(struct vfs_file *file, uint64_t offset, void *buffer, size_t size)
{
    struct node *n = file->node;
    if (n->dir)
        return -EISDIR;
    if (n->unreadable)
        return n->unreadable;
    return attr_read(volume_of(file->fs), &n->data, offset, size, buffer);
}

static long ntfs_write(struct vfs_file *file, uint64_t offset, const void *buffer, size_t size)
{
    (void)file; (void)offset; (void)buffer; (void)size;
    return -EROFS;
}

static int ntfs_truncate(struct vfs_file *file, uint64_t size)
{
    (void)file; (void)size;
    return -EROFS;
}

static int ntfs_readdir(struct vfs_file *file, uint64_t *cookie, struct file_entry *out)
{
    struct node *n = file->node;
    if (!n->dir)
        return -ENOTDIR;
    const uint8_t *e;
    int err = next_entry(volume_of(file->fs), n, cookie, &e);
    if (err != 1)
        return err;
    const uint8_t *fn = e + 0x10;
    struct file_info info;
    info_from_file_name(fn, &info);
    memset(out, 0, sizeof *out);
    uint16_t name[255];
    size_t units = fn[0x40];
    for (size_t i = 0; i < units; i++)
        name[i] = get16(fn + 0x42 + 2 * i);
    if (!utf16_to_utf8(name, units, out->name, sizeof out->name))
        strlcpy(out->name, "?", sizeof out->name);
    /* A hostile disk can name a file "..", "a/b" or worse (found by the
     * fuzzer). */
    name_make_safe(out->name);
    out->type = info.type;
    out->attributes = info.attributes;
    out->size = info.size;
    out->modified = info.modified;
    out->mode = info.mode;
    out->uid = info.uid;
    out->gid = info.gid;
    return 1;
}

static int ntfs_fstat(struct vfs_file *file, struct file_info *out)
{
    *out = ((struct node *)file->node)->info;
    return 0;
}

static int ntfs_stat(struct filesystem *fs, const char *path, struct file_info *out)
{
    struct node *n;
    int err = walk(volume_of(fs), path, &n);
    if (err < 0)
        return err;
    *out = n->info;
    node_free(n);
    return 0;
}

static int read_only_op(struct filesystem *fs, const char *path)
{
    (void)fs; (void)path;
    return -EROFS;
}

static int ntfs_rename(struct filesystem *fs, const char *from, const char *to)
{
    (void)fs; (void)from; (void)to;
    return -EROFS;
}

static int ntfs_sync(struct filesystem *fs)
{
    (void)fs;
    return 0;
}

/* Free space: count the zero bits of $Bitmap (once; it can't change). */
static void count_free(struct volume *v)
{
    struct node *n;
    if (node_load(v, RECORD_BITMAP, &n) < 0)
        return;
    uint8_t *chunk = kmalloc(65536);
    int64_t used = 0;
    uint64_t bits = v->total_clusters;
    for (uint64_t offset = 0; chunk != NULL && offset * 8 < bits; offset += 65536) {
        long got = attr_read(v, &n->data, offset, 65536, chunk);
        if (got <= 0)
            break;
        uint64_t chunk_bits = (uint64_t)got * 8;
        if (chunk_bits > bits - offset * 8)
            chunk_bits = bits - offset * 8;
        used += (int64_t)count_ones(chunk, chunk_bits);
    }
    if (chunk != NULL)
        v->free_clusters = (int64_t)v->total_clusters - used;
    kfree(chunk);
    node_free(n);
}

static int ntfs_statfs(struct filesystem *fs, struct fs_info *out)
{
    struct volume *v = volume_of(fs);
    if (v->free_clusters < 0)
        count_free(v);
    memset(out, 0, sizeof *out);
    strlcpy(out->type, "ntfs", sizeof out->type);
    strlcpy(out->label, v->label, sizeof out->label);
    out->total_bytes = v->total_clusters * v->cluster_size;
    out->free_bytes = v->free_clusters > 0 ? (uint64_t)v->free_clusters * v->cluster_size : 0;
    out->block_size = v->cluster_size;
    out->read_only = 1;
    return 0;
}

static void volume_free(struct volume *v)
{
    attr_free(&v->mft);
    kfree(v->upcase);
    kfree(v->cluster);
    kfree(v);
}

static void ntfs_unmount(struct filesystem *fs)
{
    struct volume *v = volume_of(fs);
    block_put_user(v->dev);
    volume_free(v);
    fs->data = NULL;
}

static const struct fs_ops ntfs_ops = {
    .open = ntfs_open, .close = ntfs_close, .read = ntfs_read, .write = ntfs_write,
    .truncate = ntfs_truncate, .readdir = ntfs_readdir, .fstat = ntfs_fstat,
    .stat = ntfs_stat, .mkdir = read_only_op, .unlink = read_only_op, .rmdir = read_only_op,
    .rename = ntfs_rename, .sync = ntfs_sync, .statfs = ntfs_statfs, .unmount = ntfs_unmount,
};

/* ------------------------------------------------------------ mount -- */

/* Sizes in the boot sector: a positive number is clusters, a negative
 * one is 2^-n bytes. */
static uint32_t record_bytes(int8_t value, uint32_t cluster_size)
{
    if (value > 0)
        return (uint32_t)value * cluster_size;
    if (value < 0 && value > -31)
        return 1u << -value;
    return 0;
}

bool ntfs_probe(struct block_device *dev)
{
    uint8_t sector[SECTOR_SIZE];
    if (dev->sectors < 16 || block_read(dev, 0, 1, sector) < 0)
        return false;
    return memcmp(sector + 3, "NTFS    ", 8) == 0 && sector[510] == 0x55 && sector[511] == 0xAA;
}

int ntfs_mount(struct block_device *dev, struct filesystem **out)
{
    uint8_t boot[SECTOR_SIZE];
    int err = block_read(dev, 0, 1, boot);
    if (err < 0)
        return err;
    if (memcmp(boot + 3, "NTFS    ", 8) != 0)
        return -EINVAL;
    uint16_t sector_size = get16(boot + 0x0B);
    uint8_t spc = boot[0x0D];
    /* Above 0x80 the byte is a negative power of two (Windows formats
     * clusters over 64 KiB that way). Past 2^12 sectors (2 MiB, refused
     * below anyway) the shift would be undefined: 0 means "unsupported". */
    uint32_t sectors_per_cluster = spc <= 0x80 ? spc : 256 - spc <= 12 ? 1u << (256 - spc) : 0;
    if (sector_size != SECTOR_SIZE || sectors_per_cluster == 0 ||
        sectors_per_cluster * SECTOR_SIZE > (1u << 21)) {
        klog_warn("%s: NTFS with %u-byte sectors / %u per cluster is not supported",
                  dev->name, sector_size, sectors_per_cluster);
        return -EINVAL;
    }
    struct volume *v = kzalloc(sizeof *v);
    if (v == NULL)
        return -ENOMEM;
    v->dev = dev;
    v->cluster_size = sectors_per_cluster * SECTOR_SIZE;
    v->total_clusters = get64(boot + 0x28) / sectors_per_cluster;
    v->mft_lcn = get64(boot + 0x30);
    v->serial = (uint32_t)get64(boot + 0x48);
    v->record_size = record_bytes((int8_t)boot[0x40], v->cluster_size);
    v->index_block_size = record_bytes((int8_t)boot[0x44], v->cluster_size);
    v->free_clusters = -1;
    /* The volume must fit on the device. Written as a division: the
     * cluster count is from the disk and a product could wrap. */
    if (v->record_size < 1024 || v->record_size > 4096 || v->mft_lcn >= v->total_clusters ||
        v->total_clusters > dev->sectors / sectors_per_cluster) {
        volume_free(v);
        return -EINVAL;
    }
    v->cluster = kmalloc(v->cluster_size);
    uint8_t *record = kmalloc(v->record_size);
    if (v->cluster == NULL || record == NULL) {
        kfree(record);
        volume_free(v);
        return -ENOMEM;
    }

    /* Record 0 ($MFT), straight from where the boot sector says: its own
     * $DATA tells where every other record is. */
    err = read_bytes(v, v->mft_lcn * v->cluster_size, v->record_size, record);
    if (err == 0 && !apply_fixups(record, v->record_size, "FILE"))
        err = -EIO;
    /* The same header checks read_record makes for every other record. */
    if (err == 0 && (get16(record + 0x14) < 0x30 || get16(record + 0x14) >= v->record_size ||
                     get32(record + 0x18) > v->record_size))
        err = -EIO;
    const uint8_t *data = err == 0 ? find_attr(v, record, AT_DATA, NULL, 0, -1) : NULL;
    if (err == 0 && data == NULL)
        err = -EIO;
    if (err == 0) {
        v->mft.unit_loaded = UINT64_MAX;
        err = take_attr(v, data, &v->mft, true);
    }
    /* A very fragmented MFT continues in other records (attribute list):
     * load it fully, using what we know so far. */
    if (err == 0 && find_attr(v, record, AT_ATTRIBUTE_LIST, NULL, 0, -1) != NULL) {
        struct attr full;
        err = load_attr(v, 0, record, AT_DATA, NULL, 0, &full);
        if (err == 0) {
            attr_free(&v->mft);
            v->mft = full;
        }
    }

    /* $UpCase, for comparing names like Windows does. */
    struct node *n;
    if (err == 0 && node_load(v, RECORD_UPCASE, &n) == 0) {
        if (n->data.size == 131072) {
            v->upcase = kmalloc(131072);
            if (v->upcase != NULL && attr_read(v, &n->data, 0, 131072, v->upcase) != 131072) {
                kfree(v->upcase);
                v->upcase = NULL;
            }
        }
        node_free(n);
    }
    /* The label, from $Volume. */
    if (err == 0 && read_record(v, RECORD_VOLUME, record) == 0) {
        uint32_t size;
        const uint8_t *value = resident_value(find_attr(v, record, AT_VOLUME_NAME, NULL, 0, -1),
                                              &size);
        if (value != NULL) {
            uint16_t name[32];
            size_t units = size / 2;
            if (units > 32)
                units = 32;
            memcpy(name, value, units * 2);
            if (!utf16_to_utf8(name, units, v->label, sizeof v->label))
                v->label[0] = '\0';
        }
    }
    kfree(record);
    /* The root must be a readable directory. */
    if (err == 0) {
        err = node_load(v, RECORD_ROOT, &n);
        if (err == 0) {
            /* Freed either way: a root that is not a directory leaked its
             * node here, on every mount attempt (found by the fuzzer). */
            if (!n->dir)
                err = -EIO;
            node_free(n);
        }
    }
    if (err < 0) {
        volume_free(v);
        return err;
    }
    struct filesystem *fs = kzalloc(sizeof *fs);
    if (fs == NULL) {
        volume_free(v);
        return -ENOMEM;
    }
    vfs_filesystem_init(fs, &ntfs_ops, "ntfs", v);
    fs->device = dev;
    fs->volume_serial = v->serial;
    fs->read_only = true;
    fs->ignore_case = true;
    /* Mounted means "in use", as for FAT: while it is, the device can't
     * be unregistered, repartitioned or formatted - a rescan of the disk
     * would otherwise free the partition device under this volume. */
    block_get_user(dev);
    *out = fs;
    return 0;
}

/* For the tests. */
size_t ntfs_lznt1_decompress(const uint8_t *in, size_t in_size, uint8_t *out, size_t out_size)
{
    return lznt1_decompress(in, in_size, out, out_size);
}
