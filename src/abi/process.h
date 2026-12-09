/*
 * abi/process.h - process handles, service groups, spawning for services
 * (SYS_PROCESS) and the calls only process 1 may make (SYS_INIT).
 * Shared by the kernel and programs; docs/SERVICES.md sections 2 and 3
 * are the contract these implement.
 *
 * SYS_PROCESS (a1 = op)
 *   PROCESS_OPEN (int64_t pid) -> handle (RIGHT_READ)
 *       A handle to a process (Linux's pidfd). Only root or an ancestor
 *       of the process may open one. It is readable (HANDLE_READABLE in
 *       SYS_HANDLE_WAIT) once the process has ended. -ESRCH: no such
 *       process (or it ended and was collected); -EPERM: not yours.
 *   PROCESS_STATUS (int handle, struct process_status *out) -> 0
 *       What the handle's process is doing, or how it ended - also after
 *       its exit code was collected (SYS_WAIT): the handle keeps it.
 *   PROCESS_SPAWN (const struct process_spawn *request,
 *                  struct process_spawned *out) -> child pid
 *       PIPE_SPAWN plus the working folder, the account to run as and
 *       the flags below; with PROCESS_SPAWN_ENVIRONMENT, its environment
 *       (struct process_spawn_env; else the caller's own, or the account's
 *       default one - proc/environment.h). The child is the caller's child (SYS_WAIT
 *       collects it) and out->handle is a process handle to it, made
 *       before the call returns: there is no moment where it runs but
 *       can't be watched. If the handle can't be made (-EMFILE: the
 *       caller's handle table is full) the child is killed before it ran
 *       any of its code and still has to be collected.
 *   PROCESS_GROUP_SIGNAL (int64_t group, int signal) -> processes signalled
 *       `signal` (abi/signal.h; SIGKILL kills) to every running process
 *       of the group. Root only. Process 1 and the protected security
 *       service are skipped: nobody signals them.
 *   PROCESS_GROUP_COUNT (int64_t group) -> running processes in it
 *       Root only.
 *
 * GROUPS
 *   Every process is in a group, a number. A child is in its parent's
 *   group unless it was started with PROCESS_SPAWN_NEW_GROUP (or by the
 *   kernel): then its group is its own pid. The number stays the group's
 *   when its first process ends, so a service is every process in its
 *   group, however its programs started each other.
 *
 * SYS_INIT (a1 = op) - process 1 only; -EPERM for everyone else
 *   INIT_LOG (unsigned level, const char *line, size_t length) -> 0
 *       One line into the kernel log at INIT_LOG_* (at most
 *       INIT_LOG_LINE_MAX bytes; control characters become '?').
 *   INIT_POWER (unsigned action = POWER_*) -> 0, then everything stops
 *   INIT_RESCUE (const char *reason, size_t length) -> 0
 *       A critical service failed for good: the kernel takes the screen
 *       and the input (from whatever graphical program has them), ends
 *       the session there was, and opens the rescue console with the
 *       reason - "login:" and the person's shell, the kernel's own, for
 *       as long as the computer runs (session/session.h). Process 1 keeps
 *       running. A second call only logs its reason (-EALREADY). At most
 *       INIT_RESCUE_REASON_MAX bytes.
 *   INIT_BOOT_OPTIONS (char *out, size_t capacity) -> length
 *       The kernel command line ('\0'-terminated; -ERANGE if it doesn't
 *       fit, nothing written).
 */
#ifndef ABI_PROCESS_H
#define ABI_PROCESS_H

#include <stdint.h>

/* SYS_PROCESS operations. */
#define PROCESS_OPEN           1u
#define PROCESS_STATUS         2u
#define PROCESS_SPAWN          3u
#define PROCESS_GROUP_SIGNAL   4u
#define PROCESS_GROUP_COUNT    5u

