/*
 * rootrun_test.c - the root dialog's kernel rules (TK5c; session/rootrun.h).
 *
 *   root_dialog_call_is_only_for_the_desktops_portalk   each fact about
 *                                                       the caller alone
 *   root_dialog_runs_only_the_kernels_list              every entry, and
 *                                                       what is near it
 *   root_dialog_request_strings_must_end_inside
 *   root_dialog_v2_takes_only_a_boot_image_program_text  (K539) the
 *                                                       program's text:
 *                                                       /bin/NAME only,
 *                                                       no path tricks,
 *                                                       no installed app
 *   root_dialog_v2_list_job_is_version_1s_list          (K539) the old
 *                                                       jobs, through v2
 *   root_dialog_v2_starts_the_boot_images_program_detached  (K539) as
 *                                                       root, no parent,
 *                                                       "/", root's own
 *                                                       environment
 *   root_dialog_v2_refuses_a_file_not_on_the_boot_image (K539) judged on
 *                                                       the file opened
 *   root_task_children_keep_to_the_allow_list           (K539 final
 *                                                       review) the mark,
 *                                                       its children and
 *                                                       theirs, the log
 *   root_task_mark_leaves_ordinary_root_alone           only the dialog's
 *   root_dialog_refusals_are_logged_whole               rule, program,
 *                                                       each argument;
 *                                                       the up-front job
 *   root_dialog_long_refusal_stays_within_the_log_cap   about 400 bytes,
 *                                                       then length and
 *                                                       SHA-256
 *   root_task_refusal_loop_keeps_the_log                a loop of 50
 *   root_dialog_refused_job_uses_up_the_naming          one job a dialog
 *
 * The whole way (the desktop starts the dialog, the person types root's
 * password on the secure screen, settings runs as root, a wrong password,
 * the wait) is desktop_rootdialog_test.c; the secure screen's request
 * itself (K1400) is rootprompt_test.c's; an agent's -EPERM from a real
 * program is in agenttest's check (agents_test.c).
 */
#include "test/ktest.h"
#include "session/rootrun.h"
#include "proc/cred.h"
#include "proc/process.h"
#include "proc/environment.h"
#include "security/security.h"
#include "fs/vfs.h"
#include "mm/kheap.h"
#include "drivers/timer.h"
#include "abi/pipe.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "proc/terminal.h"
#include "sched/thread.h"
#include "lib/sha256.h"
#include "lib/format.h"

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
    KCHECK_EQ(rootrun_sys_run(NULL, NULL, &r), -EPERM);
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

/* ------------------------------------------------- version 2 (K539) -- */

static struct login_root_run2 v2;

static void v2_program(const char *program, const char *a0, const char *a1)
{
    memset(&v2, 0, sizeof v2);
    v2.version = LOGIN_ROOT_RUN_VERSION2;
    v2.job = LOGIN_ROOT_JOB_PROGRAM;
    for (int i = 0; i < 3; i++)
        v2.std[i] = PIPE_SPAWN_INHERIT;
    strlcpy(v2.program, program, sizeof v2.program);
    if (a0 != NULL) {
        strlcpy(v2.args[0], a0, sizeof v2.args[0]);
        v2.argc = 1;
    }
    if (a1 != NULL) {
        strlcpy(v2.args[1], a1, sizeof v2.args[1]);
        v2.argc = 2;
    }
}

static int v2_check(const char *program, const char *a0, const char *a1)
{
    const char *why;
    v2_program(program, a0, a1);
    int r = rootrun_request2_program(&v2, &why);
    if ((r == -EPERM) != (why != NULL))
        return -12345;                  /* a refusal must name its rule */
    return r;
}

