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
 *     with '\n' only. If the file mixes both kinds, nothing is converted:
 *     the '\r's stay in the text, so the file is still saved exactly as it
 *     was (just shown with a mark at those line ends).
 *   - NUL bytes mean "this is not a text file" (a program, a picture...).
 *     It is opened READ-ONLY with a warning: typing into a binary file is
 *     almost always a mistake. Its bytes are kept exactly, so "Save as"
 *     still writes an identical copy.
 *   - Bytes that aren't valid UTF-8 (an old Latin-1 file, say) are shown
 *     as replacement characters, with a warning - but kept as they are.
 *
 * SAVING (doc_save)
 * Writing over the file directly would be a disaster if anything went
 * wrong half-way (disk full, a removed USB stick, a crash): the old text
 * would be gone and the new one incomplete. So:
 *
 *   1. the text goes into a NEW file next to the old one,
 *      "name.notepad-tmpN";
 *   2. the old file is renamed to "name.notepad-oldN";
 *   3. the new file is renamed to the real name;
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
    case EBUSY:         return "The file is in use by another program.";
    case ENOMEM:        return "There is not enough memory.";
    case EFBIG:         return "The file is too big: Notepad edits files up to 4 MB.";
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

int doc_load(struct document *doc, const char *path, char *detail, size_t detail_size)
{
    detail[0] = '\0';
    struct file_info info;
    int err = file_stat(path, &info);
    if (err == 0 && info.type == FILE_TYPE_DIR)
        err = -EISDIR;
    /* A CRLF file is up to twice as big as its text: allow the bytes,
     * check the text's size after converting. */
    size_t limit = 2 * (size_t)DOC_MAX_BYTES + 3;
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
    if (err == 0) {
        err = read_all(handle, info.size, limit, &data, &length, &capacity);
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

    /* One pass to learn about the bytes. */
    size_t nuls = 0, invalid = 0, crlf = 0, lone_lf = 0;
    for (size_t i = 0; i < length;) {
        uint8_t b = (uint8_t)data[i];
        if (b == '\n') {
            if (i > 0 && data[i - 1] == '\r')
                crlf++;
            else
                lone_lf++;
        } else if (b == 0) {
            nuls++;
        }
        if (b < 0x80) {
            i++;
            continue;
        }
        size_t size;
        if (utf8_decode(data + i, length - i, &size) == 0xFFFD && size == 1)
            invalid++;
        i += size;
    }
    enum line_ending eol = crlf > 0 && lone_lf == 0 ? EOL_CRLF : crlf > 0 ? EOL_MIXED : EOL_LF;
    if (eol == EOL_CRLF) {
        /* Squeeze out the '\r' of every "\r\n", in place. */
        size_t w = 0;
        for (size_t r = 0; r < length; r++) {
            if (data[r] == '\r' && r + 1 < length && data[r + 1] == '\n')
                continue;
            data[w++] = data[r];
        }
        length = w;
    }
    if (length > DOC_MAX_BYTES) {
        free(data);
        snprintf(detail, detail_size, "Notepad can't open %s. %s", path_base_name(path),
                 np_error_text(-EFBIG));
        return -EFBIG;
    }

    struct text_buffer text;
    tb_init(&text);
    err = tb_adopt(&text, data, length, capacity);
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
    doc->binary = nuls > 0;
    doc->read_only = nuls > 0;
    doc->invalid_utf8 = invalid;
    if (doc->binary)
        snprintf(detail, detail_size,
                 "%s does not look like a text file (it contains NUL bytes). It was opened "
                 "read-only, so it can't be damaged by accident; \"Save as\" still writes an "
                 "exact copy.", path_base_name(path));
    else if (invalid > 0)
        snprintf(detail, detail_size,
                 "%s contains %u byte%s that %s not valid UTF-8 text, shown as \xEF\xBF\xBD. "
                 "They are kept unchanged when saving.", path_base_name(path),
                 (unsigned)invalid, invalid == 1 ? "" : "s", invalid == 1 ? "is" : "are");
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
 * "\r\n" for each '\n' in a CRLF document. Converted through a fixed
 * staging block, so saving needs no memory however big the text is.
 */
static int write_contents(const struct document *doc, int handle)
{
    static char staging[64 * 1024];
    int err = 0;
    if (doc->bom)
        err = write_all(handle, "\xEF\xBB\xBF", 3);
    size_t pos = 0, length = doc_length(doc);
    while (err == 0 && pos < length) {
        size_t n;
        const char *p = tb_chunk(&doc->text, pos, &n);
        if (n == 0)
            break;
        if (doc->eol != EOL_CRLF) {
            if (n > sizeof staging)
                n = sizeof staging;     /* (not needed - just smaller writes) */
            err = write_all(handle, p, n);
        } else {
            /* Leave room for a '\r' + '\n' at the end of the block. */
            size_t used = 0, i = 0;
            while (i < n && used < sizeof staging - 1) {
                if (p[i] == '\n')
                    staging[used++] = '\r';
                staging[used++] = p[i++];
            }
            n = i;
            err = write_all(handle, staging, used);
        }
        pos += n;
        /* Self-test: "the disk filled up half-way". */
        if (err == 0 && np_save_fail_step == 1 && pos >= length / 2)
            err = -ENOSPC;
    }
    if (err == 0 && np_save_fail_step == 1)
        err = -ENOSPC;                  /* (an empty document) */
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
    err = write_contents(doc, handle);
    int close_err = handle_close(handle);
    if (err == 0 && close_err < 0)
        err = close_err;
    if (err < 0) {
        file_delete(temp);
        snprintf(detail, detail_size, "Notepad can't save %s. %s The file was not changed.",
                 name, np_error_text(err));
        return err;
    }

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
        /* 4. ...and the old one gone. If it can't be deleted, the save
         * still succeeded; a leftover backup is untidy, not harmful. */
        file_delete(backup);
    } else {
        err = np_save_fail_step == 3 ? -EIO : file_rename(temp, path);
        if (err < 0) {
            file_delete(temp);
            snprintf(detail, detail_size, "Notepad can't save %s. %s", name, np_error_text(err));
            return err;
        }
    }

    /* Push it all to the disk now: "Saved" should mean saved. */
    err = fs_sync_path(path);
    if (err < 0) {
        snprintf(detail, detail_size, "%s was written, but the disk reported an error while "
                 "storing it. %s", name, np_error_text(err));
        return err;
    }
    if (path != doc->path)
        strlcpy(doc->path, path, sizeof doc->path);
    doc_mark_saved(doc);
    return 0;
}