/* PROCESS_SPAWN flags. */
#define PROCESS_SPAWN_NEW_GROUP       (1u << 0)  /* its group is its own pid       */
#define PROCESS_SPAWN_PROTECTED       (1u << 1)  /* process 1, /bin/securityk only  */
#define PROCESS_SPAWN_FOREGROUND      (1u << 2)  /* process 1 and the session manager */
#define PROCESS_SPAWN_SESSION_MANAGER (1u << 3)  /* process 1 only                 */
#define PROCESS_SPAWN_NET_SERVICE     (1u << 4)  /* process 1 only (abi/netservice.h) */
#define PROCESS_SPAWN_ACCOUNT_SERVICE (1u << 5)  /* process 1, /bin/accountk only
                                                  * (abi/accountservice.h)        */
#define PROCESS_SPAWN_DISK_SERVICE    (1u << 6)  /* process 1, /bin/diskk only
                                                    * (abi/volume.h's DISK_SVC_*) */
/* The request is a struct process_spawn_env: the child gets that
 * environment instead of the caller's (proc/environment.h). Anyone. */
#define PROCESS_SPAWN_ENVIRONMENT     (1u << 7)
#define PROCESS_SPAWN_FLAGS           0xffu

/* process_spawn.uid / .gid: run as the caller does. Another account is
 * root's choice only. */
#define PROCESS_SPAWN_SAME_ACCOUNT    0xffffffffu

struct process_spawn {
    uint64_t program;       /* const char *: as SYS_SPAWN                      */
    uint64_t argv;          /* const char *const *                             */
    uint64_t argc;
    uint64_t cwd;           /* const char *: its working folder; 0 = the caller's */
    int32_t  std[3];        /* a handle of the caller, or PIPE_SPAWN_INHERIT (abi/pipe.h) */
    uint32_t flags;         /* PROCESS_SPAWN_*                                  */
    uint32_t uid;           /* PROCESS_SPAWN_SAME_ACCOUNT, or (root) an account */
    uint32_t gid;
};
_Static_assert(sizeof(struct process_spawn) == 56, "struct process_spawn is ABI");

/* PROCESS_SPAWN with PROCESS_SPAWN_ENVIRONMENT: the environment too,
 * `envc` strings "NAME=value" (at most SPAWN_MAX_ENV, SPAWN_MAX_ENV_BYTES
 * in all; -E2BIG past them, -EINVAL for a string without '=' or starting
 * with it). envc 0: an empty environment. */
struct process_spawn_env {
    struct process_spawn spawn;
    uint64_t envp;          /* const char *const *                             */
    uint64_t envc;
};
_Static_assert(sizeof(struct process_spawn_env) == 72, "struct process_spawn_env is ABI");

struct process_spawned {
    int64_t  pid;
    int64_t  group;
    int32_t  handle;        /* a process handle to it (RIGHT_READ)              */
    uint32_t reserved;      /* 0                                               */
};
_Static_assert(sizeof(struct process_spawned) == 24, "struct process_spawned is ABI");

/* PROCESS_STATUS. */
#define PROCESS_STATUS_RUNNING  0u
#define PROCESS_STATUS_ENDED    1u

struct process_status {
    int64_t  pid;
    int64_t  group;
    int64_t  parent_pid;    /* 0: none (started by the kernel, or collected)    */
    int64_t  ended_by;      /* pid that asked it to end (SYS_PROCESS_END,
                               PROCESS_GROUP_SIGNAL); -1 the kernel; 0 nobody   */
    uint64_t start_ms;      /* uptime when it started                          */
    uint64_t end_ms;        /* uptime when it ended; 0 while running           */
    uint32_t state;         /* PROCESS_STATUS_*                                */
    int32_t  exit_code;     /* ENDED: 0..255, or EXIT_KILLED, EXIT_CRASHED(v)... */
    uint32_t uid;
    uint32_t gid;
};
_Static_assert(sizeof(struct process_status) == 64, "struct process_status is ABI");

/* SYS_INIT operations. */
#define INIT_LOG            1u
#define INIT_POWER          2u
#define INIT_BOOT_OPTIONS   3u
#define INIT_RESCUE         4u

/* INIT_LOG levels (the kernel log's). */
#define INIT_LOG_INFO       0u
#define INIT_LOG_OK         1u
#define INIT_LOG_WARN       2u
#define INIT_LOG_FAIL       3u
#define INIT_LOG_LINE_MAX   200u
#define INIT_RESCUE_REASON_MAX 200u

#endif
