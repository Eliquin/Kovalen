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
#include "proc/process.h"
#include "mm/kheap.h"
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

/* ------------------------------------------------------------ audit 13 -- */

static struct block_device *fat_ramdisk(const char *name)
{
    struct block_device *dev = ramdisk_create(name, 40 * 2048);
    if (dev == NULL)
        return NULL;
    if (block_register(dev) < 0) {
        ramdisk_destroy(dev);
        return NULL;
    }
    if (fat_format(dev, "KTFB") < 0) {
        block_unregister(dev);
        ramdisk_destroy(dev);
        return NULL;
    }
    return dev;
}

static void drop_ramdisk(struct block_device *dev, const char *mounted_at)
{
    if (mounted_at != NULL)
        storage_unmount(mounted_at);
    if (dev != NULL) {
        block_unregister(dev);
        ramdisk_destroy(dev);
    }
}

static bool exists(const char *path)
{
    struct file_info info;
    return vfs_lstat(path, &info) == 0;
}

static int put(const char *path, const char *text)
{
    return vfs_save_atomic(path, text, strlen(text), 0);
}

/* Does the file at `path` hold exactly `text`? */
static bool holds(const char *path, const char *text)
{
    struct vfs_file *f;
    if (vfs_open(path, FILE_READ, &f) < 0)
        return false;
    char buffer[64];
    long n = vfs_read(f, buffer, sizeof buffer);
    vfs_close(f);
    return n == (long)strlen(text) && memcmp(buffer, text, (size_t)n) == 0;
}

/* Names on a disk may hold terminal control bytes (ext4 allows any byte
 * but '/'): `ls` shows them as text, never sends them to the terminal. */
KTEST(shell_ls_shows_control_bytes_in_names_as_text)
{
    clean();
    KCHECK_EQ(vfs_mkdir(DIR), 0);
    KCHECK_EQ(put(DIR "/\x1b]0;kt\x07x", "x"), 0);
    KCHECK_EQ(vfs_symlink("\x1b[2Jtarget", DIR "/ktlink"), 0);
    const char *text = said(cmd_ls, DIR);
    KCHECK(strchr(text, 0x1b) == NULL);
    KCHECK(strchr(text, 0x07) == NULL);
    KCHECK(strstr(text, "\\x1b]0;kt\\x07x") != NULL);
    KCHECK(strstr(text, "-> \\x1b[2Jtarget") != NULL);
    vfs_unlink(DIR "/\x1b]0;kt\x07x");
    vfs_unlink(DIR "/ktlink");
    clean();
}

static int run_program(const char *const *argv, size_t argc)
{
    struct process *p;
    int err = process_spawn(argv[0], argv, argc, NULL, &p);
    if (err < 0)
        return err;
    int code;
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
    return code;
}

/* rm -r never deletes / and never goes into another volume mounted
 * inside the tree - the console's rm and /bin/rm alike. */
KTEST(shell_rm_refuses_root_and_a_tree_holding_a_mounted_volume)
{
    clean();
    struct cred saved = cred_set_current(CRED_ROOT);
    struct block_device *dev = fat_ramdisk("ktfb1");
    KCHECK(dev != NULL);
    if (dev == NULL) {
        cred_set_current(saved);
        return;
    }
    vfs_mkdir(DIR);
    vfs_mkdir(DIR "/tree");
    vfs_mkdir(DIR "/tree/stick");
    char where[FILE_PATH_MAX];
    KCHECK_EQ(storage_mount_named_at("ktfb1", DIR "/tree/stick", where), 0);
    KCHECK_EQ(put(DIR "/tree/stick/keep.txt", "keep"), 0);
    KCHECK_EQ(put(DIR "/tree/a.txt", "a"), 0);

    KCHECK(says_part(cmd_rm, "-r " DIR "/tree", "holds a mounted volume (" DIR "/tree/stick)"));
    KCHECK(says_part(cmd_rm, "-r " DIR "/tree/stick", "holds a mounted volume"));
    KCHECK(exists(DIR "/tree/stick/keep.txt") && exists(DIR "/tree/a.txt"));
    KCHECK(says_part(cmd_rm, "-r /", "refusing to delete /"));

    const char *bin_rm[] = { "rm", "-r", DIR "/tree" };
    KCHECK_EQ(run_program(bin_rm, 3), 1);
    KCHECK(exists(DIR "/tree/stick/keep.txt") && exists(DIR "/tree/a.txt"));

    /* Unmounted, the folder goes as usual. */
    KCHECK_EQ(storage_unmount(DIR "/tree/stick"), 0);
    KCHECK(says_part(cmd_rm, "-r " DIR "/tree", "Deleted the folder " DIR "/tree"));
    drop_ramdisk(dev, NULL);
    cred_set_current(saved);
    clean();
}

