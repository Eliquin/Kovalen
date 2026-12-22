/*
 * fat_lookup_test.c - FAT's name lookup with its hints (K431, fs/fat.c,
 * dir_lookup_named): each directory's last found name is where the next
 * lookup there starts reading, so a folder emptied in its order costs n
 * slot reads, not n^2. The hint must never change WHAT is found:
 *
 *   fat_lookup_hint_finds_exactly_what_a_scan_from_the_start_finds
 *       a FAT32 folder of long and short names, changed in every way the
 *       driver changes one while hints are kept - names deleted in order
 *       and out of it, new long names written into the freed slots
 *       before and over the hint (runs that start before it), renames,
 *       a sibling folder removed and made again (its clusters reused),
 *       lookups that bounce between folders (more folders than hints) -
 *       and after each step every name is checked against a model, in
 *       several orders (forward, backward, jumping): the ones there are
 *       found, the ones gone (deleted, or a rename's old name) are
 *       -ENOENT, and the listing holds exactly the model's names.
 *
 * The time - linear deletes - is tree_test.c's
 * tree_delete_takes_5000_files_in_linear_time, which checks FAT32 now.
 */
#include "test/ktest.h"
#include "test/ktest_disk.h"
#include "fs/vfs.h"
#include "abi/file.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/kprintf.h"
#include "lib/errno.h"

#define VOL      "/tmp/ktfatlk"
#define VOL_MIB  64u
#define NAMES    240u                   /* several clusters of slots      */
#define FOLDERS  10u                    /* more than LOOKUP_HINTS (8)     */

struct model {
    bool there[NAMES];
    unsigned generation[NAMES];         /* a renamed name is a new name   */
};

/* Name i: every third a short 8.3 name, the others long ones of 1-3 LFN
 * slots (so runs of different lengths fill freed holes). */
static void name_of(unsigned i, unsigned generation, char *out, size_t size)
{
    if (i % 3 == 0)
        ksnprintf(out, size, "S%03u_%u.TXT", i, generation % 10);
    else if (i % 3 == 1)
        ksnprintf(out, size, "long name %u gen %u.text", i, generation);
    else
        ksnprintf(out, size, "a much longer file name, number %u, generation %u, to take three slots",
                  i, generation);
}

static void path_of(const char *dir, unsigned i, unsigned generation, char *out, size_t size)
{
    char name[96];
    name_of(i, generation, name, sizeof name);
    ksnprintf(out, size, "%s/%s", dir, name);
}

static int make_file(const char *path)
{
    struct vfs_file *f;
    int err = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE, &f);
    if (err == 0)
        vfs_close(f);
    return err;
}

/* Every name, there or not, in order `step` (1: forward; NAMES-1:
 * backward; others: jumps), against the model; then the listing. */
static size_t check_all(struct ktest_context *ktest_ctx, const char *dir, const struct model *m,
                        unsigned step, const char *when)
{
    size_t wrong = 0;
    char path[192];
    for (unsigned k = 0, i = 0; k < NAMES; k++, i = (i + step) % NAMES) {
        struct file_info info;
        path_of(dir, i, m->generation[i], path, sizeof path);
        int err = vfs_lstat(path, &info);
        bool ok = m->there[i] ? err == 0 : err == -ENOENT;
        /* An older generation's name never comes back after a rename. */
        if (ok && m->generation[i] > 0) {
            path_of(dir, i, m->generation[i] - 1, path, sizeof path);
            ok = vfs_lstat(path, &info) == -ENOENT;
        }
        if (!ok && wrong++ < 4)
            ktest_fail(ktest_ctx, __FILE__, __LINE__, "%s: name %u (%s) gave %d", when, i,
                       m->there[i] ? "there" : "gone", err);
    }
    /* The listing: exactly the model's names, each once. */
    bool *seen = kzalloc(NAMES * sizeof *seen);
    struct file_entry *entry = kmalloc(sizeof *entry);
    struct vfs_file *f = NULL;
    int err = seen != NULL && entry != NULL ? vfs_open(dir, FILE_READ | FILE_DIRECTORY, &f)
                                            : -ENOMEM;
    size_t listed = 0, unknown = 0;
    int r = 0;
    while (err == 0 && (r = vfs_readdir(f, entry)) == 1) {
        if (strcmp(entry->name, ".") == 0 || strcmp(entry->name, "..") == 0)
            continue;
        listed++;
        bool known = false;
        for (unsigned i = 0; i < NAMES && !known; i++) {
            char name[96];
            name_of(i, m->generation[i], name, sizeof name);
            if (m->there[i] && !seen[i] && strcmp(name, entry->name) == 0)
                known = seen[i] = true;
        }
        unknown += !known;
    }
    if (f != NULL)
        vfs_close(f);
    size_t expected = 0;
    for (unsigned i = 0; i < NAMES; i++)
        expected += m->there[i];
    if (err != 0 || r < 0 || listed != expected || unknown != 0) {
        wrong++;
        ktest_fail(ktest_ctx, __FILE__, __LINE__, "%s: listing %d/%d, %lu names (%lu unknown), "
                   "%lu expected", when, err, r, (unsigned long)listed, (unsigned long)unknown,
                   (unsigned long)expected);
    }
    kfree(entry);
    kfree(seen);
    return wrong;
}

