/*
 * clipboard.c - the easy clipboard functions (clipboard.h) on top of the
 * four system calls (kovalen.h: clipboard_set_raw, clipboard_get_raw,
 * clipboard_info, clipboard_clear_raw).
 *
 * READING SAFELY
 * Between asking how big the clip is and copying it, another program may
 * copy something new. The kernel returns the full size with every read,
 * and the sequence number it came from, so a read is: guess a size, read;
 * if the clip was bigger, grow the buffer and read again. A few rounds
 * at most - each retry means somebody copied something in between.
 */
#include "clipboard.h"

#define READ_ROUNDS   8         /* changes in a row while reading: give up */

/*
 * Read format `format` into memory from malloc(), NUL-terminated.
 * 0 and *data, *size, *sequence; or -ENOENT, -ENOMEM, -EAGAIN (it kept
 * changing).
 */
static int read_format(uint32_t format, char **data, size_t *size, uint64_t *sequence)
{
    struct clipboard_info info;
    if (clipboard_info(&info) < 0)
        return -EIO;
    size_t capacity = (size_t)info.size[format];
    for (int round = 0; round < READ_ROUNDS; round++) {
        char *buffer = malloc(capacity + 1);
        if (buffer == NULL)
            return -ENOMEM;
        uint64_t seq = 0;
        long n = clipboard_get_raw(format, buffer, capacity, &seq);
        if (n < 0) {
            free(buffer);
            return (int)n;
        }
        if ((size_t)n <= capacity) {
            buffer[n] = '\0';
            *data = buffer;
            *size = (size_t)n;
            if (sequence != NULL)
                *sequence = seq;
            return 0;
        }
        free(buffer);                       /* it grew meanwhile: again */
        capacity = (size_t)n;
    }
    return -EAGAIN;
}

int clipboard_put_text(const char *text, size_t length)
{
    struct clipboard_item item = { CLIPBOARD_TEXT, 0, (uint64_t)(uintptr_t)text, length };
    long r = clipboard_set_raw(&item, 1, 0);
    return r < 0 ? (int)r : 0;
}

char *clipboard_get_text(size_t *length, int *error)
{
    char *data = NULL;
    size_t size = 0;
    int err = read_format(CLIPBOARD_TEXT, &data, &size, NULL);
    if (error != NULL)
        *error = err;
    if (err < 0)
        return NULL;
    if (length != NULL)
        *length = size;
    return data;
}

int clipboard_put_files(const char *const *paths, size_t count, bool cut, uint64_t *sequence)
{
    if (count == 0)
        return -EINVAL;
    size_t total = 0;
    for (size_t i = 0; i < count; i++) {
        size_t n = strlen(paths[i]);
        if (n == 0 || paths[i][0] != '/' || n >= FILE_PATH_MAX || memchr(paths[i], '\n', n))
            return -EINVAL;
        total += n + 1;
        if (total > CLIPBOARD_ITEM_LIMIT + 1)
            return -EFBIG;
    }
    char *list = malloc(total);
    if (list == NULL)
        return -ENOMEM;
    size_t at = 0;
    for (size_t i = 0; i < count; i++) {
        size_t n = strlen(paths[i]);
        memcpy(list + at, paths[i], n);
        at += n;
        list[at++] = '\n';
    }
    size_t size = total - 1;                /* no '\n' after the last */
    /* The same bytes in both formats: files for Files, text for Notepad. */
    struct clipboard_item items[2] = {
        { CLIPBOARD_FILES, 0, (uint64_t)(uintptr_t)list, size },
        { CLIPBOARD_TEXT,  0, (uint64_t)(uintptr_t)list, size },
    };
    long r = clipboard_set_raw(items, 2, cut ? CLIPBOARD_CUT : 0);
    free(list);
    if (r < 0)
        return (int)r;
    if (sequence != NULL)
        *sequence = (uint64_t)r;
    return 0;
}

