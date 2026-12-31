/*
 * files.c - shell commands for files, directories and disks.
 *
 *   pwd, cd DIR                      where am I / go somewhere
 *   ls [-l] [PATH...]                list a directory (or show a file);
 *                                    -l adds permissions and owners
 *   cat FILE...                      print files
 *   echo TEXT > FILE, >> FILE        write (or append) a line to a file
 *   touch FILE                       create an empty file
 *   cp FROM TO, mv FROM TO           copy, move or rename
 *   ln [-s] TARGET NAME              a hard link (-s: a symbolic link)
 *   readlink PATH                    what a symbolic link points to
 *   rm [-r] PATH..., mkdir, rmdir    delete, make directories
 *   df, sync                         free space; write everything to disk
 *   disks, lspci                     what hardware is there
 *   mount DEV [DIR], umount DIR      attach / detach a FAT32 volume
 *   format DEV [LABEL]               erase a disk and make it FAT32
 *   fsck [DIR|DEV] [repair]          check (and fix) a FAT or exFAT volume
 *                                    (exFAT: fsck_cmds.c)
 *   shutdown                         save everything and power off
 *
 * Paths can be relative to the working directory: with cwd /disk,
 * "notes.txt" means /disk/notes.txt. Names with spaces go in quotes:
 * cat "my notes.txt".
 */
#include "shell/files.h"
#include "shell/fsck_cmds.h"
#include "shell/disk_cmds.h"
#include "shell/users.h"
#include "shell/common.h"
#include "shell/jobs.h"
#include "shell/power.h"
#include "fs/vfs.h"
#include "fs/fat.h"
#include "fs/ext4.h"
#include "fs/storage.h"
#include "block/block.h"
#include "drivers/pci.h"
#include "drivers/timer.h"
#include "drivers/acpi.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/io.h"
#include "mm/kheap.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/safe_name.h"
#include "lib/errno.h"
#include "lib/time.h"
#include "proc/cred.h"
#include "proc/syscall_volume.h"
#include "abi/volume.h"

#define MAX_WORDS     16
#define COPY_BUFFER   (64u * 1024)
#define MAX_LISTED    8192                  /* entries ls sorts at most       */
#define MAX_DEPTH     32                    /* rm -r nesting                  */
#define MAX_DEVICES   64

/* Split args into words; prints a message and returns -1 on bad quoting. */
static int words_of(const char *args, char *line, const char **words, const char *command)
{
    strlcpy(line, args, SHELL_LINE_MAX);
    int count = shell_split(line, words, MAX_WORDS);
    if (count < 0)
        kprintf("%s: too many arguments, or a missing \"\n", command);
    return count;
}

/* For what isn't a path (a device name, a typed word that can't be one). */
static void complain(const char *command, const char *what, int err)
{
    kprintf("%s: %s: %s\n", command, what, error_name(err));
}

/* A path typed by the user: made absolute, or said why not. */
static bool typed_path(const char *command, const char *typed, char *path)
{
    int err = shell_path(typed, path);
    if (err < 0)
        complain(command, typed, err);
    return err == 0;
}

/* "12 KiB", "3.4 MiB", "1.2 GiB" */
static void human_size(uint64_t bytes, char *out, size_t size)
{
    shell_size_text(bytes, out, size);
}

static void format_date(int64_t t, char out[20])
{
    if (t == 0) {
        strlcpy(out, "                ", 20);
        return;
    }
    struct date_time dt;
    time_from_unix(t, &dt);
    ksnprintf(out, 20, "%04d-%02u-%02u %02u:%02u", dt.year, dt.month, dt.day, dt.hour,
              dt.minute);
}

