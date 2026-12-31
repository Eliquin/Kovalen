/*
 * kz_tar.c - tar archives (POSIX ustar and pax, GNU's long names), read as a
 * stream and written.
 *
 * A tar file is 512-byte blocks: a HEADER block per entry (name, mode,
 * size, time, type, all as text: octal numbers), then the entry's data
 * padded to whole blocks; two zero blocks end it. ustar splits a long
 * name into a 155-byte prefix and a 100-byte name. Anything longer, and
 * sizes of 8 GiB or more, go in a PAX extended header (type 'x', records
 * "LENGTH key=value\n") that applies to the entry after it; GNU tar uses
 * type 'L' entries whose data is the next entry's name instead, and
 * base-256 numbers (first byte 0x80) for big sizes.
 *
 * Everything is read from a stream, front to back, so the same walk reads
 * a .tar file and the inside of a .tar.gz. Every header's checksum is
 * checked; numbers must be numbers; a pax header or long name over its
 * cap (KZ_PAX_MAX, KZ_NAME_MAX) is "damaged" - never a huge allocation.
 *
 * Types: '0' (and old '\0', and '7') are files, '5' folders; '1' hard
 * links, '2' symbolic links, '3' '4' devices, '6' FIFOs and 'S' sparse
 * files are listed so the extraction can say it skips them.
 */
#include "kz_internal.h"

#define BLOCK 512
#define RECORD (20 * BLOCK)                 /* GNU tar's default blocking   */

/* ---------------------------------------------------------------- numbers -- */

/* An octal field, or GNU's base-256. false: not a number. */
static bool tar_number(const uint8_t *field, size_t size, uint64_t *out)
{
    *out = 0;
    if (field[0] & 0x80) {
        if (field[0] != 0x80)               /* negative (0xFF): not for us   */
            return false;
        uint64_t v = 0;
        for (size_t i = 1; i < size; i++) {
            if (v >> 56)
                return false;
            v = v << 8 | field[i];
        }
        *out = v;
        return true;
    }
    size_t i = 0;
    while (i < size && field[i] == ' ')
        i++;
    uint64_t v = 0;
    for (; i < size && field[i] >= '0' && field[i] <= '7'; i++) {
        if (v >> 61)
            return false;
        v = v << 3 | (uint64_t)(field[i] - '0');
    }
    /* The rest: spaces and NULs only. */
    for (; i < size; i++)
        if (field[i] != ' ' && field[i] != '\0')
            return false;
    *out = v;
    return true;
}

bool kz_tar_header_valid(const uint8_t block[512])
{
    uint64_t stored;
    if (!tar_number(block + 148, 8, &stored))
        return false;
    uint32_t sum = 0;
    int32_t signed_sum = 0;
    bool zero = true;
    for (size_t i = 0; i < BLOCK; i++) {
        uint8_t b = i >= 148 && i < 156 ? ' ' : block[i];
        sum += b;
        signed_sum += (int8_t)b;
        if (block[i] != 0)
            zero = false;
    }
    if (zero)
        return false;
    return stored == sum || (int64_t)stored == signed_sum;
}

static bool all_zero(const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (p[i] != 0)
            return false;
    return true;
}

/* A field as a string (it may fill its whole width without a NUL). */
static size_t field_length(const uint8_t *field, size_t size)
{
    size_t n = 0;
    while (n < size && field[n] != '\0')
        n++;
    return n;
}

/* ------------------------------------------------------------------- pax -- */

struct pending {                    /* what 'x' and 'L'/'K' say about the next entry */
    char *path, *linkpath;
    bool have_size, have_mtime;
    uint64_t size;
    int64_t mtime;
};

static void pending_clear(struct pending *p)
{
    free(p->path);
    free(p->linkpath);
    memset(p, 0, sizeof *p);
}

static bool parse_decimal(const char *s, size_t n, uint64_t *out, bool allow_fraction)
{
    uint64_t v = 0;
    size_t i = 0;
    if (n == 0)
        return false;
    for (; i < n && s[i] >= '0' && s[i] <= '9'; i++) {
        if (v > (UINT64_MAX - 9) / 10)
            return false;
        v = v * 10 + (uint64_t)(s[i] - '0');
    }
    if (i == 0)
        return false;
    if (i < n && allow_fraction && s[i] == '.') {
        for (i++; i < n && s[i] >= '0' && s[i] <= '9'; i++)
            ;
    }
    if (i != n)
        return false;
    *out = v;
    return true;
}

