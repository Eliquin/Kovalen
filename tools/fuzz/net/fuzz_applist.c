/*
 * fuzz_applist.c - the list of installed apps (tools/fuzz/net).
 *
 * The list (Kovalen/System/installed-apps in the security store) decides
 * which installed apps may run: src/security/apps_list.c reads it at
 * every attach of the persistent partition. Only the kernel writes it,
 * but the partition is a plain ext4 volume anyone can edit offline, so
 * the parser must refuse anything that is not exactly the format - and
 * never read or write out of bounds.
 *
 * Input: the text of a list. Checked:
 *   - apps_list_parse never takes more than APPS_MAX entries, and every
 *     entry it takes has a good name, gen and program (the same rules as
 *     on install), and no two have the same name;
 *   - apps_list_format of what it took fits in apps_list_size(count),
 *     parses back to the same entries, and formats again to the same
 *     bytes (what the kernel writes it can read, unchanged); too small a
 *     buffer gives 0, never an overflow;
 *   - the name rules on each line of the input: never a path ('/', "..",
 *     a leading '.').
 */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "fuzz_net.h"
#include "security/apps.h"

const char *fuzz_target_name = "applist";

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "applist: broken promise: %s\n", #c); abort(); } } while (0)

static bool same(const struct app_entry *a, const struct app_entry *b)
{
    return strcmp(a->name, b->name) == 0 && strcmp(a->gen, b->gen) == 0 &&
           strcmp(a->program, b->program) == 0 && memcmp(a->hash, b->hash, 64) == 0;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static struct app_entry entries[APPS_MAX], again[APPS_MAX];
    size_t count = 99999;
    /* An exact-size copy: ASan sees any read past the end. */
    char *text = malloc(size ? size : 1);
    if (text == NULL)
        abort();
    memcpy(text, data, size);
    if (apps_list_parse(text, size, entries, &count) == 0) {
        CHECK(count <= APPS_MAX);
        for (size_t i = 0; i < count; i++) {
            CHECK(apps_name_ok(entries[i].name));
            CHECK(apps_gen_ok(entries[i].gen));
            CHECK(apps_program_ok(entries[i].program));
            CHECK(strchr(entries[i].name, '/') == NULL);
            /* Never a path step "." or "..": no part of the program's
             * path starts with a dot ("bin/paint..lf" is only a name). */
            CHECK(strstr(entries[i].program, "/.") == NULL);
            CHECK(entries[i].program[0] != '/' && entries[i].program[0] != '.');
            for (size_t k = 0; k < i; k++)
                CHECK(strcmp(entries[k].name, entries[i].name) != 0);
        }
        size_t room = apps_list_size(count);
        char *out = malloc(room), *out2 = malloc(room);
        if (out == NULL || out2 == NULL)
            abort();
        size_t n = apps_list_format(out, room, entries, count);
        CHECK(n > 0 && n < room);
        /* K500: what it writes is complete; no shorter prefix is. */
        CHECK(apps_list_complete(out, n));
        for (size_t cut = 0; cut < n; cut++)
            CHECK(!apps_list_complete(out, cut));
        size_t count2 = 0;
        CHECK(apps_list_parse(out, n, again, &count2) == 0);
        CHECK(count2 == count);
        for (size_t i = 0; i < count; i++)
            CHECK(same(&entries[i], &again[i]));
        size_t n2 = apps_list_format(out2, room, again, count2);
        CHECK(n2 == n && memcmp(out, out2, n) == 0);
        CHECK(apps_list_format(out2, n, entries, count) == 0);
        free(out);
        free(out2);
    }

    /* Each line as a name, a gen, a program and a part of a path. */
    for (size_t i = 0; i < size;) {
        size_t end = i;
        while (end < size && text[end] != '\n')
            end++;
        size_t length = end - i;
        char *line = malloc(length + 1);
        if (line == NULL)
            abort();
        memcpy(line, text + i, length);
        line[length] = '\0';
        if (apps_name_ok(line))
            CHECK(strchr(line, '/') == NULL && line[0] != '.' && strlen(line) <= APPS_NAME_MAX);
        if (apps_program_ok(line))
            CHECK(line[0] != '/' && line[0] != '.' && strstr(line, "//") == NULL &&
                  strstr(line, "/.") == NULL && strlen(line) <= APPS_PROGRAM_MAX);
        if (apps_part_ok(line, length))
            CHECK(memchr(line, '/', length) == NULL && strcmp(line, ".") != 0 &&
                  strcmp(line, "..") != 0);
        (void)apps_gen_ok(line);
        free(line);
        i = end + 1;
    }
    free(text);
    return 0;
}
