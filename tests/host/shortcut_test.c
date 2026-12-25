/*
 * shortcut_test.c - host check of a shortcut file's text
 * (user/fileops/shortcut_text.c), built with the sanitizers: what is
 * read, what is refused (a shortcut can come from any USB stick or
 * download, so its bytes are hostile), what is written, and that writing
 * then reading gives the same target back. The kernel-side behaviour
 * (opening, the icons, Create shortcut) is checked by the Files and the
 * desktop self-tests.
 */
#include "fileops/shortcut_text.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures, checks;

#define CHECK(cond, ...) do {                                                   \
    checks++;                                                                   \
    if (!(cond)) {                                                              \
        failures++;                                                             \
        printf("CHECK FAILED %s:%d: ", __FILE__, __LINE__);                     \
        printf(__VA_ARGS__);                                                    \
        printf("\n");                                                           \
    }                                                                           \
} while (0)

static int parse(const char *text, struct shortcut *s)
{
    return shortcut_parse(text, strlen(text), s);
}

int main(void)
{
    struct shortcut s;

    /* The name. */
    CHECK(name_is_shortcut("Projects.kshortcut"), "a shortcut's name");
    CHECK(name_is_shortcut("A.KSHORTCUT"), "any case (FAT keeps capitals)");
    CHECK(!name_is_shortcut(".kshortcut"), "no name before the extension");
    CHECK(!name_is_shortcut("kshortcut"), "no dot");
    CHECK(!name_is_shortcut("Projects.kshortcut.txt"), "another extension");
    CHECK(!name_is_shortcut(""), "empty");
    char shown[64];
    shortcut_display_name("Projects.kshortcut", shown, sizeof shown);
    CHECK(strcmp(shown, "Projects") == 0, "shown without the extension: %s", shown);
    shortcut_display_name("notes.txt", shown, sizeof shown);
    CHECK(strcmp(shown, "notes.txt") == 0, "any other name as it is: %s", shown);
    shortcut_display_name("Holiday video.kshortcut", shown, 5);
    CHECK(strcmp(shown, "Holi") == 0, "cut to the room given: %s", shown);

    /* Renaming keeps a shortcut a shortcut. */
    char renamed[16];
    CHECK(shortcut_rename_name("Projects.kshortcut", "Work", renamed, sizeof renamed) == 0 &&
          strcmp(renamed, "Work.kshortcut") == 0, "the extension goes back on: %s", renamed);
    CHECK(shortcut_rename_name("Projects.kshortcut", "W.KSHORTCUT", renamed,
                               sizeof renamed) == 0 && strcmp(renamed, "W.KSHORTCUT") == 0,
          "typed with it: as typed: %s", renamed);
    CHECK(shortcut_rename_name("notes.txt", "todo.md", renamed, sizeof renamed) == 0 &&
          strcmp(renamed, "todo.md") == 0, "any other file: as typed: %s", renamed);
    CHECK(shortcut_rename_name("a.kshortcut", "", renamed, sizeof renamed) == 0 &&
          renamed[0] == '\0', "nothing typed stays nothing (the rename is refused later)");
    CHECK(shortcut_rename_name("a.kshortcut", "Longer", renamed, sizeof renamed) ==
          -ENAMETOOLONG, "too long with the extension");

    /* Targets. */
    CHECK(shortcut_target_ok("/"), "the root");
    CHECK(shortcut_target_ok("/home/anna/Videos/a b.mp4"), "spaces are fine");
    CHECK(shortcut_target_ok("/home/.hidden/..x/x..") , "dots inside names are fine");
    CHECK(!shortcut_target_ok(""), "empty");
    CHECK(!shortcut_target_ok("home/anna"), "relative");
    CHECK(!shortcut_target_ok("/home//anna"), "an empty part");
    CHECK(!shortcut_target_ok("/home/anna/"), "a slash at the end");
    CHECK(!shortcut_target_ok("/home/./anna"), "a . part");
    CHECK(!shortcut_target_ok("/home/../etc"), "a .. part");
    CHECK(!shortcut_target_ok("/home/.."), "a .. at the end");
    CHECK(!shortcut_target_ok("/home/a\tb"), "a control character");
    CHECK(!shortcut_target_ok("/home/a\x7f"), "DEL");
    char longest[SHORTCUT_TARGET_MAX + 8];
    memset(longest, 'a', sizeof longest);
    longest[0] = '/';
    longest[SHORTCUT_TARGET_MAX - 1] = '\0';
    CHECK(shortcut_target_ok(longest), "the longest path that fits");
    longest[SHORTCUT_TARGET_MAX - 1] = 'a';
    longest[SHORTCUT_TARGET_MAX] = '\0';
    CHECK(!shortcut_target_ok(longest), "one byte too long");

    /* Reading. */
    CHECK(parse("Kovalen shortcut 1\ntarget=/home/anna/Projects\n", &s) == 0 &&
          strcmp(s.target, "/home/anna/Projects") == 0, "a shortcut: %s", s.target);
    CHECK(parse("Kovalen shortcut 1\r\ntarget=/tmp/x\r\n", &s) == 0 &&
          strcmp(s.target, "/tmp/x") == 0, "CR LF lines: %s", s.target);
    CHECK(parse("Kovalen shortcut 1\ntarget=/tmp/x", &s) == 0, "no newline at the end");
    CHECK(parse("Kovalen shortcut 1\n\nicon=star\ntarget=/tmp/x\ncolour=7\n", &s) == 0 &&
          strcmp(s.target, "/tmp/x") == 0, "a later version's keys are passed over");
    CHECK(parse("Kovalen shortcut 1\ntarget=/\n", &s) == 0 && strcmp(s.target, "/") == 0,
          "the root as a target");
    CHECK(parse("", &s) == -EINVAL, "empty");
    CHECK(parse("Kovalen shortcut 1\n", &s) == -EINVAL, "no target");
    CHECK(parse("Kovalen shortcut 2\ntarget=/tmp/x\n", &s) == -EINVAL, "another version");
    CHECK(parse("kovalen shortcut 1\ntarget=/tmp/x\n", &s) == -EINVAL, "the first line exactly");
    CHECK(parse(" Kovalen shortcut 1\ntarget=/tmp/x\n", &s) == -EINVAL, "nothing before it");
    CHECK(parse("target=/tmp/x\n", &s) == -EINVAL, "the first line is required");
    CHECK(parse("Kovalen shortcut 1\ntarget=/a\ntarget=/b\n", &s) == -EINVAL &&
          s.target[0] == '\0', "two targets, and neither kept (found by the fuzzer)");
    CHECK(parse("Kovalen shortcut 1\ntarget=\n", &s) == -EINVAL, "an empty target");
    CHECK(parse("Kovalen shortcut 1\ntarget=tmp/x\n", &s) == -EINVAL, "a relative target");
    CHECK(parse("Kovalen shortcut 1\ntarget=/tmp/../etc\n", &s) == -EINVAL &&
          s.target[0] == '\0', "a .. target, and nothing of it kept");
    CHECK(parse("Kovalen shortcut 1\ntarget= /tmp/x\n", &s) == -EINVAL, "a space before it");
    CHECK(parse("Kovalen shortcut 1\nTARGET=/tmp/x\n", &s) == -EINVAL, "keys are exact");
    static const char with_nul[] = "Kovalen shortcut 1\ntarget=/tmp/x\0/etc\n";
    CHECK(shortcut_parse(with_nul, sizeof with_nul - 1, &s) == -EINVAL, "a NUL byte");
    /* Too long a line, and too big a file. */
    char *big = malloc(SHORTCUT_MAX_BYTES + 64);
    CHECK(big != NULL, "memory");
    if (big != NULL) {
        int n = snprintf(big, 64, "Kovalen shortcut 1\ntarget=/");
        memset(big + n, 'a', 400);
        big[n + 400] = '\0';
        CHECK(parse(big, &s) == -EINVAL, "a line longer than any path");
        n = snprintf(big, 64, "Kovalen shortcut 1\ntarget=/tmp/x\n");
        memset(big + n, '\n', SHORTCUT_MAX_BYTES - (size_t)n);
        CHECK(shortcut_parse(big, SHORTCUT_MAX_BYTES, &s) == 0, "exactly the most bytes");
        CHECK(shortcut_parse(big, SHORTCUT_MAX_BYTES + 1, &s) == -EINVAL, "one byte more");
        free(big);
    }

    /* Writing, then reading it back. */
    char text[SHORTCUT_MAX_BYTES];
    int n = shortcut_format("/home/anna/Videos/holiday.mp4", text, sizeof text);
    CHECK(n > 0 && (size_t)n == strlen(text) &&
          strcmp(text, "Kovalen shortcut 1\ntarget=/home/anna/Videos/holiday.mp4\n") == 0,
          "the text written: %s", text);
    CHECK(shortcut_parse(text, (size_t)n, &s) == 0 &&
          strcmp(s.target, "/home/anna/Videos/holiday.mp4") == 0, "read back: %s", s.target);
    CHECK(shortcut_format("relative", text, sizeof text) == -EINVAL, "no relative target");
    CHECK(shortcut_format("/a/\nb", text, sizeof text) == -EINVAL, "no newline in it");
    CHECK(shortcut_format("/a/../b", text, sizeof text) == -EINVAL, "no .. in it");
    CHECK(shortcut_format("/tmp/x", text, 10) == -ENAMETOOLONG, "too small a buffer");
    longest[SHORTCUT_TARGET_MAX - 1] = '\0';
    n = shortcut_format(longest, text, sizeof text);
    CHECK(n > 0 && shortcut_parse(text, (size_t)n, &s) == 0 && strcmp(s.target, longest) == 0,
          "the longest path, written and read back");

    if (failures == 0)
        printf("shortcut text: %d checks passed\n", checks);
    return failures == 0 ? 0 : 1;
}
