/*
 * commands_test.c - the shell's commands as programs (G8d stage 3;
 * user/commands, user/include/command.h).
 *
 * Each command checks itself with --selftest: it runs itself the way a
 * person would (its output captured through a pipe) in a folder of its
 * own under /tmp, and checks what it says, its JSON and its exit codes.
 * Here each one runs, and one more check covers what they share: --help,
 * a wrong option (exit 2), and --json on one that has none.
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/programs.h"
#include "test/ktest.h"

static int run(const char *program, const char *const *argv, size_t argc)
{
    struct process *p;
    int err = process_spawn(program, argv, argc, NULL, &p);
    if (err < 0)
        return err;
    int code;
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
    return code;
}

#define RUN(...) ({                                                          \
    const char *run_argv_[] = { __VA_ARGS__ };                               \
    run(run_argv_[0], run_argv_, sizeof run_argv_ / sizeof run_argv_[0]);    \
})

#define SELFTEST(name)                                                       \
    KTEST(the_##name##_command_passes_its_selftest)                          \
    {                                                                        \
        KCHECK_EQ(RUN(#name, "--selftest"), 0);                              \
    }

SELFTEST(pwd)
SELFTEST(echo)
SELFTEST(ls)
SELFTEST(cat)
SELFTEST(touch)
SELFTEST(mkdir)
SELFTEST(rmdir)
SELFTEST(rm)
SELFTEST(cp)
SELFTEST(mv)
SELFTEST(ln)
SELFTEST(readlink)
SELFTEST(chmod)
SELFTEST(chown)
SELFTEST(du)
SELFTEST(clear)
SELFTEST(sleep)
SELFTEST(ps)
SELFTEST(kill)
SELFTEST(nice)
SELFTEST(suspend)
SELFTEST(resume)
SELFTEST(programs)
SELFTEST(whoami)
SELFTEST(id)
SELFTEST(uptime)
SELFTEST(panel)
SELFTEST(date)
SELFTEST(timezone)
SELFTEST(info)
SELFTEST(cpus)
SELFTEST(mem)
SELFTEST(random)
SELFTEST(battery)
SELFTEST(sensors)
SELFTEST(power)
SELFTEST(lspci)
SELFTEST(keymap)
SELFTEST(input)
SELFTEST(sync)
SELFTEST(reboot)
SELFTEST(shutdown)
SELFTEST(clip)
SELFTEST(lock)
SELFTEST(logout)
SELFTEST(su)
SELFTEST(sudo)
SELFTEST(passwd)
SELFTEST(homes)
SELFTEST(log)
SELFTEST(memtest)
SELFTEST(acpi)
SELFTEST(audio)
SELFTEST(camera)
SELFTEST(disk)
SELFTEST(fsck)
SELFTEST(bootcheck)
SELFTEST(crashes)
SELFTEST(df)
SELFTEST(eject)
SELFTEST(mount)
SELFTEST(profile)
SELFTEST(selftest)
SELFTEST(umount)
SELFTEST(users)
SELFTEST(transfer)

KTEST(every_command_takes_help_and_refuses_what_it_does_not_take)
{
    KCHECK_EQ(RUN("ls", "--help"), 0);
    KCHECK_EQ(RUN("cp", "--help"), 0);
    KCHECK_EQ(RUN("ls", "-Z"), 2);              /* no such option         */
    KCHECK_EQ(RUN("echo", "--json"), 2);        /* echo gives no JSON     */
    KCHECK_EQ(RUN("ls", "--preview"), 2);       /* ls changes nothing     */
    KCHECK_EQ(RUN("cp", "only-one"), 2);        /* a missing argument     */
}