static int parse_pax(const char *data, size_t size, struct pending *p, const char *what,
                     struct kz_result *r)
{
    size_t at = 0;
    while (at < size) {
        /* "LENGTH key=value\n", LENGTH counting the whole record. */
        size_t i = at;
        uint64_t length = 0;
        while (i < size && data[i] >= '0' && data[i] <= '9' && i - at < 10)
            length = length * 10 + (uint64_t)(data[i++] - '0');
        if (i == at || i >= size || data[i] != ' ' || length <= i - at + 1 ||
            length > size - at || data[at + length - 1] != '\n')
            return kz_fail(r, KZ_ERR_CORRUPT, 0, "%s: damaged tar (a bad pax record)", what);
        const char *key = data + i + 1;
        const char *end = data + at + length - 1;
        const char *eq = memchr(key, '=', (size_t)(end - key));
        if (eq == NULL)
            return kz_fail(r, KZ_ERR_CORRUPT, 0, "%s: damaged tar (a bad pax record)", what);
        size_t key_len = (size_t)(eq - key);
        const char *value = eq + 1;
        size_t value_len = (size_t)(end - value);
        if (key_len == 4 && memcmp(key, "path", 4) == 0) {
            free(p->path);
            p->path = kz_name_from_utf8((const uint8_t *)value, value_len);
        } else if (key_len == 8 && memcmp(key, "linkpath", 8) == 0) {
            free(p->linkpath);
            p->linkpath = kz_name_from_utf8((const uint8_t *)value, value_len);
        } else if (key_len == 4 && memcmp(key, "size", 4) == 0) {
            if (!parse_decimal(value, value_len, &p->size, false))
                return kz_fail(r, KZ_ERR_CORRUPT, 0, "%s: damaged tar (a bad pax size)", what);
            p->have_size = true;
        } else if (key_len == 5 && memcmp(key, "mtime", 5) == 0) {
            uint64_t t;
            if (value_len > 0 && value[0] != '-' && parse_decimal(value, value_len, &t, true) &&
                t < (1ull << 62)) {
                p->mtime = (int64_t)t;
                p->have_mtime = true;
            }
        }
        at += (size_t)length;
    }
    return KZ_OK;
}

/* Read an extension entry's data (capped), skipping its padding. */
static int read_extension(struct kz_stream *in, uint64_t size, uint64_t cap, char **out,
                          const char *what, struct kz_result *r)
{
    *out = NULL;
    if (size > cap)
        return kz_fail(r, KZ_ERR_CORRUPT, 0,
                       "%s: damaged tar (an extended header of %lu bytes, more than %lu)", what,
                       (unsigned long)size, (unsigned long)cap);
    char *data = malloc((size_t)size + 1);
    if (data == NULL)
        return kz_fail(r, KZ_ERR_NO_MEMORY, 0, "out of memory");
    int st = kz_stream_read_exact(in, data, (size_t)size, NULL, r);
    if (st == KZ_OK)
        st = kz_stream_skip(in, (BLOCK - size % BLOCK) % BLOCK, r);
    if (st != KZ_OK) {
        free(data);
        return st;
    }
    data[size] = '\0';
    *out = data;
    return KZ_OK;
}

/* ------------------------------------------------------------- the walk -- */

/* An entry's data: the next `left` bytes of the tar stream. */
struct piece {
    struct kz_stream base;
    struct kz_stream *in;
    uint64_t left;
};

static int piece_read(struct kz_stream *base, void *buffer, size_t size, size_t *got,
                      struct kz_result *r)
{
    struct piece *p = (struct piece *)base;
    *got = 0;
    if (p->left == 0)
        return KZ_OK;
    if (size > p->left)
        size = (size_t)p->left;
    int st = kz_stream_read(p->in, buffer, size, got, r);
    if (st != KZ_OK)
        return st;
    if (*got == 0)
        return kz_fail(r, KZ_ERR_CORRUPT, 0, "damaged or cut short tar (an entry's data ends early)");
    p->left -= *got;
    return KZ_OK;
}

