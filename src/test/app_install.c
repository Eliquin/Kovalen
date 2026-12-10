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

#define TOP     "/tmp/ktextapps"
#define APPS    TOP "/Kovalen/Apps"
#define OUT     "/tmp/ktextapps.out"
#define IN      "/tmp/ktextapps.in"

bool ktest_app_kapp(const char *name, char *path)
{
    ksnprintf(path, FILE_PATH_MAX, "%s/%s", KTEST_APPS_DIR, name);
    struct file_info info;
    if (vfs_stat(path, &info) == 0 && info.type != FILE_TYPE_DIR)
        return true;
    kprintf("(no %s on the host disk: give its repository's tests TEST_KAPPS; skipped)\n", name);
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

int ktest_app_setup(struct ktest_app_env *env)
{
    memset(env, 0, sizeof *env);
    security_store_test_get(&env->saved_fs, env->saved_mount, env->saved_folder);
    exec_policy_test_open(false);
    env->fs = ramfs_create(UID_ROOT, GID_ROOT, 0755);
    if (env->fs == NULL)
        return -ENOMEM;
    vfs_unmount(TOP);
    vfs_mkdir(TOP);
    int err = vfs_mount(TOP, env->fs);
    if (err < 0)
        return err;
    vfs_mkdir(TOP "/Kovalen");
    vfs_mkdir(TOP "/Kovalen/System");
    vfs_chmod(TOP "/Kovalen/System", 0700);
    vfs_mkdir(APPS);
    /* As on a real stick (session/homes.c): the apps' folder seen at
     * /InstalledApps, where apps are built to find their files. */
    struct file_info info;
    env->made_mount = vfs_stat(APPS_PATH, &info) < 0;
    if (env->made_mount)
        vfs_mkdir(APPS_PATH);
    err = vfs_bind(APPS_PATH, APPS);
    if (err < 0)
        return err;
    apps_attach(env->fs, APPS_PATH);
    security_store_attach(env->fs, TOP, "Kovalen/System");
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
    if (env->ready) {
        apps_detach();
        vfs_unmount(APPS_PATH);
        if (env->made_mount)
            vfs_rmdir(APPS_PATH);
    }
    if (env->saved_fs != NULL)
        security_store_attach(env->saved_fs, env->saved_mount, env->saved_folder);
    else
        security_store_detach();
    vfs_unmount(TOP);
    vfs_rmdir(TOP);
    env->ready = false;
}
