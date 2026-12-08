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
#include "proc/cred.h"
#include "shell/files.h"
#include "shell/boot_cmds.h"
#include "lib/format.h"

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

/* ------------------------------------------------------------- help -- */

static bool has_line(const char *text, const char *name)
{
    char line[48];
    ksnprintf(line, sizeof line, "\n  %s ", name);
    return strstr(text, line) != NULL;
}

KTEST(shell_help_groups_commands_and_hides_roots_from_others)
{
    enum { SIZE = 16384 };
    char *root = kzalloc(SIZE), *user = kzalloc(SIZE), *one = kzalloc(SIZE);
    KCHECK(root != NULL && user != NULL && one != NULL);
    if (root == NULL || user == NULL || one == NULL)
        goto out;
    shell_test_rescue(0);                               /* (as at the desktop) */
    KCHECK_EQ(shell_help_text(root, SIZE, true, ""), 0);
    KCHECK_EQ(shell_help_text(user, SIZE, false, NULL), 0);
    KCHECK(strlen(root) + 1 < SIZE);                    /* not cut off */

    /* Root sees every command: on its own line, or as another name. */
    for (size_t i = 0; i < shell_command_count(); i++) {
        const char *name = shell_command_name(i);
        char alias[40];
        ksnprintf(alias, sizeof alias, ", %s", name);
        char alias_first[40];
        ksnprintf(alias_first, sizeof alias_first, "(also: %s", name);
        KCHECK(has_line(root, name) || strstr(root, alias) || strstr(root, alias_first));
    }
    /* Categories: a header after a blank line each. */
    KCHECK(strstr(root, "\n\nFiles and folders\n  pwd ") != NULL);
    KCHECK(strstr(root, "\n\nNetwork\n") != NULL);
    KCHECK(strstr(root, "\n\nDebugging\n  crash ") != NULL);
    KCHECK(strstr(root, "(also: net)") != NULL);
    KCHECK(!has_line(root, "net"));
    KCHECK(strstr(root, "[root]") != NULL);

    /* Another account: no root-only command, nor a category of only those. */
    KCHECK(!has_line(user, "format") && !has_line(user, "crash") && !has_line(user, "users"));
    KCHECK(!has_line(user, "chown") && !has_line(user, "log") && !has_line(user, "profile"));
    /* ...but what the logged-in person may do: USB drives, the boot check. */
    KCHECK(has_line(user, "mount") && has_line(user, "eject") && has_line(user, "bootcheck"));
    /* Root's part of a command only for root. */
    KCHECK(strstr(user, "service start") == NULL && strstr(root, "service start") != NULL);
    KCHECK(strstr(user, "passwd alice") == NULL && strstr(root, "passwd alice") != NULL);
    KCHECK(strstr(user, "Debugging") == NULL);
    KCHECK(strstr(user, "[root]") == NULL);
    KCHECK(has_line(user, "ls") && has_line(user, "sudo") && has_line(user, "df"));
    KCHECK(strstr(user, "need root are not listed") != NULL);
    KCHECK(strstr(root, "Shift+Page Up") != NULL);      /* how to read it all */
    for (size_t i = 0; i < shell_command_count(); i++)
        KCHECK(shell_command_shown(i, true));

    /* One category, one command. */
    KCHECK_EQ(shell_help_text(one, SIZE, false, "network"), 0);
    KCHECK(strncmp(one, "Network\n", 8) == 0 && has_line(one, "ping") && !has_line(one, "ls"));
    KCHECK_EQ(shell_help_text(one, SIZE, false, "wget"), 0);
    KCHECK(strstr(one, "  fetch ") == one && strstr(one, "(also: wget)") != NULL);
    KCHECK_EQ(shell_help_text(one, SIZE, true, "format"), 0);
    KCHECK_EQ(shell_help_text(one, SIZE, false, "format"), -ENOENT);
    KCHECK_EQ(shell_help_text(one, SIZE, false, "debug"), -ENOENT);
    KCHECK_EQ(shell_help_text(one, SIZE, false, "nonsense"), -ENOENT);

    /* The recovery guide: named in the list, and every command it shows is
     * a real one that works in the rescue console - no service runs there. */
    KCHECK(strstr(root, "'help recovery'") != NULL);
    KCHECK_EQ(shell_help_text(one, SIZE, true, "recovery"), 0);
    static const char *const shown[] = {
        "disks", "hw", "df", "mount", "ls", "search", "du", "recover", "image", "fsck",
        "log", "crashes", "bootcheck", "sync", "eject", "reboot",
    };
    for (size_t k = 0; k < sizeof shown / sizeof shown[0]; k++) {
        bool known = false;
        for (size_t i = 0; i < shell_command_count(); i++)
            known |= strcmp(shell_command_name(i), shown[k]) == 0;
        char typed[24];
        ksnprintf(typed, sizeof typed, "%s ", shown[k]);
        KCHECK(known && strstr(one, typed) != NULL);
    }
    KCHECK(strstr(one, "recover --partial") != NULL);
    KCHECK(strstr(one, "image --resume nvme0p2 /rescued/nvme0p2.img") != NULL);
    KCHECK(strstr(one, "fsck /rescued repair") != NULL);
    KCHECK(strstr(one, "service ") == NULL && strstr(one, "'service") == NULL);
out:
    shell_test_rescue(-1);
    kfree(root);
    kfree(user);
    kfree(one);
}