int kz_tar_walk(struct kz_stream *in, const char *what, kz_tar_fn on_entry, void *context,
                struct kz_result *r)
{
    uint8_t h[BLOCK];
    struct pending pend;
    memset(&pend, 0, sizeof pend);
    int st = KZ_OK;
    uint64_t number = 0;
    for (;;) {
        bool at_end = false;
        st = kz_stream_read_exact(in, h, BLOCK, &at_end, r);
        if (st != KZ_OK || at_end)
            break;                          /* no end blocks: accepted, as tar does */
        if (all_zero(h, BLOCK))
            break;                          /* the end (what follows is padding) */
        number++;
        if (!kz_tar_header_valid(h)) {
            st = kz_fail(r, KZ_ERR_CORRUPT, 0,
                         "%s: damaged tar (header %lu fails its checksum)", what,
                         (unsigned long)number);
            break;
        }
        uint64_t size, mode, mtime;
        if (!tar_number(h + 124, 12, &size) || !tar_number(h + 100, 8, &mode) ||
            !tar_number(h + 136, 12, &mtime)) {
            st = kz_fail(r, KZ_ERR_CORRUPT, 0, "%s: damaged tar (a bad number in header %lu)",
                         what, (unsigned long)number);
            break;
        }
        char type = (char)h[156];
        if (type == 'x' || type == 'g' || type == 'L' || type == 'K') {
            char *data;
            st = read_extension(in, size, type == 'L' || type == 'K' ? KZ_NAME_MAX : KZ_PAX_MAX,
                                &data, what, r);
            if (st != KZ_OK)
                break;
            if (type == 'x')
                st = parse_pax(data, (size_t)size, &pend, what, r);
            else if (type == 'L' || type == 'K') {
                char **slot = type == 'L' ? &pend.path : &pend.linkpath;
                free(*slot);
                *slot = kz_name_from_utf8((const uint8_t *)data, strlen(data));
            }
            /* 'g' (global) records are read and not used: they name no file. */
            free(data);
            if (st != KZ_OK)
                break;
            continue;
        }
        if (pend.have_size)
            size = pend.size;
        if (pend.have_mtime)
            mtime = (uint64_t)pend.mtime;

        struct kz_entry_x x;
        memset(&x, 0, sizeof x);
        char *name = pend.path, *link = pend.linkpath;
        pend.path = pend.linkpath = NULL;
        if (name == NULL) {
            /* ustar: prefix "/" name, if there is a prefix (magic "ustar\0"). */
            uint8_t joined[256 + 1];
            size_t n = 0, pl = 0;
            if (memcmp(h + 257, "ustar", 6) == 0)
                pl = field_length(h + 345, 155);
            if (pl > 0) {
                memcpy(joined, h + 345, pl);
                n = pl;
                joined[n++] = '/';
            }
            size_t nl = field_length(h, 100);
            memcpy(joined + n, h, nl);
            n += nl;
            name = kz_name_from_utf8(joined, n);
        }
        if (link == NULL && (type == '1' || type == '2'))
            link = kz_name_from_utf8(h + 157, field_length(h + 157, 100));
        if (name == NULL || ((type == '1' || type == '2') && link == NULL)) {
            free(name);
            free(link);
            st = kz_fail(r, KZ_ERR_NO_MEMORY, 0, "out of memory");
            break;
        }
        uint64_t data_size = size;
        enum kz_entry_type kind;
        switch (type) {
        case '0': case '\0': case '7': kind = KZ_ENTRY_FILE; break;
        case '5': kind = KZ_ENTRY_FOLDER; data_size = 0; break;
        case '1': kind = KZ_ENTRY_HARDLINK; data_size = 0; break;
        case '2': kind = KZ_ENTRY_SYMLINK; data_size = 0; break;
        case '3': case '4': case '6': kind = KZ_ENTRY_OTHER; data_size = 0; break;
        default:  kind = KZ_ENTRY_OTHER; break;   /* 'S' sparse, 'D', vendor types */
        }
        /* Old tars mark a folder only by its trailing '/'. */
        size_t n = strlen(name);
        if (kind == KZ_ENTRY_FILE && n > 0 && name[n - 1] == '/')
            kind = KZ_ENTRY_FOLDER;
        while (n > 1 && name[n - 1] == '/')
            name[--n] = '\0';
        x.pub.name = name;
        x.pub.link_target = link;
        x.pub.type = kind;
        x.pub.size = kind == KZ_ENTRY_FILE ? data_size : 0;
        x.pub.compressed = x.pub.size;
        x.pub.modified = mtime < (1ull << 62) ? (int64_t)mtime : 0;
        x.pub.mode = (uint32_t)(mode & 07777);
        bool top = false;
        if (kz_name_check(name, &top, x.unsafe_why, sizeof x.unsafe_why) != KZ_OK &&
            !(top && kind == KZ_ENTRY_FOLDER))
            x.pub.flags |= KZ_ENTRY_UNSAFE;
        if (type == 'S')
            x.pub.flags |= KZ_ENTRY_UNSUPPORTED;

        struct piece piece = { { piece_read }, in, kind == KZ_ENTRY_FILE ? data_size : 0 };
        st = on_entry(context, &x, kind == KZ_ENTRY_FILE ? &piece.base : NULL, r);
        free(name);
        free(link);
        if (st != KZ_OK)
            break;
        /* Whatever the visitor left, and the padding. */
        uint64_t rest = kind == KZ_ENTRY_FILE ? piece.left : data_size;
        st = kz_stream_skip(in, rest + (BLOCK - data_size % BLOCK) % BLOCK, r);
        if (st != KZ_OK)
            break;
        pending_clear(&pend);
    }
    pending_clear(&pend);
    return st;
}