KTEST(root_dialog_v2_takes_only_a_boot_image_program_text)
{
    /* The boot image's programs, with arguments as the person typed them. */
    KCHECK_EQ(v2_check("/bin/taskmgr", "--service", "netk"), 0);
    KCHECK_EQ(v2_check("/bin/files", "/home/ann/my folder", NULL), 0);
    KCHECK_EQ(v2_check("/bin/service", "restart", "netk"), 0);
    /* Not on the owner's allow-list (25 December 2026). */
    KCHECK_EQ(v2_check("/bin/spin", "sleep", NULL), -EPERM);
    KCHECK_EQ(v2_check("/bin/kosh", "-c", "x"), -EPERM);
    KCHECK_EQ(v2_check("/bin/notepad", "/home/ann/todo list.txt", NULL), -EPERM);
    KCHECK(rootrun_request2_terminated(&v2));
    /* Path tricks: up and out, a folder under /bin, a relative or bare
     * name (which would fall back to an installed app), an installed
     * app's own file, doubled slashes, a hidden name, "." and "..". */
    static const char *const tricks[] = {
        "/bin/../tmp/x", "/bin/./spin", "/bin//spin", "/bin/sub/x", "bin/spin", "spin",
        "snake", "/InstalledApps/snake/snake", "/home/ann/spin", "/tmp/spin", "/bin/",
        "/bin/.hidden", "/bin/.", "/bin/..", "/bin/a b", "/bin/spin\t", "/BIN/spin",
        "/bin/sp\xC3\xA9n", "",
    };
    for (size_t i = 0; i < sizeof tricks / sizeof tricks[0]; i++)
        KCHECK_EQ(v2_check(tricks[i], NULL, NULL), -EPERM);
    /* The session's and the services' own programs: never a root task. */
    static const char *const own[] = { "initk", "securityk", "sessionk", "accountk", "netk",
                                       "diskk", "desktop", "login", "portalk" };
    for (size_t i = 0; i < sizeof own / sizeof own[0]; i++) {
        char path[32];
        strlcpy(path, "/bin/", sizeof path);
        strlcpy(path + 5, own[i], sizeof path - 5);
        KCHECK_EQ(v2_check(path, NULL, NULL), -EPERM);
    }
    KCHECK_EQ(v2_check("/bin/desktop2", NULL, NULL), -EPERM);  /* nor anything off the list */
    /* An argument the dialog can't show as it is (a right-to-left mark, a
     * control character, broken UTF-8). */
    KCHECK_EQ(v2_check("/bin/files", "a\xE2\x80\xAE" "b", NULL), -EPERM);
    KCHECK_EQ(v2_check("/bin/files", "ok", "a\nb"), -EPERM);
    KCHECK_EQ(v2_check("/bin/files", "\xFF", NULL), -EPERM);
    /* Malformed: standard handles asked for, an unused argument not
     * empty, too many, another job, version or reserved word. */
    const char *why;
    v2_program("/bin/spin", NULL, NULL);
    v2.std[1] = 3;
    KCHECK_EQ(rootrun_request2_program(&v2, &why), -EINVAL);
    v2_program("/bin/spin", "a", NULL);
    strlcpy(v2.args[5], "x", sizeof v2.args[5]);
    KCHECK_EQ(rootrun_request2_program(&v2, &why), -EINVAL);
    v2_program("/bin/spin", NULL, NULL);
    v2.argc = LOGIN_ROOT2_ARGS_MAX + 1;
    KCHECK_EQ(rootrun_request2_program(&v2, &why), -EINVAL);
    v2_program("/bin/spin", NULL, NULL);
    v2.job = 3;
    KCHECK_EQ(rootrun_request2_program(&v2, &why), -EINVAL);
    v2_program("/bin/spin", NULL, NULL);
    v2.version = LOGIN_ROOT_RUN_VERSION;
    KCHECK_EQ(rootrun_request2_program(&v2, &why), -EINVAL);
    v2_program("/bin/spin", NULL, NULL);
    v2.reserved = 1;
    KCHECK_EQ(rootrun_request2_program(&v2, &why), -EINVAL);
    /* Strings must end inside their fields. */
    v2_program("/bin/spin", NULL, NULL);
    memset(v2.args[LOGIN_ROOT2_ARGS_MAX - 1], 'a', sizeof v2.args[0]);
    KCHECK(!rootrun_request2_terminated(&v2));
    v2_program("/bin/spin", NULL, NULL);
    memset(v2.program, 'p', sizeof v2.program);
    KCHECK(!rootrun_request2_terminated(&v2));
    /* And the system call from a kernel thread (no process). */
    v2_program("/bin/spin", NULL, NULL);
    KCHECK_EQ(rootrun_sys_run(NULL, NULL, &v2), -EPERM);
}

KTEST(root_dialog_v2_list_job_is_version_1s_list)
{
    static struct login_root_run r1;
    const char *argv[ROOTRUN_ARGV_MAX];
    size_t argc;
    memset(&v2, 0, sizeof v2);
    v2.version = LOGIN_ROOT_RUN_VERSION2;
    v2.job = LOGIN_ROOT_JOB_LIST;
    v2.argc = 3;
    for (int i = 0; i < 3; i++)
        v2.std[i] = PIPE_SPAWN_INHERIT;
    strlcpy(v2.program, "settings", sizeof v2.program);
    strlcpy(v2.args[0], "--delete-account", sizeof v2.args[0]);
    strlcpy(v2.args[1], "bob", sizeof v2.args[1]);
    strlcpy(v2.args[2], "--delete-home", sizeof v2.args[2]);
    KCHECK_EQ(rootrun_request2_list(&v2, &r1), 0);
    KCHECK_EQ(rootrun_request_argv(&r1, argv, &argc), 0);
    KCHECK(argc == 4 && strcmp(argv[1], "--delete-account") == 0 &&
           strcmp(argv[3], "--delete-home") == 0);
    /* The same rules: off the list is off the list. */
    strlcpy(v2.args[0], "--set-password", sizeof v2.args[0]);
    KCHECK_EQ(rootrun_request2_list(&v2, &r1), 0);
    KCHECK_EQ(rootrun_request_argv(&r1, argv, &argc), -EPERM);
    /* Longer than any entry, or an unused argument not empty. */
    strlcpy(v2.args[0], "--delete-account", sizeof v2.args[0]);
    v2.argc = 5;
    KCHECK_EQ(rootrun_request2_list(&v2, &r1), -EPERM);
    v2.argc = 3;
    strlcpy(v2.args[6], "x", sizeof v2.args[6]);
    KCHECK_EQ(rootrun_request2_list(&v2, &r1), -EINVAL);
    v2.args[6][0] = '\0';
    /* A program name longer than version 1's field is no list entry. */
    strlcpy(v2.program, "settings-but-much-longer", sizeof v2.program);
    KCHECK_EQ(rootrun_request2_list(&v2, &r1), -EPERM);
}

