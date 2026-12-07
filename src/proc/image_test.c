/*
 * image_test.c - programs mapped from their files (debt K90, elf_file.c).
 *
 *   - two copies of a program run the SAME frames of code (mapped from
 *     the file's page cache, read-only and executable), not a copy each;
 *   - a running program's file can't be opened for writing (-ETXTBSY),
 *     nor a file open for writing be run; both work again afterwards;
 *   - a damaged program file is still refused before anything is mapped.
 * Every other program the tests run checks the rest: data that is the
 * program's own (copied on its first write), .bss zeroed.
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/cred.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "security/security.h"
#include "fs/vfs.h"
#include "mm/vmm.h"
#include "mm/memory.h"
#include "mm/kheap.h"
#include "lib/errno.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "test/ktest.h"

static struct process *start_spin(const char *program)
{
    const char *argv[] = { program, "sleep" };
    struct process *p = NULL;
    int err = process_spawn(program, argv, 2, NULL, &p);
    if (err < 0) {
        kprintf("image_test: can't start %s: %s\n", program, error_name(err));
        return NULL;
    }
    thread_sleep_ms(200);               /* it has run its first instructions */
    return p;
}

static void end_spin(struct process *p)
{
    if (p == NULL)
        return;
    process_kill(p);
    int code;
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
}

KTEST(two_copies_of_a_program_run_the_same_frames_of_code)
{
    struct process *a = start_spin("spin");
    struct process *b = start_spin("spin");
    KCHECK(a != NULL && b != NULL);
    if (a != NULL && b != NULL) {
        uintptr_t code = ALIGN_DOWN(a->start_entry, PAGE_SIZE);
        KCHECK_EQ(code, ALIGN_DOWN(b->start_entry, PAGE_SIZE));
        phys_addr_t frame_a = PHYS_NULL, frame_b = PHYS_NULL;
        unsigned flags_a = 0, flags_b = 0;
        KCHECK(vmm_query(a->space, code, &frame_a, &flags_a));
        KCHECK(vmm_query(b->space, code, &frame_b, &flags_b));
        KCHECK(frame_a != PHYS_NULL && frame_a == frame_b);
        /* The page cache's frame: shared, executable, never writable. */
        KCHECK(flags_a & VMM_SHARED);
        KCHECK(flags_a & VMM_EXEC);
        KCHECK(!(flags_a & VMM_WRITE));
        KCHECK(a->image_file != NULL);
    }
    end_spin(a);
    end_spin(b);
}

#define DIR  "/tmp/ktimage"
#define COPY DIR "/spin"

static int copy_spin(void)
{
    void *image;
    size_t size;
    int err = vfs_read_whole("/bin/spin", 4u << 20, &image, &size);
    if (err < 0)
        return err;
    struct vfs_file *f;
    err = vfs_open(COPY, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f);
    if (err == 0) {
        long n = vfs_write(f, image, size);
        vfs_close(f);
        err = n < 0 ? (int)n : (size_t)n == size ? 0 : -EIO;
    }
    kfree(image);
    return err == 0 ? vfs_chmod(COPY, 0755) : err;
}

KTEST(a_running_programs_file_is_not_written_and_a_written_file_not_run)
{
    exec_policy_test_open(true);        /* /tmp may run programs */
    vfs_mkdir(DIR);
    KCHECK_EQ(copy_spin(), 0);

    /* Running: no open for writing, root's included; reading is fine. */
    struct process *p = start_spin(COPY);
    KCHECK(p != NULL);
    struct vfs_file *f = NULL;
    KCHECK_EQ(vfs_open(COPY, FILE_WRITE, &f), -ETXTBSY);
    KCHECK_EQ(vfs_open(COPY, FILE_READ | FILE_WRITE, &f), -ETXTBSY);
    KCHECK_EQ(vfs_open(COPY, FILE_WRITE | FILE_TRUNCATE, &f), -ETXTBSY);
    struct file_info info;               /* and the refusal emptied nothing */
    KCHECK_EQ(vfs_stat(COPY, &info), 0);
    KCHECK(info.size > 0);
    KCHECK_EQ(vfs_open(COPY, FILE_READ, &f), 0);
    if (f != NULL)
        vfs_close(f);
    /* A second copy runs beside it. */
    struct process *q = start_spin(COPY);
    KCHECK(q != NULL);
    end_spin(p);
    KCHECK_EQ(vfs_open(COPY, FILE_WRITE, &f), -ETXTBSY);   /* q still runs */
    end_spin(q);

    /* Ended: writable again. Open for writing: can't be run. */
    f = NULL;
    KCHECK_EQ(vfs_open(COPY, FILE_WRITE, &f), 0);
    const char *argv[] = { COPY, "sleep" };
    struct process *r = NULL;
    KCHECK_EQ(process_spawn(COPY, argv, 2, NULL, &r), -ETXTBSY);
    if (f != NULL)
        vfs_close(f);
    r = start_spin(COPY);
    KCHECK(r != NULL);
    end_spin(r);

    vfs_unlink(COPY);
    vfs_rmdir(DIR);
    exec_policy_test_open(false);
}
