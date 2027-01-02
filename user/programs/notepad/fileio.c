/*
 * fileio.c - opening and saving text files, without ever losing one.
 *
 * LOADING
 * The whole file is read into one block of memory, which then BECOMES the
 * gap buffer (tb_adopt) - no second copy. Before that, a few things are
 * worked out from the bytes:
 *
 *   - THE ENCODING (encoding.c, K559). A byte order mark at the very
 *     start - UTF-8's EF BB BF, UTF-16's FF FE or FE FF - is taken off and
 *     remembered, and written back when saving. Without one the file is
 *     UTF-8, unless every sign says UTF-16 (encoding_detect is strict:
 *     a guess that is wrong would show nonsense), or it isn't UTF-8 and
 *     holds no UTF-8 character at all: an old Windows file, Windows-1252.
 *     A UTF-16 or Windows-1252 file is turned into UTF-8 for editing (a
 *     new block; the file's own is freed) and back into its encoding
 *     when saved - byte for byte as it was, encoding.h says how. A file
 *     with a UTF-16 byte order mark and an odd length is not UTF-16:
 *     it is opened as it is, bytes unchanged.
 *   - LINE ENDINGS. If every '\n' is preceded by '\r' (a Windows file),
 *     the '\r's are removed and put back when saving: the editor works
 *     with '\n' only. If every line ends in a lone '\r' (a classic Mac
 *     file), those become '\n' and turn back into '\r' when saving. If the
 *     file mixes kinds, nothing is converted: the '\r's stay in the text,
 *     so the file is still saved exactly as it was (just shown with a mark
 *     at those line ends) - until the user picks one kind for all.
 *   - NUL bytes mean "this is not a text file" (a program, a picture...).
 *     It is opened READ-ONLY with a warning: typing into a binary file is
 *     almost always a mistake. Its bytes are kept exactly, so "Save as"
 *     still writes an identical copy.
 *   - Bytes that aren't valid UTF-8 (a damaged file, a lone UTF-16
 *     surrogate) are shown as replacement characters, with a warning -
 *     but kept as they are.
 *   - A file Notepad may read but not write (read-only, or on a read-only
 *     disk) opens normally, marked so: Save then goes to "Save as".
 *
 * All of this is ONE pass over the bytes, eight at a time where nothing
 * interesting is in them (the common case), so loading 50 MB is quick.
 *
 * SAVING (doc_save)
 * Writing over the file directly would be a disaster if anything went
 * wrong half-way (disk full, a removed USB stick, a crash): the old text
 * would be gone and the new one incomplete. So:
 *
 *   1. the text goes into a NEW file next to the old one,
 *      "name.kvsave-PID-N" (file_save_begin, the C library);
 *   2. it is pushed to the disk (file_sync) - so the next step never puts
 *      an unwritten file in the old one's place;
 *   3. it gets the old one's permissions and takes its place in one step
 *      (file_replace), which a power cut can't leave half done - for the
 *      document's own file only while that is still the version Notepad
 *      knows (FILE_REPLACE_EXPECT: another program's newer write is never
 *      replaced unasked, audit 18 M1).
 *
 * Any failure deletes the new file, so the original is untouched; a power
 * cut at any moment leaves the name with the whole old text or the whole
 * new one (docs/SAFE_SAVING.md).
 */
#include "notepad.h"

int np_save_fail_step;

/* ---------------------------------------------------------------- words -- */

const char *np_error_text(int error)
{
    switch (error < 0 ? -error : error) {
    case ENOENT:        return "The file or the folder it should be in does not exist.";
    case ENOTDIR:       return "A part of the path is not a folder.";
    case EISDIR:        return "That is a folder, not a file.";
    case EEXIST:        return "A file with that name already exists.";
    case ENOSPC:        return "There is not enough free space on the disk.";
    case EROFS:         return "The disk is read-only.";
    case EPERM:         return "That is not allowed (the file may be read-only).";
    case EACCES:        return "You don't have permission to change that file or folder.";
    case EBUSY:         return "The file is in use by another program.";
    case ENOMEM:        return "There is not enough memory.";
    case EFBIG:         return "The file is too big: Notepad edits files up to 1 GB.";
    case ENAMETOOLONG:  return "The path is too long.";
    case EIO:           return "The disk reported an error.";
    case EINVAL:        return "That is not a valid file name.";
    case EXDEV:         return "The file can't be moved between disks.";
    case EMFILE:        return "Too many files are open.";
    case EILSEQ:        return "The text has characters the chosen encoding can't hold.";
    default:            return error_name(error < 0 ? error : -error);
    }
}