/* The program started (by pid), or NULL; with a reference. */
static struct process *started(int64_t pid)
{
    return pid > 0 ? process_find(pid) : NULL;
}

static void end_it(struct process *p)
{
    if (p == NULL)
        return;
    process_kill(p);
    int code;
    process_wait(p, &code, false, timer_deadline_ms(10000));
    process_put(p);
}

KTEST(root_dialog_v2_starts_the_boot_images_program_detached)
{
    const char *args[] = { "sleep" };
    int64_t pid = 0;
    KCHECK_EQ(rootrun_start_program("/bin/spin", args, 1, &pid), 0);
    struct process *p = started(pid);
    KCHECK(p != NULL);
    if (p != NULL) {
        struct cred c = process_cred(p);
        KCHECK_EQ(c.uid, UID_ROOT);
        KCHECK_EQ(c.agent, 0u);
        KCHECK_EQ(process_parent_pid(p), 0);        /* nobody's child */
        KCHECK(p->system_program && strcmp(p->path, "/bin/spin") == 0);
        char cwd[FILE_PATH_MAX];
        process_get_cwd(p, cwd);
        KCHECK(strcmp(cwd, "/") == 0);
        /* Root's default environment, never a caller's. */
        const char *path = env_get(&p->environment, "PATH");
        KCHECK(path != NULL && strcmp(path, "/bin") == 0);
        KCHECK(env_get(&p->environment, "LD_PRELOAD") == NULL);
        KCHECK(p->environment.count <= 5u);          /* PATH, LANG, HOME, USER, LOGNAME */
        KCHECK(strstr(p->command_line, "spin sleep") != NULL);
        KCHECK_EQ(p->std_redirected, 0u);           /* no standard handles */
    }
    end_it(p);
    /* Too many arguments never reach the spawn. */
    const char *many[LOGIN_ROOT2_ARGS_MAX + 1];
    for (size_t i = 0; i < LOGIN_ROOT2_ARGS_MAX + 1; i++)
        many[i] = "x";
    KCHECK_EQ(rootrun_start_program("/bin/spin", many, LOGIN_ROOT2_ARGS_MAX + 1, &pid), -E2BIG);
}

#define V2_DIR  "/tmp/ktrootrun"
#define V2_COPY V2_DIR "/spin"
#define V2_LINK V2_DIR "/link"

static int copy_spin(void)
{
    void *image;
    size_t size;
    int err = vfs_read_whole("/bin/spin", 4u << 20, &image, &size);
    if (err < 0)
        return err;
    struct vfs_file *f;
    err = vfs_open(V2_COPY, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f);
    if (err == 0) {
        long n = vfs_write(f, image, size);
        vfs_close(f);
        err = n < 0 ? (int)n : (size_t)n == size ? 0 : -EIO;
    }
    kfree(image);
    return err == 0 ? vfs_chmod(V2_COPY, 0755) : err;
}

KTEST(root_dialog_v2_refuses_a_file_not_on_the_boot_image)
{
    /* The same bytes as /bin/spin, in a place an open policy trusts: an
     * ordinary spawn runs it, the root dialog's never - the rule is the
     * file's place, not its contents or its name. */
    exec_policy_test_open(true);
    vfs_mkdir(V2_DIR);
    KCHECK_EQ(copy_spin(), 0);
    const char *args[] = { "sleep" };
    struct cred root = CRED_ROOT;
    struct process *plain = NULL;
    const char *argv[] = { "spin", "sleep" };
    KCHECK_EQ(process_spawn_as(V2_COPY, argv, 2, NULL, "/", 0, &root, &plain), 0);
    if (plain != NULL) {
        process_kill(plain);
        int code;
        process_wait(plain, &code, false, WAIT_FOREVER);
        process_release(plain);
    }
    int64_t pid = 0;
    KCHECK_EQ(rootrun_start_program(V2_COPY, args, 1, &pid), -EPERM);
    /* A link to it is it (links resolved before the rule). */
    vfs_unlink(V2_LINK);
    KCHECK_EQ(vfs_symlink(V2_COPY, V2_LINK), 0);
    KCHECK_EQ(rootrun_start_program(V2_LINK, args, 1, &pid), -EPERM);
    /* A link to the boot image's program is that program. */
    vfs_unlink(V2_LINK);
    KCHECK_EQ(vfs_symlink("/bin/spin", V2_LINK), 0);
    pid = 0;
    KCHECK_EQ(rootrun_start_program(V2_LINK, args, 1, &pid), 0);
    struct process *p = started(pid);
    KCHECK(p != NULL && strcmp(p->path, "/bin/spin") == 0);
    end_it(p);
    /* /bin itself is no program, nor a name with a folder under /bin. */
    KCHECK(rootrun_start_program("/bin", args, 1, &pid) < 0);
    KCHECK(rootrun_start_program("/bin/no-such-program", args, 1, &pid) < 0);
    vfs_unlink(V2_LINK);
    vfs_unlink(V2_COPY);
    vfs_rmdir(V2_DIR);
    exec_policy_test_open(false);
}

