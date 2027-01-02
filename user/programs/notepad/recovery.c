/*
 * recovery.c - the recovery file: unsaved text kept safe from crashes.
 *
 * While the document has changes that are not saved, main.c writes it
 * every so often (when the user pauses) to a file of its own in
 * RECOVERY_DIR, named after this Notepad's process id and the moment it
 * started:
 *
 *     /config/notepad-recovery/notepad-42-81234567.recovery
 *
 * (The process id alone is not enough: after a restart a new Notepad can
 * get the id the crashed one had, and must not take its file over.)
 *
 * Saving, or closing the document in any orderly way (including "Don't
 * save"), deletes it. So a recovery file whose Notepad is not running any
 * more means that Notepad ended without being asked to - it crashed, or
 * the machine went off - and the next Notepad to start offers it back.
 *
 * THE FORMAT is a few header lines, an empty line, then the text exactly
 * as the editor holds it (lines ending in '\n'; the file's own line
 * ending, byte order mark and encoding - enum text_encoding, K559 - are
 * in the header; a file from before K559 has no encoding line, and its
 * bom line says UTF-8 with or without the mark):
 *
 *     KOVALEN-NOTEPAD-RECOVERY 2
 *     path=/disk/notes.txt
 *     disk=5120 1765123000 250000000
 *     eol=1
 *     bom=0
 *     encoding=0
 *     saved=1765123456
 *     length=12345
 *
 *     ...the text...
 *
 * `length` is checked when reading: a file cut short (the crash came
 * while it was being written) is not offered as if it were complete.
 *
 * Version 2 (audit 18): the path is escaped ("\\" for a backslash, "\n"
 * for a line break - a file name may hold one, and it split version 1's
 * header, so the text was lost as garbage), and `disk` is the original
 * file as Notepad knew it when the text was kept: its size and modified
 * time to the nanosecond, or "none" (untitled, or no version of the file
 * was Notepad's). Restored text takes that as what it knows of the disk,
 * so a file another program changed since is noticed - and a save asks
 * before it replaces it (M3). Version 1 files are still read (the path
 * raw, no disk line: any file at the path then counts as changed).
 *
 * The recovery file is private (0600), made with FILE_EXCLUSIVE and
 * FILE_NOFOLLOW (L4): unsaved text can be anything, and a link planted at
 * its name is never followed.
 *
 * WRITING never destroys the previous recovery file before the new one
 * is complete: the text goes to "<name>.new", is synced, and only then
 * replaces the old one. If the machine stops between the two steps, the
 * ".new" file is complete (its length checks) and is found instead.
 *
 * Writing a big document takes a while, so it is a JOB done a slice at a
 * time between events (recovery_job_step); an edit in the middle simply
 * cancels it, and it starts again at the next pause.
 */
#include "notepad.h"

#define MAGIC        "KOVALEN-NOTEPAD-RECOVERY 2\n"
#define MAGIC_V1     "KOVALEN-NOTEPAD-RECOVERY 1\n"
#define HEADER_MAX   (2 * FILE_PATH_MAX + 256)   /* the path escaped, at most doubled */

const char *recovery_dir = RECOVERY_DIR;

void recovery_own_path(char *out, size_t size)
{
    static uint64_t started;
    if (started == 0)
        started = uptime_ns() / 1000 + 1;  /* the same name for the whole run */
    snprintf(out, size, "%s/notepad-%ld-%lu.recovery", recovery_dir, (long)getpid(),
             (unsigned long)started);
}

/* ------------------------------------------------------------- writing -- */

static int write_all(int handle, const char *data, size_t length)
{
    while (length > 0) {
        long n = file_write(handle, data, length);
        if (n < 0)
            return (int)n;
        if (n == 0)
            return -EIO;
        data += n;
        length -= (size_t)n;
    }
    return 0;
}

/* A path for the header's one line: '\\' -> "\\\\", '\n' -> "\\n" (out has
 * room for twice the path). */
static void recovery_escape(const char *path, char *out, size_t size)
{
    size_t o = 0;
    for (const char *p = path; *p != '\0' && o + 3 <= size; p++) {
        if (*p == '\\' || *p == '\n') {
            out[o++] = '\\';
            out[o++] = *p == '\n' ? 'n' : '\\';
        } else {
            out[o++] = *p;
        }
    }
    out[o < size ? o : size - 1] = '\0';
}

