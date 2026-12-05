/*
 * net_cmds.c - the network commands at the shell: `ifconfig` (also
 * `net`), `ping`, `nslookup` (also `host`), `nc` (also `netcat`), `fetch`
 * (also `wget`), `netstat`, `httpd` and `wifi`. Each is a program in
 * user/programs/ that uses the SYS_NET and SYS_SOCKET system calls, as
 * any program could; these commands only save typing `run`.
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

void cmd_nslookup(const char *args)
{
    run_program("nslookup", args);
}

void cmd_nc(const char *args)
{
    run_program("nc", args);
}

void cmd_fetch(const char *args)
{
    run_program("fetch", args);
}

void cmd_netstat(const char *args)
{
    run_program("netstat", args);
}

void cmd_httpd(const char *args)
{
    run_program("httpd", args);
}

void cmd_wifi(const char *args)
{
    run_program("wifi", args);
}
