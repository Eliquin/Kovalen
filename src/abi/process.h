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
 *       caller's handle table is full) the child is killed at once -
 *       it may have run for a moment, so a program that must not run
 *       at all should check its handle room first - and it still has
 *       to be collected. With PROCESS_SPAWN_SIGNALS the request is a
 *       struct process_spawn_sig: the child's first mask and its ignored
 *       signals (K1242); otherwise it blocks and ignores nothing.
 *   PROCESS_GROUP_SIGNAL (int64_t group, int signal) -> processes signalled
 *       `signal` (abi/signal.h; SIGKILL kills) to every running process
 *       of the group. Root only. Process 1 and the protected security
 *       service are skipped: nobody signals them.
 *   PROCESS_GROUP_COUNT (int64_t group) -> running processes in it
 *       Root only.
 *
 * RESOURCE GROUPS (G4; sched/rgroup.h) - limits shared by a set of
 * processes: a memory limit over all they are promised, and a CPU cap in
 * permille of the whole machine per 100 ms. A group is a handle; anyone
 * may make one (limits only restrict). A child goes into its parent's
 * group, so a program started in one keeps everything it starts there.
 *   PROCESS_RGROUP_CREATE (const struct process_rgroup_limits *in)
 *       -> handle (RIGHT_READ | RIGHT_WRITE | RIGHT_TRANSFER)
 *       A new group with in's limits and name. -EINVAL: a cap above
 *       1000, a name without its '\0', reserved not 0; -ENOMEM.
 *   PROCESS_RGROUP_LIMITS (int handle, const struct process_rgroup_limits *in)
 *       -> 0. New limits (RIGHT_WRITE). in->name must be empty. A memory
 *       limit below what is promised takes nothing back: nothing more
 *       is promised until the group is under it again.
 *   PROCESS_RGROUP_STATS (int handle, struct process_rgroup_stats *out)
 *       -> 0. Its limits and what its processes use (RIGHT_READ).
 *   PROCESS_RGROUP_SPAWN (const struct process_spawn_env *request,
 *                         int handle, struct process_spawned *out) -> pid
 *       PROCESS_SPAWN, the child in the group (RIGHT_WRITE). Without
 *       PROCESS_SPAWN_ENVIRONMENT, request's envp and envc must be 0.
 *       With PROCESS_SPAWN_SIGNALS, request is a struct process_spawn_sig.
 *   PROCESS_RGROUP_MORE_LIMITS (int handle,
 *                               const struct process_rgroup_more_limits *in)
 *       -> 0 (K1430; RIGHT_WRITE). A process limit (members at once; a
 *       spawn past it -EAGAIN) and a handle limit (handles each member
 *       may hold, 0 or 3..128; one more -EMFILE), 0 = none, for what
 *       starts from now on. PROCESS_RGROUP_END_ON_LIMIT (root only, never
 *       an agent: -EPERM/-EACCES): when any limit - memory, processes,
 *       handles - refuses a member, the kernel ends the whole group (every
 *       member killed, EXIT_KILLED) and nothing new starts in it; initk
 *       uses it for a service's limits. -EINVAL: reserved not 0, unknown
 *       flags, a handle limit of 1 or 2 or past 128.
 *   PROCESS_RGROUP_PASSED (int handle) -> PROCESS_RGROUP_PASSED_* bits
 *       Which limits refused one of its members so far (RIGHT_READ):
 *       why an END_ON_LIMIT group ended (K1430).
 *   PROCESS_RGROUP_KILL (int handle) -> processes killed
 *       SIGKILL to every process in the group the caller may signal (its
 *       own account's; root: any) - one call stops a whole task
 *       (RIGHT_WRITE). Process 1 and the security service are skipped.
 *   PROCESS_SPAWN_AS (const struct process_spawn_as *request,
 *                     struct process_spawned *out) -> pid
 *       PROCESS_SPAWN as another account, after that account's password
 *       (G8d stage 4: `su` and `sudo` in a shell that is an ordinary
 *       program). The account is request->account, by name; the child
 *       runs with the credentials the password check gives - the numbers
 *       in request->spawn.uid and gid must both be
 *       PROCESS_SPAWN_SAME_ACCOUNT. Only for a program in front of the
 *       person (proc/process.h process_at_keyboard: the foreground job
 *       of a terminal window that is itself in front, or the text
 *       console's job; not a desktop program without a terminal), else
 *       -EPERM; never for an agent (-EACCES). A program in front still
 *       can try passwords: accountk's waits and the security log are
 *       what limit it, as at the login screen. Root needs no password (its password field must still
 *       end inside it). The password is checked as at the login screen:
 *       the same waits after wrong tries (-EAGAIN), -EACCES for a wrong
 *       one or no such account (the same answer), -ENOKEY after a right
 *       password while the account still has the built-in one or its
 *       encrypted home has no key yet, -EPERM for a service account or
 *       nobody, -EHOSTDOWN / -ETIMEDOUT without the account service.
 *       After that, the start's own errors: -ENOENT no such program,
 *       -EUNTRUSTED not in a trusted place, -ENOEXEC one the account
 *       may not run (or not a program). No environment is passed on (PROCESS_SPAWN_ENVIRONMENT
 *       is refused, -EINVAL): the child gets the account's default one.
 *       The request is copied once; the password is wiped in the kernel's
 *       copy at once. A start is a security event ("run as"), and so is
 *       every refusal after the password was read. The agent and
 *       foreground rules are checked before the request is read, so a
 *       request at address 0 asks only "may I?": -EFAULT means yes (su
 *       asks before it asks for a password).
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
#define PROCESS_RGROUP_CREATE  6u
#define PROCESS_RGROUP_LIMITS  7u
#define PROCESS_RGROUP_STATS   8u
#define PROCESS_RGROUP_SPAWN   9u
#define PROCESS_RGROUP_KILL    10u
#define PROCESS_SPAWN_AS       11u     /* G8d stage 4: su, sudo */
#define PROCESS_MEMORY_BAND    12u     /* K835 */
#define PROCESS_SET_FRONT      13u     /* K835: the desktop only */
#define PROCESS_PROGRAM_KEY    14u     /* K814: a boot program's own key */
#define PROCESS_RGROUP_MORE_LIMITS 15u /* K1430 */
#define PROCESS_RGROUP_PASSED  16u     /* K1430 */

/*
 * PROCESS_PROGRAM_KEY (uint8_t out[PROGRAM_KEY_BYTES]) -> 0 (K814)
 *     The calling program's own secret key for its account: the same
 *     every time for the same program of the same account (across
 *     restarts while the system volume keeps its store), different for
 *     every other program or account. For sealing what a service keeps
 *     in the person's folders, which the person's other programs and
 *     agents can write: they can't make a file the service takes as its
 *     own (transferk's journals, docs/TRANSFERS.md section 12). Only a
 *     program of the boot image (/bin: its path is the program), else
 *     -EPERM; never an agent's program, -EACCES; -EAGAIN when the random
 *     generator isn't ready for a first key, or the store can't be read
 *     just now: ask again. security/program_key.h has how it is made.
 */
#define PROGRAM_KEY_BYTES      32u

/*
 * MEMORY BANDS (K835; owner, 28 December 2026). When RAM runs out and
 * nothing clean is left to give back, a program is ended - from the last
 * band to the first, the biggest in a band first:
 *   MEMORY_BAND_SYSTEM      services (process 1 and what it starts): never
 *                           ended for a program's memory
 *   MEMORY_BAND_FRONT       the app the person is using (the desktop says
 *                           which: PROCESS_SET_FRONT)
 *   MEMORY_BAND_APPS        the person's other programs (the default)
 *   MEMORY_BAND_BACKGROUND  agents (they start here) and batch jobs
 * Before anything is ended, every program in bands 1-3 is sent SIGMEMORY
 * (abi/signal.h; ignored unless it asks for it): "give back what you
 * can" - at most once in 2 s; a touch that finds no RAM waits until a
 * quarter of a second after the last notice for memory to come back. A child starts in its parent's band when that is
 * BACKGROUND. The band is in STATS_PROCESS's process_details.flags
 * (PROCESS_DETAIL_BAND_*, abi/stats.h). The band comes before the size:
 * a small background job is ended before a big app (the person's work
 * matters more than the bytes); if that frees too little, the next
 * failing touch ends the next one. A service that runs out itself is
 * ended if it holds more than the program the bands would pick, so a
 * leaking service never ends the person's programs one by one.
 *   PROCESS_MEMORY_BAND (int64_t pid, unsigned band) -> 0
 *       Move a program (0: the caller) to MEMORY_BAND_APPS or
 *       MEMORY_BAND_BACKGROUND. Itself; else SIGNAL_SEND's rules: its
 *       account or root, an agent only its own agent's programs, and
 *       only a program the caller started or while the caller is in the
 *       foreground (Task Manager). Into BACKGROUND: anyone with that
 *       right, an agent too.
 *       Into APPS - less likely to be ended - is the person's decision:
 *       never an agent (-EACCES). A service's band can't change (-EPERM);
 *       SYSTEM and FRONT can't be asked for (-EINVAL). -ESRCH no such
 *       running program; -EPERM another account's (not root).
 *   PROCESS_SET_FRONT (int64_t pid) -> 0
 *       The program whose window the person is using (0: none). Only the
 *       program that owns the screen (abi/display.h: the desktop), else
 *       -EPERM. The pid need not be running (a window that just closed);
 *       it is simply never found then.
 */
#define MEMORY_BAND_SYSTEM      0u
#define MEMORY_BAND_FRONT       1u
#define MEMORY_BAND_APPS        2u
#define MEMORY_BAND_BACKGROUND  3u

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
/* The first eight flags, as app interface v1 froze them (a frozen number
 * never changes: src/abi/interface). The kernel takes the newer ones too:
 * PROCESS_SPAWN_ALL_FLAGS. */
#define PROCESS_SPAWN_FLAGS           0xffu
/* K1066: a shell's background job (kosh's `prog &`). It and what it
 * starts are not in the foreground of their console though the shell is:
 * no console reads (they wait to be brought forward), no keyboard grab
 * (SYS_INPUT_OPEN), none of the foreground's other rights. Anyone; not
 * with PROCESS_SPAWN_FOREGROUND (-EINVAL). Bit 8 stays unused on purpose:
 * the v1-era abiprobe (tests/abi-v1/era.sh, an app built while v1 was
 * new) sets exactly that bit to check the reserved rule, so giving it a
 * meaning would change what an old binary sees. */
#define PROCESS_SPAWN_BACKGROUND      (1u << 9)
/* K1242: the request is a struct process_spawn_sig - the child's first
 * thread starts with `blocked` as its mask and the signals in `ignored`
 * at SIGNAL_IGNORE (every other at SIGNAL_DEFAULT, as always), set before
 * its first instruction: posix_spawn's POSIX_SPAWN_SETSIGMASK and
 * SETSIGDEF, and the parent's ignored signals that POSIX keeps across
 * exec. Anyone (it only shapes the caller's own child). Without the flag
 * the child blocks nothing and ignores nothing, as before. */
#define PROCESS_SPAWN_SIGNALS         (1u << 10)
/* Every flag this kernel knows: any other bit is refused (-EINVAL). */
#define PROCESS_SPAWN_ALL_FLAGS       (PROCESS_SPAWN_FLAGS | PROCESS_SPAWN_BACKGROUND | \
                                       PROCESS_SPAWN_SIGNALS)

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

/* PROCESS_SPAWN (and PROCESS_RGROUP_SPAWN) with PROCESS_SPAWN_SIGNALS
 * (K1242, an app interface addition: the flag tells it from the older,
 * shorter requests, which work as they did). Without
 * PROCESS_SPAWN_ENVIRONMENT, env.envp and env.envc must be 0. SIGKILL
 * is never blocked (dropped from `blocked`, as SIGNAL_MASK does) and
 * can't be ignored (in `ignored`: -EINVAL). */
struct process_spawn_sig {
    struct process_spawn_env env;
    uint64_t blocked;       /* SIGNAL_BIT(n) set: n blocked in the child       */
    uint64_t ignored;       /* SIGNAL_BIT(n) set: n starts at SIGNAL_IGNORE    */
};
_Static_assert(sizeof(struct process_spawn_sig) == 88, "struct process_spawn_sig is ABI");

/* PROCESS_SPAWN_AS: the spawn and whose account, by name and password. */
#define PROCESS_SPAWN_AS_NAME_MAX      32       /* = ACCOUNT_NAME_MAX           */
#define PROCESS_SPAWN_AS_PASSWORD_MAX  129      /* = ACCOUNT_PASSWORD_MAX + 1   */
struct process_spawn_as {
    struct process_spawn spawn;
    char     account[PROCESS_SPAWN_AS_NAME_MAX];        /* '\0'-terminated  */
    char     password[PROCESS_SPAWN_AS_PASSWORD_MAX];   /* '\0'-terminated  */
    uint8_t  reserved[7];                               /* 0                */
};
_Static_assert(sizeof(struct process_spawn_as) == 56 + 32 + 129 + 7,
               "struct process_spawn_as is ABI");

struct process_spawned {
    int64_t  pid;
    int64_t  group;
    int32_t  handle;        /* a process handle to it (RIGHT_READ)              */
    uint32_t reserved;      /* 0                                               */
};
_Static_assert(sizeof(struct process_spawned) == 24, "struct process_spawned is ABI");

/* Resource groups (PROCESS_RGROUP_*). 0 = no limit. */
#define PROCESS_RGROUP_NAME_MAX   32
#define PROCESS_RGROUP_CPU_MAX    1000u   /* permille: the whole machine */
struct process_rgroup_limits {
    uint64_t memory_bytes;      /* over all its processes; rounded up to pages */
    uint32_t cpu_permille;      /* 0, or 1..PROCESS_RGROUP_CPU_MAX             */
    uint32_t reserved;          /* 0                                           */
    char     name[PROCESS_RGROUP_NAME_MAX];  /* CREATE: shown in the stats    */
};
_Static_assert(sizeof(struct process_rgroup_limits) == 48,
               "struct process_rgroup_limits is ABI");

/* PROCESS_RGROUP_MORE_LIMITS (K1430). 0 = no limit. */
#define PROCESS_RGROUP_END_ON_LIMIT   (1u << 0)
#define PROCESS_RGROUP_PASSED_MEMORY    (1u << 0)
#define PROCESS_RGROUP_PASSED_PROCESSES (1u << 1)
#define PROCESS_RGROUP_PASSED_HANDLES   (1u << 2)
struct process_rgroup_more_limits {
    uint32_t processes_max;     /* members at once                             */
    uint32_t handles_max;       /* handles per member: 0, or 3..128            */
    uint32_t flags;             /* PROCESS_RGROUP_END_ON_LIMIT                 */
    uint32_t reserved;          /* 0                                           */
};
_Static_assert(sizeof(struct process_rgroup_more_limits) == 16,
               "struct process_rgroup_more_limits is ABI");

struct process_rgroup_stats {
    uint64_t id;
    uint64_t memory_limit_bytes;
    uint64_t committed_bytes;   /* promised to its processes now               */
    uint32_t cpu_permille;
    uint32_t processes;         /* in it now                                   */
    uint64_t cpu_ns;            /* run by its threads, in all                  */
    uint64_t capped_periods;    /* 100 ms periods it was held back in          */
    char     name[PROCESS_RGROUP_NAME_MAX];
    /* Disk bytes its processes read and wrote (G5; were reserved[2]): a
     * read when the data came from the disk for it (not from the cache),
     * a write when it handed the data to the disk layer - not later, when
     * the cache writes it out (block/block.c, "WHO THE DISK TRAFFIC IS
     * CHARGED TO"). */
    uint64_t disk_read_bytes;
    uint64_t disk_written_bytes;
};
_Static_assert(sizeof(struct process_rgroup_stats) == 96,
               "struct process_rgroup_stats is ABI");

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