/* The other way; false for an escape that isn't one, or a path too long. */
static bool unescape(const char *in, char *out, size_t size)
{
    size_t o = 0;
    for (const char *p = in; *p != '\0'; p++) {
        char c = *p;
        if (c == '\\') {
            p++;
            if (*p == 'n')
                c = '\n';
            else if (*p == '\\')
                c = '\\';
            else
                return false;
        }
        if (o + 1 >= size)
            return false;
        out[o++] = c;
    }
    out[o] = '\0';
    return true;
}

/* Make the folder (and /config, if it isn't there yet). */
static int make_folder(void)
{
    struct file_info info;
    if (file_stat(recovery_dir, &info) == 0)
        return info.type == FILE_TYPE_DIR ? 0 : -ENOTDIR;
    int err = dir_create(recovery_dir);
    return err == -EEXIST ? 0 : err;
}

int recovery_job_start(struct recovery_job *job, const struct document *doc, const char *file)
{
    memset(job, 0, sizeof *job);
    job->handle = -1;
    int err = make_folder();
    if (err < 0)
        return err;
    strlcpy(job->file, file, sizeof job->file);
    if ((size_t)snprintf(job->temp, sizeof job->temp, "%s.new", file) >= sizeof job->temp)
        return -ENAMETOOLONG;
    file_delete(job->temp);             /* an old, unfinished one (or a link) */
    job->handle = file_open(job->temp, FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE |
                                       FILE_NOFOLLOW | FILE_PRIVATE);
    if (job->handle < 0) {
        err = job->handle;
        job->handle = -1;
        return err;
    }
    int64_t now = 0;
    unix_time(&now);
    char path[2 * FILE_PATH_MAX], disk[80];
    recovery_escape(doc->path, path, sizeof path);
    if (doc->disk.known && !doc->disk.gone && doc->path[0] != '\0')
        snprintf(disk, sizeof disk, "%lu %ld %u", (unsigned long)doc->disk.size,
                 (long)doc->disk.modified, (unsigned)doc->disk.modified_ns);
    else
        strlcpy(disk, "none", sizeof disk);
    char header[HEADER_MAX];
    int n = snprintf(header, sizeof header, MAGIC "path=%s\ndisk=%s\neol=%d\nbom=%d\n"
                     "encoding=%d\nsaved=%ld\nlength=%lu\n\n", path, disk, (int)doc->eol,
                     doc->encoding == ENC_UTF8_BOM ||
                         ((doc->encoding == ENC_UTF16LE || doc->encoding == ENC_UTF16BE) &&
                          !doc->no_bom) ? 1 : 0, (int)doc->encoding, (long)now,
                     (unsigned long)doc_length(doc));
    err = n > 0 && (size_t)n < sizeof header ? write_all(job->handle, header, (size_t)n)
                                             : -ENAMETOOLONG;
    if (err < 0) {
        recovery_job_cancel(job);
        return err;
    }
    job->generation = doc->generation;
    job->length = doc_length(doc);
    job->active = true;
    return 0;
}

void recovery_job_cancel(struct recovery_job *job)
{
    if (job->handle >= 0)
        handle_close(job->handle);
    if (job->temp[0] != '\0')
        file_delete(job->temp);
    job->handle = -1;
    job->active = false;
}

int recovery_job_step(struct recovery_job *job, const struct document *doc, size_t budget)
{
    if (!job->active)
        return -EINVAL;
    if (doc->generation != job->generation) {
        recovery_job_cancel(job);       /* the text changed: start over later */
        return -EAGAIN;
    }
    int err = 0;
    size_t done = 0;
    while (err == 0 && job->written < job->length && done < budget) {
        size_t n;
        const char *p = tb_chunk(&doc->text, job->written, &n);
        if (n == 0)
            break;
        if (n > budget - done)
            n = budget - done;
        if (n > 1024 * 1024)
            n = 1024 * 1024;
        err = write_all(job->handle, p, n);
        job->written += n;
        done += n;
    }
    if (err == 0 && job->written < job->length)
        return 0;                       /* more next time */
    if (err == 0)
        err = file_sync(job->handle);
    int closed = handle_close(job->handle);
    if (err == 0)
        err = closed;
    job->handle = -1;
    /* The new one is complete and on the disk: now it takes the old
     * one's place, in one step a power cut can't leave half done. */
    if (err == 0)
        err = file_replace(job->temp, job->file);
    if (err < 0) {
        file_delete(job->temp);
        job->active = false;
        return err;
    }
    job->active = false;
    return 1;
}