/* --------------------------------------------------------------- loading -- */

/* Read all of an open file into a new block (with some spare room after
 * the text, for the gap). 0, -EFBIG, -ENOMEM or a read error. */
static int read_all(int handle, uint64_t size_hint, size_t limit, char **out, size_t *length,
                    size_t *capacity)
{
    size_t cap = (size_t)(size_hint < limit ? size_hint : limit);
    cap += cap / 8 + 4096;              /* the gap, for the first edits */
    char *data = np_malloc(cap);
    if (data == NULL)
        return -ENOMEM;
    size_t total = 0;
    for (;;) {
        if (total == cap) {
            /* The file is longer than it said (it grew meanwhile). */
            if (cap > limit) {
                free(data);
                return -EFBIG;
            }
            size_t bigger = cap * 2 > limit + 4096 ? limit + 4096 : cap * 2;
            char *grown = np_realloc(data, bigger);
            if (grown == NULL) {
                free(data);
                return -ENOMEM;
            }
            data = grown;
            cap = bigger;
        }
        long n = file_read(handle, data + total, cap - total);
        if (n < 0) {
            free(data);
            return (int)n;
        }
        if (n == 0)
            break;
        total += (size_t)n;
        if (total > limit) {
            free(data);
            return -EFBIG;
        }
    }
    *out = data;
    *length = total;
    *capacity = cap;
    return 0;
}

#define ONES  0x0101010101010101ull
#define HIGHS 0x8080808080808080ull

static inline uint64_t zero_bytes(uint64_t w)
{
    return ~(((w & ~HIGHS) + ~HIGHS) | w | ~HIGHS);
}

/* What one pass over a file's bytes learns. */
struct byte_census {
    size_t nuls, invalid, crlf, lone_lf, lone_cr;
};

/*
 * Count line endings, NUL bytes and invalid UTF-8. A word of eight bytes
 * with no '\n', '\r', NUL or byte >= 0x80 has nothing to count, and that
 * is decided with a few operations on the whole word.
 */
static void census(const char *data, size_t length, struct byte_census *c)
{
    memset(c, 0, sizeof *c);
    const uint64_t lf = ONES * '\n', cr = ONES * '\r';
    size_t i = 0;
    while (i < length) {
        if (i + 8 <= length) {
            uint64_t w;
            memcpy(&w, data + i, 8);
            if ((w & HIGHS) == 0 && zero_bytes(w) == 0 && zero_bytes(w ^ lf) == 0 &&
                zero_bytes(w ^ cr) == 0) {
                i += 8;
                continue;
            }
        }
        uint8_t b = (uint8_t)data[i];
        if (b == '\n') {
            if (i > 0 && data[i - 1] == '\r')
                c->crlf++;
            else
                c->lone_lf++;
        } else if (b == '\r') {
            if (i + 1 >= length || data[i + 1] != '\n')
                c->lone_cr++;
        } else if (b == 0) {
            c->nuls++;
        }
        if (b < 0x80) {
            i++;
            continue;
        }
        size_t size;
        if (utf8_decode(data + i, length - i, &size) == 0xFFFD && size == 1)
            c->invalid++;
        i += size;
    }
}

/*
 * The kind of line ending a file uses, from its census. A stray '\r' in
 * the middle of a line (not before a '\n') does not make a file "mixed":
 * it stays in the text as a character, and the file still saves back
 * byte for byte. Only '\n' and "\r\n" together are mixed - or a file
 * with no '\n' at all, whose lines end in '\r' alone: a classic Mac file.
 */
static enum line_ending eol_kind(const struct byte_census *c)
{
    if (c->crlf > 0 && c->lone_lf > 0)
        return EOL_MIXED;
    if (c->crlf > 0)
        return EOL_CRLF;
    if (c->lone_lf == 0 && c->lone_cr > 0)
        return EOL_CR;
    return EOL_LF;
}