/* The last part of a path: "/disk/a/b.txt" -> "b.txt". */
static const char *base_name(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

/* ------------------------------------------------------------ pwd, cd -- */

void cmd_pwd(const char *args)
{
    (void)args;
    kprintf("%s\n", shell_cwd());
}

void cmd_cd(const char *args)
{
    char line[SHELL_LINE_MAX];
    const char *words[MAX_WORDS];
    int count = words_of(args, line, words, "cd");
    if (count < 0)
        return;
    if (count > 1) {
        kprintf("Usage: cd [directory]\n");
        return;
    }
    /* No message when it works: the prompt shows the folder. */
    const char *where = count == 0 ? "/" : words[0];
    char path[FILE_PATH_MAX];
    if (!typed_path("cd", where, path))
        return;
    int err = shell_set_cwd(path);
    if (err < 0)
        shell_fail("cd", "go into", path, err);
}

/* ------------------------------------------------------------------ ls -- */

/*
 * One line of `ls`. The long form (`ls -l`) puts the permissions and the
 * owner in front, as Unix does:
 *
 *   drwxr-xr-x  user   users        <DIR>  2026-12-04 10:31  docs/
 *   -rw-r--r--  user   users          120  2026-12-04 10:30  notes.txt
 *   lrwxrwxrwx  user   users            9  2026-12-04 10:32  todo -> notes.txt
 *
 * `path` is where the entry is (for a link's target), or NULL.
 */
static void print_entry(const struct file_entry *e, const char *path, bool long_format)
{
    char date[20], size[16];
    format_date(e->modified, date);
    if (e->type == FILE_TYPE_DIR)
        strlcpy(size, "<DIR>", sizeof size);
    else
        ksnprintf(size, sizeof size, "%lu", e->size);
    if (long_format) {
        char mode[11], user[16], group[16];
        mode_string(e->type, e->mode, mode);
        kprintf("  %s  %-9s %-9s ", mode, account_user_name(e->uid, user, sizeof user),
                account_group_name(e->gid, group, sizeof group));
    }
    /* Names and link targets come from a disk: control bytes in them are
     * shown as text, never sent to the terminal (audit 13, lib/safe_name.h:
     * an ext4 name may clear the console and draw a fake prompt). The
     * buffers are on the heap: a target escaped may be 4x FILE_PATH_MAX. */
    char *name = kmalloc(SAFE_NAME_SIZE(FILE_NAME_MAX) + FILE_PATH_MAX +
                         SAFE_NAME_SIZE(FILE_PATH_MAX));     /* one allocation */
    if (name == NULL) {
        kprintf("  %12s  %s  (out of memory to show the name)\n", size, date);
    } else {
        char *target = name + SAFE_NAME_SIZE(FILE_NAME_MAX);
        char *shown = target + FILE_PATH_MAX;
        safe_name(e->name, name, SAFE_NAME_SIZE(FILE_NAME_MAX));
        if (e->type == FILE_TYPE_LINK && path != NULL && vfs_readlink(path, target) >= 0) {
            safe_name(target, shown, SAFE_NAME_SIZE(FILE_PATH_MAX));
            kprintf("  %12s  %s  %s -> %s\n", size, date, name, shown);
        } else {
            kprintf("  %12s  %s  %s%s\n", size, date, name,
                    e->type == FILE_TYPE_DIR ? "/" : "");
        }
    }
    kfree(name);
}

/* Directories first, then by name (ignoring case). */
static int compare_entries(const struct file_entry *a, const struct file_entry *b)
{
    if (a->type != b->type)
        return a->type == FILE_TYPE_DIR ? -1 : 1;
    for (size_t i = 0;; i++) {
        char x = a->name[i], y = b->name[i];
        if (x >= 'A' && x <= 'Z') x = (char)(x + 32);
        if (y >= 'A' && y <= 'Z') y = (char)(y + 32);
        if (x != y || x == '\0')
            return (unsigned char)x - (unsigned char)y;
    }
}

static void sort_entries(struct file_entry *list, size_t count)
{
    /* Shell sort: simple, no recursion, fast enough for a directory. */
    for (size_t gap = count / 2; gap > 0; gap /= 2) {
        for (size_t i = gap; i < count; i++) {
            struct file_entry t = list[i];
            size_t j = i;
            while (j >= gap && compare_entries(&list[j - gap], &t) > 0) {
                list[j] = list[j - gap];
                j -= gap;
            }
            list[j] = t;
        }
    }
}

static void list_directory(const char *path, bool long_format)
{
    struct vfs_file *dir;
    int err = vfs_open(path, FILE_READ | FILE_DIRECTORY, &dir);
    if (err < 0) {
        shell_fail("ls", "list", path, err);
        return;
    }
    size_t count = 0, capacity = 64;
    struct file_entry *list = kmalloc(capacity * sizeof *list);
    bool truncated = false;
    int r = list ? 0 : -ENOMEM;
    while (r == 0 || r == 1) {
        if (list == NULL)
            break;
        if (count == capacity) {
            struct file_entry *grown = capacity < MAX_LISTED
                ? krealloc(list, capacity * 2 * sizeof *list) : NULL;
            if (grown == NULL) {
                truncated = true;
                break;
            }
            list = grown;
            capacity *= 2;
        }
        r = vfs_readdir(dir, &list[count]);
        if (r == 1)
            count++;
        else
            break;
    }
    vfs_close(dir);
    if (r < 0)
        shell_fail("ls", "list", path, r);
    if (list == NULL)
        return;
    if (count == 0 && r >= 0) {
        kprintf("  The folder is empty.\n");
        kfree(list);
        return;
    }
    sort_entries(list, count);
    uint64_t mark = shell_break_mark();
    uint64_t total = 0;
    size_t files = 0;
    char *entry_path = kmalloc(FILE_PATH_MAX);
    for (size_t i = 0; i < count && !shell_break_pressed(mark); i++) {
        bool named = entry_path != NULL &&
            (size_t)ksnprintf(entry_path, FILE_PATH_MAX, "%s/%s",
                              strcmp(path, "/") == 0 ? "" : path, list[i].name) < FILE_PATH_MAX;
        print_entry(&list[i], named ? entry_path : NULL, long_format);
        if (list[i].type != FILE_TYPE_DIR) {          /* files and links */
            files++;
            total += list[i].type == FILE_TYPE_FILE ? list[i].size : 0;
        }
    }
    kfree(entry_path);
    char size[16];
    human_size(total, size, sizeof size);
    kprintf("  %lu file(s), %s; %lu dir(s)%s\n", (uint64_t)files, size,
            (uint64_t)(count - files), truncated ? " (list cut short)" : "");
    kfree(list);
}

void cmd_ls(const char *args)
{
    char line[SHELL_LINE_MAX];
    const char *words[MAX_WORDS];
    int count = words_of(args, line, words, "ls");
    if (count < 0)
        return;
    /* Options first: "-l" (long). Anything else starting with '-' is a
     * mistake, said as such - not "no such file '-x'". */
    bool long_format = false;
    int first = 0;
    for (; first < count && words[first][0] == '-' && words[first][1] != '\0'; first++) {
        if (strcmp(words[first], "-l") == 0) {
            long_format = true;
        } else {
            kprintf("ls: unknown option '%s'. Usage: ls [-l] [path...]\n", words[first]);
            return;
        }
    }
    if (first == count) {
        list_directory(shell_cwd(), long_format);
        return;
    }
    for (int i = first; i < count; i++) {
        char path[FILE_PATH_MAX];
        struct file_info info;
        if (!typed_path("ls", words[i], path))
            continue;
        int err = vfs_lstat(path, &info);
        /* A link to a folder lists the folder (as `ls` does on Unix);
         * any other link is shown as itself, "name -> target". */
        struct file_info followed;
        if (err == 0 && info.type == FILE_TYPE_LINK && vfs_stat(path, &followed) == 0 &&
            followed.type == FILE_TYPE_DIR)
            info = followed;
        if (err < 0) {
            shell_fail("ls", "list", path, err);
            continue;
        }
        if (count - first > 1)
            kprintf("%s:\n", path);
        if (info.type == FILE_TYPE_DIR) {
            list_directory(path, long_format);
        } else {
            struct file_entry e = { .type = info.type, .size = info.size,
                                    .modified = info.modified, .mode = info.mode,
                                    .uid = info.uid, .gid = info.gid };
            strlcpy(e.name, base_name(path), sizeof e.name);
            print_entry(&e, path, long_format);
        }
    }
}

/* ----------------------------------------------------------------- cat -- */

void cmd_cat(const char *args)
{
    char line[SHELL_LINE_MAX];
    const char *words[MAX_WORDS];
    int count = words_of(args, line, words, "cat");
    if (count <= 0) {
        if (count == 0)
            kprintf("Usage: cat <file>...\n");
        return;
    }
    char *buffer = kmalloc(4096);
    if (buffer == NULL)
        return;
    uint64_t mark = shell_break_mark();
    for (int i = 0; i < count && !shell_break_pressed(mark); i++) {
        char path[FILE_PATH_MAX];
        struct vfs_file *file;
        if (!typed_path("cat", words[i], path))
            continue;
        int err = vfs_open(path, FILE_READ, &file);
        if (err == -EISDIR) {
            kprintf("cat: %s is a folder ('ls %s' lists it)\n", path, words[i]);
            continue;
        }
        if (err < 0) {
            shell_fail("cat", "read", path, err);
            continue;
        }
        long n;
        char last = '\n';
        while ((n = vfs_read(file, buffer, 4096)) > 0 && !shell_break_pressed(mark)) {
            console_write(buffer, (size_t)n);
            last = buffer[n - 1];
        }
        if (n < 0)
            shell_fail("cat", "read", path, (int)n);
        if (last != '\n')
            kprintf("\n");                  /* keep the prompt on its own line */
        vfs_close(file);
    }
    kfree(buffer);
}

/* ---------------------------------------------------- echo, touch -- */

/* echo TEXT [> FILE | >> FILE] */
void cmd_echo(const char *args)
{
    const char *redirect = NULL;
    bool in_quotes = false;
    for (const char *p = args; *p; p++) {
        if (*p == '"')
            in_quotes = !in_quotes;
        else if (*p == '>' && !in_quotes) {
            redirect = p;
            break;
        }
    }
    if (redirect == NULL) {
        kprintf("%s\n", args);
        return;
    }
    bool append = redirect[1] == '>';
    char text[SHELL_LINE_MAX];
    size_t length = (size_t)(redirect - args);
    while (length > 0 && args[length - 1] == ' ')
        length--;
    if (length >= sizeof text - 1)
        length = sizeof text - 2;
    memcpy(text, args, length);
    text[length++] = '\n';
    text[length] = '\0';

    char line[SHELL_LINE_MAX];
    const char *words[MAX_WORDS];
    int count = words_of(redirect + (append ? 2 : 1), line, words, "echo");
    if (count != 1) {
        if (count >= 0)
            kprintf("Usage: echo <text> > <file>   (or >> to add to the end)\n");
        return;
    }
    shell_write_file("echo", words[0], text, length, append, "");
}

/* touch: create an empty file. One that exists is left as it is (the
 * file systems keep no separate "touched" time to set). */
void cmd_touch(const char *args)
{
    char line[SHELL_LINE_MAX];
    const char *words[MAX_WORDS];
    int count = words_of(args, line, words, "touch");
    if (count == 0)
        kprintf("Usage: touch <file>...\n");
    for (int i = 0; i < count; i++) {
        char path[FILE_PATH_MAX];
        struct vfs_file *file;
        struct file_info info;
        if (!typed_path("touch", words[i], path))
            continue;
        if (vfs_stat(path, &info) == 0) {
            kprintf("%s already exists%s; it was left as it is\n", path,
                    info.type == FILE_TYPE_DIR ? " (a folder)" : "");
            continue;
        }
        int err = vfs_open(path, FILE_WRITE | FILE_CREATE, &file);
        if (err == 0) {
            vfs_close(file);
            kprintf("Created %s\n", path);
        } else {
            shell_fail("touch", "create", path, err);
        }
    }
}

/* ------------------------------------------------------------- cp, mv -- */

/*
 * Copy one file, the safe way (docs/SAFE_SAVING.md; audit 13): into a new
 * file next to the destination, synced, then put in its place with
 * vfs_replace. After a power cut or a failure at any point the
 * destination is its whole old self or the whole copy - never the old
 * one emptied and half written over, as when it was truncated in place.
 * (As with any safe save, other hard links of an old destination keep the
 * old contents.)
 *
 * The new file is made PRIVATE (0600) under a fresh name no one uses
 * (vfs_temp_beside); only once the data is on the disk does it get the
 * old destination's mode and owner (root copying over alice's file keeps
 * it alice's), then it takes the name (vfs_temp_settle). Review r3,
 * findings 7 and 8: it was made with the default mode, so another account
 * could open it - and keep the open - while a 0600 secret went in, and a
 * mode or owner that couldn't be set was ignored, leaving the file wider
 * open or root's. Now that fails the copy, the destination untouched -
 * except on FAT and exFAT, which keep no mode or owner per file (the
 * place decides: -ENOSYS is not a failure there).
 *
 * A destination that is a symbolic link is written THROUGH, as before:
 * the file it names is replaced, with that file's mode and owner; a link
 * to nothing is refused (-ENOENT) rather than made into a file.
 *
 * A destination that exists is opened first, without changing it, and
 * compared with the source: different paths can name the same file - on
 * FAT "a.txt" and "A.TXT", or a long name and its 8.3 alias
 * ("LONGFI~1.TXT"). That is refused (-EINVAL): copying a file over
 * itself would only waste the time.
 */
static int copy_file(const char *from, const char *typed_to, uint64_t *copied, bool *reading)
{
    struct vfs_file *in, *out;
    *copied = 0;
    *reading = true;
    int err = vfs_open(from, FILE_READ, &in);
    if (err < 0)
        return err;
    *reading = false;
    char *to = kmalloc(2 * FILE_PATH_MAX);
    if (to == NULL) {
        vfs_close(in);
        return -ENOMEM;
    }
    char *temporary = to + FILE_PATH_MAX;
    struct file_info existing;
    err = vfs_realpath(typed_to, true, to);         /* a link: the file it names */
    bool replacing = err == 0 && vfs_stat(to, &existing) == 0;
    if (err == 0 && !replacing) {
        struct file_info link;
        if (vfs_lstat(typed_to, &link) == 0 && link.type == FILE_TYPE_LINK)
            err = -ENOENT;              /* a link to nothing */
    }
    if (err == 0 && replacing) {
        err = vfs_open(to, FILE_WRITE, &out);       /* no CREATE, no truncation */
        if (err == 0) {
            bool same = out->fs == in->fs && out->node == in->node;
            vfs_close(out);
            if (same)
                err = -EINVAL;          /* the same file under another name */
        }
    }
    /* The new file: in the destination's folder (vfs_replace stays on one
     * volume), private, under a name no one else uses. */
    if (err == 0)
        err = vfs_temp_beside(to, "copying", temporary, &out);
    if (err < 0) {
        kfree(to);
        vfs_close(in);
        return err;
    }
    uint8_t *buffer = kmalloc(COPY_BUFFER);
    if (buffer == NULL)
        err = -ENOMEM;
    uint64_t mark = shell_break_mark();
    while (err == 0) {
        long n = vfs_read(in, buffer, COPY_BUFFER);
        if (n <= 0) {
            err = (int)n;
            *reading = n < 0;
            break;
        }
        long w = vfs_write(out, buffer, (size_t)n);
        if (w < 0)
            err = (int)w;
        else if (w < n)
            err = -ENOSPC;
        else
            *copied += (uint64_t)w;
        if (err == 0 && shell_break_pressed(mark))
            err = -EINTR;
    }
    kfree(buffer);
    vfs_close(in);
    if (err == 0)
        err = vfs_file_sync(out);       /* on the disk before it takes the name */
    if (err == 0) {
        /* (Settled while still open, then closed: vfs_temp_settle.) */
        err = vfs_temp_settle(out, temporary, to,
                              replacing ? existing.mode & FILE_MODE_BITS : VFS_NEW_FILE_MODE,
                              replacing, replacing ? existing.uid : 0,
                              replacing ? existing.gid : 0);
    } else {
        vfs_close(out);
        vfs_unlink(temporary);          /* the destination is as it was */
    }
    kfree(to);
    return err;
}

/* Work out the source and destination paths. "cp a.txt dir" means
 * dir/a.txt. Returns false (after a message) on error. */
static bool two_paths(const char *command, const char *args, char *from, char *to,
                      struct file_info *from_info)
{
    char line[SHELL_LINE_MAX];
    const char *words[MAX_WORDS];
    int count = words_of(args, line, words, command);
    if (count != 2) {
        if (count >= 0)
            kprintf("Usage: %s <from> <to>\n", command);
        return false;
    }
    if (!typed_path(command, words[0], from))
        return false;
    int err = vfs_lstat(from, from_info);       /* a link: itself */
    if (err < 0) {
        shell_fail(command, strcmp(command, "cp") == 0 ? "copy" : "move", from, err);
        return false;
    }
    err = shell_path(words[1], to);
    struct file_info info;
    if (err == 0 && vfs_stat(to, &info) == 0 && info.type == FILE_TYPE_DIR) {
        /* Into the directory, under the same name. */
        size_t length = strlen(to);
        const char *name = base_name(from);
        if (length + 1 + strlen(name) >= FILE_PATH_MAX)
            err = -ENAMETOOLONG;
        else
            ksnprintf(to + length, FILE_PATH_MAX - length, "%s%s",
                      length > 1 ? "/" : "", name);
    }
    if (err < 0) {
        complain(command, words[1], err);
        return false;
    }
    if (strcmp(from, to) == 0) {
        kprintf("%s: '%s' and '%s' are the same file\n", command, words[0], words[1]);
        return false;
    }
    return true;
}

/* A copy that failed for want of room: how much there is, and how much it
 * needed ("cp: no room on /disk3 (2.1 MiB free, 5 MiB needed)"). */
static void say_no_room(const char *command, const char *to, uint64_t needed)
{
    char volume[FILE_PATH_MAX], free_text[24], needed_text[24];
    struct fs_info info;
    if (!shell_volume_of(to, volume) || vfs_statfs(volume, &info) < 0) {
        shell_fail(command, "write", to, -ENOSPC);
        return;
    }
    shell_size_text(info.free_bytes, free_text, sizeof free_text);
    shell_size_text(needed, needed_text, sizeof needed_text);
    kprintf("%s: no room on %s for %s (%s free, %s needed)\n", command, volume, to, free_text,
            needed_text);
}

/* Why a copy failed: the source or the destination, and why. */
static void say_copy_failed(const char *command, const char *from, const char *to, int err,
                            bool reading, uint64_t size)
{
    if (err == -EINVAL)
        kprintf("%s: '%s' and '%s' are the same file\n", command, from, to);
    else if (err == -EINTR)
        kprintf("%s: stopped (Ctrl+C) before %s was copied whole\n", command, from);
    else if (reading)
        shell_fail(command, "read", from, err);
    else if (err == -ENOSPC)
        say_no_room(command, to, size);
    else
        shell_fail(command, "write", to, err);
}

void cmd_cp(const char *args)
{
    char from[FILE_PATH_MAX], to[FILE_PATH_MAX];
    struct file_info info;
    if (!two_paths("cp", args, from, to, &info))
        return;
    /* cp copies what a link points to (as on Unix). */
    if (info.type == FILE_TYPE_LINK && vfs_stat(from, &info) < 0) {
        kprintf("cp: %s is a link to nothing\n", from);
        return;
    }
    if (info.type == FILE_TYPE_DIR) {
        kprintf("cp: %s is a folder; cp copies files ('recover' copies whole folders)\n",
                from);
        return;
    }
    uint64_t copied;
    bool reading;
    int err = copy_file(from, to, &copied, &reading);
    if (err < 0) {
        say_copy_failed("cp", from, to, err, reading, info.size);
        return;
    }
    char size[24];
    shell_size_text(copied, size, sizeof size);
    kprintf("Copied %s to %s (%s)\n", from, to, size);
}

/* "Renamed a.txt to b.txt in /disk3" when the folder stays the same,
 * else "Moved /disk3/a.txt to /disk1/a.txt". */
static void say_moved(const char *from, const char *to)
{
    const char *a = strrchr(from, '/'), *b = strrchr(to, '/');
    size_t folder = (size_t)(a - from);
    if (folder == (size_t)(b - to) && strncmp(from, to, folder) == 0) {
        char where[FILE_PATH_MAX];
        strlcpy(where, folder == 0 ? "/" : from, folder == 0 ? 2 : folder + 1);
        kprintf("Renamed %s to %s in %s\n", a + 1, b + 1, where);
    } else {
        kprintf("Moved %s to %s\n", from, to);
    }
}

void cmd_mv(const char *args)
{
    char from[FILE_PATH_MAX], to[FILE_PATH_MAX];
    struct file_info info;
    if (!two_paths("mv", args, from, to, &info))
        return;
    int err = vfs_rename(from, to);
    if (err == -EXDEV && info.type == FILE_TYPE_LINK) {
        /* Another filesystem: the same link there, then this one goes. */
        char target[FILE_PATH_MAX];
        err = vfs_readlink(from, target);
        if (err >= 0)
            err = vfs_symlink(target, to);
        if (err == 0) {
            err = vfs_unlink(from);
            if (err < 0)
                vfs_unlink(to);
        }
    } else if (err == -EXDEV && info.type == FILE_TYPE_FILE) {
        /* Another filesystem: copy, then delete the original. */
        uint64_t copied;
        bool reading;
        err = copy_file(from, to, &copied, &reading);
        if (err < 0) {
            say_copy_failed("mv", from, to, err, reading, info.size);
            return;
        }
        err = vfs_unlink(from);
        if (err < 0) {
            vfs_unlink(to);                 /* don't leave two copies */
            shell_fail("mv", "delete", from, err);
            kprintf("    (so its copy on the other volume was deleted again: nothing moved)\n");
            return;
        }
    } else if (err == -EXDEV) {
        kprintf("mv: %s is a folder, and folders can't move to another volume "
                "('recover' copies one)\n", from);
        return;
    }
    if (err == 0) {
        say_moved(from, to);
        return;
    }
    /* Which of the two is in the way. */
    struct fs_info volume;
    bool from_read_only = vfs_statfs(from, &volume) == 0 && volume.read_only;
    if (err == -EINVAL)
        kprintf("mv: can't move the folder %s into itself\n", from);
    else if (err == -ENOENT || err == -ENOTDIR || err == -EEXIST || err == -ENOTEMPTY ||
             err == -EISDIR || (err == -EROFS && !from_read_only))
        shell_fail("mv", "move to", to, err);
    else
        shell_fail("mv", "move", from, err);
}

/* ---------------------------------------------------- ln, readlink -- */

void cmd_ln(const char *args)
{
    char line[SHELL_LINE_MAX];
    const char *words[MAX_WORDS];
    int count = words_of(args, line, words, "ln");
    if (count < 0)
        return;
    bool symbolic = count > 0 && strcmp(words[0], "-s") == 0;
    int first = symbolic ? 1 : 0;
    if (count - first != 2) {
        kprintf("Usage: ln TARGET NAME     a second name for a file (a hard link)\n"
                "       ln -s TARGET NAME  a symbolic link: NAME points to TARGET\n");
        return;
    }
    char name[FILE_PATH_MAX];
    int err = shell_path(words[first + 1], name);
    struct file_info info;
    /* "ln -s a.txt docs" means docs/a.txt, like cp. */
    if (err == 0 && vfs_stat(name, &info) == 0 && info.type == FILE_TYPE_DIR) {
        const char *base = base_name(words[first]);
        size_t length = strlen(name);
        if (base[0] == '\0' || length + 1 + strlen(base) >= FILE_PATH_MAX)
            err = -ENAMETOOLONG;
        else
            ksnprintf(name + length, FILE_PATH_MAX - length, "%s%s", length > 1 ? "/" : "",
                      base);
    }
    if (err < 0) {
        complain("ln", words[first + 1], err);
        return;
    }
    char existing[FILE_PATH_MAX] = "";
    if (symbolic) {
        /* The target is kept as typed: relative to the link's folder. */
        err = vfs_symlink(words[first], name);
    } else {
        if (!typed_path("ln", words[first], existing))
            return;
        err = vfs_link(existing, name);
        if (err == -EPERM && vfs_stat(existing, &info) == 0 && info.type == FILE_TYPE_DIR) {
            kprintf("ln: %s is a folder: only files get hard links (ln -s makes a "
                    "symbolic one)\n", existing);
            return;
        }
        if (err < 0 && err != -EPERM && vfs_stat(existing, &info) < 0) {
            shell_fail("ln", "link to", existing, err);
            return;
        }
    }
    if (err == -EPERM)
        kprintf("ln: %s: not allowed (this disk may have no links, or the file isn't yours)\n",
                name);
    else if (err < 0)
        shell_fail("ln", "make", name, err);
    else if (symbolic)
        kprintf("Linked %s -> %s (a symbolic link)\n", name, words[first]);
    else
        kprintf("Linked %s to %s: one file, two names now\n", name, existing);
}

void cmd_readlink(const char *args)
{
    char line[SHELL_LINE_MAX];
    const char *words[MAX_WORDS];
    int count = words_of(args, line, words, "readlink");
    if (count <= 0) {
        if (count == 0)
            kprintf("Usage: readlink PATH...   what a symbolic link points to\n");
        return;
    }
    for (int i = 0; i < count; i++) {
        char path[FILE_PATH_MAX], target[FILE_PATH_MAX];
        if (!typed_path("readlink", words[i], path))
            continue;
        int err = vfs_readlink(path, target);
        if (err == -EINVAL)
            kprintf("readlink: %s is not a symbolic link\n", path);
        else if (err < 0)
            shell_fail("readlink", "read", path, err);
        else
            kprintf("%s\n", target);
    }
}

/* ------------------------------------------------ rm, mkdir, rmdir -- */

/* Is `place` `path` itself or inside it ("/a" holds "/a" and "/a/x", not
 * "/ab"; a trailing '/' on `place` ignored)? */
static bool path_holds(const char *path, const char *place)
{
    size_t length = strlen(path);
    if (strcmp(path, "/") == 0)
        return place[0] == '/';
    return strncmp(place, path, length) == 0 &&
           (place[length] == '\0' || place[length] == '/');
}

/* Is a volume (or a bind mount) shown at `path` or anywhere inside it, or
 * is the folder a bind mount shows (its source: /vault/alice for
 * /home/alice) `path` or inside it? Its place in `found`. rm -r refuses
 * such a folder before deleting anything (audit 13): deleting "a folder"
 * must not empty another disk mounted inside it - a stick mounted at
 * /home/root/stick - nor what a home's bind mount shows (review r3,
 * finding 5). `path` is the REAL path (links resolved: finding 4); the
 * walk itself never crosses a mount either (remove_tree). A volume is
 * unmounted, never emptied by rm. */
static bool holds_a_mount(const char *path, char found[FILE_PATH_MAX])
{
    char *where = kmalloc(2 * FILE_PATH_MAX);
    if (where == NULL) {
        strlcpy(found, "(out of memory to check)", FILE_PATH_MAX);
        return true;                    /* can't tell: don't go in */
    }
    char *shows = where + FILE_PATH_MAX;
    bool held = false;
    struct filesystem *fs;
    for (size_t i = 0; !held && vfs_mount_at_index(i, where, &fs); i++)
        held = path_holds(path, where);
    for (size_t i = 0; !held && vfs_bind_at_index(i, where, shows); i++) {
        held = path_holds(path, where);
        if (!held && path_holds(path, shows)) {
            held = true;
            strlcpy(where, shows, FILE_PATH_MAX);
        }
    }
    if (held)
        strlcpy(found, where, FILE_PATH_MAX);
    kfree(where);
    return held;
}

/* One folder of the tree rm -r deletes: `rel` below the walk's base
 * (`top`: its real path, for the messages; "" is the base itself). */
struct rm_walk {
    struct vfs_file *base;
    const char      *top;
    uint64_t         removed;
    bool             said;
};

static void rm_walk_fail(struct rm_walk *w, const char *rel, int err)
{
    if (w->said)
        return;
    char *full = kmalloc(FILE_PATH_MAX);
    const char *shown = w->top;
    if (full != NULL && rel[0] != '\0') {
        ksnprintf(full, FILE_PATH_MAX, "%s/%s", strcmp(w->top, "/") ? w->top : "", rel);
        shown = full;
    }
    if (err == -EXDEV)
        kprintf("rm: %s is another volume (mounted there since the check): it was left; "
                "unmount it first\n", shown);
    else
        shell_fail("rm", "delete", shown, err);
    kfree(full);
    w->said = true;
}

/* Delete everything in the folder `rel` (below w->base), then the folder
 * itself unless it is the base. Every name is looked up BENEATH the base
 * (vfs_open_beneath and friends, fs/vfs.c "CONFINED LOOKUPS"), which was
 * opened FILE_NO_LINKS: a link in the tree is deleted itself, never
 * followed (a folder swapped for a link meanwhile fails, -ELOOP), and a
 * mount point - another volume, a bind mount - is never crossed (-EXDEV),
 * whatever was mounted after cmd_rm's check (review r3, findings 4, 6). */
static int remove_tree(struct rm_walk *w, const char *rel, int depth)
{
    if (depth > MAX_DEPTH)
        return -ENAMETOOLONG;
    /* Read the names first: deleting while reading a directory would make
     * some filesystems skip entries. */
    struct vfs_file *dir;
    int err = vfs_open_beneath(w->base, rel[0] != '\0' ? rel : ".",
                               FILE_READ | FILE_DIRECTORY | FILE_NOFOLLOW, &dir);
    if (err < 0)
        return err;
    struct file_entry *entry = kmalloc(sizeof *entry);
    char *names = NULL;
    size_t used = 0, capacity = 0;
    int r = entry ? 0 : -ENOMEM;
    while (r == 0 && (r = vfs_readdir(dir, entry)) == 1) {
        size_t length = strlen(entry->name) + 2;    /* type byte + name + '\0' */
        if (used + length > capacity) {
            size_t bigger = capacity ? capacity * 2 : 1024;
            while (bigger < used + length)
                bigger *= 2;
            char *grown = krealloc(names, bigger);
            if (grown == NULL) {
                r = -ENOMEM;
                break;
            }
            names = grown;
            capacity = bigger;
        }
        names[used] = entry->type == FILE_TYPE_DIR ? 'd' : 'f';
        memcpy(names + used + 1, entry->name, length - 1);
        used += length;
        r = 0;
    }
    vfs_close(dir);
    kfree(entry);
    err = r < 0 ? r : 0;

    char *child = err == 0 ? kmalloc(FILE_PATH_MAX) : NULL;
    if (err == 0 && child == NULL)
        err = -ENOMEM;
    for (size_t at = 0; err == 0 && at < used; at += strlen(names + at + 1) + 2) {
        const char *name = names + at + 1;
        if (ksnprintf(child, FILE_PATH_MAX, "%s%s%s", rel, rel[0] != '\0' ? "/" : "", name)
            >= FILE_PATH_MAX) {
            err = -ENAMETOOLONG;
            break;
        }
        if (names[at] == 'd') {
            err = remove_tree(w, child, depth + 1);
        } else {
            err = vfs_unlink_beneath(w->base, child);
            if (err == 0)
                w->removed++;
        }
        if (err < 0)
            rm_walk_fail(w, child, err);
    }
    kfree(child);
    kfree(names);
    if (err == 0 && rel[0] != '\0') {
        err = vfs_rmdir_beneath(w->base, rel);
        if (err == 0)
            w->removed++;
    }
    return err;
}

/* rm -r of the folder at the real path `top`: its tree, then itself. */
static int remove_folder(const char *top, uint64_t *removed, bool *said)
{
    struct rm_walk w = { .top = top };
    int err = vfs_open(top, FILE_READ | FILE_DIRECTORY | FILE_NOFOLLOW | FILE_NO_LINKS,
                       &w.base);
    if (err == 0) {
        err = remove_tree(&w, "", 0);
        vfs_close(w.base);
    }
    if (err == 0) {
        err = vfs_rmdir(top);
        if (err == 0)
            w.removed++;
    }
    *removed = w.removed;
    *said = w.said;
    return err;
}

void cmd_rm(const char *args)
{
    char line[SHELL_LINE_MAX];
    const char *words[MAX_WORDS];
    int count = words_of(args, line, words, "rm");
    if (count < 0)
        return;
    bool recursive = count > 0 && strcmp(words[0], "-r") == 0;
    if (count == (recursive ? 1 : 0)) {
        kprintf("Usage: rm [-r] <path>...   (-r: also folders, with everything in them)\n");
        return;
    }
    for (int i = recursive ? 1 : 0; i < count; i++) {
        char path[FILE_PATH_MAX];
        struct file_info info;
        if (!typed_path("rm", words[i], path))
            continue;
        int err = vfs_lstat(path, &info);       /* a link goes, not what it names */
        if (err < 0) {
            shell_fail("rm", "delete", path, err);
            continue;
        }
        /* The real path (review r3, finding 4): links on the way resolved,
         * the last part not followed - what is checked below is what
         * gets deleted (/home/root/l/mnt with l -> / is /mnt). */
        char real[FILE_PATH_MAX];
        err = vfs_realpath(path, false, real);
        if (err < 0) {
            shell_fail("rm", "delete", path, err);
            continue;
        }
        strlcpy(path, real, sizeof path);
        if (info.type == FILE_TYPE_DIR && !recursive) {
            kprintf("rm: %s is a folder: use rmdir (an empty one), or rm -r (with "
                    "everything in it)\n", path);
            continue;
        }
        if (info.type != FILE_TYPE_DIR) {
            err = vfs_unlink(path);
            if (err < 0)
                shell_fail("rm", "delete", path, err);
            else
                kprintf("Deleted %s\n", path);
            continue;
        }
        /* Never the whole tree, never a volume itself (audit 13; GNU rm's
         * --preserve-root does the first): a typo must not erase every
         * disk, and a mounted volume is unmounted, not emptied. */
        if (strcmp(path, "/") == 0) {
            kprintf("rm: refusing to delete / (every volume is under it)\n");
            continue;
        }
        char mounted[FILE_PATH_MAX];
        if (holds_a_mount(path, mounted)) {
            kprintf("rm: %s holds a mounted volume (%s): unmount it first ('umount %s'); "
                    "nothing was deleted\n", path, mounted, mounted);
            continue;
        }
        /* Never pull the working directory out from under the shell. */
        size_t length = strlen(path);
        const char *cwd = shell_cwd();
        if (strncmp(cwd, path, length) == 0 && (cwd[length] == '/' || cwd[length] == '\0')) {
            shell_set_cwd(path);            /* then up to its parent */
            shell_set_cwd("..");
        }
        uint64_t removed = 0;
        bool said = false;
        err = remove_folder(path, &removed, &said);
        if (err == 0 && removed <= 1)
            kprintf("Deleted the folder %s (it was empty)\n", path);
        else if (err == 0)
            kprintf("Deleted the folder %s and everything in it (%lu item%s)\n", path,
                    removed - 1, removed == 2 ? "" : "s");
        else if (!said)
            shell_fail("rm", "delete", path, err);
        else if (removed > 0)
            kprintf("rm: %s is not deleted whole: %lu item%s in it went before that\n", path,
                    removed, removed == 1 ? "" : "s");
        else
            kprintf("rm: %s is not deleted: nothing in it went\n", path);
    }
}

void cmd_mkdir(const char *args)
{
    char line[SHELL_LINE_MAX];
    const char *words[MAX_WORDS];
    int count = words_of(args, line, words, "mkdir");
    if (count == 0)
        kprintf("Usage: mkdir <folder>...\n");
    for (int i = 0; i < count; i++) {
        char path[FILE_PATH_MAX];
        if (!typed_path("mkdir", words[i], path))
            continue;
        int err = vfs_mkdir(path);
        if (err < 0)
            shell_fail("mkdir", "create", path, err);
        else
            kprintf("Created the folder %s\n", path);
    }
}

void cmd_rmdir(const char *args)
{
    char line[SHELL_LINE_MAX];
    const char *words[MAX_WORDS];
    int count = words_of(args, line, words, "rmdir");
    if (count == 0)
        kprintf("Usage: rmdir <folder>...   (an empty one; 'rm -r' deletes a full one)\n");
    for (int i = 0; i < count; i++) {
        char path[FILE_PATH_MAX];
        struct file_info info;
        if (!typed_path("rmdir", words[i], path))
            continue;
        if (vfs_lstat(path, &info) == 0 && info.type != FILE_TYPE_DIR) {
            kprintf("rmdir: %s is a %s, not a folder: use rm\n", path,
                    info.type == FILE_TYPE_LINK ? "link" : "file");
            continue;
        }
        /* Not left standing in a folder that is gone (as rm -r). */
        char saved[FILE_PATH_MAX];
        strlcpy(saved, shell_cwd(), sizeof saved);
        size_t length = strlen(path);
        bool inside = strncmp(saved, path, length) == 0 &&
                      (saved[length] == '/' || saved[length] == '\0');
        if (inside) {
            shell_set_cwd(path);
            shell_set_cwd("..");
        }
        int err = vfs_rmdir(path);
        if (err < 0 && inside)
            shell_set_cwd(saved);
        if (err == -ENOTEMPTY)
            kprintf("rmdir: %s is not empty ('rm -r %s' deletes it with everything in it)\n",
                    path, words[i]);
        else if (err < 0)
            shell_fail("rmdir", "remove", path, err);
        else
            kprintf("Removed the folder %s\n", path);
    }
}

/* ------------------------------------------------------------ df, sync -- */

void cmd_df(const char *args)
{
    (void)args;
    kprintf("  %-12s %-7s %10s %10s %10s  %-9s %s\n", "Mounted on", "Type", "Size", "Used",
            "Free", "Device", "Label");
    char path[FILE_PATH_MAX];
    struct filesystem *fs;
    for (size_t i = 0; vfs_mount_at_index(i, path, &fs); i++) {
        struct fs_info info;
        if (vfs_statfs(path, &info) < 0)
            continue;
        char size[16], used[16], free[16];
        human_size(info.total_bytes, size, sizeof size);
        human_size(info.total_bytes - info.free_bytes, used, sizeof used);
        human_size(info.free_bytes, free, sizeof free);
        kprintf("  %-12s %-7s %10s %10s %10s  %-9s %s%s\n", path, info.type, size, used, free,
                fs->device ? fs->device->name : "-", info.label,
                info.read_only ? " (read-only)" : "");
    }
    char target[FILE_PATH_MAX];
    for (size_t i = 0; vfs_bind_at_index(i, path, target); i++)
        kprintf("  %-12s shows %s\n", path, target);
}

void cmd_sync(const char *args)
{
    (void)args;
    int err = vfs_sync_all();
    int err2 = block_sync(NULL);
    if (err < 0 || err2 < 0)
        kprintf("sync: some data could not be written (%s)\n",
                error_name(err < 0 ? err : err2));
    else
        kprintf("All data written to the disks.\n");
}

/* --------------------------------------------------------- disks, lspci -- */

void cmd_disks(const char *args)
{
    (void)args;
    struct block_device *list[MAX_DEVICES];
    /* Each listed device comes with a reference, so a USB stick pulled
     * out meanwhile stays valid until we are done; the storage lock keeps
     * what is mounted where from changing while we print. */
    storage_lock();
    size_t count = block_get_all(list, MAX_DEVICES);
    if (count == 0) {
        storage_unlock();
        kprintf("No disks found. (In VMware: VM Settings > Add > Hard Disk > SATA.)\n");
        return;
    }
    kprintf("  %-10s %10s  %-28s %s\n", "Device", "Size", "Description", "Mounted on");
    for (size_t i = 0; i < count; i++) {
        struct block_device *d = list[i];
        char size[16], where[FILE_PATH_MAX];
        human_size(d->sectors * SECTOR_SIZE, size, sizeof size);
        if (storage_mount_point(d, where) < 0)
            strlcpy(where, storage_is_bitlocker(d) ? "BitLocker-protected"
                           : d->parent == NULL ? "" : "-", sizeof where);
        char serial[16] = "";
        uint32_t number = storage_volume_serial(d);
        if (number != 0)                    /* what a rule in disks.conf names */
            ksnprintf(serial, sizeof serial, " [%04X-%04X]", number >> 16, number & 0xffff);
        kprintf("  %s%-*s %10s  %-28s %s%s%s\n", d->parent ? "  " : "", d->parent ? 8 : 10,
                d->name, size, d->parent ? d->partition_type : d->model, where,
                d->read_only ? " (read-only)" : "", serial);
    }
    block_put_all(list, count);
    storage_unlock();
    struct block_cache_stats s;
    block_cache_stats(&s);
    kprintf("  Cache: %lu of %lu blocks used, %lu dirty, %lu%% hits, "
            "%lu read-ahead / %lu merged writes\n", s.blocks, s.max_blocks, s.dirty,
            s.hits + s.misses ? s.hits * 100 / (s.hits + s.misses) : 0,
            s.clustered_reads, s.clustered_writes);
}

void cmd_lspci(const char *args)
{
    (void)args;
    size_t count = pci_device_count();
    for (size_t i = 0; i < count; i++) {
        const struct pci_device *d = pci_device_at(i);
        char irq[16] = "";
        if (d->irq_pin != 0 && d->irq_line != 0xFF)
            ksnprintf(irq, sizeof irq, ", IRQ %u", d->irq_line);
        kprintf("  %02x:%02x.%u  %04x:%04x  %s (%s%s)\n", d->bus, d->slot, d->function,
                d->vendor_id, d->device_id, pci_class_name(d), pci_vendor_name(d->vendor_id),
                irq);
    }
    kprintf("  %lu device(s)\n", (uint64_t)count);
}

/* --------------------------------------------------- mount, umount -- */

/* Mount a device given by NAME: storage.c finds it under its lock, so a
 * stick pulled out at that moment is "no device", never a freed one. */
/* What this account may mount and eject: the kernel's own rule
 * (syscall_volume.c): root any drive, the person logged in their USB
 * drives, other accounts none. */
static int shell_volume_rights(void)
{
    struct cred me = cred_current();
    return volume_rights(&me);
}

static bool volume_refused(const char *command, int rights)
{
    if (rights != VOLUME_RIGHTS_NONE)
        return false;
    kprintf("%s: only root or the person logged in may (this account is neither)\n", command);
    return true;
}

static int mount_point_of(const char *word, char *path);

static void mount_one(const char *name, const char *path)
{
    char where[FILE_PATH_MAX];
    int rights = shell_volume_rights();
    if (volume_refused("mount", rights))
        return;
    if (rights != VOLUME_RIGHTS_ALL && path != NULL) {
        kprintf("mount: only root picks the directory; 'mount %s' mounts it at the next "
                "free /diskN\n", name);
        return;
    }
    int err = rights == VOLUME_RIGHTS_ALL ? storage_mount_named_at(name, path, where)
                                          : storage_mount_named(name, true, where);
    if (err == -EPERM) {
        kprintf("mount: %s isn't a USB drive; only root mounts the computer's own disks\n",
                name);
        return;
    }
    if (err == -ENODEV) {
        kprintf("mount: no device '%s' ('disks' lists them)\n", name);
        return;
    }
    if (err < 0 && storage_is_bitlocker_named(name)) {
        kprintf("mount: %s is BitLocker-protected (Windows' encryption): Kovalen can't "
                "read it\n", name);
        return;
    }
    if (err == -EBUSY && mount_point_of(name, where) == 0) {
        kprintf("%s is already mounted at %s\n", name, where);
        return;
    }
    if (err == -EINVAL) {
        kprintf("mount: %s holds no file system Kovalen can read (FAT, NTFS, exFAT, "
                "ext4); 'format %s' makes it FAT32\n", name, name);
        return;
    }
    if (err < 0) {
        complain("mount", name, err);
        return;
    }
    kprintf("%s mounted at %s\n", name, where);
}

void cmd_mount(const char *args)
{
    char line[SHELL_LINE_MAX];
    const char *words[MAX_WORDS];
    int count = words_of(args, line, words, "mount");
    if (count < 0)
        return;
    if (count == 0) {
        cmd_df("");
        return;
    }
    if (count > 2) {
        kprintf("Usage: mount <device> [directory]   ('disks' lists the devices)\n");
        return;
    }
    if (count == 2) {
        char path[FILE_PATH_MAX];
        int err = shell_path(words[1], path);
        if (err < 0) {
            complain("mount", words[1], err);
            return;
        }
        mount_one(words[0], path);
    } else {
        mount_one(words[0], NULL);
    }
}

/* Unmount; the shell's working directory moves out of it first. */
static int unmount_path(const char *path)
{
    size_t length = strlen(path);
    const char *cwd = shell_cwd();
    char saved[FILE_PATH_MAX];
    strlcpy(saved, cwd, sizeof saved);
    bool inside = strncmp(cwd, path, length) == 0 && (cwd[length] == '/' || cwd[length] == '\0');
    if (inside)
        shell_set_cwd("/");
    /* Root unmounts anything; the person logged in ejects their USB drives
     * (the kernel's rule, storage_eject refuses the rest). */
    int rights = shell_volume_rights();
    int err = rights == VOLUME_RIGHTS_ALL ? storage_unmount(path) : storage_eject(path, true);
    if (err < 0 && inside)
        shell_set_cwd(saved);
    return err;
}

/* A device name ("usb1p1": where it is mounted) or a directory, as an
 * absolute path. */
static int mount_point_of(const char *word, char *path)
{
    storage_lock();
    struct block_device *dev = block_get(word);
    bool is_device = dev != NULL;
    int err = dev ? storage_mount_point(dev, path) : 0;
    block_put(dev);
    storage_unlock();
    return is_device ? err : shell_path(word, path);
}

void cmd_umount(const char *args)
{
    char line[SHELL_LINE_MAX];
    const char *words[MAX_WORDS];
    int count = words_of(args, line, words, "umount");
    if (count != 1) {
        if (count >= 0)
            kprintf("Usage: umount <directory or device>\n");
        return;
    }
    if (volume_refused("umount", shell_volume_rights()))
        return;
    char path[FILE_PATH_MAX];
    struct fs_info info = { .device = "" };
    int err = mount_point_of(words[0], path);
    if (err == 0) {
        if (vfs_mounted_at(path) == NULL || vfs_statfs(path, &info) < 0)
            info.device[0] = '\0';
        err = unmount_path(path);
    }
    if (err == 0 && info.device[0] != '\0')
        kprintf("Unmounted %s (%s)\n", path, info.device);
    else if (err == 0)
        kprintf("Unmounted %s\n", path);
    else if (err == -EPERM)
        kprintf("umount: %s isn't a USB drive; only root unmounts the computer's own disks\n",
                words[0]);
    else if (err == -EBUSY)
        kprintf("umount: %s is in use (a program has files open there)\n", words[0]);
    else if (err == -EINVAL)
        kprintf("umount: nothing is mounted at %s\n", words[0]);
    else if (err < 0)
        complain("umount", words[0], err);
}

/* Eject: everything written, unmounted, and left unmounted (automount
 * skips it) until it is plugged in again - then the stick may be pulled
 * out. Root may eject any drive's volume, the person logged in their USB
 * drives (the kernel's rule, as the Files app's Eject). */
void cmd_eject(const char *args)
{
    char line[SHELL_LINE_MAX];
    const char *words[MAX_WORDS];
    int count = words_of(args, line, words, "eject");
    if (count != 1) {
        if (count >= 0)
            kprintf("Usage: eject <directory or device>   e.g. 'eject /disk1', 'eject usb1p1'"
                    " ('df' shows what is mounted)\n");
        return;
    }
    int rights = shell_volume_rights();
    if (volume_refused("eject", rights))
        return;
    char path[FILE_PATH_MAX];
    int err = mount_point_of(words[0], path);
    if (err == 0) {
        size_t length = strlen(path);
        const char *cwd = shell_cwd();
        if (strncmp(cwd, path, length) == 0 && (cwd[length] == '/' || cwd[length] == '\0'))
            shell_set_cwd("/");             /* not left standing in it */
        err = storage_eject(path, rights != VOLUME_RIGHTS_ALL);
    }
    if (err == 0)
        kprintf("%s is ejected: it is safe to remove now.\n", words[0]);
    else if (err == -EPERM)
        kprintf("eject: %s isn't a USB drive; only root ejects the computer's own disks\n",
                words[0]);
    else if (err == -EBUSY)
        kprintf("eject: %s is in use (a program has files open there)\n", words[0]);
    else if (err == -EINVAL)
        kprintf("eject: no drive is mounted at %s ('df' shows what is)\n", words[0]);
    else
        complain("eject", words[0], err);
}

/* -------------------------------------------------------------- format -- */

/* `format [--ext4] DEVICE [LABEL]`: the disk manager does it, exactly as
 * `disk format` / `disk new-table` + `disk create` and the Disks app do
 * (audit 13): the protected-partition question, the job rules, the
 * security log, and the disk bound by identity across the question. */
void cmd_format(const char *args)
{
    char line[SHELL_LINE_MAX];
    const char *words[MAX_WORDS];
    int count = words_of(args, line, words, "format");
    /* "--ext4" anywhere: Linux's file system instead of FAT32. */
    bool ext4 = false;
    for (int i = 0; i < count; i++)
        if (strcmp(words[i], "--ext4") == 0) {
            ext4 = true;
            for (int j = i; j + 1 < count; j++)
                words[j] = words[j + 1];
            count--;
            i--;
        }
    if (count < 1 || count > 2) {
        if (count >= 0)
            kprintf("Usage: format [--ext4] <device> [label]   e.g. 'format sata1 DATA'\n"
                    "  A whole disk gets one partition covering it, formatted FAT32\n"
                    "  (readable by Windows); a partition (sata1p1) is formatted as is.\n"
                    "  --ext4 makes Linux's ext4 instead (with a journal; Windows can't\n"
                    "  read it).\n");
        return;
    }
    if (!shell_is_root()) {
        kprintf("format: only root can change disks. Try 'sudo format %s'.\n", words[0]);
        return;
    }
    disk_format_device(words[0], count == 2 ? words[1] : NULL, ext4);
}

/* ---------------------------------------------------------------- fsck -- */

struct fsck_request {
    bool                     repair;
    bool                     ext4;      /* set by run_check: ext4_report holds it */
    char                     refusal[96];   /* run_check: why a repair may not write */
    struct fat_check_report  report;
    struct ext4_check_report ext4_report;
};

static int run_check(struct filesystem *fs, void *arg)
{
    struct fsck_request *request = arg;
    if (fs->type != NULL && strcmp(fs->type, "ext4") == 0) {
        /* ext4: a check that only reads (fs/ext4_fsck.c); repairs are
         * e2fsck's, in Linux. */
        request->ext4 = true;
        return ext4_check(fs, &request->ext4_report);
    }
    if (!fat_is_fat(fs))
        return -ENODEV;
    if (request->repair) {
        /* The rule of every repair (fsck_refusal; audit 13): never the
         * NVMe SSD, even where nvme=rw lets it be written - as the help
         * says - and never a read-only device. */
        char reason[sizeof request->refusal];
        const char *why = fsck_refusal(fs->device, reason, sizeof reason);
        if (why != NULL) {
            strlcpy(request->refusal, why, sizeof request->refusal);
            return -EROFS;
        }
    }
    /* A repair stops at its next safe step when the computer starts
     * shutting down (fs/fat.h: stop_repair; shell/power.h). */
    const struct fat_progress progress = { .stop_repair = fsck_repair_should_stop };
    return fat_check_ex(fs, request->repair, &request->report, &progress);
}

/* What ext4_check found, for people. */
static void show_ext4_report(const struct ext4_check_report *r, bool repair)
{
    kprintf("  %u folders, %u files; %lu blocks used, %lu free; %lu inodes free\n",
            r->folders, r->inodes - r->folders, r->used_blocks, r->free_blocks,
            r->free_inodes);
    if (r->bad_inodes)
        kprintf("  %u damaged file(s) or folder(s)\n", r->bad_inodes);
    if (r->bad_blocks)
        kprintf("  %u block number(s) outside the volume\n", r->bad_blocks);
    if (r->claimed_twice)
        kprintf("  %u block(s) owned twice (cross-linked)\n", r->claimed_twice);
    if (r->used_but_free)
        kprintf("  %u block(s) in use but marked free\n", r->used_but_free);
    if (r->lost_blocks)
        kprintf("  %u block(s) marked used that nothing owns\n", r->lost_blocks);
    if (r->bad_counts)
        kprintf("  %u wrong free or block count(s)\n", r->bad_counts);
    if (r->bad_links)
        kprintf("  %u wrong link count(s)\n", r->bad_links);
    if (r->bad_entries)
        kprintf("  %u bad folder entr(y/ies)\n", r->bad_entries);
    if (r->has_errors)
        kprintf("  Linux marked this volume as having errors\n");
    if (r->journal_pending)
        kprintf("  Its journal still holds changes that were not written in place (see why "
                "it is read-only); this checked the volume without them\n");
    if (r->problems == 0 && !r->has_errors && !r->journal_pending)
        kprintf("  No problems found.%s\n",
                r->was_dirty ? " (It wasn't unmounted cleanly last time.)" : "");
    else
        kprintf("  Kovalen only checks ext4; repair it in Linux with 'e2fsck -f'.\n");
    if (repair)
        kprintf("  (Nothing was repaired: Kovalen doesn't repair ext4.)\n");
}

void cmd_fsck(const char *args)
{
    char line[SHELL_LINE_MAX];
    const char *words[MAX_WORDS];
    int count = words_of(args, line, words, "fsck");
    if (count < 0)
        return;
    struct fsck_request request = { .repair = false };
    const char *where = "/disk";
    for (int i = 0; i < count; i++) {
        if (strcmp(words[i], "repair") == 0 || strcmp(words[i], "--repair") == 0)
            request.repair = true;
        else
            where = words[i];
    }
    /* exFAT volumes, and devices named (usb0p1), are fsck_cmds.c's. */
    if (fsck_exfat(where, request.repair))
        return;
    char path[FILE_PATH_MAX];
    int err = shell_path(where, path);
    /* A repair writes: the shutdown waits for it (shell/power.h). */
    int hold = -1;
    if (err == 0 && request.repair && (hold = power_hold("fsck repair")) < 0) {
        kprintf("fsck: %s\n", hold == -ESHUTTINGDOWN ? "the computer is shutting down; nothing was "
                "repaired" : "too much disk work at once; try again later");
        return;
    }
    if (err == 0) {
        kprintf("Checking %s%s...\n", path, request.repair ? " (and repairing)" : "");
        err = vfs_with_filesystem(path, run_check, &request);
    }
    power_release(hold);
    if (err == -EINVAL || err == -ENODEV) {
        kprintf("fsck: %s is not a mounted FAT, exFAT or ext4 volume\n", where);
        return;
    }
    if (err == -EFBIG && request.ext4) {
        kprintf("fsck: %s is too big for Kovalen's ext4 check; use e2fsck in Linux\n", where);
        return;
    }
    if (err == -EBUSY) {
        kprintf("fsck: files are open on %s; close them (stop the programs) to repair\n", where);
        return;
    }
    if (err == -ECANCELED && request.repair) {
        kprintf("fsck: the computer is shutting down: the repair of %s stopped after %u "
                "fix%s. What it fixed is written; repair it again after the restart.\n",
                where, request.report.repaired, request.report.repaired == 1 ? "" : "es");
        return;
    }
    if (err == -EROFS && request.refusal[0] != '\0') {
        kprintf("fsck: can't repair %s: %s\n", where, request.refusal);
        return;
    }
    if (err < 0) {
        complain("fsck", where, err);
        return;
    }
    if (request.ext4) {
        show_ext4_report(&request.ext4_report, request.repair);
        return;
    }
    struct fat_check_report *r = &request.report;
    kprintf("  %u directories, %u files, %u clusters used, %u free\n", r->directories,
            r->files, r->used_clusters, r->free_clusters);
    uint32_t problems = r->lost_clusters + r->bad_chains + r->cross_links + r->size_mismatches +
                        r->fat_copies_differ + (r->free_count_wrong ? 1 : 0);
    if (r->lost_clusters)
        kprintf("  %u lost cluster(s) (used, but no file owns them)\n", r->lost_clusters);
    if (r->bad_chains)
        kprintf("  %u damaged cluster chain(s)\n", r->bad_chains);
    if (r->cross_links)
        kprintf("  %u cross-linked file(s) (sharing data with another)\n", r->cross_links);
    if (r->size_mismatches)
        kprintf("  %u file(s) whose size doesn't match their data\n", r->size_mismatches);
    if (r->fat_copies_differ)
        kprintf("  %u sector(s) of the allocation table differ between its copies%s\n",
                r->fat_copies_differ, request.repair ? " (the first copy written over the others)"
                                                     : "");
    if (r->free_count_wrong && !request.repair)
        kprintf("  the free-space count is wrong (really %u free clusters; a check changes "
                "nothing)\n", r->free_clusters);
    else if (r->free_count_wrong && r->free_count_saved)
        kprintf("  the free-space count was wrong: corrected, and saved on the disk\n");
    else if (r->free_count_wrong)
        kprintf("  the free-space count was wrong: corrected for now, but it could not be "
                "saved on the disk\n");
    if (problems == 0)
        kprintf("  No problems found.%s\n",
                r->was_dirty ? " (It wasn't unmounted cleanly last time, but it's fine.)" : "");
    else if (request.repair)
        kprintf("  %u repair(s) made.\n", r->repaired);
    else
        kprintf("  Run 'fsck %s repair' to fix this.\n", where);
}

/* ------------------------------------------------- shutdown, reboot -- */

/* The work is in shell/power.c, shared with the desktop's Shut down.
 * This shell is the console's only (a person is at the keyboard); a
 * terminal window's `shutdown` is /bin/shutdown, which asks initk. */
void cmd_shutdown(const char *args)
{
    (void)args;
    power_from_console(POWER_OFF);
}

void cmd_reboot(const char *args)
{
    (void)args;
    power_from_console(POWER_RESTART);
}
