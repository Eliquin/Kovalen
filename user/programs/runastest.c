/*
 * runastest - PROCESS_SPAWN_AS (abi/process.h; su and sudo) as a program
 * uses it, for the kernel test src/session/run_as_test.c. The password
 * is an argument here only because this is a test program (it is not on
 * the user's stick); su and sudo read it from the keyboard.
 *
 *   runastest probe                  the "may I?" call (request 0)
 *   runastest as NAME PASSWORD PROGRAM [ARG...]
 *                                    run PROGRAM as NAME, wait for it
 *   runastest raw CASE               malformed requests (as root's
 *                                    password would never be checked)
 *   runastest whoami NAME            (the child) am I NAME, with NAME's
 *                                    own environment?
 *   runastest account create NAME PASSWORD | delete NAME [home] |
 *                     password NAME PASSWORD | status | raw
 *                                    SYS_ACCOUNT (abi/syscall.h); create
 *                                    exits 0 for a uid, status 0 or 1
 *                                    (1: root's built-in password shown)
 *
 * Exit code: the child's, or for a refusal the error's number below
 * (100 + errno would not fit every errno in a byte; these do):
 */
#include "kovalen.h"

#define CODE_EACCES    10
#define CODE_EAGAIN    11
#define CODE_ENOKEY    12
#define CODE_EPERM     13
#define CODE_EINVAL    14
#define CODE_EFAULT    15
#define CODE_ENOENT    16
#define CODE_EEXIST    17
#define CODE_EBUSY     18
#define CODE_OTHER     19
#define CODE_ENOEXEC   20
#define CODE_EUNTRUSTED 21

static int code_of(int64_t err)
{
    switch (err) {
    case -EACCES: return CODE_EACCES;
    case -EAGAIN: return CODE_EAGAIN;
    case -ENOKEY: return CODE_ENOKEY;
    case -EPERM:  return CODE_EPERM;
    case -EINVAL: return CODE_EINVAL;
    case -EFAULT: return CODE_EFAULT;
    case -ENOENT: return CODE_ENOENT;
    case -EEXIST: return CODE_EEXIST;
    case -EBUSY:  return CODE_EBUSY;
    case -ENOEXEC: return CODE_ENOEXEC;
    case -EUNTRUSTED: return CODE_EUNTRUSTED;
    default:
        printf("runastest: unexpected %lld\n", (long long)err);
        return CODE_OTHER;
    }
}

static void fill(struct process_spawn_as *r, const char *name, const char *password,
                 const char *const *argv, size_t argc)
{
    memset(r, 0, sizeof *r);
    strlcpy(r->account, name, sizeof r->account);
    strlcpy(r->password, password, sizeof r->password);
    r->spawn = (struct process_spawn){
        .program = (uint64_t)(uintptr_t)argv[0],
        .argv = (uint64_t)(uintptr_t)argv,
        .argc = argc,
        .std = { PIPE_SPAWN_INHERIT, PIPE_SPAWN_INHERIT, PIPE_SPAWN_INHERIT },
        .uid = PROCESS_SPAWN_SAME_ACCOUNT,
        .gid = PROCESS_SPAWN_SAME_ACCOUNT,
    };
}

static int run(struct process_spawn_as *r)
{
    struct process_spawned out;
    int64_t pid = process_spawn_as(r, &out);
    if (pid < 0)
        return code_of(pid);
    int code = 0;
    if (wait_child(pid, &code) < 0)
        return CODE_OTHER;
    handle_close(out.handle);
    return code;
}

/* The environment follows the arguments on the start stack (abi/
 * program.h, proc/environment.h). */
static const char *const *environment;

static const char *env(const char *name)
{
    size_t n = strlen(name);
    for (size_t i = 0; environment != NULL && environment[i] != NULL; i++)
        if (strncmp(environment[i], name, n) == 0 && environment[i][n] == '=')
            return environment[i] + n + 1;
    return NULL;
}

