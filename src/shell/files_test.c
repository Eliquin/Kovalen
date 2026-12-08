/*
 * files_test.c - what the file commands SAY (files.c, common.c): a
 * command that changes something says what it did, in one line; one that
 * fails says what and why, naming the part of the path that is wrong, and
 * why a volume is read-only. In /tmp and on RAM disks of its own; the
 * shell's working directory is put back afterwards.
 */
#include "test/ktest.h"
#include "shell/files.h"
#include "shell/common.h"
#include "shell/users.h"
#include "fs/storage.h"
#include "fs/fat.h"
#include "fs/vfs.h"
#include "block/block.h"
#include "proc/cred.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"

#define DIR "/tmp/ktfb"

static char said_text[1024];

/* What `fn(args)` printed. */
static const char *said(void (*fn)(const char *), const char *args)
{
    kprintf_capture(said_text, sizeof said_text);
    fn(args);
    kprintf_capture(NULL, 0);
    return said_text;
}

static bool says(void (*fn)(const char *), const char *args, const char *expected)
{
    const char *text = said(fn, args);
    if (strcmp(text, expected) == 0)
        return true;
    kprintf("  [said] \"%s\"\n  [want] \"%s\"\n", text, expected);
    return false;
}

static bool says_part(void (*fn)(const char *), const char *args, const char *part)
{
    const char *text = said(fn, args);
    if (strstr(text, part) != NULL)
        return true;
    kprintf("  [said] \"%s\"\n  [want a part] \"%s\"\n", text, part);
    return false;
}

static void clean(void)
{
    static const char *const files[] = {
        DIR "/hello.txt", DIR "/copy.txt", DIR "/t.txt", DIR "/u.txt",
        DIR "/tree/a.txt", DIR "/tree/sub/b.txt",
    };
    for (size_t i = 0; i < sizeof files / sizeof files[0]; i++)
        vfs_unlink(files[i]);
    vfs_rmdir(DIR "/tree/sub");
    vfs_rmdir(DIR "/tree");
    vfs_rmdir(DIR "/test");
    vfs_rmdir(DIR);
}

KTEST(shell_echo_touch_and_mkdir_say_what_they_did)
{
    char cwd[FILE_PATH_MAX];
    strlcpy(cwd, shell_cwd(), sizeof cwd);
    clean();
    KCHECK(says(cmd_mkdir, DIR, "Created the folder " DIR "\n"));
    KCHECK_EQ(shell_set_cwd(DIR), 0);

    /* echo > and >>, with the path made absolute. */
    KCHECK(says(cmd_echo, "Hello > hello.txt", "Wrote 6 bytes to " DIR "/hello.txt\n"));
    KCHECK(says(cmd_echo, "again >> " DIR "/hello.txt",
                "Added 6 bytes to " DIR "/hello.txt\n"));
    KCHECK(says(cmd_echo, "just text", "just text\n"));     /* no file: printed */

    /* mkdir, and again. */
    KCHECK(says(cmd_mkdir, "test", "Created the folder " DIR "/test\n"));
    KCHECK(says(cmd_mkdir, "test", "mkdir: " DIR "/test already exists\n"));

    /* touch: made, or left as it is. */
    KCHECK(says(cmd_touch, "t.txt", "Created " DIR "/t.txt\n"));
    KCHECK(says(cmd_touch, "t.txt", DIR "/t.txt already exists; it was left as it is\n"));

    /* chmod says what the file has now. */
    KCHECK(says(cmd_chmod, "600 t.txt",
                "Changed the permissions of " DIR "/t.txt to rw-------\n"));
    KCHECK(says(cmd_chmod, "u+x t.txt",
                "Changed the permissions of " DIR "/t.txt to rwx------\n"));

    /* The prompt shows where the shell is (so cd needs no message). */
    kprintf_capture(said_text, sizeof said_text);
    shell_prompt();
    kprintf_capture(NULL, 0);
    KCHECK(strstr(said_text, "@kovalen:" DIR) != NULL);
    KCHECK(says(cmd_cd, "..", ""));
    KCHECK_STR_EQ(shell_cwd(), "/tmp");

    shell_set_cwd(cwd);
    clean();
}

