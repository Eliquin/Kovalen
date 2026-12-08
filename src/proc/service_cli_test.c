/*
 * service_cli_test.c - the `service` command (user/programs/service.c)
 * keeps its exit codes: 0 done, 1 refused or initk unreachable, 2 a
 * wrong command line.
 *
 * The test kernel runs no initk (there is no process 1 and no port
 * "init"), so every question that has to reach initk must end with "initk
 * is not running" and exit code 1 - never hang, never pretend. A command
 * line that is wrong is exit code 2 before anyone is asked, so it is the
 * same with or without initk: an unknown subcommand, a missing name, a
 * name too long to be a service's or with characters a service name
 * can't have.
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/programs.h"
#include "test/ktest.h"

static int run(const char *const *argv, size_t argc)
{
    struct process *p;
    int err = process_spawn(argv[0], argv, argc, NULL, &p);
    if (err < 0)
        return err;
    int code;
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
    return code;
}

#define RUN(...) ({                                                          \
    const char *run_argv_[] = { __VA_ARGS__ };                               \
    run(run_argv_, sizeof run_argv_ / sizeof run_argv_[0]);                  \
})

KTEST(the_service_cli_says_initk_is_not_running)
{
    const void *image;
    size_t size;
    KCHECK(program_find("service", &image, &size));
    KCHECK_EQ(RUN("service"), 1);
    KCHECK_EQ(RUN("service", "list"), 1);
    KCHECK_EQ(RUN("service", "status", "securityk"), 1);
    KCHECK_EQ(RUN("service", "start", "securityk"), 1);
    KCHECK_EQ(RUN("service", "stop", "securityk"), 1);
    KCHECK_EQ(RUN("service", "restart", "securityk"), 1);
    KCHECK_EQ(RUN("service", "log", "securityk"), 1);
    KCHECK_EQ(RUN("service", "enable", "netk"), 1);
    KCHECK_EQ(RUN("service", "disable", "netk"), 1);
    KCHECK_EQ(RUN("service", "help"), 0);
}

KTEST(the_service_cli_refuses_wrong_command_lines)
{
    KCHECK_EQ(RUN("service", "bogus"), 2);
    KCHECK_EQ(RUN("service", "list", "extra"), 2);
    KCHECK_EQ(RUN("service", "status"), 2);
    KCHECK_EQ(RUN("service", "start"), 2);
    KCHECK_EQ(RUN("service", "stop", "a", "b"), 2);
    /* 32 characters: one more than a service name may have. */
    KCHECK_EQ(RUN("service", "status", "abcdefghijklmnopqrstuvwxyz012345"), 2);
    KCHECK_EQ(RUN("service", "restart", "abcdefghijklmnopqrstuvwxyz012345"), 2);
    KCHECK_EQ(RUN("service", "start", "../securityk"), 2);
    KCHECK_EQ(RUN("service", "stop", ""), 2);
    KCHECK_EQ(RUN("service", "log"), 2);
    KCHECK_EQ(RUN("service", "log", "../securityk"), 2);
    KCHECK_EQ(RUN("service", "disable"), 2);
    KCHECK_EQ(RUN("service", "enable", "../netk"), 2);
    KCHECK_EQ(RUN("service", "disable", "netk", "now"), 2);
}
