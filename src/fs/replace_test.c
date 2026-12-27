/*
 * replace_test.c - SYS_FILE_REPLACE's flags (K2, docs/TRANSFERS.md
 * section 11): NOFOLLOW never replaces through a link at the target, and
 * EXPECT replaces only the very file a decision was made on.
 *
 * Why: the transfer engine (transferk) decides "replace" on what it saw
 * at the destination, perhaps hours before the person answered. Without
 * these, a link put at the destination meanwhile would make it write over
 * the file the link names (anywhere the person may write), and a file
 * changed meanwhile would be replaced without anyone having seen it.
 * The checks run in the VFS under the volume's lock, so they hold for
 * every file system; ramfs (/tmp) has links, so it shows both.
 */

#include "test/ktest.h"
#include "fs/vfs.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/format.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "drivers/timer.h"

#define DIR "/tmp/ktreplace"

static int put(const char *path, const char *text)
{
    struct vfs_file *f = NULL;
    int err = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f);
    if (err < 0)
        return err;
    int64_t n = vfs_write(f, text, strlen(text));
    vfs_close(f);
    return n == (int64_t)strlen(text) ? 0 : -EIO;
}

/* The file's text, or "" when it can't be read. */
static const char *text_of(const char *path)
{
    static char buf[64];
    buf[0] = '\0';
    struct vfs_file *f = NULL;
    if (vfs_open(path, FILE_READ, &f) < 0)
        return buf;
    int64_t n = vfs_read(f, buf, sizeof buf - 1);
    vfs_close(f);
    buf[n > 0 ? n : 0] = '\0';
    return buf;
}

static void clean(void)
{
    static const char *names[] = { "new", "old", "victim", "link", "other", "f" };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        char p[64];
        ksnprintf(p, sizeof p, DIR "/%s", names[i]);
        vfs_unlink(p);
    }
    vfs_rmdir(DIR);
}

KTEST(file_replace_nofollow_never_writes_through_a_link)
{
    clean();
    KCHECK_EQ(vfs_mkdir(DIR), 0);
    KCHECK_EQ(put(DIR "/victim", "precious"), 0);
    KCHECK_EQ(vfs_symlink(DIR "/victim", DIR "/link"), 0);
    KCHECK_EQ(put(DIR "/new", "copied"), 0);

    /* Refused, and nothing moved: the link, its file and the new file. */
    KCHECK_EQ(vfs_replace_ex(DIR "/new", DIR "/link", FILE_REPLACE_NOFOLLOW, NULL), -ELOOP);
    KCHECK(strcmp(text_of(DIR "/victim"), "precious") == 0);
    KCHECK(strcmp(text_of(DIR "/new"), "copied") == 0);
    char target[FILE_PATH_MAX];
    KCHECK_EQ(vfs_readlink(DIR "/link", target), (int)strlen(DIR "/victim"));

    /* NOFOLLOW onto a plain file, or onto nothing, works as before. */
    KCHECK_EQ(put(DIR "/old", "old"), 0);
    KCHECK_EQ(vfs_replace_ex(DIR "/new", DIR "/old", FILE_REPLACE_NOFOLLOW, NULL), 0);
    KCHECK(strcmp(text_of(DIR "/old"), "copied") == 0);
    KCHECK_EQ(put(DIR "/new", "again"), 0);
    KCHECK_EQ(vfs_replace_ex(DIR "/new", DIR "/other", FILE_REPLACE_NOFOLLOW, NULL), 0);
    KCHECK(strcmp(text_of(DIR "/other"), "again") == 0);

    /* Without the flag a link is still followed (savers rely on it). */
    KCHECK_EQ(put(DIR "/new", "saved"), 0);
    KCHECK_EQ(vfs_replace(DIR "/new", DIR "/link"), 0);
    KCHECK(strcmp(text_of(DIR "/victim"), "saved") == 0);
    clean();
}

/* What EXPECT takes for `path` as it is now: its size and modified time
 * to the nanosecond. */
static int expect_of(const char *path, struct file_replace_expect *out)
{
    struct file_info info;
    struct file_times t;
    int err = vfs_stat(path, &info);
    if (err == 0)
        err = vfs_get_times(path, false, &t);
    if (err == 0)
        *out = (struct file_replace_expect){ info.size, t.modified, t.modified_ns, 0 };
    return err;
}