int clipboard_get_files(struct clipboard_files *out)
{
    memset(out, 0, sizeof *out);
    char *data;
    size_t size;
    uint64_t sequence;
    int err = read_format(CLIPBOARD_FILES, &data, &size, &sequence);
    if (err < 0)
        return err;
    /* The flags must belong to the same clip: check the sequence. If it
     * changed in between, the files we have may have been a Cut while the
     * flags now say Copy (or the reverse) - read again. */
    struct clipboard_info info;
    memset(&info, 0, sizeof info);
    for (int round = 0; round < READ_ROUNDS; round++) {
        if (clipboard_info(&info) < 0) {
            free(data);                 /* no flags to trust (audit 14 L19) */
            return -EIO;
        }
        if (info.sequence == sequence)
            break;
        free(data);
        err = read_format(CLIPBOARD_FILES, &data, &size, &sequence);
        if (err < 0)
            return err;
    }
    if (info.sequence != sequence) {
        free(data);
        return -EAGAIN;
    }
    /* Any program can put a FILES clip: check it as clipboard_put_files
     * checks what it puts - each entry an absolute path shorter than
     * FILE_PATH_MAX, no NUL inside, nothing empty (audit 14 L19). A clip
     * that isn't such a list is refused whole, never half used. */
    size_t count = 1, start = 0;
    for (size_t i = 0; i <= size; i++) {
        if (i < size && data[i] == '\0') {
            free(data);
            return -EINVAL;
        }
        if (i == size || data[i] == '\n') {
            size_t n = i - start;
            if (n == 0 || data[start] != '/' || n >= FILE_PATH_MAX) {
                free(data);
                return -EINVAL;
            }
            start = i + 1;
            if (i < size)
                count++;
        }
    }
    char **paths = malloc(count * sizeof *paths);
    if (paths == NULL) {
        free(data);
        return -ENOMEM;
    }
    size_t n = 0;
    paths[n++] = data;
    for (size_t i = 0; i < size; i++) {
        if (data[i] == '\n') {
            data[i] = '\0';
            paths[n++] = data + i + 1;
        }
    }
    out->paths = paths;
    out->count = n;
    out->cut = (info.flags & CLIPBOARD_CUT) != 0;
    out->sequence = sequence;
    out->storage_ = data;
    return 0;
}

void clipboard_files_free(struct clipboard_files *files)
{
    free(files->paths);
    free(files->storage_);
    memset(files, 0, sizeof *files);
}

int clipboard_put_image(const void *bmp, size_t size)
{
    struct clipboard_item item = { CLIPBOARD_IMAGE, 0, (uint64_t)(uintptr_t)bmp, size };
    long r = clipboard_set_raw(&item, 1, 0);
    return r < 0 ? (int)r : 0;
}

void *clipboard_get_image(size_t *size, int *error)
{
    char *data = NULL;
    size_t n = 0;
    int err = read_format(CLIPBOARD_IMAGE, &data, &n, NULL);
    if (error != NULL)
        *error = err;
    if (err < 0)
        return NULL;
    if (size != NULL)
        *size = n;
    return data;
}

bool clipboard_has(uint32_t format)
{
    struct clipboard_info info;
    return format >= 1 && format <= CLIPBOARD_FORMATS && clipboard_info(&info) == 0 &&
           (info.formats & (1u << format)) != 0;
}

uint64_t clipboard_sequence(void)
{
    struct clipboard_info info;
    return clipboard_info(&info) == 0 ? info.sequence : 0;
}

int clipboard_clear(uint64_t sequence)
{
    return clipboard_clear_raw(sequence);
}

int clipboard_put_text_private(const char *text, size_t length)
{
    struct clipboard_item item = { CLIPBOARD_TEXT, 0, (uint64_t)(uintptr_t)text, length };
    long r = clipboard_set_raw(&item, 1, CLIPBOARD_PRIVATE);
    return r < 0 ? (int)r : 0;
}

/* ------------------------------------------------------------ history -- */

int clipboard_history_config(struct clipboard_history_config *out)
{
    return (int)clipboard_history_raw(CLIPBOARD_HISTORY_CONFIG_GET, (uint64_t)(uintptr_t)out, 0);
}

int clipboard_history_configure(const struct clipboard_history_config *in)
{
    return (int)clipboard_history_raw(CLIPBOARD_HISTORY_CONFIG_SET, (uint64_t)(uintptr_t)in, 0);
}

long clipboard_history_list(struct clipboard_history_entry *out, size_t max)
{
    return clipboard_history_raw(CLIPBOARD_HISTORY_LIST, (uint64_t)(uintptr_t)out, max);
}

int64_t clipboard_history_restore(uint64_t id)
{
    return clipboard_history_raw(CLIPBOARD_HISTORY_RESTORE, id, 0);
}

int clipboard_history_pin(uint64_t id, bool on)
{
    return (int)clipboard_history_raw(CLIPBOARD_HISTORY_PIN, id, on ? 1 : 0);
}

int clipboard_history_delete(uint64_t id)
{
    return (int)clipboard_history_raw(CLIPBOARD_HISTORY_DELETE, id, 0);
}

long clipboard_history_clear(bool pinned_too)
{
    return clipboard_history_raw(CLIPBOARD_HISTORY_CLEAR, pinned_too ? 1 : 0, 0);
}
