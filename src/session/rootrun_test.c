/*
 * rootrun_test.c - the root dialog's kernel rules (TK5c; session/rootrun.h).
 *
 *   root_dialog_call_is_only_for_the_desktops_portalk   each fact about
 *                                                       the caller alone
 *   root_dialog_runs_only_the_kernels_list              every entry, and
 *                                                       what is near it
 *   root_dialog_request_strings_must_end_inside
 *
 * The whole way (the desktop starts the dialog, the person types root's
 * password, settings runs as root, a wrong password, the wait) is
 * desktop_rootdialog_test.c; an agent's -EPERM from a real program is in
 * agenttest's check (agents_test.c).
 */
#include "test/ktest.h"
#include "session/rootrun.h"
#include "proc/cred.h"
#include "lib/errno.h"
#include "lib/string.h"

KTEST(root_dialog_call_is_only_for_the_desktops_portalk)
{
    struct cred person = { 1000, 1000, 0 }, agent = { 1000, 1000, 7 }, other = { 1001, 1001, 0 };
    /* The one caller that may. */
    KCHECK_EQ(rootrun_caller_allowed(true, "/bin/portalk", 40, 40, &person, true, 1000), 0);
    /* A copy of portalk on a disk is not the boot image's. */
    KCHECK_EQ(rootrun_caller_allowed(false, "/bin/portalk", 40, 40, &person, true, 1000),
              -EPERM);
    /* Another program of the boot image. */
    KCHECK_EQ(rootrun_caller_allowed(true, "/bin/settings", 40, 40, &person, true, 1000),
              -EPERM);
    KCHECK_EQ(rootrun_caller_allowed(true, "/bin/portalk2", 40, 40, &person, true, 1000),
              -EPERM);
    /* portalk started by someone else than the desktop (a program can
     * start /bin/portalk itself), or with no desktop at all. */
    KCHECK_EQ(rootrun_caller_allowed(true, "/bin/portalk", 41, 40, &person, true, 1000),
              -EPERM);
    KCHECK_EQ(rootrun_caller_allowed(true, "/bin/portalk", 0, 0, &person, true, 1000), -EPERM);
    /* As an agent, as someone else, or with nobody logged in. */
    KCHECK_EQ(rootrun_caller_allowed(true, "/bin/portalk", 40, 40, &agent, true, 1000), -EPERM);
    KCHECK_EQ(rootrun_caller_allowed(true, "/bin/portalk", 40, 40, &other, true, 1000), -EPERM);
    KCHECK_EQ(rootrun_caller_allowed(true, "/bin/portalk", 40, 40, &person, false, 1000),
              -EPERM);
    /* K488: only the portalk the desktop named for this dialog, named by
     * the desktop of now - not another portalk of the same desktop (a
     * chooser's), none named, nor one a desktop that is gone named. */
    KCHECK_EQ(rootrun_dialog_named(52, 52, 40, 40), 0);
    KCHECK_EQ(rootrun_dialog_named(53, 52, 40, 40), -EPERM);
    KCHECK_EQ(rootrun_dialog_named(52, 0, 0, 40), -EPERM);
    KCHECK_EQ(rootrun_dialog_named(0, 0, 40, 40), -EPERM);
    KCHECK_EQ(rootrun_dialog_named(52, 52, 39, 40), -EPERM);
    KCHECK_EQ(rootrun_dialog_named(52, 52, 40, 0), -EPERM);
    /* Naming is the desktop's alone (a kernel thread is no desktop). */
    KCHECK_EQ(rootrun_sys_dialog(NULL, 52), -EPERM);
    KCHECK_EQ(rootrun_sys_dialog(NULL, 0), -EPERM);
    /* And the system call itself from a kernel thread (no process). */
    struct login_root_run r;
    memset(&r, 0, sizeof r);
    KCHECK_EQ(rootrun_sys_run(NULL, &r), -EPERM);
    KCHECK_EQ(rootrun_sys_password(NULL, "a", "b"), -EPERM);
}

static int request4(const char *program, const char *a0, const char *a1, const char *a2,
                    const char *a3, const char *argv[ROOTRUN_ARGV_MAX], size_t *argc)
{
    static struct login_root_run r;
    memset(&r, 0, sizeof r);
    r.version = LOGIN_ROOT_RUN_VERSION;
    strlcpy(r.program, program, sizeof r.program);
    const char *args[4] = { a0, a1, a2, a3 };
    for (int i = 0; i < 4; i++)
        if (args[i] != NULL) {
            strlcpy(r.args[i], args[i], sizeof r.args[i]);
            r.argc = (uint32_t)i + 1;
        }
    return rootrun_request_argv(&r, argv, argc);
}

