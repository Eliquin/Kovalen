/*
 * app_install.h - for the app test runner (proc/app_selftest_test.c),
 * which tests apps that live in other repositories (docs/APPS-SDK.md):
 * install the app's .kapp the way the
 * owner does (`install FILE.kapp`, Kondensar's program, as root), into an
 * apps folder of the test's own, so the app then runs by its name -
 * spawn("video", ...) finds /InstalledApps/video/ - and is checked by the
 * hash rule like any installed app.
 *
 *   struct ktest_app_env env;
 *   if (!ktest_app_kapp(ktest_ctx, "video.kapp", path))   no package: SKIP
 *       return;
 *   KCHECK_EQ(ktest_app_setup(&env), 0);
 *   KCHECK_EQ(ktest_app_install(path), 0);
 *   ... spawn and check the app ...
 *   ktest_app_teardown(&env);                     uninstalled, all put back
 *
 * The packages come from the host disk's Kovalen/extapps
 * (KTEST_APPS_DIR), put there by tests/run-tests.sh from TEST_KAPPS. The
 * apps folder is a
 * RAM file system laid out as on a stick with kept files (as
 * src/proc/kapp_test.c does), bound at /InstalledApps; the security store
 * goes there too for the test and is put back after.
 */
#ifndef TEST_APP_INSTALL_H
#define TEST_APP_INSTALL_H

#include <stdbool.h>
#include "fs/vfs.h"

#define KTEST_APPS_DIR "/disk/Kovalen/extapps"

struct ktest_app_env {
    struct filesystem *fs;              /* the RAM apps folder */
    struct filesystem *saved_fs;        /* the security store's, put back */
    char saved_mount[FILE_PATH_MAX];
    char saved_folder[FILE_PATH_MAX];
    int  saved_policy;                  /* exec_policy_test_override's, put back */
    /* What setup has done so far, each undone by the teardown (or by
     * setup itself when a later step fails: nothing is left behind). */
    bool policy_changed, mounted, made_mount, bound, apps_attached, store_moved;
    bool ready;
};

struct ktest_context;
/* KTEST_APPS_DIR/name into path (FILE_PATH_MAX); false if it is not there
 * (the app's repository did not pass TEST_KAPPS) - the test is then
 * marked skipped (KSKIP: told in the summary, a failure with
 * ktest.no_skip=1) and returns. */
bool ktest_app_kapp(struct ktest_context *ctx, const char *name, char *path);

/* The apps folder and the security store, ready for installing. 0 or a
 * negative error; on an error nothing is left set up. */
int  ktest_app_setup(struct ktest_app_env *env);

/* `kondensar install PATH --yes` as root: its exit code (0: installed),
 * or a negative error; what it said goes to the log when not 0. */
int  ktest_app_install(const char *path);

/* `kondensar uninstall NAME --yes` as root: its exit code. */
int  ktest_app_uninstall(const char *name);

/* Everything as before ktest_app_setup (installed apps go with it). */
void ktest_app_teardown(struct ktest_app_env *env);

#endif