/* ---------------------------------------------------------------- writing -- */

static void octal(uint8_t *field, size_t size, uint64_t value)
{
    /* size - 1 digits and a NUL. */
    field[size - 1] = '\0';
    for (size_t i = size - 1; i-- > 0;) {
        field[i] = (uint8_t)('0' + (value & 7));
        value >>= 3;
    }
}

static void checksum(uint8_t *h)
{
    memset(h + 148, ' ', 8);
    uint32_t sum = 0;
    for (size_t i = 0; i < BLOCK; i++)
        sum += h[i];
    octal(h + 148, 7, sum);                 /* six digits, a NUL, a space */
    h[155] = ' ';
}

static void plain_header(uint8_t *h, char type, uint64_t size, int64_t mtime, uint32_t mode)
{
    memset(h, 0, BLOCK);
    octal(h + 100, 8, mode);
    octal(h + 108, 8, 0);
    octal(h + 116, 8, 0);
    octal(h + 124, 12, size);
    octal(h + 136, 12, mtime > 0 && mtime < 077777777777ll ? (uint64_t)mtime : 0);
    h[156] = (uint8_t)type;
    memcpy(h + 257, "ustar", 6);
    memcpy(h + 263, "00", 2);
}

/* A pax record "LENGTH key=value\n" into out (NULL: just measure). */
static size_t pax_record(char *out, size_t size, const char *key, const char *value)
{
    size_t body = 1 + strlen(key) + 1 + strlen(value) + 1;  /* " key=value\n" */
    size_t digits = 1, length;
    for (;;) {
        length = body + digits;
        size_t d = 1;
        for (size_t v = length; v >= 10; v /= 10)
            d++;
        if (d == digits)
            break;
        digits = d;
    }
    if (out != NULL)
        snprintf(out, size, "%lu %s=%s\n", (unsigned long)length, key, value);
    return length;
}

int kz_tar_write_header(struct kz_sink *out, const char *name, bool folder, uint64_t size,
                        int64_t mtime, struct kz_result *r)
{
    struct kz_tar_out e = { name, folder ? '5' : '0', size, mtime, 0, NULL };
    return kz_tar_write_entry(out, &e, r);
}

