/*
 * net_cmds.c - `ifconfig` (also `net`) and `ping` at the shell. Both are
 * programs (user/programs/ifconfig.c, ping.c) that use the SYS_NET system
 * call, as any program could; these commands only save typing `run`.
 */
#include "shell/net_cmds.h"
#include "shell/jobs.h"
#include "shell/common.h"
#include "lib/kprintf.h"

static void run_program(const char *program, const char *args)
{
    char line[SHELL_LINE_MAX];
    if ((size_t)ksnprintf(line, sizeof line, "%s %s", program, args) >= sizeof line) {
        kprintf("%s: the line is too long\n", program);
        return;
    }
    cmd_run(line);
}

void cmd_ifconfig(const char *args)
{
    run_program("ifconfig", args);
}

void cmd_ping(const char *args)
{
    run_program("ping", args);
}