static int request(const char *program, const char *a0, const char *a1, const char *a2,
                   const char *argv[ROOTRUN_ARGV_MAX], size_t *argc)
{
    return request4(program, a0, a1, a2, NULL, argv, argc);
}

/* An install as the dialog asks it (K487): the app's name and the SHA-256
 * of the bytes it read and showed. */
#define EXPECT "--expect=hello-window"
#define SHA    "--sha256=00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff"
static int install(const char *path, const char *argv[ROOTRUN_ARGV_MAX], size_t *argc)
{
    return request4("settings", "--install-app", path, EXPECT, SHA, argv, argc);
}

KTEST(root_dialog_runs_only_the_kernels_list)
{
    const char *argv[ROOTRUN_ARGV_MAX];
    size_t argc;
    /* Every entry, and what the kernel starts for it. */
    KCHECK_EQ(install("/home/ann/Downloads/x.kapp", argv, &argc), 0);
    KCHECK_EQ(argc, 6u);
    KCHECK(strcmp(argv[0], "settings") == 0 && strcmp(argv[1], "--install-app") == 0 &&
           strcmp(argv[2], "/home/ann/Downloads/x.kapp") == 0 &&
           strcmp(argv[3], "--no-window") == 0 && strcmp(argv[4], EXPECT) == 0 &&
           strcmp(argv[5], SHA) == 0);
    /* K487: an install without what the dialog showed, or with anything
     * else in its place, is not on the list. */
    KCHECK_EQ(request("settings", "--install-app", "/x.kapp", NULL, argv, &argc), -EPERM);
    KCHECK_EQ(request("settings", "--install-app", "/x.kapp", EXPECT, argv, &argc), -EPERM);
    KCHECK_EQ(request4("settings", "--install-app", "/x.kapp", SHA, EXPECT, argv, &argc),
              -EPERM);
    KCHECK_EQ(request4("settings", "--install-app", "/x.kapp", "--expect=Hello", SHA, argv,
                       &argc), -EPERM);
    KCHECK_EQ(request4("settings", "--install-app", "/x.kapp", "--expect=a b", SHA, argv,
                       &argc), -EPERM);
    KCHECK_EQ(request4("settings", "--install-app", "/x.kapp", "--expect=", SHA, argv, &argc),
              -EPERM);
    KCHECK_EQ(request4("settings", "--install-app", "/x.kapp", EXPECT, "--sha256=00ff", argv,
                       &argc), -EPERM);
    KCHECK_EQ(request4("settings", "--install-app", "/x.kapp", EXPECT,
                       "--sha256=00112233445566778899AABBCCDDEEFF00112233445566778899aabbccddeeff",
                       argv, &argc), -EPERM);
    KCHECK_EQ(request4("settings", "--install-app", "/x.kapp", EXPECT,
                       "--sha256=00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff0",
                       argv, &argc), -EPERM);
    KCHECK_EQ(request4("settings", "--install-app", "/x.kapp", EXPECT, "--no-window", argv,
                       &argc), -EPERM);
    /* Two options belong to an install only. */
    KCHECK_EQ(request4("settings", "--uninstall-app", "snake", "--delete-data", "--delete-data",
                       argv, &argc), -EPERM);
    KCHECK_EQ(request("settings", "--uninstall-app", "snake", NULL, argv, &argc), 0);
    KCHECK_EQ(argc, 3u);
    KCHECK_EQ(request("settings", "--uninstall-app", "snake", "--delete-data", argv, &argc), 0);
    KCHECK(argc == 4 && strcmp(argv[3], "--delete-data") == 0);
    KCHECK_EQ(request("settings", "--create-account", "bob", NULL, argv, &argc), 0);
    KCHECK_EQ(request("settings", "--delete-account", "bob", NULL, argv, &argc), 0);
    KCHECK_EQ(request("settings", "--delete-account", "bob", "--delete-home", argv, &argc), 0);
    KCHECK(argc == 4 && strcmp(argv[3], "--delete-home") == 0);

    /* Not on the list: another program, another action, too few or too
     * many words, an option of another entry. */
    KCHECK_EQ(request("shell", "--create-account", "bob", NULL, argv, &argc), -EPERM);
    KCHECK_EQ(request("settings", "--set-password", "root", NULL, argv, &argc), -EPERM);
    KCHECK_EQ(request("settings", "--create-account", NULL, NULL, argv, &argc), -EPERM);
    KCHECK_EQ(request("settings", "--create-account", "bob", "--delete-home", argv, &argc),
              -EPERM);
    KCHECK_EQ(request4("settings", "--install-app", "/x.kapp", "--no-window", SHA, argv, &argc),
              -EPERM);
    KCHECK_EQ(request("settings", "--uninstall-app", "snake", "--delete-home", argv, &argc),
              -EPERM);
    /* Arguments that would be read as options, or aren't names. */
    KCHECK_EQ(request("settings", "--uninstall-app", "--delete-data", NULL, argv, &argc),
              -EPERM);
    KCHECK_EQ(request("settings", "--uninstall-app", "../etc", NULL, argv, &argc), -EPERM);
    KCHECK_EQ(request("settings", "--delete-account", "root", NULL, argv, &argc), -EPERM);
    KCHECK_EQ(request("settings", "--create-account", "-x", NULL, argv, &argc), -EPERM);
    KCHECK_EQ(install("x.kapp", argv, &argc), -EPERM);
    KCHECK_EQ(install("--no-window", argv, &argc), -EPERM);
    /* A path whose shown text is not what root opens: a control
     * character, a right-to-left mark (U+202E), an isolate (U+2066). */
    KCHECK_EQ(install("/a\tb.kapp", argv, &argc), -EPERM);
    KCHECK_EQ(install("/a\xE2\x80\xAEppak.exe", argv, &argc), -EPERM);
    KCHECK_EQ(install("/a\xE2\x81\xA6x.kapp", argv, &argc), -EPERM);
    /* ... a line separator (U+2028), a zero-width space (U+200B), a byte
     * order mark (U+FEFF), the Arabic letter mark (U+061C), C1 controls,
     * and broken UTF-8 (TK5c review). */
    static const char *const hidden[] = { "/a\xE2\x80\xA8" "b.kapp", "/a\xE2\x80\x8B" "b.kapp",
                                          "/a\xEF\xBB\xBF" "b.kapp", "/a\xD8\x9C" "b.kapp",
                                          "/a\xC2\x85" "b.kapp", "/a\xC3" "b.kapp",
                                          "/a\xFF.kapp", "/a\xE2\x81\x9F.kapp" };
    for (size_t i = 0; i < sizeof hidden / sizeof hidden[0]; i++)
        KCHECK_EQ(install(hidden[i], argv, &argc), -EPERM);
    /* Other UTF-8 is fine. */
    KCHECK_EQ(install("/home/ann/caf\xC3\xA9.kapp", argv, &argc), 0);
}