int kz_tar_write_entry(struct kz_sink *out, const struct kz_tar_out *e, struct kz_result *r)
{
    const char *name = e->name;
    bool folder = e->type == '5', link = e->type == '1' || e->type == '2';
    if (link && e->link == NULL)
        return kz_fail(r, KZ_ERR_ARGUMENT, 0, "%s: a link without a target", name);
    uint64_t size = link || folder ? 0 : e->size;
    size_t name_len = strlen(name);
    if (name_len >= KZ_NAME_MAX)
        return kz_fail(r, KZ_ERR_NAME_TOO_LONG, 0, "%s: the name is too long", name);
    size_t link_len = link ? strlen(e->link) : 0;
    if (link_len >= KZ_NAME_MAX)
        return kz_fail(r, KZ_ERR_NAME_TOO_LONG, 0, "%s: the link's target is too long", name);
    /* On the heap: a name may be 64 KiB, too big for a thread's stack
     * (audit 14 L4; a 64 KiB thread stack overflowed here before). */
    char *path = malloc(name_len + 2);
    if (path == NULL)
        return kz_fail(r, KZ_ERR_NO_MEMORY, 0, "out of memory");
    size_t n = kz_strlcpy(path, name, name_len + 2);
    if (folder && (n == 0 || path[n - 1] != '/')) {
        path[n++] = '/';
        path[n] = '\0';
    }
    bool big = size > 077777777777ull;
    bool long_link = link_len > 100;
    /* ustar: name (100), or prefix (155) "/" name (100). */
    size_t split = 0;
    bool fits = n <= 100;
    if (!fits && n <= 256) {
        for (size_t i = n - 1; i-- > 0;) {
            if (path[i] == '/' && i <= 155 && n - i - 1 <= 100 && n - i - 1 > 0) {
                split = i;
                fits = true;
                break;
            }
        }
    }
    uint32_t mode = e->mode & 07777;
    if (mode == 0)
        mode = folder ? 0755 : link ? 0777 : 0644;
    uint8_t h[BLOCK];
    int st = KZ_OK;
    if (!fits || big || long_link) {
        /* A pax header first, named after the file as GNU tar does. */
        char size_text[24];
        snprintf(size_text, sizeof size_text, "%lu", (unsigned long)size);
        size_t length = (fits ? 0 : pax_record(NULL, 0, "path", path)) +
                        (big ? pax_record(NULL, 0, "size", size_text) : 0) +
                        (long_link ? pax_record(NULL, 0, "linkpath", e->link) : 0);
        char *data = malloc(length + 1);
        if (data == NULL) {
            free(path);
            return kz_fail(r, KZ_ERR_NO_MEMORY, 0, "out of memory");
        }
        size_t at = 0;
        if (!fits)
            at += pax_record(data + at, length + 1 - at, "path", path);
        if (big)
            at += pax_record(data + at, length + 1 - at, "size", size_text);
        if (long_link)
            at += pax_record(data + at, length + 1 - at, "linkpath", e->link);
        plain_header(h, 'x', at, e->mtime, 0644);
        const char *base = strrchr(name, '/');
        base = base != NULL && base[1] != '\0' ? base + 1 : name;
        snprintf((char *)h, 100, "PaxHeaders/%.80s", base);
        checksum(h);
        st = kz_sink_write(out, h, BLOCK, r);
        if (st == KZ_OK)
            st = kz_sink_write(out, data, at, r);
        if (st == KZ_OK)
            st = kz_tar_write_padding(out, at, r);
        free(data);
        if (st != KZ_OK) {
            free(path);
            return st;
        }
    }
    plain_header(h, e->type, big ? 0 : size, e->mtime, mode);
    if (fits && split == 0) {
        memcpy(h, path, n < 100 ? n : 100);
    } else if (fits) {
        memcpy(h + 345, path, split);
        memcpy(h, path + split + 1, n - split - 1);
    } else {
        /* The pax path counts; the plain name is the end of it. */
        size_t keep = n > 100 ? 100 : n;
        memcpy(h, path + n - keep, keep);
    }
    free(path);
    if (link)                           /* the pax linkpath counts if longer */
        memcpy(h + 157, e->link, link_len < 100 ? link_len : 100);
    if (big) {
        /* GNU's base-256 too, for readers that don't know pax. */
        memset(h + 124, 0, 12);
        h[124] = 0x80;
        for (int i = 0; i < 8; i++)
            h[128 + i] = (uint8_t)(size >> (56 - 8 * i));
    }
    checksum(h);
    return kz_sink_write(out, h, BLOCK, r);
}

int kz_tar_write_padding(struct kz_sink *out, uint64_t size, struct kz_result *r)
{
    static const uint8_t zeros[BLOCK];
    size_t pad = (size_t)((BLOCK - size % BLOCK) % BLOCK);
    return pad > 0 ? kz_sink_write(out, zeros, pad, r) : KZ_OK;
}

int kz_tar_write_end(struct kz_sink *out, uint64_t written, struct kz_result *r)
{
    static const uint8_t zeros[BLOCK];
    written += 2 * BLOCK;
    int st = kz_sink_write(out, zeros, BLOCK, r);
    if (st == KZ_OK)
        st = kz_sink_write(out, zeros, BLOCK, r);
    /* Up to a whole record, as tar writes it. */
    while (st == KZ_OK && written % RECORD != 0) {
        st = kz_sink_write(out, zeros, BLOCK, r);
        written += BLOCK;
    }
    return st;
}
