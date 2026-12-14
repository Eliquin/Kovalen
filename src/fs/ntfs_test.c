/*
 * ntfs_test.c - the NTFS driver (fs/ntfs.c, read-only) on hostile disks.
 *
 * The NTFS volumes of foreign_fs_test.c come from the host's mkntfs, and
 * only when the host has it. These are made here, by hand, on a RAM disk:
 * a small but real NTFS - boot sector, $MFT, $Volume, the root folder and
 * a few folders of test files - with each test file damaged in one way,
 * the ways a broken or crafted disk could be:
 *
 *   list/  the attribute list ($ATTRIBUTE_LIST): a file in pieces read
 *          right; one piece listed twice (a loop), pieces backwards, a
 *          piece in a record past the end of the MFT, a piece that isn't
 *          where the list says;
 *   runs/  run lists: a run of length 0, a cluster past the volume, a
 *          length near 2^64, a cluster number below 0, a list cut short;
 *   comp/  compressed files: the last unit of a file, cut by the file's
 *          end; data that would decompress past its buffer; a compression
 *          unit far too big to allocate;
 *   rep/   reparse points: a symbolic link and a junction are shown as
 *          what they are on disk (an empty file, an empty folder) and
 *          never followed; a Windows-compressed (WOF) file says -ENOSYS;
 *   rec/   damaged MFT records: a torn write (fixup mismatch), a fixup
 *          array of the wrong size, an attribute longer than its record,
 *          a value outside its attribute, a record claiming more than its
 *          size, a record not in use;
 *   big/   sizes near 2^63 and at 2^64 - 1: reads at the far end give
 *          zeros or the data there, and nothing overflows.
 *
 * What a damaged file gives is an error (-EIO mostly) or less data, never
 * a crash, a hang or another file's bytes - and the rest of the volume
 * still reads. The fuzzer (tools/fuzz/storage, make_seeds.py) starts from
 * the same kinds of damage.
 */
#include "test/ktest.h"
#include "fs/vfs.h"
#include "fs/ntfs.h"
#include "block/block.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/panic.h"

#define CS          512u                    /* bytes per cluster (1 sector) */
#define RS          1024u                   /* bytes per MFT record */
#define DISK_SECTORS 8192u                  /* 4 MiB */
#define MFT_LCN     16u
#define MFT_RECORDS 96u
#define DATA_LCN    (MFT_LCN + MFT_RECORDS * RS / CS + 16)
#define MOUNT       "/tmp/ktntfs"

#define AT_STD      0x10u
#define AT_LIST     0x20u
#define AT_NAME     0x30u
#define AT_VOLNAME  0x60u
#define AT_DATA     0x80u
#define AT_IROOT    0x90u
#define AT_REPARSE  0xC0u

static void w16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void w32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void w64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

/* ------------------------------------------------------------ the image -- */

struct image {
    uint8_t *data;                          /* DISK_SECTORS * 512 bytes */
    uint32_t next_record;                   /* the next free MFT record */
    uint32_t next_cluster;                  /* the next free data cluster */
};

/* A record being built: attributes are appended at `used`. */
struct rec {
    uint8_t *r;
    uint32_t used;
    uint16_t next_id;
};

static uint8_t *record_at(struct image *m, uint32_t n)
{
    return m->data + (size_t)MFT_LCN * CS + (size_t)n * RS;
}

static struct rec record_begin(struct image *m, uint32_t n, bool dir)
{
    uint8_t *r = record_at(m, n);
    memset(r, 0, RS);
    memcpy(r, "FILE", 4);
    w16(r + 4, 0x30);                       /* the fixup array */
    w16(r + 6, RS / 512 + 1);
    w16(r + 0x10, 1);                       /* sequence number */
    w16(r + 0x12, 1);                       /* hard links */
    w16(r + 0x14, 0x38);                    /* first attribute */
    w16(r + 0x16, (uint16_t)(1 | (dir ? 2 : 0)));
    w32(r + 0x1C, RS);
    w32(r + 0x2C, n);
    return (struct rec){ r, 0x38, 0 };
}

/* Close the record: the end marker, its size, then the fixups. */
static void record_end(struct rec *b)
{
    KASSERT(b->used + 8 <= RS);
    w32(b->r + b->used, 0xFFFFFFFFu);
    w32(b->r + 0x18, b->used + 8);
    w16(b->r + 0x28, b->next_id);
    uint16_t sequence = 0x0001;
    w16(b->r + 0x30, sequence);
    for (unsigned i = 1; i <= RS / 512; i++) {
        uint8_t *end = b->r + i * 512 - 2;
        memcpy(b->r + 0x30 + 2 * i, end, 2);
        w16(end, sequence);
    }
}

static uint32_t align8(uint32_t n) { return (n + 7) & ~7u; }

/* A resident attribute holding `value`; returns where it starts. */
static uint8_t *add_resident(struct rec *b, uint32_t type, const uint16_t *name, uint8_t name_length,
                             const void *value, uint32_t size)
{
    uint8_t *a = b->r + b->used;
    uint32_t value_at = align8(0x18 + 2u * name_length);
    uint32_t length = align8(value_at + size);
    memset(a, 0, length);
    w32(a, type);
    w32(a + 4, length);
    a[9] = name_length;
    w16(a + 0xA, 0x18);
    w16(a + 0xE, b->next_id++);
    w32(a + 0x10, size);
    w16(a + 0x14, (uint16_t)value_at);
    if (name_length)
        memcpy(a + 0x18, name, 2u * name_length);
    memcpy(a + value_at, value, size);
    b->used += length;
    return a;
}