/* Review r3, findings 4-6: rm -r judged the TYPED path against the mounts
 * (a link on the way led into a mounted stick and emptied it), never the
 * folder a bind mount shows, and its walk followed the path text into a
 * volume mounted after the check. */
static bool mount_in_hook_done;

static void mount_during_walk(void *arg)
{
    (void)arg;
    if (mount_in_hook_done)
        return;
    mount_in_hook_done = true;
    char where[FILE_PATH_MAX];
    storage_mount_named_at("ktfb4", DIR "/tree/stick", where);
}

KTEST(shell_rm_judges_the_real_path_and_never_crosses_a_mount)
{
    clean();
    struct cred saved = cred_set_current(CRED_ROOT);
    struct block_device *dev = fat_ramdisk("ktfb4");
    KCHECK(dev != NULL);
    if (dev == NULL) {
        cred_set_current(saved);
        return;
    }
    vfs_mkdir(DIR);
    vfs_mkdir(DIR "/tree");
    vfs_mkdir(DIR "/tree/stick");
    char where[FILE_PATH_MAX];
    KCHECK_EQ(storage_mount_named_at("ktfb4", DIR "/tree/stick", where), 0);
    KCHECK_EQ(put(DIR "/tree/stick/keep.txt", "keep"), 0);

    /* (4) Through a link: DIR/l -> DIR/tree, so DIR/l/stick IS the stick. */
    KCHECK_EQ(vfs_symlink(DIR "/tree", DIR "/l"), 0);
    KCHECK(says_part(cmd_rm, "-r " DIR "/l/stick", "holds a mounted volume (" DIR
                     "/tree/stick)"));
    KCHECK(exists(DIR "/tree/stick/keep.txt"));
    const char *bin_rm[] = { "rm", "-r", DIR "/l/stick" };
    KCHECK_EQ(run_program(bin_rm, 3), 1);
    KCHECK(exists(DIR "/tree/stick/keep.txt"));
    KCHECK_EQ(vfs_unlink(DIR "/l"), 0);

    /* (6) Mounted after the check, while rm walks the tree: left alone. */
    KCHECK_EQ(storage_unmount(DIR "/tree/stick"), 0);
    KCHECK_EQ(put(DIR "/tree/a.txt", "a"), 0);
    mount_in_hook_done = false;
    vfs_beneath_set_test_hook(mount_during_walk, NULL);
    const char *text = said(cmd_rm, "-r " DIR "/tree");
    vfs_beneath_set_test_hook(NULL, NULL);
    KCHECK(mount_in_hook_done);
    KCHECK(strstr(text, "another volume") != NULL);
    KCHECK(exists(DIR "/tree/stick/keep.txt"));
    /* ... and /bin/rm (fileops' tree_remove, SYS_FILE_BENEATH) alike. */
    KCHECK_EQ(storage_unmount(DIR "/tree/stick"), 0);
    KCHECK_EQ(put(DIR "/tree/a.txt", "a"), 0);
    mount_in_hook_done = false;
    vfs_beneath_set_test_hook(mount_during_walk, NULL);
    const char *bin_rm_tree[] = { "rm", "-r", DIR "/tree" };
    KCHECK_EQ(run_program(bin_rm_tree, 3), 1);
    vfs_beneath_set_test_hook(NULL, NULL);
    KCHECK(mount_in_hook_done);
    KCHECK(exists(DIR "/tree/stick/keep.txt"));
    storage_unmount(DIR "/tree/stick");
    vfs_unlink(DIR "/tree/a.txt");

    /* (5) The folder a bind mount shows: refused like the bind itself. */
    vfs_mkdir(DIR "/src");
    vfs_mkdir(DIR "/shown");
    KCHECK_EQ(put(DIR "/src/t.txt", "t"), 0);
    KCHECK_EQ(vfs_bind(DIR "/shown", DIR "/src"), 0);
    KCHECK(says_part(cmd_rm, "-r " DIR "/src", "holds a mounted volume (" DIR "/src"));
    KCHECK(says_part(cmd_rm, "-r " DIR "/shown", "holds a mounted volume"));
    const char *bin_rm_src[] = { "rm", "-r", DIR "/src" };
    KCHECK_EQ(run_program(bin_rm_src, 3), 1);
    KCHECK(exists(DIR "/src/t.txt"));
    KCHECK_EQ(vfs_unmount(DIR "/shown"), 0);
    vfs_unlink(DIR "/src/t.txt");
    vfs_rmdir(DIR "/src");
    vfs_rmdir(DIR "/shown");

    vfs_rmdir(DIR "/tree/stick");
    drop_ramdisk(dev, NULL);
    cred_set_current(saved);
    clean();
}