int recovery_write(const struct document *doc, const char *file)
{
    struct recovery_job job;
    int err = recovery_job_start(&job, doc, file);
    while (err == 0)
        err = recovery_job_step(&job, doc, SIZE_MAX);
    return err == 1 ? 0 : err;
}

void recovery_delete(const char *file)
{
    char temp[FILE_PATH_MAX + 8];
    snprintf(temp, sizeof temp, "%s.new", file);
    file_delete(file);
    file_delete(temp);
}

/* ------------------------------------------------------------- reading -- */

/* Parse a header line "key=value\n" starting at *p; false if it isn't. */
static bool header_value(const char **p, const char *end, const char *key, char *out,
                         size_t size)
{
    size_t k = strlen(key);
    if ((size_t)(end - *p) <= k || memcmp(*p, key, k) != 0 || (*p)[k] != '=')
        return false;
    const char *v = *p + k + 1;
    const char *nl = np_find_byte(v, (size_t)(end - v), '\n');
    if (nl == NULL || (size_t)(nl - v) >= size)
        return false;
    memcpy(out, v, (size_t)(nl - v));
    out[nl - v] = '\0';
    *p = nl + 1;
    return true;
}

static int64_t parse_number(const char *s, bool *ok)
{
    int64_t v = 0;
    *ok = *s != '\0';
    for (; *s != '\0'; s++) {
        if (*s < '0' || *s > '9' || v > INT64_MAX / 10 - 10) {
            *ok = false;
            return 0;
        }
        v = v * 10 + (*s - '0');
    }
    return v;
}

/* A signed number ("-12"), for a time before 1970. */
static int64_t parse_signed(const char *s, bool *ok)
{
    if (*s == '-') {
        int64_t v = parse_number(s + 1, ok);
        return -v;
    }
    return parse_number(s, ok);
}

/* "none", or "SIZE MODIFIED NS": the original file as Notepad knew it. */
static bool parse_disk(char *value, struct recovery_info *out)
{
    out->disk_known = false;
    if (strcmp(value, "none") == 0)
        return true;
    char *second = strchr(value, ' ');
    char *third = second != NULL ? strchr(second + 1, ' ') : NULL;
    if (second == NULL || third == NULL)
        return false;
    *second = '\0';
    *third = '\0';
    bool ok1, ok2, ok3;
    int64_t size = parse_number(value, &ok1);
    int64_t modified = parse_signed(second + 1, &ok2);
    int64_t ns = parse_number(third + 1, &ok3);
    if (!ok1 || !ok2 || !ok3 || ns >= 1000000000)
        return false;
    out->disk_known = true;
    out->disk_size = (uint64_t)size;
    out->disk_modified = modified;
    out->disk_modified_ns = (uint32_t)ns;
    return true;
}

/* Read and check a recovery file's header (version 2, or 1). On success
 * *text_offset is where the text starts, and eol / bom are filled. */
