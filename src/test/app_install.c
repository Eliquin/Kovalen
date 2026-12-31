/*
 * app_install.c - installing an app's .kapp for its kernel tests
 * (test/app_install.h; the same steps as src/proc/kapp_test.c).
 */
#include <stdint.h>
#include "test/app_install.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "security/security.h"
#include "security/apps.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/kprintf.h"
#include "test/ktest.h"

#define TOP     "/tmp/ktextapps"
#define APPS    TOP "/Kovalen/Apps"
#define OUT     "/tmp/ktextapps.out"
#define IN      "/tmp/ktextapps.in"

bool ktest_app_kapp(struct ktest_context *ctx, const char *name, char *path)
{
    ksnprintf(path, FILE_PATH_MAX, "%s/%s", KTEST_APPS_DIR, name);
    struct file_info info;
    if (vfs_stat(path, &info) == 0 && info.type != FILE_TYPE_DIR)
        return true;
    /* Not a silent pass (audit 13): a SKIP in the run's summary, and a
     * failure with ktest.no_skip=1. */
    ktest_skip(ctx, "no %s on the host disk: its repository's tests give it with TEST_KAPPS",
               name);
    return false;
}

/* Kondensar's program as root, its output to the log if it fails. */
static int kondensar(const char *const *argv, size_t argc)
{
    struct vfs_file *log, *in;
    int err = vfs_open(OUT, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &log);
    if (err < 0)
        return err;
    /* An empty input: a question would be answered "no". */
    err = vfs_open(IN, FILE_READ | FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &in);
    if (err < 0) {
        vfs_close(log);
        return err;
    }
    struct spawn_std std = {
        .object = { &in->object, &log->object, &log->object },
        .rights = { RIGHT_READ, RIGHT_WRITE, RIGHT_WRITE },
    };
    struct cred root = CRED_ROOT;
    struct process *p;
    err = process_spawn_with(argv[0], argv, argc, NULL, "/", 0, &root, &std, &p);
    vfs_close(log);
    vfs_close(in);
    if (err < 0)
        return err;
    int code = -1;
    if (process_wait(p, &code, false, timer_deadline_ms(300000)) < 0) {
        process_kill(p);
        process_wait(p, &code, false, timer_deadline_ms(10000));
        code = -ETIMEDOUT;
    }
    process_release(p);
    if (code != 0) {
        void *data = NULL;
        size_t size = 0;
        vfs_read_whole(OUT, 1 << 16, &data, &size);
        char chunk[257];
        kprintf("%s %s said (exit %d):\n", argv[0], argv[1], code);
        for (size_t at = 0; data != NULL && at < size; at += 256) {
            size_t n = size - at < 256 ? size - at : 256;
            memcpy(chunk, (const char *)data + at, n);
            chunk[n] = 0;
            kprintf("%s", chunk);
        }
        kfree(data);
    }
    vfs_unlink(OUT);
    vfs_unlink(IN);
    return code;
}

/* Put back what setup did so far (and teardown all of it): each step is
 * undone only if it was done. */
static void undo_setup(struct ktest_app_env *env)
{
    if (env->apps_attached)
        apps_detach();
    if (env->bound)
        vfs_unmount(APPS_PATH);
    if (env->made_mount)
        vfs_rmdir(APPS_PATH);
    if (env->store_moved) {
        if (env->saved_fs != NULL)
            security_store_attach(env->saved_fs, env->saved_mount, env->saved_folder);
        else
            security_store_detach();
    }
    if (env->mounted) {
        /* Mounted: unmounting hands the RAM file system back (it is the
         * mount's now). Not mounted: ours to free. */
        vfs_unmount(TOP);
    } else if (env->fs != NULL) {
        mutex_lock(&env->fs->lock);     /* (as homes.c: never mounted) */
        env->fs->ops->unmount(env->fs);
        mutex_unlock(&env->fs->lock);
        kfree(env->fs);
    }
    env->fs = NULL;
    vfs_rmdir(TOP);
    if (env->policy_changed)
        exec_policy_test_override(env->saved_policy);
    env->bound = env->made_mount = env->apps_attached = env->store_moved = false;
    env->mounted = env->policy_changed = env->ready = false;
}

int ktest_app_setup(struct ktest_app_env *env)
{
    memset(env, 0, sizeof *env);
    security_store_test_get(&env->saved_fs, env->saved_mount, env->saved_folder);
    /* Closed, as on a real stick: an installed app runs by the hash rule.
     * What it was is put back by the teardown (audit 13: it was left
     * closed for every later test). */
    env->saved_policy = exec_policy_test_override(0);
    env->policy_changed = true;
    env->fs = ramfs_create(UID_ROOT, GID_ROOT, 0755);
    if (env->fs == NULL) {
        undo_setup(env);
        return -ENOMEM;
    }
    vfs_unmount(TOP);                   /* one a crashed run may have left */
    int err = vfs_mkdir(TOP);
    if (err < 0 && err != -EEXIST) {
        undo_setup(env);
        return err;
    }
    err = vfs_mount(TOP, env->fs);
    if (err < 0) {
        undo_setup(env);
        return err;
    }
    env->mounted = true;
    static const struct { const char *path; uint32_t mode; } dirs[] = {
        { TOP "/Kovalen", 0755 }, { TOP "/Kovalen/System", 0700 }, { APPS, 0755 },
    };
    for (size_t i = 0; i < sizeof dirs / sizeof dirs[0]; i++) {
        err = vfs_mkdir(dirs[i].path);
        if (err == 0)
            err = vfs_chmod(dirs[i].path, dirs[i].mode);
        if (err < 0) {
            undo_setup(env);
            return err;
        }
    }
    /* As on a real stick (session/homes.c): the apps' folder seen at
     * /InstalledApps, where apps are built to find their files. */
    struct file_info info;
    if (vfs_stat(APPS_PATH, &info) < 0) {
        err = vfs_mkdir(APPS_PATH);
        if (err < 0) {
            undo_setup(env);
            return err;
        }
        env->made_mount = true;
    }
    err = vfs_bind(APPS_PATH, APPS);
    if (err < 0) {
        undo_setup(env);
        return err;
    }
    env->bound = true;
    apps_attach(env->fs, APPS_PATH);
    env->apps_attached = true;
    security_store_attach(env->fs, TOP, "Kovalen/System");
    env->store_moved = true;
    env->ready = true;
    return 0;
}

int ktest_app_install(const char *path)
{
    const char *argv[] = { "kondensar", "install", path, "--yes" };
    return kondensar(argv, 4);
}

int ktest_app_uninstall(const char *name)
{
    const char *argv[] = { "kondensar", "uninstall", name, "--yes" };
    return kondensar(argv, 4);
}

void ktest_app_teardown(struct ktest_app_env *env)
{
    undo_setup(env);
}