/* K539 review: a detached start has no terminal - not even the calling
 * thread's (a terminal window's shell): SPAWN_NO_TERMINAL. */
KTEST(root_dialog_v2_start_has_no_terminal)
{
    struct terminal *t = terminal_test_make();
    KCHECK(t != NULL);
    if (t == NULL)
        return;
    struct thread *self = thread_current();
    struct terminal *before = self->terminal;
    self->terminal = t;
    const char *args[] = { "sleep" };
    int64_t pid = 0;
    int err = rootrun_start_program("/bin/spin", args, 1, &pid);
    self->terminal = before;
    struct process *p = err == 0 ? started(pid) : NULL;
    bool none = p != NULL && p->terminal == NULL;
    end_it(p);
    terminal_put(t);
    KCHECK_EQ(err, 0);
    KCHECK(none);
}

static void append(char *to, size_t size, const char *piece)
{
    size_t used = strlen(to);
    if (used < size)
        strlcpy(to + used, piece, size - used);
}

/* K539 review: the security log has the whole command line of a start -
 * every argument, each whole however long (in parts), nothing cut. */
KTEST(root_dialog_v2_start_logs_every_argument)
{
    static char long_one[128];
    for (size_t i = 0; i < 127; i++)
        long_one[i] = (char)('a' + i % 26);
    long_one[127] = '\0';
    const char *args[6] = { "first", "second argument", long_one, "", "fifth", "sixth-last" };
    uint64_t before = security_events_last();
    rootrun_log_start(1000, 77, 4242, "/bin/spin", args, 6);
    static struct security_event events[64];
    size_t n = security_events_copy(events, 64, before);
    static char rebuilt[6][256];
    memset(rebuilt, 0, sizeof rebuilt);
    char program[64] = "";
    bool header = false;
    for (size_t i = 0; i < n; i++) {
        const char *d = events[i].detail;
        if (events[i].kind != SECURITY_EVENT_ROOT_DIALOG)
            continue;
        if (strstr(d, "started as root, detached (process 4242), 6 argument(s)") == d)
            header = true;
        if (strncmp(d, "process 4242 ", 13) != 0)
            continue;
        const char *colon = strstr(d, ": ");
        if (colon == NULL)
            continue;
        if (strncmp(d + 13, "program", 7) == 0) {
            append(program, sizeof program, colon + 2);
        } else if (strncmp(d + 13, "argument ", 9) == 0) {
            unsigned a = (unsigned)(d[22] - '1');
            if (a < 6)
                append(rebuilt[a], sizeof rebuilt[a], colon + 2);
        }
    }
    KCHECK(header);
    KCHECK_EQ(strcmp(program, "/bin/spin"), 0);
    for (size_t a = 0; a < 6; a++)
        KCHECK_EQ(strcmp(rebuilt[a], args[a]), 0);
}

/* Owner, 25 December 2026: only the short allow-list runs as root - each
 * allowed program passes; everything else (interpreters, file tools,
 * network servers, fsck, a crash test, an unknown name) is refused by the
 * allow-list's own rule. The arguments' rules: test switches, Settings'
 * job switches, and the switches that write a file the argument names. */
static int v2_rule(const char *program, const char *a, const char *b, const char *c,
                   const char **why)
{
    static struct login_root_run2 r;
    memset(&r, 0, sizeof r);
    r.version = LOGIN_ROOT_RUN_VERSION2;
    r.job = LOGIN_ROOT_JOB_PROGRAM;
    for (int k = 0; k < 3; k++)
        r.std[k] = PIPE_SPAWN_INHERIT;
    strlcpy(r.program, program, sizeof r.program);
    const char *args[3] = { a, b, c };
    for (int k = 0; k < 3 && args[k] != NULL; k++) {
        strlcpy(r.args[k], args[k], sizeof r.args[k]);
        r.argc++;
    }
    *why = NULL;
    return rootrun_request2_program(&r, why);
}