KTEST(fat_lookup_hint_finds_exactly_what_a_scan_from_the_start_finds)
{
    struct ktest_volume v;
    int err = ktest_volume_make(&v, KTEST_FS_FAT32, "ktfatlk", (uint64_t)VOL_MIB * 2048, VOL);
    if (err == 0)
        err = ktest_volume_mount(&v);
    KCHECK_EQ(err, 0);
    if (err != 0)
        return;
    struct model *m = kzalloc(sizeof *m);
    KCHECK(m != NULL);
    if (m == NULL) {
        ktest_volume_drop(&v);
        return;
    }
    char dir[64], path[192], to[192];
    ksnprintf(dir, sizeof dir, "%s/F", VOL);
    KCHECK_EQ(vfs_mkdir(dir), 0);
    /* Sibling folders, so lookups bounce between more folders than the
     * volume keeps hints for. */
    for (unsigned f = 0; f < FOLDERS; f++) {
        ksnprintf(path, sizeof path, "%s/G%u", VOL, f);
        KCHECK_EQ(vfs_mkdir(path), 0);
        ksnprintf(path, sizeof path, "%s/G%u/x", VOL, f);
        KCHECK_EQ(make_file(path), 0);
    }
    for (unsigned i = 0; i < NAMES; i++) {
        path_of(dir, i, 0, path, sizeof path);
        KCHECK_EQ(make_file(path), 0);
        m->there[i] = true;
    }
    size_t wrong = check_all(ktest_ctx, dir, m, 1, "made");
    wrong += check_all(ktest_ctx, dir, m, NAMES - 1, "made, backward");

    /* Every other name deleted in order (the hint follows), with a stat
     * of a sibling folder's file between (other hints). */
    for (unsigned i = 0; i < NAMES; i += 2) {
        path_of(dir, i, 0, path, sizeof path);
        KCHECK_EQ(vfs_unlink(path), 0);
        m->there[i] = false;
        struct file_info info;
        ksnprintf(path, sizeof path, "%s/G%u/x", VOL, i % FOLDERS);
        KCHECK_EQ(vfs_lstat(path, &info), 0);
    }
    wrong += check_all(ktest_ctx, dir, m, 7, "every other deleted");

    /* New names into the holes: a lookup near the end first (the hint
     * there), then creates, whose runs land in holes before it and may
     * reach over slots the hint points at. */
    struct file_info info;
    path_of(dir, NAMES - 1, 0, path, sizeof path);
    KCHECK_EQ(vfs_lstat(path, &info), 0);
    for (unsigned i = 0; i < NAMES; i += 2) {
        m->generation[i]++;
        path_of(dir, i, m->generation[i], path, sizeof path);
        KCHECK_EQ(make_file(path), 0);
        m->there[i] = true;
    }
    wrong += check_all(ktest_ctx, dir, m, 1, "holes filled");
    wrong += check_all(ktest_ctx, dir, m, 11, "holes filled, jumping");

    /* Renames in the folder, backward: each moves a name to a new run. */
    for (unsigned i = NAMES - 1; i < NAMES; i -= 5) {
        path_of(dir, i, m->generation[i], path, sizeof path);
        m->generation[i]++;
        path_of(dir, i, m->generation[i], to, sizeof to);
        KCHECK_EQ(vfs_rename(path, to), 0);
        if (i < 5)
            break;
    }
    wrong += check_all(ktest_ctx, dir, m, 1, "renamed");

    /* A sibling folder removed and made again: its clusters are freed and
     * may come back as the new one's (the hints are forgotten then). */
    ksnprintf(path, sizeof path, "%s/G3/x", VOL);
    KCHECK_EQ(vfs_unlink(path), 0);
    ksnprintf(path, sizeof path, "%s/G3", VOL);
    KCHECK_EQ(vfs_rmdir(path), 0);
    KCHECK_EQ(vfs_mkdir(path), 0);
    ksnprintf(path, sizeof path, "%s/G3/x", VOL);
    KCHECK_EQ(vfs_lstat(path, &info), -ENOENT);
    KCHECK_EQ(make_file(path), 0);
    KCHECK_EQ(vfs_lstat(path, &info), 0);

    /* Everything deleted in reverse, then in order what is left. */
    for (unsigned i = NAMES - 1; i < NAMES; i -= 3) {
        path_of(dir, i, m->generation[i], path, sizeof path);
        KCHECK_EQ(vfs_unlink(path), 0);
        m->there[i] = false;
        if (i < 3)
            break;
    }
    wrong += check_all(ktest_ctx, dir, m, 1, "a third deleted backward");
    for (unsigned i = 0; i < NAMES; i++) {
        if (!m->there[i])
            continue;
        path_of(dir, i, m->generation[i], path, sizeof path);
        KCHECK_EQ(vfs_unlink(path), 0);
        m->there[i] = false;
    }
    wrong += check_all(ktest_ctx, dir, m, 1, "emptied");
    KCHECK_EQ(wrong, 0);
    KCHECK_EQ(vfs_rmdir(dir), 0);
    kfree(m);
    ktest_volume_drop(&v);
}