/* A run list, encoded: `runs` pairs of (first cluster or UINT64_MAX for a
 * hole, length). Returns its size. */
static size_t encode_runs(uint8_t *out, const uint64_t (*runs)[2], size_t count)
{
    size_t p = 0;
    int64_t previous = 0;
    for (size_t i = 0; i < count; i++) {
        uint64_t length = runs[i][1];
        uint8_t ls = 1;
        while (ls < 8 && (length >> (8 * ls)) != 0)
            ls++;
        uint8_t os = 0;
        int64_t delta = 0;
        if (runs[i][0] != UINT64_MAX) {
            delta = (int64_t)runs[i][0] - previous;
            previous = (int64_t)runs[i][0];
            os = 1;
            while (os < 8 && !(delta >= -(1ll << (8 * os - 1)) && delta < (1ll << (8 * os - 1))))
                os++;
        }
        out[p++] = (uint8_t)(ls | os << 4);
        for (uint8_t k = 0; k < ls; k++)
            out[p++] = (uint8_t)(length >> (8 * k));
        for (uint8_t k = 0; k < os; k++)
            out[p++] = (uint8_t)((uint64_t)delta >> (8 * k));
    }
    out[p++] = 0;
    return p;
}

/* A non-resident attribute: its sizes, the piece starting at `vcn`, the
 * run list bytes as given. */
static uint8_t *add_nonresident(struct rec *b, uint32_t type, uint64_t vcn, uint64_t last_vcn,
                                uint64_t size, uint64_t initialized, uint16_t flags,
                                uint16_t unit, const uint8_t *runs, size_t runs_size)
{
    uint8_t *a = b->r + b->used;
    uint32_t runs_at = (flags & 1) ? 0x48 : 0x40;
    uint32_t length = align8(runs_at + (uint32_t)runs_size);
    memset(a, 0, length);
    w32(a, type);
    w32(a + 4, length);
    a[8] = 1;
    w16(a + 0xA, (uint16_t)runs_at);
    w16(a + 0xC, flags);
    w16(a + 0xE, b->next_id++);
    w64(a + 0x10, vcn);
    w64(a + 0x18, last_vcn);
    w16(a + 0x20, (uint16_t)runs_at);
    w16(a + 0x22, unit);
    w64(a + 0x28, (size + CS - 1) / CS * CS);
    w64(a + 0x30, size);
    w64(a + 0x38, initialized);
    memcpy(a + runs_at, runs, runs_size);
    b->used += length;
    return a;
}

static void add_std(struct rec *b)
{
    uint8_t value[0x48];
    memset(value, 0, sizeof value);
    w64(value, 132000000000000000ull);      /* 2019 */
    w64(value + 8, 132000000000000000ull);
    add_resident(b, AT_STD, NULL, 0, value, sizeof value);
}

static uint32_t take_clusters(struct image *m, uint32_t n)
{
    uint32_t first = m->next_cluster;
    m->next_cluster += n;
    KASSERT(m->next_cluster < DISK_SECTORS);
    return first;
}

static void fill(struct image *m, uint32_t lcn, uint32_t clusters, uint8_t seed)
{
    uint8_t *p = m->data + (size_t)lcn * CS;
    for (size_t i = 0; i < (size_t)clusters * CS; i++)
        p[i] = (uint8_t)(seed + i % 251);
}

/* A folder's entries, for its $INDEX_ROOT (sorted by name: the names
 * used here are ASCII, compared upper-cased, as NTFS sorts them). */
struct entry {
    const char *name;
    uint32_t record;
    bool dir;
    uint64_t size;
};

static int upper_cmp(const char *a, const char *b)
{
    for (;; a++, b++) {
        char x = *a >= 'a' && *a <= 'z' ? (char)(*a - 32) : *a;
        char y = *b >= 'a' && *b <= 'z' ? (char)(*b - 32) : *b;
        if (x != y || x == '\0')
            return x - y;
    }
}

static void add_index_root(struct rec *b, uint32_t parent, struct entry *e, size_t count)
{
    for (size_t i = 1; i < count; i++)             /* insertion sort */
        for (size_t j = i; j > 0 && upper_cmp(e[j - 1].name, e[j].name) > 0; j--) {
            struct entry t = e[j];
            e[j] = e[j - 1];
            e[j - 1] = t;
        }
    static uint8_t value[RS];
    memset(value, 0, sizeof value);
    w32(value, AT_NAME);
    w32(value + 4, 1);                      /* collation: file names */
    w32(value + 8, 4096);
    value[12] = 1;
    uint32_t p = 0x20;
    for (size_t i = 0; i < count; i++) {
        size_t n = strlen(e[i].name);
        uint32_t key = 0x42 + 2 * (uint32_t)n;
        uint32_t length = align8(0x10 + key);
        uint8_t *x = value + p;
        w64(x, e[i].record | (1ull << 48));
        w16(x + 8, (uint16_t)length);
        w16(x + 0xA, (uint16_t)key);
        uint8_t *fn = x + 0x10;
        w64(fn, parent | (1ull << 48));
        w64(fn + 0x08, 132000000000000000ull);
        w64(fn + 0x10, 132000000000000000ull);
        w64(fn + 0x28, e[i].size);
        w64(fn + 0x30, e[i].size);
        w32(fn + 0x38, e[i].dir ? 0x10000000u : 0x20u);
        fn[0x40] = (uint8_t)n;
        fn[0x41] = 1;                       /* Win32 name */
        for (size_t k = 0; k < n; k++)
            w16(fn + 0x42 + 2 * k, (uint8_t)e[i].name[k]);
        p += length;
    }
    w16(value + p + 8, 0x10);               /* the end entry */
    w16(value + p + 0xC, 2);
    p += 0x10;
    w32(value + 0x10, 0x10);                /* entries start (from 0x10) */
    w32(value + 0x14, p - 0x10);            /* in use */
    w32(value + 0x18, p - 0x10);            /* allocated */
    static const uint16_t i30[4] = { '$', 'I', '3', '0' };
    add_resident(b, AT_IROOT, i30, 4, value, p);
}