/* Squeeze out the '\r' of every "\r\n", in place; the new length. */
static size_t remove_crs(char *data, size_t length)
{
    size_t w = 0, r = 0;
    while (r < length) {
        const char *cr = np_find_byte(data + r, length - r, '\r');
        size_t run = cr != NULL ? (size_t)(cr - (data + r)) : length - r;
        memmove(data + w, data + r, run);
        w += run;
        r += run;
        if (cr == NULL)
            break;
        if (r + 1 < length && data[r + 1] == '\n')
            r++;                            /* drop it */
        else
            data[w++] = data[r++];          /* a stray '\r' stays */
    }
    return w;
}

/* Can this program write the file? Opening it for writing (without
 * changing it) is the one question the file system answers for sure. */
static bool writable(const char *path, const struct file_info *info)
{
    if (info->attributes & FILE_ATTR_READ_ONLY)
        return false;
    int h = file_open(path, FILE_WRITE);
    if (h < 0)
        return h != -EPERM && h != -EACCES && h != -EROFS;
    handle_close(h);
    return true;
}

/* The file's size and its modified time to the nanosecond, in one look
 * (FILE_TIMES_STAT by path, FILE_TIMES_FSTAT by handle when `handle` >= 0):
 * what FILE_REPLACE_EXPECT compares. 0 or the error. */
static int disk_look(const char *path, int handle, struct file_details *out)
{
    long r = handle >= 0
           ? syscall4(SYS_FILE_TIMES, FILE_TIMES_FSTAT, (uint64_t)handle, (uintptr_t)out, 0)
           : syscall4(SYS_FILE_TIMES, FILE_TIMES_STAT, (uintptr_t)path, (uintptr_t)out, 0);
    return (int)r;
}

static void disk_take(struct disk_state *disk, const struct file_details *d)
{
    disk->known = true;
    disk->gone = false;
    disk->size = d->info.size;
    disk->modified = d->times.modified;
    disk->modified_ns = d->times.modified_ns;
}

void doc_disk_refresh(struct document *doc)
{
    struct file_details d;
    doc->disk.gone = false;
    doc->disk.known = doc->path[0] != '\0' && disk_look(doc->path, -1, &d) == 0 &&
                      d.info.type != FILE_TYPE_DIR;
    if (doc->disk.known)
        disk_take(&doc->disk, &d);
}

void doc_disk_gone(struct document *doc)
{
    doc->disk.known = false;
    doc->disk.gone = doc->path[0] != '\0';
}

enum disk_change doc_disk_check(const struct document *doc)
{
    if ((!doc->disk.known && !doc->disk.gone) || doc->path[0] == '\0')
        return DISK_SAME;
    struct file_details d;
    int err = disk_look(doc->path, -1, &d);
    if (err == -ENOENT || err == -ENOTDIR || (err == 0 && d.info.type == FILE_TYPE_DIR))
        return DISK_GONE;
    if (err < 0)
        return DISK_SAME;               /* can't tell (the disk is busy...) */
    if (doc->disk.gone)
        return DISK_CHANGED;            /* a file came back: not ours */
    if (d.info.size != doc->disk.size || d.times.modified != doc->disk.modified ||
        d.times.modified_ns != doc->disk.modified_ns)
        return DISK_CHANGED;
    return DISK_SAME;
}

int doc_load(struct document *doc, const char *path, char *detail, size_t detail_size)
{
    detail[0] = '\0';
    struct file_info info;
    int err = file_stat(path, &info);
    if (err == 0 && info.type == FILE_TYPE_DIR)
        err = -EISDIR;
    int handle = -1;
    if (err == 0) {
        handle = file_open(path, FILE_READ);
        if (handle < 0)
            err = handle;
    }
    if (err < 0) {
        snprintf(detail, detail_size, "Notepad can't open %s. %s", path_base_name(path),
                 np_error_text(err));
        return err;
    }
    err = doc_load_handle(doc, handle, path, detail, detail_size);
    handle_close(handle);
    return err;
}

/* `handle`: `path` opened for reading (by Notepad, or by the system file
 * chooser, which hands over the file the person chose). Not closed here. */
