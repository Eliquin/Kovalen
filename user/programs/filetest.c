/*
 * filetest - checks the file system calls from a user program.
 *
 *     run filetest            test in /tmp (RAM)
 *     run filetest /disk      test on the FAT32 disk too
 *
 * It creates a scratch directory "filetest.tmp" in each place, exercises
 * every file call (and the errors they must give), and removes everything
 * again. Exit code = number of failures (0 = all passed).
 */
#include "kovalen.h"

static int failures;

#define EXPECT(call, expected)                                                 \
    do {                                                                       \
        int64_t got_ = (int64_t)(call);                                        \
        if (got_ != (int64_t)(expected)) {                                     \
            printf("filetest: FAILED line %d: %s = %ld, expected %ld\n",       \
                   __LINE__, #call, (long)got_, (long)(expected));             \
            failures++;                                                        \
        }                                                                      \
    } while (0)

#define BIG_SIZE   (1u << 20)               /* 1 MiB */

/* A recognisable byte for every offset (not a multiple of any cluster). */
static uint8_t pattern(uint32_t offset)
{
    return (uint8_t)((offset * 7u) ^ (offset >> 9));
}

static void test_basic_file(void)
{
    int h = file_open("a.txt", FILE_READ | FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE);
    EXPECT(h >= 0, 1);
    EXPECT(file_open("a.txt", FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE), -EEXIST);
    EXPECT(file_write(h, "hello, world\n", 13), 13);
    EXPECT(file_seek(h, 0, SEEK_CUR), 13);
    EXPECT(file_seek(h, 0, SEEK_SET), 0);
    char buffer[64];
    memset(buffer, 0, sizeof buffer);
    EXPECT(file_read(h, buffer, sizeof buffer), 13);
    EXPECT(memcmp(buffer, "hello, world\n", 13), 0);
    EXPECT(file_read(h, buffer, sizeof buffer), 0);         /* end of file */

    /* Overwrite in the middle, then check. */
    EXPECT(file_seek(h, 7, SEEK_SET), 7);
    EXPECT(file_write(h, "WORLD", 5), 5);
    EXPECT(file_seek(h, -13, SEEK_END), 0);
    EXPECT(file_read(h, buffer, 13), 13);
    EXPECT(memcmp(buffer, "hello, WORLD\n", 13), 0);
    EXPECT(file_seek(h, -1, SEEK_SET), -EINVAL);

    struct file_info info;
    EXPECT(file_fstat(h, &info), 0);
    EXPECT(info.type, FILE_TYPE_FILE);
    EXPECT(info.size, 13);
    EXPECT(info.modified > 1600000000, 1);

    /* Shrink, then grow: the new part must read as zeros. */
    EXPECT(file_truncate(h, 5), 0);
    EXPECT(file_truncate(h, 9), 0);
    EXPECT(file_seek(h, 0, SEEK_SET), 0);
    EXPECT(file_read(h, buffer, sizeof buffer), 9);
    EXPECT(memcmp(buffer, "hello\0\0\0\0", 9), 0);

    /* Writing past the end leaves a hole of zeros. */
    EXPECT(file_seek(h, 100, SEEK_SET), 100);
    EXPECT(file_write(h, "!", 1), 1);
    EXPECT(file_fstat(h, &info), 0);
    EXPECT(info.size, 101);
    EXPECT(file_seek(h, 9, SEEK_SET), 9);
    EXPECT(file_read(h, buffer, 50), 50);
    bool zeros = true;
    for (int i = 0; i < 50; i++)
        zeros = zeros && buffer[i] == 0;
    EXPECT(zeros, true);
    /* fsync (SYS_FILE_SYNC): this file on the disk, by any handle. */
    EXPECT(file_sync(h), 0);
    EXPECT(handle_close(h), 0);
    h = file_open("a.txt", FILE_READ);
    EXPECT(file_sync(h), 0);
    EXPECT(handle_close(h), 0);
    h = file_open(".", FILE_READ | FILE_DIRECTORY);
    EXPECT(file_sync(h), 0);                             /* a folder: its entries */
    EXPECT(handle_close(h), 0);

    /* Append mode always writes at the end. */
    h = file_open("a.txt", FILE_WRITE | FILE_APPEND);
    EXPECT(h >= 0, 1);
    EXPECT(file_write(h, "XY", 2), 2);
    EXPECT(handle_close(h), 0);
    EXPECT(file_stat("a.txt", &info), 0);
    EXPECT(info.size, 103);

    /* A read-only handle can't write, and vice versa. */
    h = file_open("a.txt", FILE_READ);
    EXPECT(file_write(h, "z", 1), -EPERM);
    EXPECT(file_truncate(h, 0), -EPERM);
    EXPECT(handle_close(h), 0);
    h = file_open("a.txt", FILE_WRITE | FILE_TRUNCATE);
    EXPECT(file_read(h, buffer, 1), -EPERM);
    EXPECT(file_fstat(h, &info), 0);
    EXPECT(info.size, 0);
    EXPECT(handle_close(h), 0);
    EXPECT(file_delete("a.txt"), 0);
    EXPECT(file_stat("a.txt", &info), -ENOENT);
}

static void test_big_file(void)
{
    uint8_t *data = malloc(BIG_SIZE);
    if (data == NULL) {
        printf("filetest: out of memory\n");
        failures++;
        return;
    }
    for (uint32_t i = 0; i < BIG_SIZE; i++)
        data[i] = pattern(i);
    int h = file_open("big.bin", FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    EXPECT(h >= 0, 1);
    /* In odd-sized pieces, to cross every kind of boundary. */
    uint32_t done = 0;
    while (done < BIG_SIZE) {
        uint32_t piece = BIG_SIZE - done < 12345 ? BIG_SIZE - done : 12345;
        long n = file_write(h, data + done, piece);
        if (n != (long)piece) {
            EXPECT(n, piece);
            break;
        }
        done += piece;
    }
    EXPECT(handle_close(h), 0);

    memset(data, 0, BIG_SIZE);
    h = file_open("big.bin", FILE_READ);
    EXPECT(file_read(h, data, BIG_SIZE), BIG_SIZE);
    uint32_t wrong = 0;
    for (uint32_t i = 0; i < BIG_SIZE; i++)
        wrong += data[i] != pattern(i);
    EXPECT(wrong, 0);
    /* Random access. */
    uint8_t byte = 0;
    EXPECT(file_seek(h, 777777, SEEK_SET), 777777);
    EXPECT(file_read(h, &byte, 1), 1);
    EXPECT(byte, pattern(777777));
    EXPECT(handle_close(h), 0);
    free(data);
    EXPECT(file_delete("big.bin"), 0);
}

/* The volume under test lets the names of open files go, so renaming or
 * deleting an open file works there. None does today: Kovalen's lock
 * files rely on an open file's name staying (K760, reopened). */
static bool unix_names;
/* The volume keeps a mode, owner and links per file (ramfs, ext4). */
static bool rights_kept;

static void test_directories(void)
{
    EXPECT(dir_create("sub"), 0);
    EXPECT(dir_create("sub"), -EEXIST);
    EXPECT(dir_create("sub/deeper"), 0);
    const char *names[] = { "one.txt", "Two Words.txt", "a-rather-long-file-name.text",
                            "UPPER.TXT" };
    for (int i = 0; i < 4; i++) {
        char path[128];
        snprintf(path, sizeof path, "sub/%s", names[i]);
        int h = file_open(path, FILE_WRITE | FILE_CREATE);
        EXPECT(h >= 0, 1);
        EXPECT(file_write(h, names[i], strlen(names[i])), (long)strlen(names[i]));
        EXPECT(handle_close(h), 0);
    }

    /* List it: every name exactly once, plus "deeper". */
    int d = file_open("sub", FILE_READ | FILE_DIRECTORY);
    EXPECT(d >= 0, 1);
    struct file_entry entry;
    int seen[5] = { 0 };
    int r;
    while ((r = dir_read(d, &entry)) == 1) {
        for (int i = 0; i < 4; i++)
            if (strcmp(entry.name, names[i]) == 0) {
                seen[i]++;
                EXPECT(entry.size, strlen(names[i]));
                EXPECT(entry.type, FILE_TYPE_FILE);
            }
        if (strcmp(entry.name, "deeper") == 0) {
            seen[4]++;
            EXPECT(entry.type, FILE_TYPE_DIR);
        }
    }
    EXPECT(r, 0);
    for (int i = 0; i < 5; i++)
        EXPECT(seen[i], 1);
    EXPECT(file_seek(d, 0, SEEK_SET), 0);              /* start over */
    EXPECT(dir_read(d, &entry), 1);
    EXPECT(file_read(d, &entry, 1), -EISDIR);
    EXPECT(handle_close(d), 0);
    EXPECT(file_open("sub", FILE_WRITE), -EISDIR);
    EXPECT(file_open("sub/one.txt", FILE_READ | FILE_DIRECTORY), -ENOTDIR);

    /* Names are found regardless of case (FAT) or exactly (RAM). */
    struct file_info info;
    EXPECT(file_stat("sub/one.txt", &info), 0);
    EXPECT(file_stat("sub/deeper/../one.txt", &info), 0);
    EXPECT(file_stat("sub/one.txt/x", &info), -ENOTDIR);
    EXPECT(file_stat("sub/nothing", &info), -ENOENT);

    /* Rename and move. An open file can't be renamed or deleted on FAT
     * and exFAT, nor in RAM (K760: the lock files rely on it). */
    int h = file_open("sub/one.txt", FILE_READ);
    if (unix_names) {
        EXPECT(file_rename("sub/one.txt", "sub/open.txt"), 0);
        EXPECT(file_rename("sub/open.txt", "sub/one.txt"), 0);
    } else {
        EXPECT(file_rename("sub/one.txt", "sub/uno.txt"), -EBUSY);
        EXPECT(file_delete("sub/one.txt"), -EBUSY);
    }
    EXPECT(handle_close(h), 0);
    EXPECT(file_rename("sub/one.txt", "sub/uno.txt"), 0);
    EXPECT(file_stat("sub/one.txt", &info), -ENOENT);
    EXPECT(file_stat("sub/uno.txt", &info), 0);
    EXPECT(info.size, 7);
    EXPECT(file_rename("sub/uno.txt", "sub/UPPER.TXT"), -EEXIST);
    EXPECT(file_rename("sub/uno.txt", "sub/deeper/moved.txt"), 0);
    EXPECT(file_rename("sub/deeper", "moved-dir"), 0);
    EXPECT(file_stat("moved-dir/moved.txt", &info), 0);
    EXPECT(file_rename("moved-dir", "moved-dir/inside"), -EINVAL);
    /* A moved directory's ".." must lead to its new parent. */
    EXPECT(file_stat("moved-dir/../sub/UPPER.TXT", &info), 0);

    /* Removing: not-empty directories and wrong types are refused. */
    EXPECT(dir_delete("sub"), -ENOTEMPTY);
    EXPECT(dir_delete("sub/UPPER.TXT"), -ENOTDIR);
    EXPECT(file_delete("moved-dir"), -EISDIR);
    EXPECT(file_delete("moved-dir/moved.txt"), 0);
    EXPECT(dir_delete("moved-dir"), 0);
    for (int i = 1; i < 4; i++) {
        char path[128];
        snprintf(path, sizeof path, "sub/%s", names[i]);
        EXPECT(file_delete(path), 0);
    }
    EXPECT(dir_delete("sub"), 0);
}

static void test_many_files(void)
{
    /* Enough long names to need several directory clusters. */
    EXPECT(dir_create("many"), 0);
    for (int i = 0; i < 150; i++) {
        char path[96];
        snprintf(path, sizeof path, "many/a file with a long name number %d.dat", i);
        int h = file_open(path, FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE);
        if (h < 0) {
            EXPECT(h, 0);
            break;
        }
        handle_close(h);
    }
    int d = file_open("many", FILE_READ | FILE_DIRECTORY);
    struct file_entry entry;
    int count = 0;
    while (dir_read(d, &entry) == 1)
        count++;
    handle_close(d);
    EXPECT(count, 150);
    for (int i = 0; i < 150; i++) {
        char path[96];
        snprintf(path, sizeof path, "many/a file with a long name number %d.dat", i);
        EXPECT(file_delete(path), 0);
    }
    EXPECT(dir_delete("many"), 0);
}

static void test_bad_arguments(void)
{
    EXPECT(file_open((const char *)0xffffffff80000000ull, FILE_READ), -EFAULT);
    EXPECT(file_open("x", 0), -EINVAL);
    EXPECT(file_open("x", 0x1000 | FILE_READ), -EINVAL);
    EXPECT(file_open("x", FILE_READ | FILE_TRUNCATE), -EINVAL);
    EXPECT(file_open("", FILE_READ), -EINVAL);
    EXPECT(file_read(12345, NULL, 0), -EBADF);
    EXPECT(file_sync(12345), -EBADF);
    EXPECT(file_sync(-1), -EBADF);
    int ends[2];
    EXPECT(pipe_create(ends, 0), 0);
    EXPECT(file_sync(ends[0]), -EBADF);                  /* not a file */
    handle_close(ends[0]);
    handle_close(ends[1]);
    int h = file_open("bad.txt", FILE_READ | FILE_WRITE | FILE_CREATE);
    EXPECT(file_read(h, (void *)0xffffffff80000000ull, 16), -EFAULT);
    EXPECT(file_write(h, (const void *)0x1000, 16), -EFAULT);
    EXPECT(file_fstat(h, (struct file_info *)0x1000), -EFAULT);
    EXPECT(file_seek(h, 0, 7), -EINVAL);
    EXPECT(handle_close(h), 0);
    EXPECT(file_delete("bad.txt"), 0);
    EXPECT(file_open("/bin/hello", FILE_WRITE), -EROFS);
    EXPECT(file_delete("/bin/hello"), -EROFS);
    EXPECT(dir_create("/bin/x"), -EROFS);
    EXPECT(file_rename("/tmp/nothing", "/bin/x"), -EXDEV);
    EXPECT(dir_delete("/tmp"), -EBUSY);                  /* a mount point */
    char tiny[2];
    EXPECT(getcwd(tiny, sizeof tiny) == -ERANGE || getcwd(tiny, sizeof tiny) == 1, 1);
}

/* SYS_FILE_TIMES by handle (K236 review): FSET needs a handle that may
 * write - one given to read sets nothing, "now" included - and the
 * unused fifth argument must be 0. */
static void test_file_times(void)
{
    int h = file_open("times.txt", FILE_READ | FILE_WRITE | FILE_CREATE);
    EXPECT(h >= 0, 1);
    struct file_times t;
    memset(&t, 0, sizeof t);
    t.accessed_ns = t.modified_ns = FILE_TIME_NOW;
    EXPECT(syscall5(SYS_FILE_TIMES, FILE_TIMES_FSET, (uint64_t)h, (uint64_t)&t, 0, 0), 0);
    EXPECT(syscall5(SYS_FILE_TIMES, FILE_TIMES_FSET, (uint64_t)h, (uint64_t)&t, 0, 1), -EINVAL);
    struct file_times got;
    EXPECT(syscall5(SYS_FILE_TIMES, FILE_TIMES_FGET, (uint64_t)h, (uint64_t)&got, 0, 7), -EINVAL);
    EXPECT(handle_close(h), 0);
    h = file_open("times.txt", FILE_READ);
    EXPECT(h >= 0, 1);
    EXPECT(syscall5(SYS_FILE_TIMES, FILE_TIMES_FSET, (uint64_t)h, (uint64_t)&t, 0, 0), -EPERM);
    t.accessed = t.modified = 1000000000;
    t.accessed_ns = t.modified_ns = 0;
    EXPECT(syscall5(SYS_FILE_TIMES, FILE_TIMES_FSET, (uint64_t)h, (uint64_t)&t, 0, 0), -EPERM);
    EXPECT(syscall5(SYS_FILE_TIMES, FILE_TIMES_FGET, (uint64_t)h, (uint64_t)&got, 0, 0), 0);
    EXPECT(got.modified != 1000000000, 1);
    /* STAT / FSTAT: stat's details and GET's times in one call. */
    struct file_details d;
    struct file_info info;
    memset(&d, 0, sizeof d);
    memset(&info, 0, sizeof info);
    EXPECT(syscall5(SYS_FILE_TIMES, FILE_TIMES_STAT, (uint64_t)"times.txt", (uint64_t)&d, 0, 0), 0);
    EXPECT(file_stat("times.txt", &info), 0);
    EXPECT(memcmp(&d.info, &info, sizeof info), 0);
    EXPECT(memcmp(&d.times, &got, sizeof got), 0);
    EXPECT(syscall5(SYS_FILE_TIMES, FILE_TIMES_FSTAT, (uint64_t)h, (uint64_t)&d, 0, 0), 0);
    EXPECT(memcmp(&d.info, &info, sizeof info), 0);
    EXPECT(syscall5(SYS_FILE_TIMES, FILE_TIMES_FSTAT, (uint64_t)h, (uint64_t)&d,
                    FILE_TIMES_NOFOLLOW, 0), -EINVAL);
    EXPECT(syscall5(SYS_FILE_TIMES, FILE_TIMES_STAT, (uint64_t)"none", (uint64_t)&d, 0, 0),
           -ENOENT);
    EXPECT(syscall5(SYS_FILE_TIMES, FILE_TIMES_STAT, (uint64_t)"times.txt", 0x1000, 0, 0),
           -EFAULT);
    EXPECT(syscall5(SYS_FILE_TIMES, 6, (uint64_t)"times.txt", (uint64_t)&d, 0, 0), -EINVAL);
    EXPECT(handle_close(h), 0);
    EXPECT(file_delete("times.txt"), 0);
}

static int put_text(const char *path, const char *text)
{
    int h = file_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    if (h < 0)
        return h;
    long n = file_write(h, text, strlen(text));
    handle_close(h);
    return n == (long)strlen(text) ? 0 : -EIO;
}

/* SYS_FILE_REPLACE's flags (K2), on every file system the test runs on:
 * EXPECT replaces only the file as it was seen; NOFOLLOW refuses a link
 * where the file system has links; wrong arguments are refused. */
static void test_replace_flags(void)
{
    struct file_info seen;
    EXPECT(put_text("r_old", "seen"), 0);
    EXPECT(put_text("r_new", "copied"), 0);
    EXPECT(file_stat("r_old", &seen), 0);
    struct file_times t;
    EXPECT(syscall5(SYS_FILE_TIMES, FILE_TIMES_GET, (uint64_t)"r_old", (uint64_t)&t, 0, 0), 0);
    struct file_replace_expect wrong = { seen.size + 1, t.modified, t.modified_ns, 0 };
    struct file_replace_expect right = { seen.size, t.modified, t.modified_ns, 0 };
    EXPECT(file_replace_ex("r_new", "r_old", FILE_REPLACE_EXPECT, &wrong), -ESTALE);
    EXPECT(file_stat("r_new", &seen), 0);                   /* still there */
    EXPECT(file_replace_ex("r_new", "r_gone", FILE_REPLACE_EXPECT, &right), -ESTALE);
    EXPECT(syscall5(SYS_FILE_REPLACE, (uint64_t)"r_new", (uint64_t)"r_old", 0x40, 0, 0), -EINVAL);
    EXPECT(syscall5(SYS_FILE_REPLACE, (uint64_t)"r_new", (uint64_t)"r_old",
                    FILE_REPLACE_EXPECT, 0, 0), -EINVAL);
    EXPECT(syscall5(SYS_FILE_REPLACE, (uint64_t)"r_new", (uint64_t)"r_old", 0,
                    (uint64_t)&right, 0), -EINVAL);
    EXPECT(syscall5(SYS_FILE_REPLACE, (uint64_t)"r_new", (uint64_t)"r_old",
                    FILE_REPLACE_EXPECT, 0x1000, 0), -EFAULT);
    EXPECT(syscall5(SYS_FILE_REPLACE, (uint64_t)"r_new", (uint64_t)"r_old",
                    (1ull << 32) | FILE_REPLACE_NOFOLLOW, 0, 0), -EINVAL);
    EXPECT(file_replace_ex("r_new", "r_old", FILE_REPLACE_EXPECT | FILE_REPLACE_NOFOLLOW, &right),
           0);
    EXPECT(file_stat("r_new", &seen), -ENOENT);
    /* K4: reading from the disk itself (synced: the same bytes). */
    EXPECT(fs_sync(), 0);
    int m = file_open("r_old", FILE_READ | FILE_FROM_MEDIA);
    EXPECT(m >= 0, 1);
    if (m >= 0) {
        char buf[16] = { 0 };
        EXPECT(file_read(m, buf, sizeof buf), 6);
        EXPECT(memcmp(buf, "copied", 6), 0);
        EXPECT(handle_close(m), 0);
    }
    EXPECT(file_open("r_old", FILE_READ | FILE_WRITE | FILE_FROM_MEDIA), -EINVAL);
    EXPECT(file_open("r_old", FILE_FROM_MEDIA), -EINVAL);
    if (file_symlink("r_old", "r_link") == 0) {
        EXPECT(put_text("r_new", "through?"), 0);
        EXPECT(file_replace_ex("r_new", "r_link", FILE_REPLACE_NOFOLLOW, NULL), -ELOOP);
        EXPECT(file_delete("r_link"), 0);
        EXPECT(file_delete("r_new"), 0);
    }
    EXPECT(file_delete("r_old"), 0);
}

/* Safe saving (safesave.c; audit 14, M2): the temporary is private
 * while the data goes in, the file keeps its mode (and, saved by root,
 * its owner), a new file gets 0644 (mode 0: the temporary's own), and a mode that can't be set fails
 * the save with the old file untouched. `rights`: the file system keeps
 * modes and owners per file (not FAT, exFAT). */
static void test_safe_save(bool rights)
{
    struct account_entry me;
    EXPECT(identity(&me), 0);
    EXPECT(put_text("s_file", "old text"), 0);
    if (rights)
        EXPECT(file_chmod("s_file", 0600), 0);
    bool root = me.uid == 0 && rights;
    if (root)
        EXPECT(file_chown("s_file", 1000, 1000), 0);
    struct file_save save;
    EXPECT(file_save_begin(&save, "s_file"), 0);
    struct file_info info;
    EXPECT(file_lstat(save.temp, &info), 0);
    if (rights) {
        EXPECT(info.mode & FILE_MODE_BITS, 0600);           /* private at once */
        EXPECT(info.uid, me.uid);
    }
    EXPECT(file_save_write(&save, "new text", 8), 0);
    EXPECT(file_save_commit(&save), 0);
    EXPECT(file_lstat("s_file", &info), 0);
    EXPECT(info.size, 8);
    if (rights)
        EXPECT(info.mode & FILE_MODE_BITS, 0600);           /* the old mode kept */
    if (root) {
        EXPECT(info.uid, 1000);                             /* the old owner kept */
        EXPECT(info.gid, 1000);
    }
    /* Setting the rights fails: the save fails, the old file stays, the
     * temporary is gone. */
    EXPECT(file_save_begin(&save, "s_file"), 0);
    char temp[FILE_PATH_MAX];
    strlcpy(temp, save.temp, sizeof temp);
    EXPECT(file_save_write(&save, "lost", 4), 0);
    file_save_fail_step = FILE_SAVE_FAIL_RIGHTS;
    EXPECT(file_save_commit(&save), -EIO);
    file_save_fail_step = 0;
    EXPECT(file_lstat("s_file", &info), 0);
    EXPECT(info.size, 8);
    EXPECT(file_lstat(temp, &info), -ENOENT);
    EXPECT(file_delete("s_file"), 0);
    /* A new file: 0644, as one made with file_open. */
    EXPECT(file_save_atomic("s_new", "x", 1), 0);
    EXPECT(file_lstat("s_new", &info), 0);
    if (rights)
        EXPECT(info.mode & FILE_MODE_BITS, 0644);
    EXPECT(file_delete("s_new"), 0);
    /* mode 0 (kovalen.h): the new file keeps the temporary's own mode -
     * a caller that wants it private (Search's index) chmods the
     * temporary and sets 0, over an old 0644 file and for a new one
     * (the full test of int-854: both came out 0644). */
    if (rights) {
        EXPECT(put_text("s_priv", "old"), 0);
        EXPECT(file_chmod("s_priv", 0644), 0);
        const char *names[2] = { "s_priv", "s_priv_new" };
        for (int i = 0; i < 2; i++) {
            EXPECT(file_save_begin(&save, names[i]), 0);
            EXPECT(file_chmod(save.temp, 0600), 0);
            save.mode = 0;
            EXPECT(file_save_write(&save, "secret", 6), 0);
            EXPECT(file_save_commit(&save), 0);
            EXPECT(file_lstat(names[i], &info), 0);
            EXPECT(info.mode & FILE_MODE_BITS, 0600);
            EXPECT(file_delete(names[i]), 0);
        }
    }
}

/*
 * The fresh review of audit 14, F1, played out with no timing: in
 * /dev/shm the name of an open file may be removed (as on Unix), so the
 * test removes the save's open temporary and puts a hard link to another
 * file at its name - what someone who writes the folder could do the
 * moment after a close. The commit must fail (-ESTALE) and leave that
 * file's mode alone and the saved file as it was. (Before the fix the
 * rights went by name after the close, and the victim got the saved
 * file's mode.)
 */
static void test_safe_save_swapped_temporary(void)
{
    const char *victim = "/dev/shm/filetest-victim";
    const char *saved = "/dev/shm/filetest-saved";
    struct file_info info;
    if (file_stat("/dev/shm", &info) < 0)
        return;                             /* (no /dev/shm: nothing to show) */
    EXPECT(put_text(victim, "theirs"), 0);
    EXPECT(file_chmod(victim, 0600), 0);
    EXPECT(put_text(saved, "old"), 0);
    EXPECT(file_chmod(saved, 0644), 0);
    struct file_save save;
    EXPECT(file_save_begin(&save, saved), 0);
    EXPECT(file_save_write(&save, "new text", 8), 0);
    EXPECT(file_delete(save.temp), 0);      /* the open temporary's name goes */
    EXPECT(file_link(victim, save.temp), 0);
    EXPECT(file_save_commit(&save), -ESTALE);
    EXPECT(file_stat(victim, &info), 0);
    EXPECT(info.mode & FILE_MODE_BITS, 0600);
    EXPECT(info.size, 6);
    EXPECT(file_stat(saved, &info), 0);
    EXPECT(info.size, 3);                   /* "old": as it was */
    EXPECT(file_delete(victim), 0);
    EXPECT(file_delete(saved), 0);
}

/* SYS_FILE_BENEATH (K3), from a program, on every volume tested: the
 * engine's steps at a destination (a folder, a .kpart opened exclusively,
 * written, renamed into place, replaced as seen), ways out refused, and
 * the arguments checked. */
static void test_beneath(void)
{
    EXPECT(dir_create("bn"), 0);
    int base = file_open("bn", FILE_READ | FILE_DIRECTORY);
    EXPECT(base >= 0, 1);
    if (base < 0)
        return;
    EXPECT(dir_create_beneath(base, "d"), 0);
    int h = file_open_beneath(base, "d/x.kpart", FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE);
    EXPECT(h >= 0, 1);
    if (h >= 0) {
        EXPECT(file_write(h, "data", 4), 4);
        EXPECT(handle_close(h), 0);
    }
    EXPECT(file_open_beneath(base, "d/x.kpart", FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE),
           -EEXIST);
    EXPECT(file_rename_beneath(base, "d/x.kpart", "d/x"), 0);
    struct file_info info;
    EXPECT(file_stat_beneath(base, "d/x", false, &info), 0);
    EXPECT(info.size, 4);
    EXPECT(put_text("bn/d/y.kpart", "newer"), 0);
    EXPECT(file_rename_beneath(base, "d/y.kpart", "d/x"), -EEXIST);
    /* The time to the nanosecond, from an open of its own (FGET). */
    struct file_times t;
    int th = file_open_beneath(base, "d/x", FILE_READ | FILE_NOFOLLOW);
    EXPECT(th >= 0, 1);
    EXPECT(syscall5(SYS_FILE_TIMES, FILE_TIMES_FGET, (uint64_t)th, (uint64_t)&t, 0, 0), 0);
    EXPECT(handle_close(th), 0);
    struct file_replace_expect wrong = { info.size + 1, t.modified, t.modified_ns, 0 };
    struct file_replace_expect right = { info.size, t.modified, t.modified_ns, 0 };
    EXPECT(file_replace_beneath(base, "d/y.kpart", "d/x", &wrong), -ESTALE);
    EXPECT(file_replace_beneath(base, "d/x", "d/x", &wrong), -ESTALE);     /* onto itself */
    EXPECT(file_replace_beneath(base, "d/y.kpart", "d/x", &right), 0);
    EXPECT(file_stat_beneath(base, "d/x", true, &info), 0);
    EXPECT(info.size, 5);
    /* K811: an open that must reach the very file a handle holds - the
     * same file under its name; another file's handle: -ESTALE. (While
     * it is open its name can't be taken either: -EBUSY.) */
    int held = file_open_beneath(base, "d/x", FILE_READ | FILE_NOFOLLOW);
    EXPECT(held >= 0, 1);
    int other = file_open_beneath(base, "d/other.kpart", FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE);
    EXPECT(other >= 0, 1);
    if (held >= 0 && other >= 0) {
        int same = file_open_beneath_same(base, "d/x", FILE_READ | FILE_NOFOLLOW, held);
        EXPECT(same >= 0, 1);
        if (same >= 0)
            EXPECT(handle_close(same), 0);
        EXPECT(file_write(other, "other", 5), 5);           /* the same size, another file */
        EXPECT(file_open_beneath_same(base, "d/x", FILE_READ | FILE_NOFOLLOW, other), -ESTALE);
        EXPECT(file_open_beneath_same(base, "d/other.kpart", FILE_READ | FILE_NOFOLLOW, held),
               -ESTALE);
        EXPECT(file_open_beneath_same(base, "d/x", FILE_READ | FILE_NOFOLLOW, base), -ESTALE);
        EXPECT(file_open_beneath_same(base, "d/x", FILE_READ | FILE_NOFOLLOW, 4000), -EBADF);
        EXPECT(handle_close(other), 0);
        other = -1;
        EXPECT(file_replace_beneath(base, "d/other.kpart", "d/x", NULL), -EBUSY);
    }
    if (other >= 0)
        EXPECT(handle_close(other), 0);
    if (held >= 0)
        EXPECT(handle_close(held), 0);
    EXPECT(file_delete_beneath(base, "d/other.kpart"), 0);
    /* Only with OPEN, and the handle only with the flag. */
    EXPECT(file_open("bn/d/x", FILE_READ | FILE_SAME_AS), -EINVAL);
    EXPECT(KV_BENEATH(FILE_BENEATH_OPEN, base, "d/x", FILE_READ, 3), -EINVAL);
    EXPECT(file_open_beneath_same(base, "d/new", FILE_WRITE | FILE_CREATE, base), -EINVAL);
    EXPECT(file_open_beneath_same(base, "d/x", FILE_WRITE | FILE_TRUNCATE, base), -EINVAL);
    EXPECT(file_stat_beneath(base, "d/new", false, &info), -ENOENT);  /* nothing made */
    /* Out of the folder: refused, nothing made outside. */
    EXPECT(dir_create_beneath(base, "../out"), -EXDEV);
    EXPECT(file_open_beneath(base, "/tmp/out", FILE_WRITE | FILE_CREATE), -EXDEV);
    EXPECT(file_rename_beneath(base, "d/x", "../out"), -EXDEV);
    EXPECT(file_stat("out", &info), -ENOENT);
    EXPECT(file_stat("bn/d/x", &info), 0);
    /* Arguments: a bad op, unused arguments not 0, no such handle, a
     * handle not open for reading, bad pointers. */
    EXPECT(syscall5(SYS_FILE_BENEATH, 0, (uint64_t)base, (uint64_t)"d", 0, 0), -EINVAL);
    EXPECT(syscall5(SYS_FILE_BENEATH, 14, (uint64_t)base, (uint64_t)"d", 0, 0), -EINVAL);
    /* CHOWN (audit 14): root only, never through a link, both numbers
     * 32-bit, accounts that exist. */
    struct account_entry me;
    EXPECT(identity(&me), 0);
    EXPECT(syscall5(SYS_FILE_BENEATH, FILE_BENEATH_CHOWN, (uint64_t)base, (uint64_t)"d/x",
                    1ull << 32, 0), -EINVAL);
    if (me.uid != 0) {
        EXPECT(file_chown_beneath(base, "d/x", me.uid, me.gid), -EPERM);
    } else if (rights_kept) {
        EXPECT(file_chown_beneath(base, "d/x", 1000, 1000), 0);
        EXPECT(file_stat_beneath(base, "d/x", false, &info), 0);
        EXPECT(info.uid, 1000);
        EXPECT(file_symlink_beneath(base, "d/cl", "x"), 0);
        EXPECT(file_chown_beneath(base, "d/cl", 0, 0), -ELOOP);
        EXPECT(file_stat_beneath(base, "d/x", false, &info), 0);
        EXPECT(info.uid, 1000);                     /* not through the link */
        EXPECT(file_delete_beneath(base, "d/cl"), 0);
        EXPECT(file_chown_beneath(base, "d/x", 4242424, 0), -EINVAL);
        EXPECT(file_chown_beneath(base, "d/x", 0, 0), 0);
    }
    /* RIGHTS (fresh review of audit 14, F1): the owner and mode of the
     * name only while it is the file a handle holds; else -ESTALE and
     * nothing changed. The request is copied and checked: reserved must
     * be 0, at least one part must change, the pointer must be good. */
    {
        int held_x = file_open_beneath(base, "d/x", FILE_READ | FILE_NOFOLLOW);
        EXPECT(held_x >= 0, 1);
        struct file_rights keep_owner = { 0640, FILE_RIGHTS_KEEP, FILE_RIGHTS_KEEP, 0 };
        struct file_rights reserved = { 0640, FILE_RIGHTS_KEEP, FILE_RIGHTS_KEEP, 1 };
        struct file_rights nothing = { FILE_RIGHTS_KEEP, FILE_RIGHTS_KEEP, FILE_RIGHTS_KEEP, 0 };
        struct file_rights give = { FILE_RIGHTS_KEEP, 1000, 1000, 0 };
        if (held_x >= 0) {
            EXPECT(file_rights_beneath(base, "d/x", held_x, &reserved), -EINVAL);
            EXPECT(file_rights_beneath(base, "d/x", held_x, &nothing), -EINVAL);
            EXPECT(file_rights_beneath(base, "d/x", held_x, NULL), -EINVAL);
            EXPECT(file_rights_beneath(base, "d/x", held_x, (const struct file_rights *)8),
                   -EFAULT);
            EXPECT(file_rights_beneath(base, "d/x", 4000, &keep_owner), -EBADF);
            /* The folder's handle is not the file's. */
            EXPECT(file_rights_beneath(base, "d/x", base, &keep_owner), -ESTALE);
            if (rights_kept) {
                EXPECT(file_rights_beneath(base, "d/x", held_x, &keep_owner), 0);
                EXPECT(file_stat_beneath(base, "d/x", false, &info), 0);
                EXPECT(info.mode & FILE_MODE_BITS, 0640);
            }
            if (me.uid != 0) {
                EXPECT(file_rights_beneath(base, "d/x", held_x, &give), -EPERM);
            } else if (rights_kept) {
                EXPECT(file_rights_beneath(base, "d/x", held_x, &give), 0);
                EXPECT(file_stat_beneath(base, "d/x", false, &info), 0);
                EXPECT(info.uid, 1000);
                give.uid = give.gid = 0;
                EXPECT(file_rights_beneath(base, "d/x", held_x, &give), 0);
            }
            EXPECT(handle_close(held_x), 0);
        }
    }
    /* Links and modes (where the file system has them). */
    char text[64];
    if (unix_names) {
        EXPECT(file_symlink_beneath(base, "d/ln", "x"), 0);
        EXPECT(file_readlink_beneath(base, "d/ln", text, sizeof text), 1);
        EXPECT(strcmp(text, "x"), 0);
        EXPECT(file_readlink_beneath(base, "d/ln", text, 1), -ERANGE);
        EXPECT(file_chmod_beneath(base, "d/ln", 0600), -ELOOP);
        EXPECT(file_chmod_beneath(base, "d/x", 0600), 0);
        EXPECT(file_delete_beneath(base, "d/ln"), 0);
    }
    EXPECT(file_symlink_beneath(base, "../ln", "x"), -EXDEV);
    EXPECT(syscall5(SYS_FILE_BENEATH, FILE_BENEATH_SYMLINK, (uint64_t)base, (uint64_t)"d/l", 0, 0),
           -EINVAL);
    EXPECT(syscall5(SYS_FILE_BENEATH, FILE_BENEATH_READLINK, (uint64_t)base, (uint64_t)"d/l",
                    (uint64_t)text, 0), -EINVAL);
    EXPECT(syscall5(SYS_FILE_BENEATH, FILE_BENEATH_CHMOD, (uint64_t)base, (uint64_t)"d/x",
                    0x10000, 0), -EINVAL);
    EXPECT(syscall5(SYS_FILE_BENEATH, FILE_BENEATH_CHMOD, (uint64_t)base, (uint64_t)"d/x", 0600,
                    1), -EINVAL);
    EXPECT(file_symlink_beneath(base, "d/l", (const char *)8), -EFAULT);
    EXPECT(syscall5(SYS_FILE_BENEATH, FILE_BENEATH_MKDIR, (uint64_t)base, (uint64_t)"e", 1, 0),
           -EINVAL);
    /* RENAME's b is what `path` must be (K820): a bad address is -EFAULT,
     * a malformed expectation (nanoseconds past a second) -EINVAL. */
    EXPECT(syscall5(SYS_FILE_BENEATH, FILE_BENEATH_RENAME, (uint64_t)base, (uint64_t)"d/x",
                    (uint64_t)"d/z", 1), -EFAULT);
    struct file_replace_expect malformed = { 0, 0, 1000000000u, 0 };
    EXPECT(syscall5(SYS_FILE_BENEATH, FILE_BENEATH_RENAME, (uint64_t)base, (uint64_t)"d/x",
                    (uint64_t)"d/z", (uint64_t)&malformed), -EINVAL);
    EXPECT(syscall5(SYS_FILE_BENEATH, FILE_BENEATH_STAT, (uint64_t)base, (uint64_t)"d/x",
                    (uint64_t)&info, 2), -EINVAL);
    EXPECT(syscall5(SYS_FILE_BENEATH, FILE_BENEATH_OPEN, (uint64_t)base, (uint64_t)"d/x", 0, 0),
           -EINVAL);
    EXPECT(dir_create_beneath(4000, "e"), -EBADF);
    EXPECT(file_stat_beneath(base, "d/x", false, (struct file_info *)8), -EFAULT);
    EXPECT(file_replace_beneath(base, "d/x", "d/z", (struct file_replace_expect *)8), -EFAULT);
    EXPECT(dir_create_beneath(base, (const char *)8), -EFAULT);
    int w = file_open("bn/d/x", FILE_WRITE);
    EXPECT(w >= 0, 1);
    if (w >= 0) {
        EXPECT(file_stat_beneath(w, "x", false, &info), -EPERM);    /* no read right */
        EXPECT(handle_close(w), 0);
    }
    /* Clean up through the same calls. */
    EXPECT(file_delete_beneath(base, "d/x"), 0);
    EXPECT(dir_delete_beneath(base, "d"), 0);
    EXPECT(dir_delete_beneath(base, "."), -EBUSY);
    EXPECT(handle_close(base), 0);
    EXPECT(dir_delete("bn"), 0);
}

/* Run every test in directory `base`. */
static void test_in(const char *base)
{
    char start[FILE_PATH_MAX], path[FILE_PATH_MAX];
    struct fs_info fs;
    int err = fs_info(base, &fs);
    if (err < 0) {
        printf("filetest: %s: %s\n", base, error_name(err));
        failures++;
        return;
    }
    printf("filetest: testing in %s (%s, %lu KiB free)\n", base, fs.type,
           (unsigned long)(fs.free_bytes / 1024));
    unix_names = false;                 /* (every file system today, K760) */
    rights_kept = strcmp(fs.type, "ramfs") == 0 || strcmp(fs.type, "ext4") == 0;
    EXPECT(getcwd(start, sizeof start) > 0, 1);
    snprintf(path, sizeof path, "%s/filetest.tmp", base);
    EXPECT(dir_create(path), 0);
    EXPECT(chdir(path), 0);
    EXPECT(getcwd(path, sizeof path) > 0, 1);
    test_basic_file();
    test_big_file();
    test_directories();
    test_many_files();
    test_bad_arguments();
    test_file_times();
    test_replace_flags();
    test_safe_save(rights_kept);
    test_beneath();
    EXPECT(chdir(".."), 0);
    EXPECT(dir_delete("filetest.tmp"), 0);
    EXPECT(chdir(start), 0);
    EXPECT(fs_sync(), 0);
    struct fs_info after;
    EXPECT(fs_info(base, &after), 0);
    if (strcmp(fs.type, "fat32") == 0)
        EXPECT(after.free_bytes, fs.free_bytes);        /* nothing leaked */
}

int main(int argc, char **argv)
{
    test_in("/tmp");
    test_safe_save_swapped_temporary();
    for (int i = 1; i < argc; i++)
        test_in(argv[i]);
    if (failures == 0)
        printf("filetest: all tests passed\n");
    else
        printf("filetest: %d FAILED\n", failures);
    return failures;
}