int main(int argc, char **argv)
{
    environment = (const char *const *)(argv + argc + 1);
    if (argc == 2 && strcmp(argv[1], "probe") == 0)
        return code_of(process_spawn_as(NULL, NULL));
    if (argc >= 5 && strcmp(argv[1], "as") == 0) {
        struct process_spawn_as r;
        fill(&r, argv[2], argv[3], (const char *const *)argv + 4, (size_t)argc - 4);
        return run(&r);
    }
    if (argc == 3 && strcmp(argv[1], "raw") == 0) {
        const char *child[] = { "true" };
        struct process_spawn_as r;
        fill(&r, "ktuser", "ktuser password", child, 1);  /* KTUSER_PASSWORD */
        if (strcmp(argv[2], "uid") == 0)
            r.spawn.uid = r.spawn.gid = 0;              /* numbers: never */
        else if (strcmp(argv[2], "env") == 0)
            r.spawn.flags = PROCESS_SPAWN_ENVIRONMENT;  /* no environment */
        else if (strcmp(argv[2], "flags") == 0)
            r.spawn.flags = PROCESS_SPAWN_FOREGROUND;
        else if (strcmp(argv[2], "reserved") == 0)
            r.reserved[3] = 1;
        else if (strcmp(argv[2], "name") == 0)
            memset(r.account, 'a', sizeof r.account);   /* no '\0' inside */
        else if (strcmp(argv[2], "password") == 0)
            memset(r.password, 'a', sizeof r.password);
        else if (strcmp(argv[2], "empty") == 0)
            r.account[0] = '\0';
        else
            return CODE_OTHER;
        return run(&r);
    }
    if (argc >= 3 && strcmp(argv[1], "account") == 0) {
        const char *op = argv[2];
        if (strcmp(op, "create") == 0 && argc == 5) {
            int64_t uid = account_make(argv[3], argv[4], NULL);
            return uid >= 0 ? 0 : code_of(uid);
        }
        if (strcmp(op, "delete") == 0 && (argc == 4 || argc == 5)) {
            struct account_deleted done;
            int err = account_remove(argv[3], argc == 5 ? ACCOUNT_DELETE_HOME : 0, &done);
            if (err == 0 && done.home_error != 0)
                return CODE_OTHER;
            if (err == 0 && argc == 4)
                printf("runastest: kept as %s\n", done.kept);
            return err < 0 ? code_of(err) : 0;
        }
        if (strcmp(op, "password") == 0 && argc == 5) {
            int err = account_password_set(argv[3], argv[4]);
            return err < 0 ? code_of(err) : 0;
        }
        if (strcmp(op, "status") == 0 && argc == 3) {
            struct account_status st;
            int err = account_status_get(&st);
            if (err < 0)
                return code_of(err);
            return (st.flags & ACCOUNT_STATUS_ROOT_DEFAULT) ? 1 : 0;
        }
        if (strcmp(op, "raw") == 0 && argc == 4) {
            struct account_request r;
            memset(&r, 0, sizeof r);
            strlcpy(r.name, "ktrawacct", sizeof r.name);
            strlcpy(r.password, "raw password", sizeof r.password);
            uint64_t which = ACCOUNT_CREATE;
            if (strcmp(argv[3], "reserved") == 0)
                r.reserved[1] = 1;
            else if (strcmp(argv[3], "name") == 0)
                memset(r.name, 'a', sizeof r.name);
            else if (strcmp(argv[3], "password") == 0)
                memset(r.password, 'a', sizeof r.password);
            else if (strcmp(argv[3], "flags") == 0)
                r.flags = ACCOUNT_DELETE_HOME;          /* create takes none */
            else if (strcmp(argv[3], "op") == 0)
                which = 77;
            else if (strcmp(argv[3], "fault") == 0)
                return code_of(syscall4(SYS_ACCOUNT, ACCOUNT_CREATE, 16, 0, 0));
            else
                return CODE_OTHER;
            return code_of(syscall4(SYS_ACCOUNT, which, &r, 0, 0));
        }
        return CODE_OTHER;
    }
    if (argc == 3 && strcmp(argv[1], "whoami") == 0) {
        struct account_entry me;
        if (identity(&me) < 0 || strcmp(me.name, argv[2]) != 0)
            return 1;
        const char *user = env("USER");
        char home[64];
        snprintf(home, sizeof home, "/home/%s", argv[2]);
        const char *h = env("HOME");
        if (user == NULL || strcmp(user, argv[2]) != 0 || h == NULL || strcmp(h, home) != 0)
            return 2;
        return 0;
    }
    printf("usage: runastest probe | as NAME PASSWORD PROGRAM [ARG...] | raw CASE | "
           "whoami NAME\n");
    return CODE_OTHER;
}