KTEST(file_replace_expect_replaces_only_the_file_decided_on)
{
    clean();
    KCHECK_EQ(vfs_mkdir(DIR), 0);
    KCHECK_EQ(put(DIR "/old", "seen by the person"), 0);
    struct file_info seen;
    struct file_replace_expect expect;
    KCHECK_EQ(expect_of(DIR "/old", &expect), 0);

    /* Changed since (another size): refused, both files as they were. */
    KCHECK_EQ(put(DIR "/old", "changed meanwhile, longer"), 0);
    KCHECK_EQ(put(DIR "/new", "copied"), 0);
    KCHECK_EQ(vfs_replace_ex(DIR "/new", DIR "/old", FILE_REPLACE_EXPECT, &expect), -ESTALE);
    KCHECK(strcmp(text_of(DIR "/old"), "changed meanwhile, longer") == 0);
    KCHECK(strcmp(text_of(DIR "/new"), "copied") == 0);

    /* Another time, same size: refused too. */
    KCHECK_EQ(expect_of(DIR "/old", &expect), 0);
    struct file_replace_expect older = expect;
    older.modified -= 10;
    KCHECK_EQ(vfs_replace_ex(DIR "/new", DIR "/old", FILE_REPLACE_EXPECT, &older), -ESTALE);

    /* Another nanosecond: refused (where the format keeps them). */
    struct file_replace_expect tick = expect;
    tick.modified_ns = (tick.modified_ns + 1) % 1000000000u;
    KCHECK_EQ(vfs_replace_ex(DIR "/new", DIR "/old", FILE_REPLACE_EXPECT, &tick), -ESTALE);
    /* `reserved` not 0, or a nanosecond count past a second: refused. */
    struct file_replace_expect odd = expect;
    odd.reserved = 1;
    KCHECK_EQ(vfs_replace_ex(DIR "/new", DIR "/old", FILE_REPLACE_EXPECT, &odd), -EINVAL);
    odd = expect;
    odd.modified_ns = 1000000000u;
    KCHECK_EQ(vfs_replace_ex(DIR "/new", DIR "/old", FILE_REPLACE_EXPECT, &odd), -EINVAL);

    /* As decided on: replaced. */
    KCHECK_EQ(vfs_replace_ex(DIR "/new", DIR "/old", FILE_REPLACE_EXPECT, &expect), 0);
    KCHECK(strcmp(text_of(DIR "/old"), "copied") == 0);
    KCHECK_EQ(vfs_stat(DIR "/new", &seen), -ENOENT);

    /* Gone since: refused, not a plain rename into its place. */
    KCHECK_EQ(put(DIR "/new", "copied"), 0);
    KCHECK_EQ(vfs_replace_ex(DIR "/new", DIR "/other", FILE_REPLACE_EXPECT, &expect), -ESTALE);
    KCHECK_EQ(vfs_stat(DIR "/other", &seen), -ENOENT);
    KCHECK(strcmp(text_of(DIR "/new"), "copied") == 0);

    /* Both flags: a link is refused before anything is compared. */
    KCHECK_EQ(vfs_symlink(DIR "/old", DIR "/link"), 0);
    KCHECK_EQ(expect_of(DIR "/old", &expect), 0);
    KCHECK_EQ(vfs_replace_ex(DIR "/new", DIR "/link", FILE_REPLACE_NOFOLLOW | FILE_REPLACE_EXPECT,
                             &expect), -ELOOP);

    /* Asked wrongly: unknown bits, EXPECT without its struct or the
     * struct without EXPECT. */
    KCHECK_EQ(vfs_replace_ex(DIR "/new", DIR "/old", 0x80, NULL), -EINVAL);
    KCHECK_EQ(vfs_replace_ex(DIR "/new", DIR "/old", FILE_REPLACE_EXPECT, NULL), -EINVAL);
    KCHECK_EQ(vfs_replace_ex(DIR "/new", DIR "/old", 0, &expect), -EINVAL);
    KCHECK(strcmp(text_of(DIR "/old"), "copied") == 0);
    clean();
}

/* A name renamed or replaced onto itself changes nothing, but answers as
 * the rename would: missing is -ENOENT, a link with NOFOLLOW -ELOOP, a
 * file not as EXPECT says -ESTALE (it was 0 for all of these). */
KTEST(file_rename_onto_itself_still_checks)
{
    clean();
    KCHECK_EQ(vfs_mkdir(DIR), 0);
    KCHECK_EQ(put(DIR "/f", "kept"), 0);
    struct file_replace_expect expect;
    KCHECK_EQ(expect_of(DIR "/f", &expect), 0);
    struct file_replace_expect wrong = expect;
    wrong.size++;
    KCHECK_EQ(vfs_rename(DIR "/gone", DIR "/gone"), -ENOENT);
    KCHECK_EQ(vfs_replace_ex(DIR "/gone", DIR "/gone", 0, NULL), -ENOENT);
    KCHECK_EQ(vfs_rename(DIR "/f", DIR "/f"), 0);
    KCHECK_EQ(vfs_replace_ex(DIR "/f", DIR "/f", FILE_REPLACE_EXPECT, &wrong), -ESTALE);
    KCHECK_EQ(vfs_replace_ex(DIR "/f", DIR "/f", FILE_REPLACE_EXPECT, &expect), 0);
    KCHECK_EQ(vfs_symlink(DIR "/f", DIR "/link"), 0);
    KCHECK_EQ(vfs_replace_ex(DIR "/link", DIR "/link", FILE_REPLACE_NOFOLLOW, NULL), -ELOOP);
    KCHECK(strcmp(text_of(DIR "/f"), "kept") == 0);
    clean();
}

/* The same flags from a program, through the system call, on /tmp and on
 * the test disk (FAT32 or ext4 there: EXPECT on file systems without
 * links too): filetest's test_replace_flags. */
KTEST(file_replace_flags_work_from_a_program_on_each_volume)
{
    const char *argv[] = { "filetest", "/disk" };
    int argc = vfs_mounted_at("/disk") != NULL ? 2 : 1;
    struct cred root = CRED_ROOT;
    struct process *p = NULL;
    KCHECK_EQ(process_spawn_as("filetest", argv, argc, NULL, "/", 0, &root, &p), 0);
    if (p == NULL)
        return;
    int code = -1;
    if (process_wait(p, &code, false, timer_deadline_ms(120000)) != 0) {
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
    }
    process_release(p);
    KCHECK_EQ(code, 0);
}
