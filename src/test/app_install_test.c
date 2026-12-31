/*
 * app_install_test.c - the app tests' apps folder (src/test/app_install.c)
 * puts back everything it changed (audit 13).
 *
 * It used to leave execution control "closed" for every later test (it
 * closed it and never put back what was there), and a set-up that failed
 * half-way left its RAM folder mounted at /tmp/ktextapps (and leaked it)
 * for the next app test to trip over. Here: the override, the security
 * store and the mounts are the same after a set-up and tear-down, and
 * after a set-up made to fail at its bind (a FILE where /InstalledApps,
 * the bind's folder, goes).
 */
#include "test/ktest.h"
#include "test/app_install.h"
#include "security/security.h"
#include "security/apps.h"
#include "fs/vfs.h"
#include "lib/errno.h"
#include "lib/string.h"

#define TOP "/tmp/ktextapps"            /* app_install.c's */

static struct filesystem *store_fs(void)
{
    struct filesystem *fs = NULL;
    static char mount[FILE_PATH_MAX], folder[FILE_PATH_MAX];
    security_store_test_get(&fs, mount, folder);
    return fs;
}

KTEST(app_install_puts_back_what_it_changed)
{
    struct filesystem *store_before = store_fs();
    int policy_before = exec_policy_test_override(1);   /* open, to see it come back */
    struct ktest_app_env env;
    int err = ktest_app_setup(&env);
    bool set_up = err == 0 && vfs_mounted_at(TOP) != NULL && store_fs() != store_before;
    int closed = exec_policy_test_override(0);
    exec_policy_test_override(closed);
    ktest_app_teardown(&env);
    int after = exec_policy_test_override(policy_before);
    KCHECK_EQ(err, 0);
    KCHECK(set_up);
    KCHECK_EQ(closed, 0);                               /* closed while installed */
    KCHECK_EQ(after, 1);                                /* and put back */
    KCHECK(vfs_mounted_at(TOP) == NULL);
    KCHECK(store_fs() == store_before);
}

KTEST(app_install_set_up_that_fails_leaves_nothing)
{
    struct file_info info;
    if (vfs_stat(APPS_PATH, &info) == 0)
        KSKIP(APPS_PATH " exists on this image: its bind can't be made to fail here");
    struct vfs_file *f;
    KCHECK_EQ(vfs_open(APPS_PATH, FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE, &f), 0);
    vfs_close(f);
    struct filesystem *store_before = store_fs();
    int policy_before = exec_policy_test_override(1);
    struct ktest_app_env env;
    int err = ktest_app_setup(&env);
    bool mounted = vfs_mounted_at(TOP) != NULL;
    bool top_left = vfs_stat(TOP, &info) == 0;
    bool store_moved = store_fs() != store_before;
    int after = exec_policy_test_override(policy_before);
    bool ready = env.ready;
    ktest_app_teardown(&env);                           /* harmless after a failure */
    int removed = vfs_unlink(APPS_PATH);
    KCHECK(err < 0);
    KCHECK(!ready);
    KCHECK(!mounted);
    KCHECK(!top_left);
    KCHECK(!store_moved);
    KCHECK_EQ(after, 1);
    KCHECK_EQ(removed, 0);
}