int doc_load_handle(struct document *doc, int handle, const char *path, char *detail,
                    size_t detail_size)
{
    detail[0] = '\0';
    /* The version read, as the disk has it before the read (audit 18
     * M1: a change while reading is seen by the next check). */
    struct file_details details = { 0 };
    int err = disk_look(NULL, handle, &details);
    struct file_info opened = details.info;
    if (err == 0 && opened.type == FILE_TYPE_DIR)
        err = -EISDIR;
    /* A CRLF file is up to twice as big as its text: allow the bytes,
     * check the text's size after converting. */
    size_t limit = 2 * doc_max_bytes + 3;
    if (err == 0 && opened.size > limit)
        err = -EFBIG;
    char *data = NULL;
    size_t length = 0, capacity = 0;
    if (err == 0)
        err = read_all(handle, opened.size, limit, &data, &length, &capacity);
    if (err < 0) {
        snprintf(detail, detail_size, "Notepad can't open %s. %s", path_base_name(path),
                 np_error_text(err));
        return err;
    }

    /* The encoding and its byte order mark. */
    size_t bom = 0;
    enum text_encoding encoding = encoding_detect((const uint8_t *)data, length, &bom);
    if (encoding == ENC_UTF8 || encoding == ENC_UTF8_BOM) {
        memmove(data, data + bom, length - bom);
        length -= bom;
    } else {
        /* Into UTF-8, in a block of its own with room for the gap. */
        size_t most = encoding_decoded_max(encoding, length - bom);
        size_t room = most + most / 8 + 4096;
        char *text = most <= 3 * limit ? np_malloc(room) : NULL;
        if (text == NULL) {
            free(data);
            snprintf(detail, detail_size, "Notepad can't open %s. %s", path_base_name(path),
                     np_error_text(-ENOMEM));
            return -ENOMEM;
        }
        long decoded = encoding_decode(encoding, (const uint8_t *)data + bom, length - bom,
                                       text);
        if (decoded < 0) {
            /* A UTF-16 byte order mark on an odd length: not UTF-16.
             * Taken as it is (UTF-8 rules: every byte kept). */
            free(text);
            encoding = ENC_UTF8;
        } else {
            free(data);
            data = text;
            length = (size_t)decoded;
            capacity = room;
        }
    }

    /* One pass to learn about the bytes, then the line endings. */
    struct byte_census c;
    census(data, length, &c);
    enum line_ending eol = eol_kind(&c);
    size_t newlines = c.lone_lf + c.crlf;
    if (eol == EOL_CRLF) {
        length = remove_crs(data, length);
    } else if (eol == EOL_CR) {
        for (char *p = data, *end = data + length;
             (p = (char *)np_find_byte(p, (size_t)(end - p), '\r')) != NULL; p++)
            *p = '\n';
        newlines = c.lone_cr;
    }
    if (length > doc_max_bytes) {
        free(data);
        snprintf(detail, detail_size, "Notepad can't open %s. %s", path_base_name(path),
                 np_error_text(-EFBIG));
        return -EFBIG;
    }

    struct text_buffer text;
    tb_init(&text);
    err = tb_adopt(&text, data, length, capacity, newlines);
    if (err < 0) {
        free(data);
        snprintf(detail, detail_size, "Notepad can't open %s. %s", path_base_name(path),
                 np_error_text(err));
        return err;
    }

    /* Success: only now is the document touched. */
    doc_replace_text(doc, &text);
    strlcpy(doc->path, path, sizeof doc->path);
    doc->eol = eol;
    doc->encoding = encoding;
    doc->no_bom = (encoding == ENC_UTF16LE || encoding == ENC_UTF16BE) && bom == 0;
    doc->binary = c.nuls > 0;
    doc->read_only = c.nuls > 0;
    doc->invalid_utf8 = c.invalid;
    doc->file_read_only = !writable(path, &opened);
    disk_take(&doc->disk, &details);
    if (doc->binary)
        snprintf(detail, detail_size,
                 "%s does not look like a text file (it contains NUL bytes). It was opened "
                 "read-only, so it can't be damaged by accident; \"Save as\" still writes an "
                 "exact copy.", path_base_name(path));
    else if (c.invalid > 0 && (encoding == ENC_UTF16LE || encoding == ENC_UTF16BE))
        snprintf(detail, detail_size,
                 "%s contains 16-bit values that are not UTF-16 text (a surrogate without its "
                 "partner), shown as \xEF\xBF\xBD. They are kept unchanged when saving.",
                 path_base_name(path));
    else if (c.invalid > 0)
        snprintf(detail, detail_size,
                 "%s contains %lu byte%s that %s not valid UTF-8 text, shown as \xEF\xBF\xBD. "
                 "They are kept unchanged when saving.", path_base_name(path),
                 (unsigned long)c.invalid, c.invalid == 1 ? "" : "s",
                 c.invalid == 1 ? "is" : "are");
    else if (doc->file_read_only)
        snprintf(detail, detail_size,
                 "%s is read-only. You can edit the text, but to keep your changes save it "
                 "under another name (File, Save as).", path_base_name(path));
    return 0;
}