/* cp writes a new file and puts it in place (docs/SAFE_SAVING.md): a copy
 * that fails half way - here for want of room - leaves the destination
 * as it was, not emptied and half written over; mv across volumes keeps
 * the original until the copy is safe on the disk. */
KTEST(shell_cp_and_echo_replace_a_destination_whole_or_not_at_all)
{
    clean();
    struct block_device *dev = fat_ramdisk("ktfb2");
    KCHECK(dev != NULL);
    if (dev == NULL)
        return;
    char where[FILE_PATH_MAX];
    KCHECK_EQ(storage_mount_named_at("ktfb2", "/ktfbcp", where), 0);
    vfs_mkdir(DIR);
    KCHECK_EQ(put("/ktfbcp/dest.txt", "the old contents"), 0);

    /* Fill the volume to 256 KiB of free space; the source is 1 MiB. */
    uint8_t *chunk = kzalloc(64 * 1024);
    KCHECK(chunk != NULL);
    struct fs_info info;
    KCHECK_EQ(vfs_statfs("/ktfbcp", &info), 0);
    struct vfs_file *f;
    if (chunk != NULL && vfs_open("/ktfbcp/filler", FILE_WRITE | FILE_CREATE, &f) == 0) {
        for (uint64_t left = info.free_bytes - 256 * 1024; left >= 64 * 1024; left -= 64 * 1024)
            if (vfs_write(f, chunk, 64 * 1024) != 64 * 1024)
                break;
        vfs_close(f);
    }
    if (chunk != NULL && vfs_open(DIR "/big.bin", FILE_WRITE | FILE_CREATE, &f) == 0) {
        for (int i = 0; i < 16; i++)
            vfs_write(f, chunk, 64 * 1024);
        vfs_close(f);
    }
    KCHECK(says_part(cmd_cp, DIR "/big.bin /ktfbcp/dest.txt", "cp: no room on /ktfbcp"));
    KCHECK(holds("/ktfbcp/dest.txt", "the old contents"));
    /* No half copy left behind. */
    struct vfs_file *d;
    struct file_entry e;
    bool leftover = false;
    if (vfs_open("/ktfbcp", FILE_READ | FILE_DIRECTORY, &d) == 0) {
        while (vfs_readdir(d, &e) == 1)
            leftover |= strncmp(e.name, ".copying-", 9) == 0;
        vfs_close(d);
    }
    KCHECK(!leftover);

    /* A file the shell writes whole (`echo >`, `clip >`, `power report`:
     * shell_write_file) is saved the same way: 1 MiB into 256 KiB of room
     * fails and the old file is whole (truncated in place, it was lost). */
    uint8_t *mib = kzalloc(1024 * 1024);
    KCHECK(mib != NULL);
    if (mib != NULL)
        KCHECK(shell_write_file("echo", "/ktfbcp/dest.txt", (const char *)mib, 1024 * 1024,
                                false, "") < 0);
    kfree(mib);
    KCHECK(holds("/ktfbcp/dest.txt", "the old contents"));

    /* With room: replaced whole. mv across volumes: the copy, then the
     * original goes. */
    KCHECK_EQ(vfs_unlink("/ktfbcp/filler"), 0);
    KCHECK(says_part(cmd_cp, DIR "/big.bin /ktfbcp/dest.txt", "Copied "));
    struct file_info copied;
    KCHECK(vfs_stat("/ktfbcp/dest.txt", &copied) == 0 && copied.size == 1024 * 1024);
    KCHECK_EQ(put(DIR "/m.txt", "moved"), 0);
    KCHECK(says_part(cmd_mv, DIR "/m.txt /ktfbcp/m.txt", "Moved "));
    KCHECK(holds("/ktfbcp/m.txt", "moved") && !exists(DIR "/m.txt"));

    /* The destination's permissions stay (a file system that keeps them). */
    KCHECK_EQ(put(DIR "/p.txt", "p"), 0);
    KCHECK_EQ(vfs_chmod(DIR "/p.txt", 0600), 0);
    KCHECK_EQ(put(DIR "/q.txt", "q"), 0);
    KCHECK(says_part(cmd_cp, DIR "/q.txt " DIR "/p.txt", "Copied "));
    struct file_info p;
    KCHECK(vfs_stat(DIR "/p.txt", &p) == 0 && (p.mode & FILE_MODE_BITS) == 0600);
    KCHECK(holds(DIR "/p.txt", "q"));

    kfree(chunk);
    vfs_unlink(DIR "/big.bin");
    vfs_unlink(DIR "/p.txt");
    vfs_unlink(DIR "/q.txt");
    drop_ramdisk(dev, "/ktfbcp");
    vfs_rmdir("/ktfbcp");
    clean();
}