static int read_header(int handle, struct recovery_info *out, size_t *text_offset,
                       enum line_ending *eol, enum text_encoding *encoding, bool *no_bom)
{
    char header[HEADER_MAX];
    long n = file_read(handle, header, sizeof header);
    if (n < 0)
        return (int)n;
    const char *p = header, *end = header + n;
    size_t magic = sizeof MAGIC - 1;
    _Static_assert(sizeof MAGIC == sizeof MAGIC_V1, "the versions' first lines are as long");
    bool v2 = (size_t)n >= magic && memcmp(header, MAGIC, magic) == 0;
    if (!v2 && ((size_t)n < magic || memcmp(header, MAGIC_V1, magic) != 0))
        return -EINVAL;
    p += magic;
    char value[2 * FILE_PATH_MAX], number[80];
    bool ok1, ok2, ok3, ok4;
    if (!header_value(&p, end, "path", value, sizeof value))
        return -EINVAL;
    if (v2) {
        if (!unescape(value, out->path, sizeof out->path))
            return -EINVAL;
        if (!header_value(&p, end, "disk", number, sizeof number) || !parse_disk(number, out))
            return -EINVAL;
        out->disk_line = true;
    } else {
        if (strlen(value) >= sizeof out->path)
            return -EINVAL;
        strlcpy(out->path, value, sizeof out->path);
        out->disk_known = false;
        out->disk_line = false;         /* version 1 didn't say */
    }
    if (!header_value(&p, end, "eol", number, sizeof number))
        return -EINVAL;
    int64_t e = parse_number(number, &ok1);
    if (!header_value(&p, end, "bom", number, sizeof number))
        return -EINVAL;
    int64_t b = parse_number(number, &ok2);
    int64_t enc = b == 1 ? ENC_UTF8_BOM : ENC_UTF8;
    if (header_value(&p, end, "encoding", number, sizeof number)) {
        bool ok;
        enc = parse_number(number, &ok);
        if (!ok || enc < 0 || enc >= ENC_COUNT)
            return -EINVAL;
    }
    if (!header_value(&p, end, "saved", number, sizeof number))
        return -EINVAL;
    out->saved = parse_number(number, &ok3);
    if (!header_value(&p, end, "length", number, sizeof number))
        return -EINVAL;
    out->length = (uint64_t)parse_number(number, &ok4);
    if (!ok1 || !ok2 || !ok3 || !ok4 || e < 0 || e > EOL_MIXED || b < 0 || b > 1 ||
        p >= end || *p != '\n' || out->length > DOC_MAX_BYTES)
        return -EINVAL;
    *text_offset = (size_t)(p + 1 - header);
    *eol = (enum line_ending)e;
    *encoding = (enum text_encoding)enc;
    /* For UTF-16 the bom line says whether the file had its mark. */
    *no_bom = (enc == ENC_UTF16LE || enc == ENC_UTF16BE) && b == 0;
    return 0;
}

int recovery_read_info(const char *file, struct recovery_info *out)
{
    memset(out, 0, sizeof *out);
    struct file_info info;
    int err = file_stat(file, &info);
    if (err < 0)
        return err;
    int handle = file_open(file, FILE_READ);
    if (handle < 0)
        return handle;
    size_t offset;
    enum line_ending eol;
    enum text_encoding encoding;
    bool no_bom;
    err = read_header(handle, out, &offset, &eol, &encoding, &no_bom);
    handle_close(handle);
    if (err < 0)
        return err;
    if (info.size != offset + out->length)
        return -EIO;                    /* cut short: not complete */
    strlcpy(out->file, file, sizeof out->file);
    return 0;
}

int recovery_load(struct document *doc, const char *file, char *detail, size_t detail_size)
{
    detail[0] = '\0';
    struct recovery_info info;
    int err = recovery_read_info(file, &info);
    int handle = -1;
    size_t offset = 0;
    enum line_ending eol = EOL_LF;
    enum text_encoding encoding = ENC_UTF8;
    bool no_bom = false;
    if (err == 0) {
        handle = file_open(file, FILE_READ);
        if (handle < 0)
            err = handle;
    }
    if (err == 0)
        err = read_header(handle, &info, &offset, &eol, &encoding, &no_bom);
    char *data = NULL;
    size_t length = (size_t)info.length, capacity = length + length / 8 + 4096;
    if (err == 0 && file_seek(handle, (int64_t)offset, SEEK_SET) < 0)
        err = -EIO;
    if (err == 0) {
        data = np_malloc(capacity);
        if (data == NULL)
            err = -ENOMEM;
    }
    size_t got = 0;
    while (err == 0 && got < length) {
        long n = file_read(handle, data + got, length - got);
        if (n < 0)
            err = (int)n;
        else if (n == 0)
            err = -EIO;
        else
            got += (size_t)n;
    }
    if (handle >= 0)
        handle_close(handle);
    struct text_buffer text;
    tb_init(&text);
    if (err == 0)
        err = tb_adopt(&text, data, length, capacity, SIZE_MAX);
    if (err < 0) {
        free(data);
        snprintf(detail, detail_size, "The recovered text can't be opened. %s",
                 np_error_text(err));
        return err;
    }
    doc_replace_text(doc, &text);
    strlcpy(doc->path, info.path, sizeof doc->path);
    doc->eol = eol;
    doc->encoding = encoding;
    doc->no_bom = no_bom;
    doc->invalid_utf8 = 0;
    /* It is not what is on the disk: modified until saved. What Notepad
     * knew of the disk is the header's, not the file there now (audit 18
     * M3): a file changed since the crash is noticed, and Save asks
     * before it replaces it. No version known (or a version 1 file):
     * whatever is at the path counts as another program's. */
    doc->save_point_lost = true;
    memset(&doc->disk, 0, sizeof doc->disk);
    if (info.disk_known && doc->path[0] != '\0') {
        doc->disk.known = true;
        doc->disk.size = info.disk_size;
        doc->disk.modified = info.disk_modified;
        doc->disk.modified_ns = info.disk_modified_ns;
    } else {
        doc_disk_gone(doc);
    }
    return 0;
}