KTEST(root_dialog_v2_runs_only_the_allow_list)
{
    const char *why;
    /* (the service and power tools with a change: alone they only print) */
    static const char *const allowed[][3] = {
        { "/bin/taskmgr", NULL, NULL },      { "/bin/settings", NULL, NULL },
        { "/bin/files", NULL, NULL },        { "/bin/disks", NULL, NULL },
        { "/bin/sysmon", NULL, NULL },       { "/bin/service", "restart", "netk" },
        { "/bin/power", "balanced", NULL },  { "/bin/reboot", NULL, NULL },
        { "/bin/shutdown", NULL, NULL },
    };
    for (size_t i = 0; i < sizeof allowed / sizeof allowed[0]; i++) {
        KCHECK_EQ(v2_rule(allowed[i][0], allowed[i][1], allowed[i][2], NULL, &why), 0);
        KCHECK(login_root_program_ok(allowed[i][0]));
    }
    static const char *const refused[] = { "/bin/lua", "/bin/fetch", "/bin/httpd", "/bin/nc",
                                           "/bin/fsck", "/bin/crashme", "/bin/no-such-thing",
                                           "/bin/kui-lua", "/bin/sqlite3", "/bin/kosh",
                                           "/bin/sudo", "/bin/su", "/bin/terminal",
                                           "/bin/cp", "/bin/rm", "/bin/notepad", "/bin/spin" };
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        KCHECK_EQ(v2_rule(refused[i], NULL, NULL, NULL, &why), -EPERM);
        KCHECK(why != NULL && strcmp(why, LOGIN_ROOT_RULE_ALLOWED) == 0);
    }
    KCHECK_EQ(v2_rule("/bin/initk", NULL, NULL, NULL, &why), -EPERM);
    KCHECK(why != NULL && strcmp(why, LOGIN_ROOT_RULE_SERVICE) == 0);
    /* The arguments. */
    KCHECK_EQ(v2_rule("/bin/taskmgr", "--golden-out", "/bin", NULL, &why), -EPERM);
    KCHECK(why != NULL && strcmp(why, LOGIN_ROOT_RULE_TEST) == 0);
    KCHECK_EQ(v2_rule("/bin/files", "--selftest-links", "/tmp", NULL, &why), -EPERM);
    KCHECK(why != NULL && strcmp(why, LOGIN_ROOT_RULE_TEST) == 0);
    KCHECK_EQ(v2_rule("/bin/settings", "--install-app", "/tmp/x.kapp", NULL, &why), -EPERM);
    KCHECK(why != NULL && strcmp(why, LOGIN_ROOT_RULE_JOBS) == 0);
    KCHECK_EQ(v2_rule("/bin/settings", "--delete-account", "ann", NULL, &why), -EPERM);
    KCHECK(why != NULL && strcmp(why, LOGIN_ROOT_RULE_JOBS) == 0);
    KCHECK_EQ(v2_rule("/bin/sysmon", "--report", "/bin/x", NULL, &why), -EPERM);
    KCHECK(why != NULL && strcmp(why, LOGIN_ROOT_RULE_WRITES) == 0);
    KCHECK_EQ(v2_rule("/bin/power", "report", "/bin/x", NULL, &why), -EPERM);
    KCHECK(why != NULL && strcmp(why, LOGIN_ROOT_RULE_WRITES) == 0);
    KCHECK_EQ(v2_rule("/bin/power", "report", "30", "/etc/x", &why), -EPERM);
    KCHECK_EQ(v2_rule("/bin/power", "balanced", NULL, NULL, &why), 0);
    KCHECK_EQ(v2_rule("/bin/settings", NULL, NULL, NULL, &why), 0);
    KCHECK_EQ(v2_rule("/bin/service", "restart", "netk", NULL, &why), 0);
    KCHECK_EQ(v2_rule("/bin/reboot", NULL, NULL, NULL, &why), 0);
}

/* A root task has no output: a command that only prints is refused up
 * front, saying so, instead of being run into nothing. */
KTEST(root_dialog_v2_refuses_a_print_only_command)
{
    const char *why;
    static const char *const print_only[][3] = {
        { "/bin/service", NULL, NULL },        { "/bin/service", "list", NULL },
        { "/bin/service", "status", "netk" },  { "/bin/service", "log", "netk" },
        { "/bin/power", NULL, NULL },          { "/bin/power", "report", NULL },
        { "/bin/power", "report", "30" },      { "/bin/reboot", "--preview", NULL },
        { "/bin/sysmon", "--print", "cpu" },   { "/bin/files", "--json", "/tmp" },
        { "/bin/taskmgr", "--services", NULL }, { "/bin/settings", "--help", NULL },
    };
    for (size_t i = 0; i < sizeof print_only / sizeof print_only[0]; i++) {
        KCHECK_EQ(v2_rule(print_only[i][0], print_only[i][1], print_only[i][2], NULL, &why),
                  -EPERM);
        KCHECK(why != NULL && strcmp(why, LOGIN_ROOT_RULE_PRINTS) == 0);
    }
    KCHECK(login_root_program_is_tool("service") && login_root_program_is_tool("shutdown"));
    KCHECK(!login_root_program_is_tool("taskmgr"));
}

/* Is there a root-dialog event since `before` whose detail has `text`? */
static bool logged(uint64_t before, const char *text)
{
    static struct security_event events[64];
    size_t n = security_events_copy(events, 64, before);
    for (size_t i = 0; i < n; i++)
        if (events[i].kind == SECURITY_EVENT_ROOT_DIALOG && strstr(events[i].detail, text))
            return true;
    return false;
}

/* Start `program` from `parent` as root (kernel-side, like the child's
 * own SYS_SPAWN would), the new process held. */
static int child_of(struct process *parent, const char *program, const char *arg,
                    struct process **out)
{
    const char *argv[] = { program, arg };
    struct cred root = CRED_ROOT;
    *out = NULL;
    return process_spawn_as(program, argv, arg != NULL ? 2 : 1, parent, "/", SPAWN_HOLD, &root,
                            out);
}

static void end_held(struct process *p)
{
    if (p == NULL)
        return;
    process_kill(p);
    int code;
    process_wait(p, &code, false, timer_deadline_ms(10000));
    process_put(p);
}

/* End a program the test started itself with SPAWN_HOLD and no parent:
 * the held reference goes (process_put) and so does the creator's handle
 * (process_release), which only the test can give up. end_held's put
 * alone left an ended program counted against its account for the rest
 * of the boot: `an_account_cannot_fill_the_process_table` found 127
 * threads for 128 programs (the full test run, 29 December 2026, K936). */