KTEST(root_dialog_request_strings_must_end_inside)
{
    static struct login_root_run r;
    memset(&r, 0, sizeof r);
    r.version = LOGIN_ROOT_RUN_VERSION;
    r.argc = 2;
    strlcpy(r.program, "settings", sizeof r.program);
    strlcpy(r.args[0], "--create-account", sizeof r.args[0]);
    strlcpy(r.args[1], "bob", sizeof r.args[1]);
    KCHECK(rootrun_request_terminated(&r));
    const char *argv[ROOTRUN_ARGV_MAX];
    size_t argc;
    KCHECK_EQ(rootrun_request_argv(&r, argv, &argc), 0);
    /* Each field full to its end, without a '\0'. */
    memset(r.password, 'p', sizeof r.password);
    KCHECK(!rootrun_request_terminated(&r));
    r.password[0] = '\0';
    memset(r.args[3], 'a', sizeof r.args[3]);
    KCHECK(!rootrun_request_terminated(&r));
    r.args[3][0] = '\0';
    memset(r.program, 's', sizeof r.program);
    KCHECK(!rootrun_request_terminated(&r));
    strlcpy(r.program, "settings", sizeof r.program);
    /* An unused argument that is not empty, another version, reserved. */
    strlcpy(r.args[3], "x", sizeof r.args[3]);
    KCHECK_EQ(rootrun_request_argv(&r, argv, &argc), -EINVAL);
    r.args[3][0] = '\0';
    r.version = 2;
    KCHECK_EQ(rootrun_request_argv(&r, argv, &argc), -EINVAL);
    r.version = LOGIN_ROOT_RUN_VERSION;
    r.reserved = 1;
    KCHECK_EQ(rootrun_request_argv(&r, argv, &argc), -EINVAL);
}