/* ---------------------------------------------------------------- saving -- */

/* Write all of data, however many calls it takes. */
static int write_all(int handle, const char *data, size_t length)
{
    while (length > 0) {
        long n = file_write(handle, data, length);
        if (n < 0)
            return (int)n;
        if (n == 0)
            return -EIO;                /* no progress: don't loop forever */
        data += n;
        length -= (size_t)n;
    }
    return 0;
}

/* The bytes of `n` going out, in the document's encoding (through
 * `enc`); -EILSEQ, with doc->encode_bad set, at text it can't hold. */
static int write_encoded(struct document *doc, int handle, struct text_encoder *enc,
                         const char *p, size_t n)
{
    static uint8_t out[2 * 16 * 1024 + 4];
    while (n > 0) {
        size_t take = n < 16 * 1024 ? n : 16 * 1024;
        uint64_t bad = 0;
        long put = encoder_put(enc, p, take, out, &bad);
        if (put < 0) {
            doc->encode_bad = bad;
            return -EILSEQ;
        }
        int err = write_all(handle, (const char *)out, (size_t)put);
        if (err < 0)
            return err;
        p += take;
        n -= take;
    }
    return 0;
}

/*
 * The document's bytes as they go into the file: the byte order mark,
 * then the text with "\r\n" (CRLF) or '\r' (CR) for each '\n', in its
 * encoding. UTF-8 runs without a line break are written as they are;
 * converted text goes through fixed staging blocks, so saving needs no
 * memory however big the text is. The encoder counts the bytes it was
 * given, so a place it can't write is found back in the text by taking
 * the '\r's added before it away.
 */
int doc_write_contents(struct document *doc, int handle)
{
    static char staging[64 * 1024];
    int err = 0;
    uint8_t bom[3];
    size_t bom_size = doc->no_bom ? 0 : encoding_bom(doc->encoding, bom);
    if (bom_size > 0)
        err = write_all(handle, (const char *)bom, bom_size);
    struct text_encoder enc;
    encoder_start(&enc, doc->encoding);
    bool plain = doc->encoding == ENC_UTF8 || doc->encoding == ENC_UTF8_BOM;
    size_t pos = 0, length = doc_length(doc);
    bool convert = doc->eol == EOL_CRLF || doc->eol == EOL_CR;
    while (err == 0 && pos < length) {
        size_t n;
        const char *p = tb_chunk(&doc->text, pos, &n);
        if (n == 0)
            break;
        if (n > 1024 * 1024)
            n = 1024 * 1024;            /* one write call need not be huge */
        if (!convert) {
            /* The encoder is given the text itself: its offsets are
             * the text's. */
            err = plain ? write_all(handle, p, n) : write_encoded(doc, handle, &enc, p, n);
            pos += n;
            continue;
        }
        size_t used = 0, i = 0;
        while (i < n && used + 2 <= sizeof staging) {
            size_t room = sizeof staging - used - 2;
            size_t take = n - i < room ? n - i : room;
            const char *nl = np_find_byte(p + i, take, '\n');
            size_t run = nl != NULL ? (size_t)(nl - (p + i)) : take;
            memcpy(staging + used, p + i, run);
            used += run;
            i += run;
            if (nl == NULL)
                break;
            staging[used++] = '\r';
            if (doc->eol == EOL_CRLF)
                staging[used++] = '\n';
            i++;
        }
        if (plain) {
            err = write_all(handle, staging, used);
        } else {
            uint64_t before = enc.offset;
            err = write_encoded(doc, handle, &enc, staging, used);
            if (err == -EILSEQ) {
                /* Back to the text's offset. A character cut at the last
                 * block's end began before this block (no line break in
                 * it, so one byte for one); in this block, every '\n'
                 * before the bad place is one we added (CRLF: the text's
                 * '\n' became "\r\n"; CR adds nothing). */
                if (doc->encode_bad < before) {
                    doc->encode_bad = pos - (size_t)(before - doc->encode_bad);
                } else {
                    size_t into = (size_t)(doc->encode_bad - before), made = 0;
                    for (size_t k = 0; k < into && doc->eol == EOL_CRLF; k++)
                        made += staging[k] == '\n';
                    doc->encode_bad = pos + into - made;
                }
            }
        }
        pos += i;
    }
    if (err == 0 && !plain) {
        uint64_t bad = 0;
        if (encoder_finish(&enc, NULL, &bad) < 0) {
            /* A character cut short at the very end (no line break in
             * it): as many bytes before the text's end. */
            doc->encode_bad = length - (size_t)(enc.offset - bad);
            err = -EILSEQ;
        }
    }
    return err;
}