static void make_dir(struct image *m, uint32_t record, uint32_t parent, struct entry *e,
                     size_t count, uint32_t reparse_tag)
{
    struct rec b = record_begin(m, record, true);
    add_std(&b);
    if (reparse_tag != 0) {
        uint8_t value[16] = { 0 };
        w32(value, reparse_tag);
        add_resident(&b, AT_REPARSE, NULL, 0, value, sizeof value);
    }
    add_index_root(&b, parent, e, count);
    record_end(&b);
}

/* A file with resident data. */
static void make_small(struct image *m, uint32_t record, const char *text)
{
    struct rec b = record_begin(m, record, false);
    add_std(&b);
    add_resident(&b, AT_DATA, NULL, 0, text, (uint32_t)strlen(text));
    record_end(&b);
}

/* A file with non-resident data in the given runs. */
static void make_runs(struct image *m, uint32_t record, const uint64_t (*runs)[2], size_t count,
                      uint64_t size, uint64_t initialized, uint16_t flags, uint16_t unit)
{
    uint8_t encoded[256];
    size_t n = encode_runs(encoded, runs, count);
    uint64_t clusters = 0;
    for (size_t i = 0; i < count; i++)
        clusters += runs[i][1];
    struct rec b = record_begin(m, record, false);
    add_std(&b);
    add_nonresident(&b, AT_DATA, 0, clusters - 1, size, initialized, flags, unit, encoded, n);
    record_end(&b);
}

/* A file with raw (possibly damaged) run list bytes. */
static void make_raw_runs(struct image *m, uint32_t record, const uint8_t *runs, size_t n,
                          uint64_t size)
{
    struct rec b = record_begin(m, record, false);
    add_std(&b);
    add_nonresident(&b, AT_DATA, 0, 0, size, size, 0, 0, runs, n);
    record_end(&b);
}

/* ---- attribute lists: a base record and pieces of $DATA elsewhere. ---- */

struct piece {
    uint64_t holder;                        /* the record the list names */
    uint64_t vcn;                           /* the piece's first cluster */
    uint16_t id;                            /* its attribute id there */
};

static void make_listed(struct image *m, uint32_t base, const struct piece *pieces, size_t count)
{
    uint8_t list[256];
    memset(list, 0, sizeof list);
    size_t p = 0;
    for (size_t i = 0; i < count; i++) {
        w32(list + p, AT_DATA);
        w16(list + p + 4, 0x20);
        list[p + 6] = 0;
        list[p + 7] = 0x1A;
        w64(list + p + 8, pieces[i].vcn);
        w64(list + p + 0x10, pieces[i].holder | (1ull << 48));
        w16(list + p + 0x18, pieces[i].id);
        p += 0x20;
    }
    struct rec b = record_begin(m, base, false);
    add_std(&b);
    add_resident(&b, AT_LIST, NULL, 0, list, (uint32_t)p);
    record_end(&b);
}

/* One piece of $DATA (2 clusters of data at `lcn`) in record `n`, as the
 * piece starting at `vcn`; the first piece carries the sizes. */
static void make_piece(struct image *m, uint32_t n, uint64_t vcn, uint32_t lcn, uint64_t size)
{
    uint64_t runs[1][2] = { { lcn, 2 } };
    uint8_t encoded[32];
    size_t e = encode_runs(encoded, runs, 1);
    struct rec b = record_begin(m, n, false);
    add_nonresident(&b, AT_DATA, vcn, vcn + 1, size, size, 0, 0, encoded, e);
    record_end(&b);
}

/* --------------------------------------------------------- the volume -- */

/* Record numbers of the files, by folder. */
enum {
    R_ROOT = 5,
    R_OK = 24, R_BIG, R_COMP, R_LIST, R_RUNS, R_REC, R_REP,
    R_OK_A, R_OK_BIG, R_OK_INIT,
    R_BIG_HUGE, R_BIG_MAX,
    R_COMP_END, R_COMP_BAD, R_COMP_HUGE,
    R_LIST_GOOD, R_LIST_TWICE, R_LIST_FAR, R_LIST_SELF, R_LIST_BACK,
    R_PIECE_A, R_PIECE_B,
    R_RUNS_ZERO, R_RUNS_LCN, R_RUNS_LEN, R_RUNS_NEG, R_RUNS_CUT,
    R_REC_TORN, R_REC_COUNT, R_REC_ALEN, R_REC_VOFF, R_REC_USED, R_REC_FREE,
    R_REP_LINK, R_REP_JUNC, R_REP_WOF,
    R_LAST
};

