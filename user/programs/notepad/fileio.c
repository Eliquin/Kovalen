/*
 * fileio.c - opening and saving text files, without ever losing one.
 *
 * LOADING
 * The whole file is read into one block of memory, which then BECOMES the
 * gap buffer (tb_adopt) - no second copy. Before that, a few things are
 * worked out from the bytes:
 *
 *   - A UTF-8 "byte order mark" (EF BB BF) at the very start is taken off
 *     and remembered, and written back when saving. Windows tools like to
 *     add one; showing it as a strange first character would be wrong.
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
 *   - Bytes that aren't valid UTF-8 (an old Latin-1 file, say) are shown
 *     as replacement characters, with a warning - but kept as they are.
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
 *      "name.notepad-tmpN", which is then pushed to the disk (sync) - so
 *      the next steps never put an unwritten file in the old one's place;
 *   2. the old file is renamed to "name.notepad-oldN";
 *   3. the new file gets the old one's permissions and is renamed to the
 *      real name;
 *   4. the old one is deleted.
 *
 * Any failure undoes the steps before it, so the original is untouched.
 * Kovalen's rename never replaces an existing file (it fails with
 * -EEXIST), which is why the old file is moved aside instead of being
 * renamed over in one atomic step as on Unix. The only moment the real
 * name doesn't exist is between steps 2 and 3, and even a power cut
 * there leaves BOTH versions on the disk under their temporary names.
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

void doc_disk_refresh(struct document *doc)
{
    struct file_info info;
    doc->disk.known = doc->path[0] != '\0' && file_stat(doc->path, &info) == 0;
    if (doc->disk.known) {
        doc->disk.size = info.size;
        doc->disk.modified = info.modified;
    }
}

enum disk_change doc_disk_check(const struct document *doc)
{
    if (!doc->disk.known || doc->path[0] == '\0')
        return DISK_SAME;
    struct file_info info;
    int err = file_stat(doc->path, &info);
    if (err == -ENOENT || err == -ENOTDIR || (err == 0 && info.type == FILE_TYPE_DIR))
        return DISK_GONE;
    if (err < 0)
        return DISK_SAME;               /* can't tell (the disk is busy...) */
    if (info.size != doc->disk.size || info.modified != doc->disk.modified)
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
    /* A CRLF file is up to twice as big as its text: allow the bytes,
     * check the text's size after converting. */
    size_t limit = 2 * doc_max_bytes + 3;
    if (err == 0 && info.size > limit)
        err = -EFBIG;
    int handle = -1;
    if (err == 0) {
        handle = file_open(path, FILE_READ);
        if (handle < 0)
            err = handle;
    }
    char *data = NULL;
    size_t length = 0, capacity = 0;
    struct file_info opened = info;
    if (err == 0) {
        err = read_all(handle, info.size, limit, &data, &length, &capacity);
        if (file_fstat(handle, &opened) < 0)
            opened = info;
        handle_close(handle);
    }
    if (err < 0) {
        snprintf(detail, detail_size, "Notepad can't open %s. %s", path_base_name(path),
                 np_error_text(err));
        return err;
    }

    /* The byte order mark. */
    bool bom = length >= 3 && (uint8_t)data[0] == 0xEF && (uint8_t)data[1] == 0xBB &&
               (uint8_t)data[2] == 0xBF;
    if (bom) {
        memmove(data, data + 3, length - 3);
        length -= 3;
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
    doc->bom = bom;
    doc->binary = c.nuls > 0;
    doc->read_only = c.nuls > 0;
    doc->invalid_utf8 = c.invalid;
    doc->file_read_only = !writable(path, &opened);
    doc->disk.known = true;
    doc->disk.size = opened.size;
    doc->disk.modified = opened.modified;
    if (doc->binary)
        snprintf(detail, detail_size,
                 "%s does not look like a text file (it contains NUL bytes). It was opened "
                 "read-only, so it can't be damaged by accident; \"Save as\" still writes an "
                 "exact copy.", path_base_name(path));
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

/*
 * The document's bytes as they go into the file: BOM, then the text with
 * "\r\n" (CRLF) or '\r' (CR) for each '\n'. Runs without a line break are
 * written as they are; converted text goes through a fixed staging block,
 * so saving needs no memory however big the text is.
 */
int doc_write_contents(const struct document *doc, int handle)
{
    static char staging[64 * 1024];
    int err = 0;
    if (doc->bom)
        err = write_all(handle, "\xEF\xBB\xBF", 3);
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
            err = write_all(handle, p, n);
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
        err = write_all(handle, staging, used);
        pos += i;
    }
    return err;
}