KTEST(shell_cp_mv_rm_and_rmdir_say_what_they_did)
{
    clean();
    vfs_mkdir(DIR);
    KCHECK(says(cmd_echo, "hello world > " DIR "/hello.txt",
                "Wrote 12 bytes to " DIR "/hello.txt\n"));
    KCHECK(says(cmd_cp, DIR "/hello.txt " DIR "/copy.txt",
                "Copied " DIR "/hello.txt to " DIR "/copy.txt (12 B)\n"));
    KCHECK(says(cmd_cp, DIR "/nope.txt " DIR "/copy.txt", "cp: there is no " DIR "/nope.txt\n"));
    KCHECK(says(cmd_mv, DIR "/copy.txt " DIR "/u.txt", "Renamed copy.txt to u.txt in " DIR "\n"));
    KCHECK(says(cmd_rm, DIR "/u.txt", "Deleted " DIR "/u.txt\n"));
    KCHECK(says(cmd_rm, DIR "/u.txt", "rm: there is no " DIR "/u.txt\n"));

    /* Folders: rm says to use rmdir or -r; rmdir a full one says so too. */
    vfs_mkdir(DIR "/tree");
    vfs_mkdir(DIR "/tree/sub");
    KCHECK(says(cmd_echo, "a > " DIR "/tree/a.txt", "Wrote 2 bytes to " DIR "/tree/a.txt\n"));
    KCHECK(says(cmd_echo, "b > " DIR "/tree/sub/b.txt",
                "Wrote 2 bytes to " DIR "/tree/sub/b.txt\n"));
    KCHECK(says_part(cmd_rm, DIR "/tree", "rm: " DIR "/tree is a folder: use rmdir"));
    KCHECK(says_part(cmd_rmdir, DIR "/tree", "rmdir: " DIR "/tree is not empty"));
    KCHECK(says_part(cmd_rmdir, DIR "/hello.txt", "is a file, not a folder: use rm"));
    KCHECK(says(cmd_rm, "-r " DIR "/tree",
                "Deleted the folder " DIR "/tree and everything in it (3 items)\n"));
    vfs_mkdir(DIR "/test");
    KCHECK(says(cmd_rmdir, DIR "/test", "Removed the folder " DIR "/test\n"));
    clean();
}

KTEST(shell_errors_name_the_missing_part_of_a_path)
{
    clean();
    vfs_mkdir(DIR);
    /* The first part that isn't there, walking down from /. */
    KCHECK(says(cmd_echo, "hi > /ktfb-none/a.txt",
                "echo: can't write /ktfb-none/a.txt: there is no /ktfb-none\n"));
    KCHECK(says(cmd_mkdir, DIR "/a/b/c",
                "mkdir: can't create " DIR "/a/b/c: there is no " DIR "/a\n"));
    KCHECK(says(cmd_cat, DIR "/none.txt", "cat: there is no " DIR "/none.txt\n"));
    /* A file where a folder should be. */
    vfs_mkdir(DIR "/test");
    KCHECK(says(cmd_touch, DIR "/t.txt", "Created " DIR "/t.txt\n"));
    KCHECK(says(cmd_echo, "hi > " DIR "/t.txt/x",
                "echo: can't write " DIR "/t.txt/x: " DIR "/t.txt is a file, not a folder\n"));
    KCHECK(says(cmd_cp, DIR "/t.txt /ktfb-none/x",
                "cp: can't write /ktfb-none/x: there is no /ktfb-none\n"));
    KCHECK(says(cmd_cd, "/ktfb-none", "cd: there is no /ktfb-none\n"));

    /* Permission denied: whose the place is, and sudo. */
    struct cred before = cred_set_current(CRED_USER);
    KCHECK(says_part(cmd_echo, "hi > /ktfb-x.txt",
                     "echo: can't write /ktfb-x.txt: permission denied: the folder / is root's"));
    KCHECK(says_part(cmd_echo, "hi > /ktfb-x.txt", "(try 'sudo echo ...')"));
    cred_set_current(before);
    clean();
}

KTEST(shell_errors_say_why_a_volume_is_read_only)
{
    /* The programs the boot loaded: never written. */
    KCHECK(says(cmd_echo, "hi > /bin/ktfb.txt",
                "echo: can't write /bin/ktfb.txt: /bin is read-only: it holds the files "
                "Kovalen started with, which never change\n"));

    /* A USB disk in a boot without usbdisk=rw. */
    struct block_device *dev = ramdisk_create("ktfb0", 40 * 2048);
    KCHECK(dev != NULL);
    if (dev == NULL)
        return;
    if (block_register(dev) < 0) {
        ramdisk_destroy(dev);
        KCHECK(false);
        return;
    }
    KCHECK_EQ(fat_format(dev, "KTFB"), 0);
    dev->read_only = true;
    strlcpy(dev->read_only_reason, "started without the boot option usbdisk=rw",
            sizeof dev->read_only_reason);
    char where[FILE_PATH_MAX];
    KCHECK_EQ(storage_mount_named_at("ktfb0", "/ktfbro", where), 0);
    KCHECK(says(cmd_echo, "hi > /ktfbro/a.txt",
                "echo: can't write /ktfbro/a.txt: /ktfbro is read-only: USB disks are "
                "read-only in this boot; to write to them, start Kovalen with a boot menu "
                "entry that writes to USB disks\n"));
    KCHECK(says_part(cmd_mkdir, "/ktfbro/x", "mkdir: can't create /ktfbro/x: /ktfbro is "
                                             "read-only: USB disks"));
    KCHECK(says(cmd_umount, "/ktfbro", "Unmounted /ktfbro (ktfb0)\n"));
    vfs_rmdir("/ktfbro");
    dev->read_only = false;
    block_unregister(dev);
    ramdisk_destroy(dev);
}