static void end_spawned(struct process *p)
{
    end_held(p);
    if (p != NULL)
        process_release(p);
}

/* The account's program count, once it is back to `want` or `ms` passed:
 * a program leaves the count when its last reference goes, which on
 * several CPUs can be a moment after the wait saw it end (the scheduler
 * drops its thread's reference once that thread's stack is freed). */
static uint32_t account_settles(uint32_t uid, uint32_t want, uint64_t ms)
{
    uint64_t until = timer_uptime_ms() + ms;
    uint32_t now = 0, threads = 0;
    for (;;) {
        process_account_use(uid, &now, &threads);
        if (now == want || timer_uptime_ms() >= until)
            return now;
        thread_sleep_ms(5);
    }
}

/* K539 final review (owner, 25 December 2026): the root dialog's program
 * and everything under it keep to the dialog's allow-list. A root task
 * starting a shell is refused and logged whole, with the rule; an allowed
 * program with allowed arguments starts and is marked too, and so is its
 * own child, which can't start the shell either. */
KTEST(root_task_children_keep_to_the_allow_list)
{
    const char *args[] = { "sleep" };
    int64_t pid = 0;
    KCHECK_EQ(rootrun_start_program("/bin/spin", args, 1, &pid), 0);
    struct process *task = started(pid);
    KCHECK(task != NULL && task->root_task);
    if (task == NULL)
        return;
    uint64_t before = security_events_last();
    struct process *shell = NULL;
    KCHECK_EQ(child_of(task, "kosh", NULL, &shell), -EPERM);
    KCHECK(shell == NULL);
    KCHECK(logged(before, "a root task's start refused (as uid 0), 0 argument(s)"));
    KCHECK(logged(before, "refused program: /bin/kosh"));
    KCHECK(logged(before, "refused rule (part 1 of"));
    /* Every refusal says its rule: a test switch, a file not on the boot
     * image (a full path to one that is not /bin's). */
    before = security_events_last();
    KCHECK_EQ(child_of(task, "files", "--selftest", &shell), -EPERM);
    KCHECK(logged(before, "refused argument 1: --selftest"));
    KCHECK(logged(before, "test switches (--selftest, --golden-out)"));
    /* Allowed: Files on a folder (a self-start like Files' own). */
    struct process *child = NULL;
    KCHECK_EQ(child_of(task, "files", "/tmp", &child), 0);
    KCHECK(child != NULL && child->root_task && process_cred(child).uid == UID_ROOT);
    /* Its child: marked, held to the same rules. */
    struct process *grandchild = NULL;
    if (child != NULL) {
        KCHECK_EQ(child_of(child, "kosh", NULL, &shell), -EPERM);
        KCHECK_EQ(child_of(child, "taskmgr", NULL, &grandchild), 0);
        KCHECK(grandchild != NULL && grandchild->root_task);
        if (grandchild != NULL)
            KCHECK_EQ(child_of(grandchild, "lua", NULL, &shell), -EPERM);
    }
    /* A program can read its own mark (process_details), never set or
     * drop it. */
    struct process_details d;
    struct cred asker = CRED_ROOT;
    KCHECK_EQ(process_get_details(pid, &asker, &d), 0);
    KCHECK((d.flags & PROCESS_DETAIL_ROOT_TASK) != 0);
    end_held(grandchild);
    end_held(child);
    end_it(task);
}

/* The mark is the root dialog's alone: an ordinary root process (a
 * service's child, sudo's program) starts what it may as before, and its
 * children carry no mark. */
KTEST(root_task_mark_leaves_ordinary_root_alone)
{
    const char *argv[] = { "spin", "sleep" };
    struct cred root = CRED_ROOT;
    struct process *plain = NULL;
    KCHECK_EQ(process_spawn_as("spin", argv, 2, NULL, "/", SPAWN_HOLD, &root, &plain), 0);
    KCHECK(plain != NULL && !plain->root_task);
    if (plain == NULL)
        return;
    struct process *child = NULL;
    KCHECK_EQ(child_of(plain, "spin", "sleep", &child), 0);   /* not on the list: fine */
    KCHECK(child != NULL && !child->root_task);
    struct process_details d;
    KCHECK_EQ(process_get_details(process_pid(plain), &root, &d), 0);
    KCHECK((d.flags & PROCESS_DETAIL_ROOT_TASK) == 0);
    end_held(child);
    end_spawned(plain);
}

/* K539 final review: a refusal is logged whole - the rule, the program,
 * every argument however long - and the dialog's up-front refusals reach
 * the log through LOGIN_ROOT_JOB_REFUSED, which never takes a password. */