int doc_save(struct document *doc, const char *path, char *detail, size_t detail_size)
{
    detail[0] = '\0';
    const char *name = path_base_name(path);
    int err = path[0] == '\0' || name[0] == '\0' ? -EINVAL : 0;

    /* 1. The new text into a new file next to the old one (the library
     * refuses a folder or a read-only file, and makes the new file with
     * FILE_EXCLUSIVE: never one that appeared meanwhile). */
    struct file_save save;
    if (err == 0)
        err = file_save_begin(&save, path);
    if (err == -EACCES)
        err = -EPERM;                   /* "the file may be read-only" */
    if (err < 0) {
        snprintf(detail, detail_size, "Notepad can't save %s. %s", name, np_error_text(err));
        return err;
    }
    err = doc_write_contents(doc, save.handle);
    if (err == 0 && np_save_fail_step == 1)
        err = -ENOSPC;                  /* self-test: "the disk is full" */
    if (err < 0) {
        file_save_abort(&save);
        if (err == -EILSEQ) {
            char where[160];
            doc_encode_problem(doc, where, sizeof where);
            snprintf(detail, detail_size, "Notepad can't save %s as %s: %s. Choose another "
                     "encoding in the Format menu (UTF-8 holds everything). The file was not "
                     "changed.", name, encoding_name(doc->encoding), where);
        } else {
            snprintf(detail, detail_size, "Notepad can't save %s. %s The file was not changed.",
                     name, np_error_text(err));
        }
        return err;
    }
    /* 2. and 3. Synced, then in the old file's place in one step (with
     * its permissions); on any failure the old file is untouched and the
     * new one gone. The document's own file is replaced only while it is
     * still the version Notepad last loaded or saved (audit 18 M1): the
     * kernel compares its size and time with the change itself, so a
     * write by another program a moment before is never lost unasked. */
    bool expect = save.replacing && doc->disk.known && !doc->disk.gone &&
                  strcmp(path, doc->path) == 0;
    struct file_replace_expect known = { .size = doc->disk.size,
                                         .modified = doc->disk.modified,
                                         .modified_ns = doc->disk.modified_ns };
    file_save_fail_step = np_save_fail_step == 2 ? FILE_SAVE_FAIL_SYNC : 0;
    err = file_save_seal(&save);
    file_save_fail_step = 0;
    if (err == 0) {
        if (np_save_fail_step == 3)
            err = -EIO;                 /* self-test: the replace fails */
        else if (expect)
            err = file_replace_ex(save.temp, save.path, FILE_REPLACE_EXPECT, &known);
        else
            err = file_save_put_in_place(&save);
        if (err < 0)
            file_save_abort(&save);     /* the new file goes, the old stays */
        else
            save.temp[0] = '\0';
    }
    if (err == -ESTALE) {
        snprintf(detail, detail_size, "%s was changed by another program a moment ago, so "
                 "Notepad did not replace it. The file was not changed.", name);
        return err;
    }
    if (err < 0) {
        snprintf(detail, detail_size, "Notepad can't save %s. %s The file was not changed.",
                 name, np_error_text(err));
        return err;
    }
    if (path != doc->path)
        strlcpy(doc->path, path, sizeof doc->path);
    doc_mark_saved(doc);
    doc->file_read_only = false;
    doc_disk_refresh(doc);
    return 0;
}
