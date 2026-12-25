/*
 * shortcut_text.h - the shortcut file's text, without the file system:
 * reading it (as hostile input), writing it, and the ".kshortcut" name.
 * Pure C with no system calls, so the host test and the fuzzer build it
 * as it is (tests/host/shortcut_test.c, tools/fuzz/shortcut). The format
 * and why it is strict: shortcut.c and docs/SHORTCUTS.md.
 */
#ifndef FILEOPS_SHORTCUT_TEXT_H
#define FILEOPS_SHORTCUT_TEXT_H

#include <stdbool.h>
#include <stddef.h>

#define SHORTCUT_EXTENSION   ".kshortcut"
#define SHORTCUT_MAX_BYTES   4096
#define SHORTCUT_TARGET_MAX  256        /* FILE_PATH_MAX, with its NUL   */

struct shortcut {
    char target[SHORTCUT_TARGET_MAX];   /* absolute and canonical        */
};

/* Is `name` a shortcut's ("x.kshortcut", any case; not ".kshortcut")? */
bool name_is_shortcut(const char *name);
/* `name` as Files and the desktop show it: without ".kshortcut". */
void shortcut_display_name(const char *name, char *out, size_t size);
/* The name a rename gives: `typed` as it is, except that a shortcut
 * renamed by the name it shows ("Work") keeps its hidden extension
 * ("Work.kshortcut") - it stays a shortcut. 0, or -ENAMETOOLONG. */
int  shortcut_rename_name(const char *old_name, const char *typed, char *out, size_t size);
/* Is `path` absolute and canonical: starts with '/', no empty, "." or
 * ".." part, no '/' at the end (but "/" itself), no control character,
 * shorter than SHORTCUT_TARGET_MAX? */
bool shortcut_target_ok(const char *path);
/* Read a shortcut's bytes: 0, or -EINVAL (not a shortcut of a version
 * we read, a NUL, a line too long, no target or two, a target that isn't
 * absolute and canonical, more than SHORTCUT_MAX_BYTES). */
int  shortcut_parse(const char *data, size_t size, struct shortcut *out);
/* A shortcut's text for `target`: its length, or -EINVAL (not a good
 * target) / -ENAMETOOLONG (doesn't fit `size`). */
int  shortcut_format(const char *target, char *out, size_t size);

#endif