/* Is there a leftover temporary (".copying-" or ".saving-") in `dir`? */
static bool temporary_left(const char *dir)
{
    struct vfs_file *d;
    struct file_entry e;
    bool left = false;
    if (vfs_open(dir, FILE_READ | FILE_DIRECTORY, &d) == 0) {
        while (vfs_readdir(d, &e) == 1)
            left |= strncmp(e.name, ".copying-", 9) == 0 || strncmp(e.name, ".saving-", 8) == 0;
        vfs_close(d);
    }
    return left;
}

/* Review r3, findings 7 and 8: cp's temporary was made with the default
 * mode (readable by others while a secret went in), a mode it couldn't
 * set was ignored, and the owner was lost when root copied over another
 * account's file; a link as the destination is written through. */
KTEST(shell_cp_temporary_is_private_and_the_owner_and_mode_stay)
{
    clean();
    struct cred saved = cred_set_current(CRED_ROOT);
    vfs_mkdir(DIR);

    /* The temporary is private from its create on. */
    char temp[FILE_PATH_MAX];
    struct vfs_file *f;
    KCHECK_EQ(vfs_temp_beside(DIR "/x.txt", "copying", temp, &f), 0);
    struct file_info info;
    KCHECK(vfs_stat(temp, &info) == 0 && (info.mode & FILE_MODE_BITS) == 0600);
    vfs_close(f);
    vfs_unlink(temp);

    /* Root copying over alice's 0640 file: hers, 0640, the new bytes. */
    KCHECK_EQ(put(DIR "/src.txt", "new"), 0);
    KCHECK_EQ(put(DIR "/hers.txt", "old"), 0);
    KCHECK_EQ(vfs_chown(DIR "/hers.txt", UID_USER, GID_USERS), 0);
    KCHECK_EQ(vfs_chmod(DIR "/hers.txt", 0640), 0);
    KCHECK(says_part(cmd_cp, DIR "/src.txt " DIR "/hers.txt", "Copied "));
    KCHECK(vfs_stat(DIR "/hers.txt", &info) == 0 && info.uid == UID_USER &&
           info.gid == GID_USERS && (info.mode & FILE_MODE_BITS) == 0640);
    KCHECK(holds(DIR "/hers.txt", "new"));

    /* An owner that can't be kept (alice copying over root's 0666 file
     * in a folder anyone writes): refused, root's file as it was. */
    KCHECK_EQ(vfs_chmod(DIR, 0777), 0);
    KCHECK_EQ(put(DIR "/roots.txt", "old"), 0);
    KCHECK_EQ(vfs_chmod(DIR "/roots.txt", 0666), 0);
    KCHECK_EQ(vfs_chmod(DIR "/src.txt", 0644), 0);
    cred_set_current((struct cred){ UID_USER, GID_USERS, 0 });
    const char *text = said(cmd_cp, DIR "/src.txt " DIR "/roots.txt");
    cred_set_current(CRED_ROOT);
    KCHECK(strstr(text, "Copied ") == NULL);
    KCHECK(vfs_stat(DIR "/roots.txt", &info) == 0 && info.uid == 0);
    KCHECK(holds(DIR "/roots.txt", "old"));
    KCHECK(!temporary_left(DIR));

    /* A link as the destination: the file it names gets the copy; a link
     * to nothing is refused, nothing made at its target. */
    KCHECK_EQ(put(DIR "/target.txt", "t"), 0);
    KCHECK_EQ(vfs_symlink(DIR "/target.txt", DIR "/lnk"), 0);
    KCHECK(says_part(cmd_cp, DIR "/src.txt " DIR "/lnk", "Copied "));
    KCHECK(holds(DIR "/target.txt", "new"));
    KCHECK(vfs_lstat(DIR "/lnk", &info) == 0 && info.type == FILE_TYPE_LINK);
    KCHECK_EQ(vfs_symlink(DIR "/none.txt", DIR "/dangling"), 0);
    said(cmd_cp, DIR "/src.txt " DIR "/dangling");
    KCHECK(!exists(DIR "/none.txt"));
    KCHECK(vfs_lstat(DIR "/dangling", &info) == 0 && info.type == FILE_TYPE_LINK);

    static const char *const gone[] = { "/src.txt", "/hers.txt", "/roots.txt", "/target.txt",
                                        "/lnk", "/dangling" };
    for (size_t i = 0; i < sizeof gone / sizeof gone[0]; i++) {
        char path[FILE_PATH_MAX];
        ksnprintf(path, sizeof path, DIR "%s", gone[i]);
        vfs_unlink(path);
    }
    cred_set_current(saved);
    clean();
}

