/*
 * environment_test.c - programs' environments (proc/environment.h): what
 * a block may hold, the account's default one, one given at spawn, and a
 * child inheriting its parent's. That a program finds them as `environ`
 * is checked from inside one (musltest env, src/proc/musl_test.c).
 */
#include "test/ktest.h"
#include "proc/environment.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "drivers/timer.h"
#include "lib/errno.h"
#include "lib/string.h"

KTEST(environment_blocks_are_checked)
{
    KCHECK(env_valid(NULL, 0, 0));
    KCHECK(env_valid("A=1\0B=\0", 7, 2));
    KCHECK(!env_valid("A=1\0B=\0", 7, 1));          /* wrong count     */
    KCHECK(!env_valid("A=1\0B", 5, 2));             /* not terminated  */
    KCHECK(!env_valid("A1\0", 3, 1));               /* no '='          */
    KCHECK(!env_valid("=1\0", 3, 1));               /* empty name      */
    KCHECK(!env_valid("A=1\0", 4, SPAWN_MAX_ENV + 1));
}

KTEST(each_account_has_a_default_environment)
{
    struct cred root = CRED_ROOT, user = CRED_USER;
    struct spawn_env env;
    KCHECK_EQ(env_default(&root, &env), 0);
    KCHECK(env_valid(env.block, env.size, env.count));
    KCHECK_STR_EQ(env_get(&env, "PATH"), "/bin");
    KCHECK_STR_EQ(env_get(&env, "HOME"), "/home/root");
    KCHECK_STR_EQ(env_get(&env, "USER"), "root");
    KCHECK_STR_EQ(env_get(&env, "LANG"), "C.UTF-8");
    env_free(&env);
    KCHECK_EQ(env_default(&user, &env), 0);
    const char *home = env_get(&env, "HOME");
    KCHECK(home != NULL && strncmp(home, "/home/", 6) == 0);
    KCHECK(env_get(&env, "NOPE") == NULL);
    env_free(&env);
}

KTEST(a_program_gets_the_environment_it_was_given_or_its_parents)
{
    struct cred user = CRED_USER;
    struct spawn_env given = { .block = (char *)"FOO=bar\0LANG=en_GB.UTF-8\0", .size = 25,
                               .count = 2 };
    const char *argv[] = { "threadtest", "nap", "500" };
    struct process *parent;
    KCHECK_EQ(process_spawn_env("threadtest", argv, 3, NULL, "/", 0, &user, NULL, &given,
                                &parent), 0);
    KCHECK_STR_EQ(env_get(&parent->environment, "FOO"), "bar");
    KCHECK_STR_EQ(env_get(&parent->environment, "LANG"), "en_GB.UTF-8");
    KCHECK(env_get(&parent->environment, "PATH") == NULL);  /* only what was given */

    /* Its child, with no environment given: the parent's. As another
     * account: that account's default one. */
    struct process *child;
    int err = process_spawn_env("threadtest", argv, 2, parent, "/", SPAWN_HOLD, &user, NULL,
                                NULL, &child);
    KCHECK_EQ(err, 0);
    if (err == 0) {
        KCHECK_STR_EQ(env_get(&child->environment, "FOO"), "bar");
        process_put(child);
    }
    struct cred root = CRED_ROOT;
    err = process_spawn_env("threadtest", argv, 2, parent, "/", SPAWN_HOLD, &root, NULL, NULL,
                            &child);
    KCHECK_EQ(err, 0);
    if (err == 0) {
        KCHECK(env_get(&child->environment, "FOO") == NULL);
        KCHECK_STR_EQ(env_get(&child->environment, "HOME"), "/home/root");
        process_put(child);
    }

    /* A malformed block is refused before anything runs. */
    struct spawn_env bad = { .block = (char *)"NOEQUALS\0", .size = 9, .count = 1 };
    struct process *none = NULL;
    KCHECK_EQ(process_spawn_env("threadtest", argv, 2, NULL, "/", 0, &user, NULL, &bad, &none),
              -EINVAL);
    KCHECK(none == NULL);

    int code = -1;
    KCHECK_EQ(process_wait(parent, &code, false, timer_deadline_ms(10000)), 0);
    KCHECK_EQ(code, 7);
    process_release(parent);
}