KTEST(root_dialog_refusals_are_logged_whole)
{
    static struct login_root_run2 r;
    memset(&r, 0, sizeof r);
    r.version = LOGIN_ROOT_RUN_VERSION2;
    r.job = LOGIN_ROOT_JOB_REFUSED;
    for (int k = 0; k < 3; k++)
        r.std[k] = PIPE_SPAWN_INHERIT;
    strlcpy(r.program, "/bin/files", sizeof r.program);
    strlcpy(r.args[0], "/tmp", sizeof r.args[0]);
    for (size_t i = 0; i < 100; i++)
        r.args[1][i] = (char)('a' + i % 26);
    strlcpy(r.args[2], "--selftest", sizeof r.args[2]);
    r.argc = 3;
    const char *rule = NULL;
    KCHECK_EQ(rootrun_request2_refused(&r, &rule), -EPERM);
    KCHECK(rule != NULL && strcmp(rule, LOGIN_ROOT_RULE_TEST) == 0);
    uint64_t before = security_events_last();
    rootrun_log_refusal(1000, 77, rule, &r);
    KCHECK(logged(before, "refused a root task, 3 argument(s)"));
    KCHECK(logged(before, "refused program: /bin/files"));
    KCHECK(logged(before, "refused argument 1: /tmp"));
    KCHECK(logged(before, "refused argument 2 (part 3 of 3): "));     /* 100 bytes, whole */
    KCHECK(logged(before, "refused argument 3: --selftest"));
    KCHECK(logged(before, "refused rule (part 1 of 2): test switches"));
    /* A password in it: malformed, never a try. */
    strlcpy(r.password, "x", sizeof r.password);
    KCHECK_EQ(rootrun_request2_refused(&r, &rule), -EINVAL);
    r.password[0] = '\0';
    /* A line the dialog couldn't read: whole in args[0], the dialog's rule. */
    memset(r.args, 0, sizeof r.args);
    r.program[0] = '\0';
    strlcpy(r.args[0], "files \"unclosed", sizeof r.args[0]);
    r.argc = 1;
    KCHECK_EQ(rootrun_request2_refused(&r, &rule), -EPERM);
    KCHECK(rule != NULL && strstr(rule, "refused by the root dialog") == rule);
    /* Allowed by the kernel's rules, refused by the dialog's own (a line
     * too long to show): still -EPERM, the dialog's rule. */
    strlcpy(r.program, "/bin/files", sizeof r.program);
    strlcpy(r.args[0], "/tmp", sizeof r.args[0]);
    KCHECK_EQ(rootrun_request2_refused(&r, &rule), -EPERM);
    KCHECK(rule != NULL && strstr(rule, "refused by the root dialog") == rule);
    /* Other jobs' fields stay checked: an unused argument filled. */
    strlcpy(r.args[5], "x", sizeof r.args[5]);
    KCHECK_EQ(rootrun_request2_refused(&r, &rule), -EINVAL);
}

/* Count the root-dialog events since `before`. */
static size_t dialog_events(uint64_t before)
{
    static struct security_event events[128];
    size_t n = security_events_copy(events, 128, before), count = 0;
    for (size_t i = 0; i < n; i++)
        if (events[i].kind == SECURITY_EVENT_ROOT_DIALOG)
            count++;
    return count;
}

/* logged(), over the whole ring. */
static bool dialog_seen(uint64_t before, const char *text)
{
    static struct security_event events[128];
    size_t n = security_events_copy(events, 128, before);
    for (size_t i = 0; i < n; i++)
        if (events[i].kind == SECURITY_EVENT_ROOT_DIALOG && strstr(events[i].detail, text))
            return true;
    return false;
}

/* K539 final review: the longest request the dialog can send is logged
 * within the cap - its rule whole, about 400 bytes of the line, then the
 * line's length and SHA-256 - so one refusal can't flood the ring. */
KTEST(root_dialog_long_refusal_stays_within_the_log_cap)
{
    static struct login_root_run2 r;
    memset(&r, 0, sizeof r);
    r.version = LOGIN_ROOT_RUN_VERSION2;
    r.job = LOGIN_ROOT_JOB_REFUSED;
    for (int k = 0; k < 3; k++)
        r.std[k] = PIPE_SPAWN_INHERIT;
    memset(r.program, 'p', sizeof r.program - 1);
    memcpy(r.program, "/bin/", 5);
    for (size_t a = 0; a < LOGIN_ROOT2_ARGS_MAX; a++)
        memset(r.args[a], (char)('a' + a), sizeof r.args[a] - 1);
    r.argc = LOGIN_ROOT2_ARGS_MAX;
    const char *args[LOGIN_ROOT2_ARGS_MAX];
    for (size_t a = 0; a < LOGIN_ROOT2_ARGS_MAX; a++)
        args[a] = r.args[a];
    uint8_t digest[32];
    size_t bytes;
    security_command_hash(r.program, args, LOGIN_ROOT2_ARGS_MAX, digest, &bytes);
    char expect[96] = "refused sha256 ";
    for (size_t i = 0; i < 32; i++)
        ksnprintf(expect + 15 + i * 2, 3, "%02x", digest[i]);
    char cut[64];
    ksnprintf(cut, sizeof cut, "refused cut here: the line is %lu bytes, 8 argument(s)",
              (unsigned long)bytes);
    uint64_t before = security_events_last();
    rootrun_log_refusal(1000, 77, LOGIN_ROOT_RULE_TEST, &r);   /* the rule: 2 parts */
    size_t n = dialog_events(before);
    KCHECK(n <= 1 + 2 + SECURITY_LOG_COMMAND_PARTS + 2);
    KCHECK_EQ(bytes, (size_t)(64 + 8 * 256));
    KCHECK(logged(before, expect));
    KCHECK(logged(before, cut));
    KCHECK(logged(before, "refused rule (part 1 of 2): test switches (--selftest, --golden-out)"));
    /* A short line is logged whole, with no hash. */
    memset(r.args, 0, sizeof r.args);
    strlcpy(r.program, "/bin/kosh", sizeof r.program);
    r.argc = 0;
    before = security_events_last();
    rootrun_log_refusal(1000, 77, "x", &r);
    KCHECK(logged(before, "refused program: /bin/kosh"));
    KCHECK(!logged(before, "sha256"));
    /* A start keeps to the same cap (the long arguments again). */
    for (size_t a = 0; a < LOGIN_ROOT2_ARGS_MAX; a++)
        memset(r.args[a], (char)('a' + a), sizeof r.args[a] - 1);
    before = security_events_last();
    rootrun_log_start(1000, 77, 4243, "/bin/spin", args,
                      LOGIN_ROOT2_ARGS_MAX);
    KCHECK(dialog_events(before) <= 1 + SECURITY_LOG_COMMAND_PARTS + 2);
    KCHECK(logged(before, "process 4243 sha256 "));
}

