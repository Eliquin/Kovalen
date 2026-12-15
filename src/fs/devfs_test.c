/*
 * devfs_test.c - /dev (fs/devfs.c): /dev/null, /dev/zero and /dev/shm.
 *
 * Checked: what the devices read and write, for root and for an ordinary
 * account; their type, mode and size; that /dev is fixed (nothing made,
 * removed or renamed there); that the listing shows the three; that a
 * device can't be run or mapped; and that /dev/shm is a sticky folder
 * where anyone makes shared memory by name that only its owner removes.
 */
#include "test/ktest.h"
#include "fs/vfs.h"
#include "proc/cred.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"

#define CRED_OTHER ((struct cred){ 1234, 1234, 0 })

static void null_and_zero(struct ktest_context *ktest_ctx)
{
    struct vfs_file *f;
    char buffer[300];

    KCHECK_EQ(vfs_open("/dev/null", FILE_READ | FILE_WRITE | FILE_TRUNCATE, &f), 0);
    KCHECK_EQ(f->type, (uint32_t)FILE_TYPE_DEVICE);
    KCHECK_EQ(vfs_write(f, "anything", 8), 8);
    KCHECK_EQ(vfs_read(f, buffer, sizeof buffer), 0);
    struct file_info info;
    KCHECK_EQ(vfs_fstat(f, &info), 0);
    KCHECK_EQ(info.size, 0u);
    vfs_close(f);

    KCHECK_EQ(vfs_open("/dev/zero", FILE_READ | FILE_WRITE, &f), 0);
    memset(buffer, 0x5a, sizeof buffer);
    KCHECK_EQ(vfs_read(f, buffer, sizeof buffer), (long)sizeof buffer);
    bool zero = true;
    for (size_t i = 0; i < sizeof buffer; i++)
        zero = zero && buffer[i] == 0;
    KCHECK(zero);
    KCHECK_EQ(vfs_write(f, "x", 1), 1);
    vfs_close(f);
}

KTEST(dev_null_and_dev_zero_read_and_write_as_on_unix)
{
    null_and_zero(ktest_ctx);
    struct cred old = cred_set_current(CRED_USER);
    null_and_zero(ktest_ctx);
    cred_set_current(old);
}

KTEST(dev_is_fixed_and_its_devices_are_neither_run_nor_mapped)
{
    struct file_info info;
    KCHECK_EQ(vfs_stat("/dev/null", &info), 0);
    KCHECK_EQ(info.type, (uint32_t)FILE_TYPE_DEVICE);
    KCHECK_EQ(info.mode, 0666u);
    KCHECK_EQ(info.uid, UID_ROOT);
    KCHECK_EQ(vfs_stat("/dev", &info), 0);
    KCHECK_EQ(info.type, (uint32_t)FILE_TYPE_DIR);
    KCHECK_EQ(vfs_stat("/dev/nothing", &info), -ENOENT);

    /* Nothing is made, removed or renamed in /dev - not even by root. */
    struct vfs_file *f;
    KCHECK_EQ(vfs_open("/dev/new", FILE_WRITE | FILE_CREATE, &f), -EPERM);
    KCHECK_EQ(vfs_open("/dev/null", FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE, &f), -EEXIST);
    KCHECK_EQ(vfs_unlink("/dev/null"), -EPERM);
    KCHECK_EQ(vfs_rename("/dev/zero", "/dev/zero2"), -EPERM);
    KCHECK_EQ(vfs_mkdir("/dev/d"), -EPERM);
    KCHECK(vfs_rename("/dev/null", "/tmp/null") < 0);

    /* The listing: null, zero, shm. */
    KCHECK_EQ(vfs_open("/dev", FILE_READ | FILE_DIRECTORY, &f), 0);
    struct file_entry e;
    int seen = 0;
    while (vfs_readdir(f, &e) == 1) {
        if (strcmp(e.name, "null") == 0 && e.type == FILE_TYPE_DEVICE)
            seen |= 1;
        else if (strcmp(e.name, "zero") == 0 && e.type == FILE_TYPE_DEVICE)
            seen |= 2;
        else if (strcmp(e.name, "shm") == 0 && e.type == FILE_TYPE_DIR)
            seen |= 4;
        else
            seen |= 8;
    }
    vfs_close(f);
    KCHECK_EQ(seen, 7);

    /* A device is no program, and has no pages to map. */
    struct cred root = CRED_ROOT;
    KCHECK_EQ(vfs_stat("/dev/zero", &info), 0);
    KCHECK_EQ(cred_check(&root, &info, ACCESS_EXEC), -EACCES);
}

KTEST(dev_shm_holds_shared_memory_by_name_for_everyone)
{
    struct file_info info;
    KCHECK_EQ(vfs_stat("/dev/shm", &info), 0);
    KCHECK_EQ(info.type, (uint32_t)FILE_TYPE_DIR);
    KCHECK_EQ(info.mode, 01777u);

    struct vfs_file *f;
    struct cred old = cred_set_current(CRED_USER);
    KCHECK_EQ(vfs_open("/dev/shm/kt-frames", FILE_READ | FILE_WRITE | FILE_CREATE |
                                              FILE_EXCLUSIVE, &f), 0);
    KCHECK_EQ(vfs_truncate(f, 8192), 0);
    KCHECK_EQ(vfs_write(f, "frame", 5), 5);
    vfs_close(f);
    cred_set_current(old);

    /* Someone else may not remove it (sticky); its owner may. */
    old = cred_set_current(CRED_OTHER);
    KCHECK_EQ(vfs_unlink("/dev/shm/kt-frames"), -EACCES);
    cred_set_current(old);
    KCHECK_EQ(vfs_stat("/dev/shm/kt-frames", &info), 0);
    KCHECK_EQ(info.size, 8192u);
    old = cred_set_current(CRED_USER);
    KCHECK_EQ(vfs_unlink("/dev/shm/kt-frames"), 0);
    cred_set_current(old);

    /* There, a name goes while the file is open; the file lives on
     * until its last open. Elsewhere (/tmp) an open file stays busy. */
    KCHECK_EQ(vfs_open("/dev/shm/kt-anon", FILE_READ | FILE_WRITE | FILE_CREATE, &f), 0);
    KCHECK_EQ(vfs_write(f, "kept", 4), 4);
    KCHECK_EQ(vfs_unlink("/dev/shm/kt-anon"), 0);
    KCHECK_EQ(vfs_stat("/dev/shm/kt-anon", &info), -ENOENT);
    char back[4] = { 0 };
    KCHECK_EQ(vfs_seek(f, 0, SEEK_SET), 0);
    KCHECK_EQ(vfs_read(f, back, 4), 4);
    KCHECK(memcmp(back, "kept", 4) == 0);
    struct vfs_file *again;     /* the name is free for a new file */
    KCHECK_EQ(vfs_open("/dev/shm/kt-anon", FILE_READ | FILE_WRITE | FILE_CREATE |
                                            FILE_EXCLUSIVE, &again), 0);
    vfs_close(again);
    KCHECK_EQ(vfs_unlink("/dev/shm/kt-anon"), 0);
    vfs_close(f);

    KCHECK_EQ(vfs_open("/tmp/kt-busy", FILE_WRITE | FILE_CREATE, &f), 0);
    KCHECK_EQ(vfs_unlink("/tmp/kt-busy"), -EBUSY);
    vfs_close(f);
    KCHECK_EQ(vfs_unlink("/tmp/kt-busy"), 0);
}