_Static_assert(R_LAST <= MFT_RECORDS, "the MFT holds every test record");

/* An LZNT1 chunk expanding to 4096 times `c`: the literal, then one back
 * reference (1 back, 4095 long). */
static size_t lznt1_run_of(uint8_t *out, uint8_t c)
{
    out[0] = 0x03;
    out[1] = 0xB0;                          /* compressed, 4 bytes follow */
    out[2] = 0x02;                          /* item 1 is a reference */
    out[3] = c;
    w16(out + 4, 0x0FFC);                   /* back 1, length 4092 + 3 */
    return 6;
}

static void build(struct image *m)
{
    memset(m->data, 0, (size_t)DISK_SECTORS * 512);
    m->next_cluster = DATA_LCN;

    /* The boot sector. */
    uint8_t *boot = m->data;
    boot[0] = 0xEB; boot[1] = 0x52; boot[2] = 0x90;
    memcpy(boot + 3, "NTFS    ", 8);
    w16(boot + 0x0B, 512);
    boot[0x0D] = CS / 512;
    w64(boot + 0x28, DISK_SECTORS - 1);
    w64(boot + 0x30, MFT_LCN);
    w64(boot + 0x38, MFT_LCN + 64);
    boot[0x40] = 0xF6;                      /* records of 2^10 bytes */
    boot[0x44] = 0xF4;                      /* index blocks of 2^12 */
    w64(boot + 0x48, 0x1234ABCD5678EF00ull);
    boot[510] = 0x55; boot[511] = 0xAA;

    /* $MFT: its $DATA covers the whole table. */
    uint64_t mft_runs[1][2] = { { MFT_LCN, MFT_RECORDS * RS / CS } };
    make_runs(m, 0, mft_runs, 1, MFT_RECORDS * RS, MFT_RECORDS * RS, 0, 0);
    /* $Volume, with its label. */
    struct rec b = record_begin(m, 3, false);
    static const uint16_t label[6] = { 'K', 'T', 'N', 'T', 'F', 'S' };
    add_resident(&b, AT_VOLNAME, NULL, 0, label, sizeof label);
    record_end(&b);

    struct entry root[] = {
        { "ok", R_OK, true, 0 }, { "big", R_BIG, true, 0 }, { "comp", R_COMP, true, 0 },
        { "list", R_LIST, true, 0 }, { "runs", R_RUNS, true, 0 }, { "rec", R_REC, true, 0 },
        { "rep", R_REP, true, 0 },
    };
    make_dir(m, R_ROOT, R_ROOT, root, sizeof root / sizeof root[0], 0);

    /* ok/: a resident file, a non-resident one, one initialized only in part. */
    struct entry ok[] = {
        { "a.txt", R_OK_A, false, 10 }, { "big.bin", R_OK_BIG, false, 1500 },
        { "init.bin", R_OK_INIT, false, 1024 },
    };
    make_dir(m, R_OK, R_ROOT, ok, 3, 0);
    make_small(m, R_OK_A, "hello ntfs");
    uint32_t lcn = take_clusters(m, 3);
    fill(m, lcn, 3, 7);
    uint64_t big_runs[1][2] = { { lcn, 3 } };
    make_runs(m, R_OK_BIG, big_runs, 1, 1500, 1500, 0, 0);
    lcn = take_clusters(m, 2);
    fill(m, lcn, 2, 9);
    uint64_t init_runs[1][2] = { { lcn, 2 } };
    make_runs(m, R_OK_INIT, init_runs, 1, 1024, 600, 0, 0);

    /* big/: 2^63 + 512 bytes (a hole of 2^54 clusters, then one of data),
     * and 2^64 - 1 bytes, all hole. */
    struct entry big[] = { { "huge", R_BIG_HUGE, false, 0 }, { "max", R_BIG_MAX, false, 0 } };
    make_dir(m, R_BIG, R_ROOT, big, 2, 0);
    lcn = take_clusters(m, 1);
    fill(m, lcn, 1, 11);
    uint64_t huge_runs[2][2] = { { UINT64_MAX, 1ull << 54 }, { lcn, 1 } };
    make_runs(m, R_BIG_HUGE, huge_runs, 2, (1ull << 63) + CS, (1ull << 63) + CS, 0x8000, 0);
    uint64_t max_runs[1][2] = { { UINT64_MAX, 1ull << 56 } };
    make_runs(m, R_BIG_MAX, max_runs, 1, UINT64_MAX, UINT64_MAX, 0x8000, 0);

    /* comp/: units of 16 clusters (8 KiB). "end": unit 0 all 'A' (two
     * chunks in one cluster, then 15 sparse), unit 1 'B' and cut by the
     * file's end at 3000 bytes. "bad": chunks that claim too much. "huge":
     * a compression unit of 2^8 clusters - refused. */
    struct entry comp[] = {
        { "end", R_COMP_END, false, 0 }, { "bad", R_COMP_BAD, false, 0 },
        { "huge", R_COMP_HUGE, false, 0 },
    };
    make_dir(m, R_COMP, R_ROOT, comp, 3, 0);
    uint32_t u0 = take_clusters(m, 1), u1 = take_clusters(m, 1);
    uint8_t *p = m->data + (size_t)u0 * CS;
    size_t n = lznt1_run_of(p, 'A');
    lznt1_run_of(p + n, 'A');
    lznt1_run_of(m->data + (size_t)u1 * CS, 'B');
    uint64_t comp_runs[4][2] = { { u0, 1 }, { UINT64_MAX, 15 }, { u1, 1 }, { UINT64_MAX, 15 } };
    make_runs(m, R_COMP_END, comp_runs, 4, 8192 + 3000, 8192 + 3000, 0x0001, 4);
    uint32_t ub = take_clusters(m, 1);
    p = m->data + (size_t)ub * CS;
    n = lznt1_run_of(p, 'C');
    w16(p + n - 2, 0x0FFF);                 /* 4098 long: 2 past the chunk */
    /* Then a chunk saying 4096 bytes follow, in what is left of the
     * cluster (zeros: literals and flag bytes of 0). */
    w16(p + n, 0xBFFF);
    uint64_t bad_runs[2][2] = { { ub, 1 }, { UINT64_MAX, 15 } };
    make_runs(m, R_COMP_BAD, bad_runs, 2, 8192, 8192, 0x0001, 4);
    uint64_t chuge_runs[2][2] = { { ub, 1 }, { UINT64_MAX, 255 } };
    make_runs(m, R_COMP_HUGE, chuge_runs, 2, 256 * CS, 256 * CS, 0x0001, 8);

    /* list/: $DATA in two pieces (records R_PIECE_A: clusters 0-1, and
     * R_PIECE_B: 2-3). */
    struct entry list[] = {
        { "good", R_LIST_GOOD, false, 2048 }, { "twice", R_LIST_TWICE, false, 2048 },
        { "far", R_LIST_FAR, false, 2048 }, { "self", R_LIST_SELF, false, 2048 },
        { "back", R_LIST_BACK, false, 2048 },
    };
    make_dir(m, R_LIST, R_ROOT, list, 5, 0);
    uint32_t la = take_clusters(m, 2), lb = take_clusters(m, 2);
    fill(m, la, 2, 21);
    fill(m, lb, 2, 23);
    make_piece(m, R_PIECE_A, 0, la, 2048);
    make_piece(m, R_PIECE_B, 2, lb, 2048);
    struct piece good[] = { { R_PIECE_A, 0, 0 }, { R_PIECE_B, 2, 0 } };
    make_listed(m, R_LIST_GOOD, good, 2);
    struct piece twice[] = { { R_PIECE_A, 0, 0 }, { R_PIECE_A, 0, 0 }, { R_PIECE_B, 2, 0 } };
    make_listed(m, R_LIST_TWICE, twice, 3);
    struct piece far[] = { { R_PIECE_A, 0, 0 }, { 0xFFFFFFFFFFull, 2, 0 } };
    make_listed(m, R_LIST_FAR, far, 2);
    struct piece self[] = { { R_LIST_SELF, 0, 0 } };
    make_listed(m, R_LIST_SELF, self, 1);
    struct piece back[] = { { R_PIECE_B, 2, 0 }, { R_PIECE_A, 0, 0 } };
    make_listed(m, R_LIST_BACK, back, 2);

    /* runs/: damaged run lists. */
    struct entry runs[] = {
        { "zero", R_RUNS_ZERO, false, 512 }, { "lcn", R_RUNS_LCN, false, 512 },
        { "len", R_RUNS_LEN, false, 512 }, { "neg", R_RUNS_NEG, false, 512 },
        { "cut", R_RUNS_CUT, false, 512 },
    };
    make_dir(m, R_RUNS, R_ROOT, runs, 5, 0);
    static const uint8_t zero[] = { 0x11, 0x00, 0x40, 0x11, 0x01, 0x01, 0x00 };
    make_raw_runs(m, R_RUNS_ZERO, zero, sizeof zero, 512);
    static const uint8_t past[] = { 0x31, 0x01, 0x00, 0x00, 0x01, 0x00 };   /* 65536 */
    make_raw_runs(m, R_RUNS_LCN, past, sizeof past, 512);
    static const uint8_t len[] = { 0x18, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x7F,
                                   0x40, 0x00 };
    make_raw_runs(m, R_RUNS_LEN, len, sizeof len, 512);
    static const uint8_t neg[] = { 0x11, 0x01, 0x40, 0x11, 0x01, 0x80, 0x00 };
    make_raw_runs(m, R_RUNS_NEG, neg, sizeof neg, 1024);
    /* A header promising 8 bytes of length and 8 of offset, at the very
     * end of the attribute (its padding is only what align8 leaves). */
    static const uint8_t cut[] = { 0x88, 0x01 };
    make_raw_runs(m, R_RUNS_CUT, cut, sizeof cut, 512);

    /* rec/: damaged records (each starts as a good small file). */
    struct entry rec[] = {
        { "torn", R_REC_TORN, false, 4 }, { "count", R_REC_COUNT, false, 4 },
        { "alen", R_REC_ALEN, false, 4 }, { "voff", R_REC_VOFF, false, 4 },
        { "used", R_REC_USED, false, 4 }, { "free", R_REC_FREE, false, 4 },
    };
    make_dir(m, R_REC, R_ROOT, rec, 6, 0);
    for (uint32_t r = R_REC_TORN; r <= R_REC_FREE; r++)
        make_small(m, r, "good");
    w16(record_at(m, R_REC_TORN) + 1022, 0x0002);          /* torn: sector 2 */
    w16(record_at(m, R_REC_COUNT) + 6, 2);                 /* fixups for 1 sector */
    /* The $DATA attribute is the second one (after $STANDARD_INFORMATION). */
    uint8_t *r = record_at(m, R_REC_ALEN);
    uint32_t second = 0x38 + 0x60;              /* std: 0x18 + 0x48 */
    w32(r + second + 4, 0x2000);                /* longer than the record */
    r = record_at(m, R_REC_VOFF);
    w16(r + second + 0x14, 0x3F0);              /* value far outside */
    w32(record_at(m, R_REC_USED) + 0x18, 0x2000);
    w16(record_at(m, R_REC_FREE) + 0x16, 0);    /* not in use */

    /* rep/: a symbolic link (file) and a junction (folder) pointing at
     * C:\Windows, and a WOF-compressed file. */
    struct entry rep[] = {
        { "link", R_REP_LINK, false, 0 }, { "junc", R_REP_JUNC, true, 0 },
        { "wof", R_REP_WOF, false, 16 },
    };
    make_dir(m, R_REP, R_ROOT, rep, 3, 0);
    b = record_begin(m, R_REP_LINK, false);
    add_std(&b);
    uint8_t reparse[64];
    memset(reparse, 0, sizeof reparse);
    w32(reparse, 0xA000000Cu);                  /* IO_REPARSE_TAG_SYMLINK */
    w16(reparse + 4, 56);
    static const char target[] = "\\??\\C:\\Windows";
    for (size_t k = 0; k < sizeof target - 1; k++)
        w16(reparse + 8 + 2 * k, (uint8_t)target[k]);
    add_resident(&b, AT_REPARSE, NULL, 0, reparse, sizeof reparse);
    record_end(&b);
    make_dir(m, R_REP_JUNC, R_REP, NULL, 0, 0xA0000003u);  /* MOUNT_POINT */
    b = record_begin(m, R_REP_WOF, false);
    add_std(&b);
    uint8_t wof[16] = { 0 };
    w32(wof, 0x80000017u);
    add_resident(&b, AT_REPARSE, NULL, 0, wof, sizeof wof);
    add_resident(&b, AT_DATA, NULL, 0, "0000000000000000", 16);
    record_end(&b);
}

