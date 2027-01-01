/*
 * syscall_spawn.h - starting programs from a program: SYS_SPAWN, and the
 * shared part PIPE_SPAWN (proc/pipe.c) uses to start one with chosen
 * standard handles.
 */
#ifndef PROC_SYSCALL_SPAWN_H
#define PROC_SYSCALL_SPAWN_H

#include <stdint.h>

struct spawn_std;

/* Copy the program name and its arguments from the calling program and
 * start it as the caller's child (process_spawn_with; `std` NULL: the
 * caller's own redirections are passed on). The child's pid, or an
 * error (abi/syscall.h, SYS_SPAWN). */
int64_t spawn_from_user(uint64_t program, uint64_t argv, uint64_t argc,
                        const struct spawn_std *std);

/* The same with PROCESS_SPAWN's choices (abi/process.h): `cwd` (a kernel
 * string; NULL = the caller's), `cred` (NULL = the caller's), SPAWN_*
 * `flags` (process.h; already checked by the caller) and, with
 * SPAWN_HOLD, the child in *child (a reference to process_put). */
/* `env`: the child's environment (proc/environment.h), or NULL for the
 * usual one (the caller's, or the account's default). */
struct cred;
struct process;
struct spawn_env;
/* `signals` (may be NULL): the child's first mask and ignored signals
 * (PROCESS_SPAWN_SIGNALS, K1242; proc/process.h). */
struct spawn_signals;
/* `group`: the resource group to start it in (sched/rgroup.h), or NULL
 * for the caller's. */
struct rgroup;
/* `log` (may be NULL): a start to put in the security log, with the
 * kernel's own copy of the program's path and every argument (what really
 * ran, not the caller's memory read again) - PROCESS_SPAWN_AS's su and
 * sudo (audit 13: a command run as another account left no record of
 * what it was). Logged only when the program started. */
struct spawn_log {
    uint32_t    kind;           /* enum security_event_kind             */
    uint32_t    uid;            /* who asked                            */
    int64_t     pid;            /* the asking program                   */
    const char *subject;        /* the account it runs as               */
};
int64_t spawn_from_user_with(uint64_t program, uint64_t argv, uint64_t argc,
                             const struct spawn_std *std, const char *cwd,
                             const struct cred *cred, unsigned flags,
                             const struct spawn_env *env, struct rgroup *group,
                             const struct spawn_log *log, const struct spawn_signals *signals,
                             struct process **child);

/* The same, as agent `agent` (security/agents.c, AGENT_SPAWN): the
 * caller's own redirections, the account's environment. */
int64_t spawn_from_user_agent(uint64_t program, uint64_t argv, uint64_t argc, const char *cwd,
                              const struct cred *cred, unsigned flags, uint32_t agent,
                              struct process **held);

int64_t sys_spawn(uint64_t program, uint64_t argv, uint64_t argc, uint64_t a4, uint64_t a5);

#endif
