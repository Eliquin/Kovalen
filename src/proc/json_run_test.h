/*
 * json_run_test.h - for kernel tests only (included by *_test.c files, so
 * it never reaches the release kernel): run a /bin program with its
 * standard output and standard error in two files, read both back, and
 * check the output with /bin/jsoncheck (K1790, docs/JSON_OUTPUT.md).
 *
 * The two are kept apart because a command's failure line goes to
 * standard error while the JSON (with the same failure in "errors") goes
 * to standard output: a person's terminal interleaves them, a program
 * reading the JSON gets only its own stream.
 */
#ifndef PROC_JSON_RUN_TEST_H
#define PROC_JSON_RUN_TEST_H

#include <stdint.h>
#include "proc/process.h"
#include "proc/cred.h"
#include "fs/vfs.h"
#include "mm/kheap.h"
#include "drivers/timer.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/kprintf.h"
#include "abi/file.h"
#include "abi/syscall.h"            /* SPAWN_MAX_ARGS */

#define JSON_RUN_OUT "/tmp/ktjson.out"
#define JSON_RUN_ERR "/tmp/ktjson.err"

struct json_run {
    int   code;                         /* exit code, or a negative error   */
    char *out, *err;                    /* kmalloc'd, '\0'-ended; "" if none */
};

static char *json_run_read(const char *path)
{
    void *data = NULL;
    size_t size = 0;
    char *text = NULL;
    if (vfs_read_whole(path, 1 << 20, &data, &size) == 0) {
        text = kmalloc(size + 1);
        if (text != NULL) {
            memcpy(text, data, size);
            text[size] = '\0';
        }
        kfree(data);
    } else {
        text = kmalloc(1);
        if (text != NULL)
            text[0] = '\0';
    }
    return text;
}

static void json_run_free(struct json_run *r)
{
    kfree(r->out);
    kfree(r->err);
    r->out = r->err = NULL;
}

/* argv[0] as `who`, 30 s at most (then killed: -ETIMEDOUT). The files are
 * removed again (tests leave /tmp empty); their text is in r->out and
 * r->err. */
static void json_run(const struct cred *who, const char *const *argv, size_t argc,
                     struct json_run *r)
{
    r->code = -ENOMEM;
    r->out = r->err = NULL;
    struct vfs_file *out = NULL, *err = NULL;
    int e = vfs_open(JSON_RUN_OUT, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &out);
    if (e == 0)
        e = vfs_open(JSON_RUN_ERR, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &err);
    if (e < 0) {
        if (out != NULL)
            vfs_close(out);
        r->code = e;
        return;
    }
    struct spawn_std std = {
        .object = { NULL, &out->object, &err->object },
        .rights = { 0, RIGHT_WRITE, RIGHT_WRITE },
    };
    struct process *p;
    e = process_spawn_with(argv[0], argv, argc, NULL, "/", 0, who, &std, &p);
    vfs_close(out);
    vfs_close(err);
    if (e < 0) {
        r->code = e;
    } else {
        int code = -1;
        if (process_wait(p, &code, false, timer_deadline_ms(30000)) < 0) {
            process_kill(p);
            process_wait(p, &code, false, WAIT_FOREVER);
            code = -ETIMEDOUT;
        }
        process_release(p);
        r->code = code;
    }
    r->out = json_run_read(JSON_RUN_OUT);
    r->err = json_run_read(JSON_RUN_ERR);
    vfs_unlink(JSON_RUN_OUT);
    vfs_unlink(JSON_RUN_ERR);
    if (r->code == -ENOMEM || r->out == NULL || r->err == NULL)
        kprintf("json_run: %s: %d\n", argv[0], r->code);
}

/* /bin/jsoncheck on `text` (written to a file for it, removed after): 0
 * when it is one whole JSON object and a line end with every key in
 * `keys` (NULL-ended, at most SPAWN_MAX_ARGS - 2), else jsoncheck's exit code or an
 * error. */
static int json_run_check(const char *text, const char *const *keys)
{
    struct vfs_file *f;
    int e = vfs_open(JSON_RUN_OUT, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f);
    if (e < 0)
        return e;
    size_t n = strlen(text);
    long w = vfs_write(f, text, n);
    vfs_close(f);
    if (w < 0 || (size_t)w != n)
        return w < 0 ? (int)w : -EIO;
    const char *argv[SPAWN_MAX_ARGS] = { "jsoncheck", JSON_RUN_OUT };
    size_t argc = 2;
    for (size_t i = 0; keys[i] != NULL; i++) {
        if (argc == sizeof argv / sizeof argv[0]) {
            vfs_unlink(JSON_RUN_OUT);
            return -E2BIG;              /* the test's own mistake: said, not cut */
        }
        argv[argc++] = keys[i];
    }
    struct cred root = CRED_ROOT;
    struct process *p;
    e = process_spawn_with("jsoncheck", argv, argc, NULL, "/", 0, &root, NULL, &p);
    if (e < 0)
        return e;
    int code = -1;
    if (process_wait(p, &code, false, timer_deadline_ms(30000)) < 0) {
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
        code = -ETIMEDOUT;
    }
    process_release(p);
    vfs_unlink(JSON_RUN_OUT);
    if (code != 0)
        kprintf("json_run: jsoncheck said no (%d) to:\n%s\n", code, text);
    return code;
}

#endif