/* ------------------------------------------------------------ mounting -- */

static struct block_device *disk;

static int mount_image(struct image *m)
{
    disk = ramdisk_create("ktntfs", DISK_SECTORS);
    if (disk == NULL)
        return -ENOMEM;
    disk->ejected = true;                   /* never mounted by the kernel itself */
    int err = 0;
    for (uint32_t s = 0; err == 0 && s < DISK_SECTORS; s += 64)
        err = disk->ops->write(disk, s, 64, m->data + (size_t)s * 512);
    if (err == 0)
        err = block_register(disk);
    if (err < 0) {
        ramdisk_destroy(disk);
        disk = NULL;
        return err;
    }
    struct filesystem *fs = NULL;
    err = ntfs_mount(disk, &fs);
    if (err == 0) {
        err = vfs_mkdir(MOUNT);
        if (err == -EEXIST)
            err = 0;                        /* (left by a failed run) */
    }
    if (err == 0)
        err = vfs_mount(MOUNT, fs);
    if (err < 0 && fs != NULL) {
        fs->ops->unmount(fs);
        kfree(fs);
    }
    return err;
}

static void unmount_image(void)
{
    vfs_unmount(MOUNT);
    vfs_rmdir(MOUNT);
    if (disk != NULL) {
        block_unregister(disk);
        ramdisk_destroy(disk);
        disk = NULL;
    }
}