/* Review r3, finding 9: a whole-file write went through a fixed PATH.new,
 * opened to truncate and following links: an unrelated file of that name
 * was emptied and taken, a link there written through. */
KTEST(shell_whole_file_write_never_takes_an_existing_dot_new)
{
    clean();
    struct cred saved = cred_set_current(CRED_ROOT);
    vfs_mkdir(DIR);
    KCHECK_EQ(put(DIR "/w.txt", "w"), 0);
    KCHECK_EQ(put(DIR "/w.txt.new", "unrelated"), 0);
    KCHECK_EQ(put(DIR "/victim.txt", "victim"), 0);
    KCHECK_EQ(shell_write_file("echo", DIR "/w.txt", "fresh", 5, false, ""), 0);
    KCHECK(holds(DIR "/w.txt", "fresh"));
    KCHECK(holds(DIR "/w.txt.new", "unrelated"));

    /* A link at PATH.new: never followed. */
    KCHECK_EQ(vfs_unlink(DIR "/w.txt.new"), 0);
    KCHECK_EQ(vfs_symlink(DIR "/victim.txt", DIR "/w.txt.new"), 0);
    KCHECK_EQ(shell_write_file("echo", DIR "/w.txt", "again", 5, false, ""), 0);
    KCHECK(holds(DIR "/w.txt", "again"));
    KCHECK(holds(DIR "/victim.txt", "victim"));
    /* The kernel's own fixed-name saves refuse the link too. */
    KCHECK_EQ(vfs_save_atomic(DIR "/w.txt", "x", 1, 0), -ELOOP);
    KCHECK(holds(DIR "/victim.txt", "victim") && holds(DIR "/w.txt", "again"));
    KCHECK(!temporary_left(DIR));

    vfs_unlink(DIR "/w.txt.new");
    vfs_unlink(DIR "/w.txt");
    vfs_unlink(DIR "/victim.txt");
    cred_set_current(saved);
    clean();
}

/* A FAT32 repair never writes a disk on the NVMe SSD, whatever the boot
 * options say (as the help promises, and as the exFAT repair already
 * did): here a RAM disk that says it is one. */
KTEST(shell_fsck_never_repairs_a_disk_on_the_nvme_ssd)
{
    struct cred saved = cred_set_current(CRED_ROOT);
    struct block_device *dev = fat_ramdisk("ktfb3");
    KCHECK(dev != NULL);
    if (dev == NULL) {
        cred_set_current(saved);
        return;
    }
    char where[FILE_PATH_MAX];
    KCHECK_EQ(storage_mount_named_at("ktfb3", "/ktfbnv", where), 0);
    uint8_t bus = dev->bus;
    dev->bus = BLOCK_BUS_NVME;
    uint64_t written = dev->sectors_written;
    KCHECK(says_part(cmd_fsck, "/ktfbnv repair", "can't repair /ktfbnv: it is on the NVMe SSD"));
    KCHECK_EQ(dev->sectors_written, written);
    KCHECK(says_part(cmd_fsck, "/ktfbnv", "No problems found."));      /* a check reads */
    dev->bus = bus;
    KCHECK(says_part(cmd_fsck, "/ktfbnv repair", "No problems found."));
    drop_ramdisk(dev, "/ktfbnv");
    vfs_rmdir("/ktfbnv");
    cred_set_current(saved);
}
