/*
 * print.c - Search at the console: `search --print [--in DIR] [--sort
 * name|size|date|path] WORDS...` walks DIR (all of "/" by default) with
 * the window's own index, runs the same query (search.h lists the rules:
 * report 2026, *.jpg, ext:mp3;flac, path:music, file:, folder:, !tmp)
 * and prints every match: size, date and full path, then how many and
 * how long. Folders it may not open are counted, never fatal - each
 * account finds only what it may read.
 *
 * A name on a disk may hold any byte but '/': ESC, BEL, the C1 controls.
 * Printed raw it would be a terminal command (clear the screen, set the
 * window's title), so every path goes through safe_name (lib/safe_name.h),
 * as `ls` does (audit 17 L1).
 *
 * Exit code 0 (something found), 1 (nothing found), 2 (a wrong argument).
 */
#include "search.h"
#include "lib/safe_name.h"

size_t search_print_line(const char *size, const char *date, const char *path, char *out,
                         size_t out_size)
{
    static char shown[SAFE_NAME_SIZE(SEARCH_PATH_MAX)];
    safe_name(path, shown, sizeof shown);
    int n = snprintf(out, out_size, "%10s  %-16s  %s\n", size, date, shown);
    if (n < 0)
        return 0;
    return (size_t)n < out_size ? (size_t)n : out_size - 1;
}

static int usage(void)
{
    printf("usage: search --print [--in DIR] [--sort name|size|date|path] WORDS...\n");
    return 2;
}

int search_print(int argc, char **argv)
{
    const char *root = "/";
    enum column column = COL_PATH;
    bool descending = false;
    char text[QUERY_TEXT_MAX * 2];
    size_t used = 0;
    text[0] = '\0';
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--in") == 0 && i + 1 < argc) {
            root = argv[++i];
            continue;
        }
        if (strcmp(argv[i], "--sort") == 0 && i + 1 < argc) {
            const char *by = argv[++i];
            if (strcmp(by, "name") == 0)
                column = COL_NAME;
            else if (strcmp(by, "size") == 0)
                column = COL_SIZE, descending = true;
            else if (strcmp(by, "date") == 0)
                column = COL_DATE, descending = true;
            else if (strcmp(by, "path") == 0)
                column = COL_PATH;
            else
                return usage();
            continue;
        }
        if (argv[i][0] == '-' && argv[i][1] == '-')
            return usage();
        int n = snprintf(text + used, sizeof text - used, "%s%s", used ? " " : "", argv[i]);
        if (n < 0 || (size_t)n >= sizeof text - used) {
            printf("search: the search is too long\n");
            return 2;
        }
        used += (size_t)n;
    }
    if (root[0] != '/') {
        printf("search: --in needs a full path (/disk1/Photos)\n");
        return 2;
    }
    struct file_info info;
    if (file_stat(root, &info) < 0 || info.type != FILE_TYPE_DIR) {
        printf("search: %s is not a folder\n", root);
        return 2;
    }

    static struct index ix;
    index_init(&ix);
    index_options_default(&ix.options);         /* the built-in places left out */
    uint64_t start = uptime_ms();
    index_start(&ix, root);
    while (index_step(&ix, 1000))
        ;
    struct query q;
    query_parse(&q, text);
    uint32_t *found = NULL;
    size_t count = 0;
    if (!search_run(&ix, &q, column, descending, &found, &count)) {
        printf("search: out of memory\n");
        index_free(&ix);
        return 2;
    }
    uint64_t bytes = 0;
    size_t files = 0;
    for (size_t i = 0; i < count; i++) {
        const struct entry *e = &ix.entries[found[i]];
        char path[SEARCH_PATH_MAX], size[24], date[24];
        if (!index_path(&ix, found[i], path, sizeof path))
            strlcpy(path, "(path too long)", sizeof path);
        if (entry_is_dir(e)) {
            strlcpy(size, "<folder>", sizeof size);
        } else {
            search_format_size(e->size, size, sizeof size);
            bytes += e->size;
            files++;
        }
        search_format_date(e->modified, date, sizeof date);
        static char line[SAFE_NAME_SIZE(SEARCH_PATH_MAX) + 64];
        search_print_line(size, date, path, line, sizeof line);
        printf("%s", line);
    }
    char total[24];
    search_format_size(bytes, total, sizeof total);
    printf("%lu found (%lu file%s, %s) among %lu in %s, %lu ms",
           (unsigned long)count, (unsigned long)files, files == 1 ? "" : "s", total,
           (unsigned long)(ix.files + ix.folders), root,
           (unsigned long)(uptime_ms() - start));
    if (ix.unreadable > 0)
        printf("; %u folders could not be read", ix.unreadable);
    printf("\n");
    free(found);
    index_free(&ix);
    return count > 0 ? 0 : 1;
}