/* A root task looping on refused starts writes its first few whole, then
 * a count now and then: an earlier start stays in the ring. */
KTEST(root_task_refusal_loop_keeps_the_log)
{
    uint64_t before = security_events_last();
    const char *sleep_arg[] = { "sleep" };
    int64_t pid = 0;
    KCHECK_EQ(rootrun_start_program("/bin/spin", sleep_arg, 1, &pid), 0);
    struct process *task = started(pid);
    KCHECK(task != NULL);
    if (task == NULL)
        return;
    /* The start as run_v2 logs it (rootrun_start_program itself doesn't). */
    rootrun_log_start(1000, 77, pid, "/bin/spin", sleep_arg, 1);
    static char long_arg[100];
    memset(long_arg, 'z', sizeof long_arg - 1);
    const char *argv[33];
    argv[0] = "kosh";
    for (size_t i = 1; i < 33; i++)
        argv[i] = long_arg;
    struct cred root = CRED_ROOT;
    int refused = 0;
    for (int i = 0; i < 50; i++) {
        struct process *p = NULL;
        if (process_spawn_as("kosh", argv, 33, task, "/", SPAWN_HOLD, &root, &p) == -EPERM)
            refused++;
        if (p != NULL)
            end_held(p);
    }
    KCHECK_EQ(refused, 50);
    /* The ring still holds the start: the oldest event after `before` is
     * its header, not a later one (the ring drops the oldest first). */
    static struct security_event first;
    char start[80];
    ksnprintf(start, sizeof start, "started as root, detached (process %ld)", (long)pid);
    KCHECK_EQ(security_events_copy(&first, 1, before), (size_t)1);
    KCHECK(first.seq == before + 1);
    KCHECK(strstr(first.detail, start) != NULL);
    /* 4 logged whole, then one count per 16: at 20 and at 36. */
    KCHECK(dialog_seen(before, "refused 16 more root-task starts (20 in all)"));
    KCHECK(dialog_seen(before, "refused 16 more root-task starts (36 in all)"));
    KCHECK(!dialog_seen(before, "(52 in all)"));
    KCHECK(dialog_events(before) < 100);
    end_it(task);
}

/* The REFUSED job is the dialog's one job too: the naming is used up,
 * so a second call from the same portalk fails the caller check. */
KTEST(root_dialog_refused_job_uses_up_the_naming)
{
    const char *argv[] = { "spin", "sleep" };
    struct cred person = { 1000, 1000, 0 };
    struct process *p = NULL;
    uint32_t before = 0, threads = 0, after = 0;
    process_account_use(1000, &before, &threads);
    KCHECK_EQ(process_spawn_as("spin", argv, 2, NULL, "/", SPAWN_HOLD, &person, &p), 0);
    if (p == NULL)
        return;
    rootrun_test_name(process_pid(p), 40);
    KCHECK_EQ(rootrun_test_named(), process_pid(p));
    KCHECK_EQ(rootrun_dialog_named(process_pid(p), rootrun_test_named(), 40, 40), 0);
    static struct login_root_run2 r;
    memset(&r, 0, sizeof r);
    r.version = LOGIN_ROOT_RUN_VERSION2;
    r.job = LOGIN_ROOT_JOB_REFUSED;
    for (int k = 0; k < 3; k++)
        r.std[k] = PIPE_SPAWN_INHERIT;
    strlcpy(r.program, "/bin/kosh", sizeof r.program);
    KCHECK_EQ(rootrun_refused_job(p, 1000, &r), -EPERM);
    KCHECK_EQ(rootrun_test_named(), 0);
    /* What a second LOGIN_ROOT_RUN from it meets (caller_check): */
    KCHECK_EQ(rootrun_dialog_named(process_pid(p), rootrun_test_named(), 0, 40), -EPERM);
    rootrun_test_name(0, 0);
    end_spawned(p);
    /* Nothing of it is left counted against the account (K936). */
    after = account_settles(1000, before, 2000);
    KCHECK_EQ(after, before);
}