/* --------------------------------------------------------------- finding -- */

/* Is process `pid` a Notepad that is still running? (Our own file
 * never gets here: main.c starts looking before it writes one, and
 * recovery_find skips it by name.) */
static bool notepad_running(int64_t pid)
{
    struct process_details details;
    if (process_details(pid, &details) < 0)
        return false;
    const char *name = path_base_name(details.path);
    return strcmp(name, "notepad") == 0;
}

/* "notepad-<pid>-<start>.recovery" (or "notepad-<pid>.recovery", as
 * older versions named it), maybe + ".new": its pid, or -1. */
static int64_t recovery_pid(const char *name, bool *is_new)
{
    const char *prefix = "notepad-", *suffix = ".recovery";
    size_t lp = strlen(prefix), ls = strlen(suffix), n = strlen(name);
    *is_new = n > 4 && strcmp(name + n - 4, ".new") == 0;
    if (*is_new)
        n -= 4;
    if (n <= lp + ls || memcmp(name, prefix, lp) != 0 || memcmp(name + n - ls, suffix, ls) != 0)
        return -1;
    int64_t pid = 0;
    bool dash = false;
    for (size_t i = lp; i < n - ls; i++) {
        if (name[i] == '-' && !dash && i > lp && i + 1 < n - ls) {
            dash = true;
            continue;
        }
        if (name[i] < '0' || name[i] > '9')
            return -1;
        if (!dash) {
            if (pid > INT64_MAX / 10 - 10)
                return -1;
            pid = pid * 10 + (name[i] - '0');
        }
    }
    return pid;
}

size_t recovery_find(struct recovery_info *out, size_t max)
{
    int dir = file_open(recovery_dir, FILE_READ | FILE_DIRECTORY);
    if (dir < 0)
        return 0;
    size_t count = 0;
    struct file_entry entry;
    char own[FILE_PATH_MAX];
    recovery_own_path(own, sizeof own);
    while (count < max && dir_read(dir, &entry) > 0) {
        bool is_new;
        int64_t pid = recovery_pid(entry.name, &is_new);
        if (pid < 0 || entry.type == FILE_TYPE_DIR)
            continue;
        char file[FILE_PATH_MAX];
        if ((size_t)snprintf(file, sizeof file, "%s/%s", recovery_dir, entry.name) >= sizeof file)
            continue;
        if (strncmp(file, own, strlen(own)) == 0 || notepad_running(pid))
            continue;                   /* ours, or another Notepad's that runs */
        if (is_new) {
            /* Only when the finished one is missing (the machine stopped
             * between "written" and "renamed"). */
            char finished[FILE_PATH_MAX];
            strlcpy(finished, file, sizeof finished);
            finished[strlen(finished) - 4] = '\0';
            struct file_info info;
            if (file_stat(finished, &info) == 0)
                continue;
        }
        if (recovery_read_info(file, &out[count]) == 0)
            count++;
    }
    handle_close(dir);
    /* Oldest first (a few entries: insertion sort). */
    for (size_t i = 1; i < count; i++)
        for (size_t j = i; j > 0 && out[j].saved < out[j - 1].saved; j--) {
            struct recovery_info t = out[j];
            out[j] = out[j - 1];
            out[j - 1] = t;
        }
    return count;
}