static bool exists(const char *path)
{
    struct file_info info;
    return file_stat(path, &info) == 0;
}

/* A name next to `path` that doesn't exist yet: path + suffix + digit. */
static int sibling_name(const char *path, const char *suffix, char *out, size_t size)
{
    for (int i = 0; i < 100; i++) {
        size_t n = snprintf(out, size, "%s.%s%d", path, suffix, i);
        if (n >= size)
            return -ENAMETOOLONG;
        if (!exists(out))
            return 0;
    }
    return -EEXIST;
}

int doc_save(struct document *doc, const char *path, char *detail, size_t detail_size)
{
    detail[0] = '\0';
    const char *name = path_base_name(path);
    int err = path[0] == '\0' || name[0] == '\0' ? -EINVAL : 0;
    struct file_info info;
    bool replacing = false;
    if (err == 0) {
        int r = file_stat(path, &info);
        if (r == 0) {
            replacing = true;
            if (info.type == FILE_TYPE_DIR)
                err = -EISDIR;
            else if (info.attributes & FILE_ATTR_READ_ONLY)
                err = -EPERM;
        } else if (r != -ENOENT) {
            err = r;
        }
    }

    /* 1. The new text into a new file. */
    char temp[FILE_PATH_MAX], backup[FILE_PATH_MAX];
    int handle = -1;
    if (err == 0)
        err = sibling_name(path, "notepad-tmp", temp, sizeof temp);
    if (err == 0) {
        /* EXCLUSIVE: never write into a file that appeared meanwhile. */
        handle = file_open(temp, FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE);
        if (handle < 0)
            err = handle;
    }
    if (err < 0) {
        snprintf(detail, detail_size, "Notepad can't save %s. %s", name, np_error_text(err));
        return err;
    }
    err = doc_write_contents(doc, handle);
    if (err == 0 && np_save_fail_step == 1)
        err = -ENOSPC;                  /* self-test: "the disk is full" */
    int close_err = handle_close(handle);
    if (err == 0 && close_err < 0)
        err = close_err;
    /* The new text must be on the disk before it takes the old one's
     * place: a crash after the rename must not leave an empty file. */
    if (err == 0)
        err = fs_sync_path(temp);
    if (err < 0) {
        file_delete(temp);
        snprintf(detail, detail_size, "Notepad can't save %s. %s The file was not changed.",
                 name, np_error_text(err));
        return err;
    }

    /* The same permissions as the file it replaces (best effort: the
     * text is saved either way). */
    if (replacing && info.mode != 0)
        file_chmod(temp, info.mode & FILE_MODE_BITS);

    if (replacing) {
        /* 2. The old file aside... */
        err = sibling_name(path, "notepad-old", backup, sizeof backup);
        if (err == 0)
            err = np_save_fail_step == 2 ? -EIO : file_rename(path, backup);
        if (err < 0) {
            file_delete(temp);
            snprintf(detail, detail_size, "Notepad can't save %s. %s The file was not changed.",
                     name, np_error_text(err));
            return err;
        }
        /* 3. ...the new one in its place... */
        err = np_save_fail_step == 3 ? -EIO : file_rename(temp, path);
        if (err < 0) {
            int restored = file_rename(backup, path);
            file_delete(temp);
            if (restored == 0)
                snprintf(detail, detail_size,
                         "Notepad can't save %s. %s The file was not changed.", name,
                         np_error_text(err));
            else
                snprintf(detail, detail_size,
                         "Notepad can't save %s. %s The old version is safe in %s.", name,
                         np_error_text(err), backup);
            return err;
        }
    } else {
        err = np_save_fail_step == 3 ? -EIO : file_rename(temp, path);
        if (err < 0) {
            file_delete(temp);
            snprintf(detail, detail_size, "Notepad can't save %s. %s", name, np_error_text(err));
            return err;
        }
    }

    /* Push it all to the disk now: "Saved" should mean saved - and before
     * the old file's space is given back (FAT frees a deleted file's
     * clusters in a sector written before the directory's: deleted in the
     * same write-back as the renames, a power cut could leave the name
     * over freed clusters). */
    err = fs_sync_path(path);
    if (err < 0) {
        snprintf(detail, detail_size, "%s was written, but the disk reported an error while "
                 "storing it. %s", name, np_error_text(err));
        return err;
    }
    /* 4. ...and the old one gone. If it can't be deleted, the save still
     * succeeded; a leftover backup is untidy, not harmful. */
    if (replacing)
        file_delete(backup);
    if (path != doc->path)
        strlcpy(doc->path, path, sizeof doc->path);
    doc_mark_saved(doc);
    doc->file_read_only = false;
    doc_disk_refresh(doc);
    return 0;
}
