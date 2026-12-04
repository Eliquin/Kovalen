/*
 * complete_test.c - tests for the shell's Tab completion (complete.h):
 * what it offers for commands, programs, files and folders.
 */
#include "test/ktest.h"
#include "shell/complete.h"
#include "fs/vfs.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "mm/kheap.h"

/* What the shell offers for the word at the end of `line`. */
static void complete_line(struct line_completion *c, const char *line)
{
    size_t length = strlen(line), start = length;
    while (start > 0 && line[start - 1] != ' ')
        start--;
    memset(c, 0, sizeof *c);
    c->word_length = length - start;
    memcpy(c->word, line + start, c->word_length);
    shell_complete(c, line, start, NULL);
}

static bool listed(const struct line_completion *c, const char *name)
{
    for (unsigned i = 0; i < c->listed; i++)
        if (strcmp(c->names[i], name) == 0)
            return true;
    return false;
}

static int make_file(const char *path)
{
    struct vfs_file *f;
    int err = vfs_open(path, FILE_WRITE | FILE_CREATE, &f);
    if (err == 0)
        vfs_close(f);
    return err;
}

KTEST(shell_completion_offers_commands_and_programs)
{
    struct line_completion *c = kzalloc(sizeof *c);
    KCHECK(c != NULL);
    if (c == NULL)
        return;
    complete_line(c, "ech");
    KCHECK_EQ(c->count, 1);
    KCHECK_STR_EQ(c->common, "echo");
    /* "c": cat, cd, clear, ... - all listed, sharing only "c". */
    complete_line(c, "c");
    KCHECK(c->count > 3);
    KCHECK(listed(c, "cat") && listed(c, "cd"));
    KCHECK_STR_EQ(c->common, "c");
    /* After sudo: a command again. */
    complete_line(c, "sudo forma");
    KCHECK_EQ(c->count, 1);
    KCHECK_STR_EQ(c->common, "format");
    /* After run: a program. */
    complete_line(c, "run termt");
    KCHECK_EQ(c->count, 1);
    KCHECK_STR_EQ(c->common, "termtest");
    complete_line(c, "nosuchcommandatall");
    KCHECK_EQ(c->count, 0);
    kfree(c);
}

KTEST(shell_completion_offers_files_and_folders)
{
    struct line_completion *c = kzalloc(sizeof *c);
    KCHECK(c != NULL);
    if (c == NULL)
        return;
    KCHECK_EQ(vfs_mkdir("/tmp/ctest"), 0);
    KCHECK_EQ(vfs_mkdir("/tmp/ctest/docs"), 0);
    KCHECK_EQ(make_file("/tmp/ctest/document.txt"), 0);
    KCHECK_EQ(make_file("/tmp/ctest/docs/notes.txt"), 0);
    KCHECK_EQ(make_file("/tmp/ctest/.hidden"), 0);

    /* Both start with "doc": the common part, both listed by name. */
    complete_line(c, "cat /tmp/ctest/do");
    KCHECK_EQ(c->count, 2);
    KCHECK_STR_EQ(c->common, "/tmp/ctest/doc");
    KCHECK(listed(c, "docs/") && listed(c, "document.txt"));
    /* cd: folders only - so just one, with its '/'. */
    complete_line(c, "cd /tmp/ctest/do");
    KCHECK_EQ(c->count, 1);
    KCHECK_STR_EQ(c->common, "/tmp/ctest/docs/");
    KCHECK(c->only_one_is_folder);
    /* Inside a folder. */
    complete_line(c, "cat /tmp/ctest/docs/");
    KCHECK_EQ(c->count, 1);
    KCHECK_STR_EQ(c->common, "/tmp/ctest/docs/notes.txt");
    /* Hidden names only when asked for with a '.'. */
    complete_line(c, "ls /tmp/ctest/");
    KCHECK_EQ(c->count, 2);
    complete_line(c, "ls /tmp/ctest/.");
    KCHECK_EQ(c->count, 1);
    /* A folder that isn't there offers nothing (and doesn't fail). */
    complete_line(c, "cat /tmp/no/such/x");
    KCHECK_EQ(c->count, 0);

    vfs_unlink("/tmp/ctest/docs/notes.txt");
    vfs_unlink("/tmp/ctest/document.txt");
    vfs_unlink("/tmp/ctest/.hidden");
    vfs_rmdir("/tmp/ctest/docs");
    vfs_rmdir("/tmp/ctest");
    kfree(c);
}