static int setup(struct image *m)
{
    m->data = kmalloc((size_t)DISK_SECTORS * 512);
    if (m->data == NULL)
        return -ENOMEM;
    build(m);
    return mount_image(m);
}

static void teardown(struct image *m)
{
    unmount_image();
    kfree(m->data);
    m->data = NULL;
}

/* Read a whole file (at most `size` bytes): its length, or the error. */
static long read_file(const char *path, void *out, size_t size)
{
    struct vfs_file *f;
    int err = vfs_open(path, FILE_READ, &f);
    if (err < 0)
        return err;
    long n = vfs_pread_direct(f, 0, out, size);
    vfs_close(f);
    return n;
}

static long open_error(const char *path)
{
    struct vfs_file *f;
    int err = vfs_open(path, FILE_READ, &f);
    if (err == 0)
        vfs_close(f);
    return err;
}

static bool pattern_ok(const uint8_t *p, size_t n, uint8_t seed)
{
    for (size_t i = 0; i < n; i++)
        if (p[i] != (uint8_t)(seed + i % 251))
            return false;
    return true;
}

/* --------------------------------------------------------------- tests -- */

KTEST(ntfs_hand_made_volume_reads)
{
    struct image m = { 0 };
    KCHECK_EQ(setup(&m), 0);
    static uint8_t buf[16384];
    KCHECK_EQ(read_file(MOUNT "/ok/a.txt", buf, sizeof buf), 10);
    KCHECK_EQ(memcmp(buf, "hello ntfs", 10), 0);
    KCHECK_EQ(read_file(MOUNT "/OK/A.TXT", buf, sizeof buf), 10);   /* any case */
    KCHECK_EQ(read_file(MOUNT "/ok/big.bin", buf, sizeof buf), 1500);
    KCHECK(pattern_ok(buf, 1500, 7));
    /* Past the initialized size: zeros, whatever the disk holds there. */
    memset(buf, 0xEE, 1024);
    KCHECK_EQ(read_file(MOUNT "/ok/init.bin", buf, sizeof buf), 1024);
    KCHECK(pattern_ok(buf, 600, 9));
    bool zeros = true;
    for (size_t i = 600; i < 1024; i++)
        zeros &= buf[i] == 0;
    KCHECK(zeros);
    /* The root lists the folders. */
    struct vfs_file *dir;
    KCHECK_EQ(vfs_open(MOUNT, FILE_READ, &dir), 0);
    struct file_entry e;
    unsigned count = 0;
    while (vfs_readdir(dir, &e) == 1)
        count++;
    vfs_close(dir);
    KCHECK_EQ(count, 7);
    /* Read-only, whatever is asked. */
    struct vfs_file *f;
    KCHECK_EQ(vfs_open(MOUNT "/ok/a.txt", FILE_WRITE, &f), -EROFS);
    KCHECK_EQ(vfs_mkdir(MOUNT "/new"), -EROFS);
    KCHECK_EQ(vfs_unlink(MOUNT "/ok/a.txt"), -EROFS);
    teardown(&m);
}

