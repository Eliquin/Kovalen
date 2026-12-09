/*
 * musl_test.c - programs built with Kovalen's musl (docs/MUSL.md) run.
 *
 * The checks themselves run inside the programs (user/musl/tests/): musl
 * is the C library of ported programs, and its translation layer turns
 * Linux system calls into Kovalen's in user space, so the place to see it
 * work is a real program. The kernel's part, checked here: such a program
 * - marked as Kovalen's by musl's crt1.o (abi/program.h) - loads, gets
 * the System V start (arguments and the auxiliary vector), and exits 0,
 * both on the console and with its standard output redirected to a file.
 */
#include "test/ktest.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "fs/vfs.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "lib/kprintf.h"

#define OUT "/tmp/musl-test.out"

/* Run argv as `who` (standard output to OUT if to_file); its exit code. */
static int run(const char *const *argv, size_t argc, struct cred who, bool to_file)
{
    struct vfs_file *log = NULL;
    struct spawn_std std = { 0 };
    if (to_file) {
        int err = vfs_open(OUT, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &log);
        if (err < 0)
            return err;
        std.object[1] = &log->object;
        std.object[2] = &log->object;
        std.rights[1] = RIGHT_WRITE;
        std.rights[2] = RIGHT_WRITE;
    }
    struct process *p;
    int err = process_spawn_with(argv[0], argv, argc, NULL, "/", 0, &who,
                                 to_file ? &std : NULL, &p);
    if (log != NULL)
        vfs_close(log);
    if (err < 0)
        return err;
    int code = -99999;
    if (process_wait(p, &code, false, timer_deadline_ms(60000)) < 0) {
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
        code = -99999;
    }
    process_release(p);
    return code;
}

KTEST(a_program_built_with_musl_runs_on_the_console)
{
    const char *argv[] = { "muslhello" };
    struct cred user = CRED_USER;
    KCHECK_EQ(run(argv, 1, user, false), 0);
}

KTEST(a_program_built_with_musl_writes_to_a_redirected_output)
{
    const char *argv[] = { "muslhello", "file" };
    struct cred user = CRED_USER;
    int code = run(argv, 2, user, true);
    void *data = NULL;
    size_t size = 0;
    KCHECK_EQ(vfs_read_whole(OUT, 1 << 16, &data, &size), 0);
    char text[512] = { 0 };
    if (data != NULL)
        memcpy(text, data, size < sizeof text - 1 ? size : sizeof text - 1);
    if (code != 0)
        kprintf("muslhello said:\n%s\n", text);
    KCHECK_EQ(code, 0);
    KCHECK(strstr(text, "Hello from musl on Kovalen!\n") == text);
    KCHECK(strstr(text, "muslhello: all checks passed\n") != NULL);
    kfree(data);
    vfs_unlink(OUT);
}