KTEST(shell_completion_offers_root_commands_to_root_only)
{
    struct line_completion *c = kzalloc(sizeof *c);
    KCHECK(c != NULL);
    if (c == NULL)
        return;
    struct cred before = cred_set_current(CRED_USER);
    complete_line(c, "forma");
    KCHECK_EQ(c->count, 0);
    complete_line(c, "sudo cras");
    KCHECK_EQ(c->count, 0);
    complete_line(c, "ls");
    KCHECK(c->count >= 1);
    cred_set_current(CRED_ROOT);
    complete_line(c, "forma");
    KCHECK_EQ(c->count, 1);
    cred_set_current(before);
    kfree(c);
}

/* Another account (not root) may eject USB drives only: the test disk at
 * /disk, the computer's own, stays mounted. (The kernel's rule,
 * volume_rights; the shell asks it rather than deciding itself.) */
KTEST(shell_eject_and_umount_leave_the_computers_disks_to_root)
{
    if (vfs_mounted_at("/disk") == NULL)
        return;                                     /* no test disk here */
    struct cred before = cred_set_current(CRED_USER);
    cmd_eject("/disk");
    KCHECK(vfs_mounted_at("/disk") != NULL);
    cmd_umount("/disk");
    KCHECK(vfs_mounted_at("/disk") != NULL);
    cmd_mount("sata1p1 /elsewhere");                /* no directory of their choosing */
    KCHECK(vfs_mounted_at("/elsewhere") == NULL);
    cmd_eject("/");                                 /* not a drive at all */
    KCHECK(vfs_mounted_at("/") != NULL);
    cmd_bootcheck("");                              /* read-only: for everyone now */
    cred_set_current(before);
}

/* The rescue console: no service runs there, so `help` and Tab leave out
 * what needs them (`service`); `help service` says why; the rest is as
 * ever. */
KTEST(shell_help_and_tab_in_the_rescue_console_leave_out_service)
{
    enum { SIZE = 16384 };
    char *text = kzalloc(SIZE);
    struct line_completion *c = kzalloc(sizeof *c);
    KCHECK(text != NULL && c != NULL);
    if (text == NULL || c == NULL)
        goto out;
    shell_test_rescue(1);
    KCHECK_EQ(shell_help_text(text, SIZE, true, ""), 0);
    KCHECK(!has_line(text, "service"));
    KCHECK(has_line(text, "recover") && has_line(text, "fsck") && has_line(text, "log"));
    KCHECK(strstr(text, "no service runs") != NULL);
    KCHECK_EQ(shell_help_text(text, SIZE, true, "system"), 0);
    KCHECK(!has_line(text, "service") && has_line(text, "uptime"));
    KCHECK_EQ(shell_help_text(text, SIZE, true, "service"), 0);
    KCHECK(strstr(text, "not in the rescue console") != NULL);
    complete_line(c, "servic");
    KCHECK_EQ(c->count, 0);
    complete_line(c, "sudo servic");
    KCHECK_EQ(c->count, 0);

    /* Not the rescue console: there again. */
    shell_test_rescue(0);
    KCHECK_EQ(shell_help_text(text, SIZE, true, ""), 0);
    KCHECK(has_line(text, "service"));
    KCHECK(strstr(text, "not in the rescue console") == NULL);
    complete_line(c, "servic");
    KCHECK_EQ(c->count, 1);
out:
    shell_test_rescue(-1);
    kfree(text);
    kfree(c);
}