KTEST(ntfs_attribute_lists_damaged)
{
    struct image m = { 0 };
    KCHECK_EQ(setup(&m), 0);
    static uint8_t buf[4096];
    /* Two pieces, read as one. */
    KCHECK_EQ(read_file(MOUNT "/list/good", buf, sizeof buf), 2048);
    KCHECK(pattern_ok(buf, 1024, 21));
    KCHECK(pattern_ok(buf + 1024, 1024, 23));
    /* One piece twice (as a loop in the list would give), pieces
     * backwards, a piece in a record past the MFT, a piece not where the
     * list says: each refused, nothing else read. */
    KCHECK_EQ(open_error(MOUNT "/list/twice"), -EIO);
    KCHECK_EQ(open_error(MOUNT "/list/back"), -EIO);
    KCHECK_EQ(open_error(MOUNT "/list/far"), -EIO);
    KCHECK_EQ(open_error(MOUNT "/list/self"), -EIO);
    /* And the good one still reads after them. */
    KCHECK_EQ(read_file(MOUNT "/list/good", buf, sizeof buf), 2048);
    teardown(&m);
}

KTEST(ntfs_run_lists_damaged)
{
    struct image m = { 0 };
    KCHECK_EQ(setup(&m), 0);
    KCHECK_EQ(open_error(MOUNT "/runs/zero"), -EIO);     /* a run of length 0 */
    KCHECK_EQ(open_error(MOUNT "/runs/lcn"), -EIO);      /* past the volume */
    KCHECK_EQ(open_error(MOUNT "/runs/len"), -EIO);      /* 2^63 clusters long */
    KCHECK_EQ(open_error(MOUNT "/runs/neg"), -EIO);      /* below cluster 0 */
    KCHECK_EQ(open_error(MOUNT "/runs/cut"), -EIO);      /* cut short */
    struct file_info info;
    KCHECK_EQ(vfs_stat(MOUNT "/ok/a.txt", &info), 0);
    teardown(&m);
}

KTEST(ntfs_compressed_edge_cases)
{
    struct image m = { 0 };
    KCHECK_EQ(setup(&m), 0);
    uint8_t *buf = kmalloc(16384);
    KCHECK(buf != NULL);
    if (buf == NULL) {
        teardown(&m);
        return;
    }
    /* The last unit, cut by the end of the file: 8192 'A', 3000 'B'. */
    memset(buf, 0xEE, 16384);
    KCHECK_EQ(read_file(MOUNT "/comp/end", buf, 16384), 8192 + 3000);
    bool right = true;
    for (size_t i = 0; i < 8192; i++)
        right &= buf[i] == 'A';
    for (size_t i = 8192; i < 8192 + 3000; i++)
        right &= buf[i] == 'B';
    KCHECK(right);
    KCHECK_EQ(buf[8192 + 3000], 0xEE);                  /* nothing past it */
    /* Reading the last unit alone, and across the two. */
    struct vfs_file *f;
    KCHECK_EQ(vfs_open(MOUNT "/comp/end", FILE_READ, &f), 0);
    KCHECK_EQ(vfs_pread_direct(f, 8192 + 2990, buf, 100), 10);
    KCHECK_EQ(buf[0], 'B');
    KCHECK_EQ(vfs_pread_direct(f, 8190, buf, 4), 4);
    KCHECK(buf[0] == 'A' && buf[1] == 'A' && buf[2] == 'B' && buf[3] == 'B');
    vfs_close(f);
    /* Chunks that claim more than there is: the unit is 8 KiB, whatever
     * they say - the first chunk's 4096 'C' (its reference cut at the
     * chunk's end), then zeros. */
    memset(buf, 0xEE, 16384);
    KCHECK_EQ(read_file(MOUNT "/comp/bad", buf, 16384), 8192);
    right = true;
    for (size_t i = 0; i < 4096; i++)
        right &= buf[i] == 'C';
    for (size_t i = 4096; i < 8192; i++)
        right &= buf[i] == 0;
    KCHECK(right);
    /* A compression unit of 256 clusters: refused, not allocated. */
    KCHECK_EQ(open_error(MOUNT "/comp/huge"), -EIO);
    kfree(buf);
    teardown(&m);
}

