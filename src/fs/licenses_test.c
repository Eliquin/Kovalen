/*
 * licenses_test.c - the stick carries the third-party licence notices
 * (PLAN.md K259): /res/licenses/INDEX.txt, made by tools/make_licenses.sh
 * and loaded as boot modules like every /res file, lists every part, and
 * each licence text it names in /res/licenses is there.
 *
 * The build machine checks the same index more closely (each text holds
 * its licence, tcc.kapp carries its notices): tests/host/licenses_check.py,
 * whose list of parts this one follows.
 */
#include "test/ktest.h"
#include "fs/vfs.h"
#include "proc/programs.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "mm/kheap.h"
#include "lib/kprintf.h"

#define INDEX_PATH  "/res/licenses/INDEX.txt"
#define TEXT_FOLDER "/res/licenses/"
#define INDEX_MAX   (64 * 1024)

/* Every part the stick carries (and TinyCC, whose text is in its app). */
static const char *const parts[] = {
    "Limine", "shim and MokManager", "ACPICA", "font8x8", "Inter", "JetBrains Mono",
    "miniz", "musl", "Lua", "zlib", "SQLite", "LibBF", "Mbed TLS",
    "Mozilla's root certificates", "FFmpeg", "dav1d", "TinyCC",
};

/* The value of the line "key: value" that follows `from` in the index
 * (up to the end of that line), or NULL. Keys start a line; the value
 * comes after the colon and its padding. */
static const char *field_after(const char *from, const char *key, size_t *length)
{
    size_t n = strlen(key);
    for (const char *line = from; *line != '\0';) {
        if (strncmp(line, key, n) == 0 && line[n] == ':') {
            const char *value = line + n + 1;
            while (*value == ' ')
                value++;
            const char *end = strchr(value, '\n');
            *length = end != NULL ? (size_t)(end - value) : strlen(value);
            return value;
        }
        const char *end = strchr(line, '\n');
        if (end == NULL)
            break;
        line = end + 1;
    }
    return NULL;
}

/* Does the index have an entry called `name`? (Its "name:" line.) */
static const char *entry_of(const char *index, const char *name)
{
    size_t length;
    for (const char *at = index; (at = field_after(at, "name", &length)) != NULL; at += length)
        if (length == strlen(name) && memcmp(at, name, length) == 0)
            return at;
    return NULL;
}

KTEST(licenses_index_lists_every_part)
{
    void *data = NULL;
    size_t size = 0;
    KCHECK_EQ(vfs_read_whole(INDEX_PATH, INDEX_MAX, &data, &size), 0);
    if (data == NULL)
        return;
    /* A C string to search (the file holds no NUL). */
    char *index = kmalloc(size + 1);
    KCHECK(index != NULL);
    if (index == NULL) {
        kfree(data);
        return;
    }
    memcpy(index, data, size);
    index[size] = '\0';
    kfree(data);
    KCHECK(strlen(index) == size);

    for (size_t i = 0; i < sizeof parts / sizeof parts[0]; i++) {
        const char *entry = entry_of(index, parts[i]);
        if (entry == NULL)
            kprintf("  %s is not in %s\n", parts[i], INDEX_PATH);
        KCHECK(entry != NULL);
    }
    /* The Wi-Fi firmware is on the stick only when it was fetched; when
     * it is, so is its licence. */
    if (boot_file_count("firmware") > 0)
        KCHECK(entry_of(index, "Intel Wi-Fi firmware") != NULL);

    /* Every entry: all its fields, in order, and its text where it says
     * (those in /res/licenses here and now; TinyCC's is in its app). */
    static const char *const fields[] = { "version", "licence", "used in", "source", "text" };
    size_t length, entries = 0;
    for (const char *at = index; (at = field_after(at, "name", &length)) != NULL; at += length) {
        entries++;
        const char *next_entry = strstr(at, "\nname:");
        for (size_t f = 0; f < sizeof fields / sizeof fields[0]; f++) {
            size_t n;
            const char *value = field_after(at, fields[f], &n);
            KCHECK(value != NULL && n > 0 && (next_entry == NULL || value < next_entry));
        }
        size_t n;
        const char *text = field_after(at, "text", &n);
        if (text == NULL || n <= sizeof TEXT_FOLDER - 1 ||
            strncmp(text, TEXT_FOLDER, sizeof TEXT_FOLDER - 1) != 0)
            continue;
        char path[FILE_PATH_MAX];
        KCHECK(n < sizeof path);
        if (n >= sizeof path)
            continue;
        memcpy(path, text, n);
        path[n] = '\0';
        struct file_info info;
        int err = vfs_stat(path, &info);
        if (err < 0)
            kprintf("  %s: %d\n", path, err);
        KCHECK_EQ(err, 0);
        KCHECK(err < 0 || (info.type == FILE_TYPE_FILE && info.size > 100));
    }
    KCHECK(entries >= sizeof parts / sizeof parts[0]);

    /* Read-only, like all of /res. */
    struct vfs_file *f;
    KCHECK_EQ(vfs_open(INDEX_PATH, FILE_WRITE, &f), -EROFS);
    kfree(index);
}