KTEST(ntfs_reparse_points_are_never_followed)
{
    struct image m = { 0 };
    KCHECK_EQ(setup(&m), 0);
    struct file_info info;
    /* A symbolic link to C:\Windows: an empty file here, not a link. */
    KCHECK_EQ(vfs_lstat(MOUNT "/rep/link", &info), 0);
    KCHECK_EQ(info.type, FILE_TYPE_FILE);
    KCHECK_EQ(info.size, 0);
    char target[FILE_PATH_MAX];
    KCHECK(vfs_readlink(MOUNT "/rep/link", target) < 0);
    uint8_t buf[64];
    KCHECK_EQ(read_file(MOUNT "/rep/link", buf, sizeof buf), 0);
    /* A junction: an empty folder; nothing found through it. */
    KCHECK_EQ(vfs_stat(MOUNT "/rep/junc", &info), 0);
    KCHECK_EQ(info.type, FILE_TYPE_DIR);
    struct vfs_file *dir;
    KCHECK_EQ(vfs_open(MOUNT "/rep/junc", FILE_READ, &dir), 0);
    struct file_entry e;
    KCHECK_EQ(vfs_readdir(dir, &e), 0);
    vfs_close(dir);
    KCHECK_EQ(vfs_stat(MOUNT "/rep/junc/System32", &info), -ENOENT);
    KCHECK_EQ(vfs_stat(MOUNT "/rep/junc/..", &info), 0);       /* (the text's "..") */
    /* A WOF file's data is elsewhere: it says so instead of zeros. */
    KCHECK_EQ(read_file(MOUNT "/rep/wof", buf, sizeof buf), -ENOSYS);
    teardown(&m);
}

KTEST(ntfs_damaged_records)
{
    struct image m = { 0 };
    KCHECK_EQ(setup(&m), 0);
    uint8_t buf[64];
    KCHECK_EQ(open_error(MOUNT "/rec/torn"), -EIO);       /* fixup mismatch */
    KCHECK_EQ(open_error(MOUNT "/rec/count"), -EIO);      /* 1 fixup for 2 sectors */
    KCHECK_EQ(open_error(MOUNT "/rec/used"), -EIO);       /* used > record */
    KCHECK_EQ(open_error(MOUNT "/rec/free"), -EIO);       /* not in use */
    KCHECK_EQ(open_error(MOUNT "/rec/voff"), -EIO);       /* value outside */
    /* An attribute longer than its record ends the walk there: no $DATA
     * is found - an empty file, not bytes from past the record. */
    KCHECK_EQ(read_file(MOUNT "/rec/alen", buf, sizeof buf), 0);
    /* The folder itself, and the good files elsewhere, still read. */
    struct vfs_file *dir;
    KCHECK_EQ(vfs_open(MOUNT "/rec", FILE_READ, &dir), 0);
    struct file_entry e;
    unsigned count = 0;
    while (vfs_readdir(dir, &e) == 1)
        count++;
    vfs_close(dir);
    KCHECK_EQ(count, 6);
    KCHECK_EQ(read_file(MOUNT "/ok/a.txt", buf, sizeof buf), 10);
    teardown(&m);
}

KTEST(ntfs_sizes_near_2_to_the_64)
{
    struct image m = { 0 };
    KCHECK_EQ(setup(&m), 0);
    struct file_info info;
    KCHECK_EQ(vfs_stat(MOUNT "/big/huge", &info), 0);
    KCHECK_EQ(info.size, (1ull << 63) + 512);
    KCHECK_EQ(vfs_stat(MOUNT "/big/max", &info), 0);
    KCHECK_EQ(info.size, UINT64_MAX);
    uint8_t buf[1024];
    struct vfs_file *f;
    KCHECK_EQ(vfs_open(MOUNT "/big/huge", FILE_READ, &f), 0);
    /* Just before 2^63: the end of the hole, then the data. */
    memset(buf, 0xEE, sizeof buf);
    KCHECK_EQ(vfs_pread_direct(f, (1ull << 63) - 8, buf, 16), 16);
    bool right = true;
    for (int i = 0; i < 8; i++)
        right &= buf[i] == 0;
    KCHECK(right);
    KCHECK(pattern_ok(buf + 8, 8, 11));
    /* The last bytes, and past the end. */
    KCHECK_EQ(vfs_pread_direct(f, (1ull << 63) + 500, buf, 100), 12);
    KCHECK_EQ(vfs_pread_direct(f, (1ull << 63) + 512, buf, 1), 0);
    KCHECK_EQ(vfs_pread_direct(f, UINT64_MAX, buf, 1), 0);
    /* Early on: zeros. */
    memset(buf, 0xEE, sizeof buf);
    KCHECK_EQ(vfs_pread_direct(f, 12345, buf, sizeof buf), (long)sizeof buf);
    right = true;
    for (size_t i = 0; i < sizeof buf; i++)
        right &= buf[i] == 0;
    KCHECK(right);
    vfs_close(f);
    KCHECK_EQ(vfs_open(MOUNT "/big/max", FILE_READ, &f), 0);
    memset(buf, 0xEE, sizeof buf);
    KCHECK_EQ(vfs_pread_direct(f, UINT64_MAX - 5, buf, 100), 5);
    KCHECK(buf[0] == 0 && buf[4] == 0 && buf[5] == 0xEE);
    KCHECK_EQ(vfs_pread_direct(f, 1ull << 63, buf, 64), 64);
    KCHECK_EQ(vfs_pread_direct(f, UINT64_MAX, buf, 1), 0);
    vfs_close(f);
    teardown(&m);
}
