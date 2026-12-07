# System services and process 1 (`initk`)

This is the design of Kovalen's service manager: Foundation 2 item 1 in
PLAN.md, the "Init / service manager" row of THE_BIG_PICTURE.md section I,
and Boot hardening items 4 and 10 (and part of 8). It is the contract that
the code and the tests are written against. When the code and this file
disagree, one of them is a bug.

## 1. Why

Until now the kernel itself ran the end of the boot. A kernel thread was
the session manager (`src/session/session.c`), starting the login screen
and the desktop; another kernel thread kept `securityk` running. Policy -
what to start, in which order, what to do when it fails - lived in the
kernel, against layer rule 7 ("the kernel provides mechanisms, services
provide policy").

From now on the kernel starts exactly one program, `initk`, as process 1.
`initk` starts every service from description files, in dependency order,
watches them, restarts them within limits, keeps their output in the log
and stops them in order at shutdown. Industry precedent: systemd and s6 on
Linux, launchd on macOS, the Service Control Manager on Windows. Kovalen
takes their common core and leaves out what it does not need yet (socket
activation, timers, cgroup resource limits).

## 2. The process 1 contract

1. **Who starts it.** At the end of the boot the kernel spawns
   `/bin/initk` as root, before any other program, so its pid is 1. The
   program comes from the boot image, so it was checked against
   `hashes.b2` like every boot file (verified boot, S9).
2. **It can't be ended by anyone else.** `SYS_KILL`, `SYS_PROCESS_END`
   and any signal whose default ends a program are refused for pid 1
   (`-EPERM`), whoever asks, root included. Only the kernel stops it.
3. **If it ends, the kernel stops.** An exit or a crash of process 1 is a
   kernel panic with the usual report (its exit code or crash trace).
   Without process 1 nothing is supervised and nothing can shut the
   machine down cleanly; Linux and Windows do the same. If `/bin/initk`
   is missing or can't start, the kernel opens the rescue console (the
   kernel shell, as root, on the screen and the serial line) with the
   reason - never a black screen.
4. **It adopts orphans.** When a program ends, its children become
   process 1's children (not ownerless as before), and process 1 gets
   `SIGCHLD` for them; it collects them with `SYS_WAIT` and pid -1.
5. **Only it switches the machine off.** `SYS_POWER` is refused to every
   other program. The desktop (or `shutdown` in a terminal) asks
   `initk` over its port (section 6); `initk` decides whether the asker
   may (root, or the program in the foreground: the person at the
   machine), stops the services in order and then calls `SYS_POWER`; the
   kernel does the last part (K140: the remaining programs, the disks,
   Wi-Fi).
6. **Its port.** The port name `init` is reserved: only process 1 may
   publish it.
7. **Its log.** Only process 1 may write lines into the kernel log
   (`INIT_LOG`). It does so for its own decisions and for every line its
   services write.

## 3. Kernel mechanisms (phase A)

Each is a mechanism usable on its own, with its own kernel tests.

**Process handles** (`SYS_PROCESS`, `PROCESS_OPEN`, like Linux's pidfd):
a handle to a process, of type `KOBJECT_PROCESS`. It is readable
(`HANDLE_READABLE` in `SYS_HANDLE_WAIT`) once the process has ended;
`PROCESS_STATUS` then gives its exit code, and keeps giving it after the
process was collected. Only root or an ancestor of the process may open
one. One `handle_wait` over many process handles is how `initk` watches
every service without polling.

**Service groups**: every process belongs to a group, a number. A
child is in its parent's group unless it was started with
`PROCESS_SPAWN_NEW_GROUP`; then its group is its own pid. The group is
kept when the first process of it ends, so a service is "every process
in its group", however its programs started each other.
`PROCESS_GROUP_SIGNAL` sends a signal to all of a group (root only), and
`PROCESS_GROUP_COUNT` says how many of it are still running. Stopping a
service is: `SIGTERM` to its group, wait at most its stop timeout for the
count to reach 0, then `SIGKILL` to the group.

**Spawning for services** (`PROCESS_SPAWN`): like `spawn_with` (program,
arguments, standard input, output and error), plus the working folder,
the user and group to run as (root only), the flags
`PROCESS_SPAWN_NEW_GROUP`, `PROCESS_SPAWN_PROTECTED` (process 1 only, and
only for programs in `/bin`: `securityk`), `PROCESS_SPAWN_FOREGROUND`
(the process starts owning the keyboard and screen; process 1 and the
session manager only) and `PROCESS_SPAWN_SESSION_MANAGER` (process 1
only: marks the session service, section 7). It returns the pid and a
process handle at once, so there is no moment where the process exists
but can't be watched.

**`SYS_WAIT` with pid -1**: collects any ended child (adopted orphans
included); `-ECHILD` when there is none, `-EAGAIN` with `WAIT_NO_HANG`
when none has ended yet.

**`SYS_INIT`** (process 1 only, `-EPERM` for everyone else):
`INIT_LOG` (a level and a line for the kernel log), `INIT_POWER` (what
`SYS_POWER` was), `INIT_BOOT_OPTIONS` (the kernel command line, for
`service.<name>=off`). Phase C adds `INIT_RESCUE` (a critical service
failed for good: the kernel takes the screen and opens the rescue console
with the reason, while process 1 keeps running): it needs the console to
be free, which it is only once the session no longer runs inside the
kernel.

**Status (phase A, done).** All of the above except `INIT_RESCUE` is in
the kernel: `src/proc/syscall_process.c`, the process 1 rules in
`src/proc/process.c` (`process_is_init`, `process_unstoppable`), checked
by `src/proc/service_test.c` and `user/programs/servicetest.c`. Two rules
take effect only when phase B starts `initk`: `SYS_POWER` keeps its old
rule (the foreground program) until the desktop asks `initk` instead, and
without a process 1 orphans are released as before.

## 4. Service files

One file per service in `/res/services/<name>.conf`, in the settings
format (user/include/settings.h). They come from the boot image, so they
are covered by the hash check: a service file changed on the stick is
not used. Example:

    # securityk.conf - the protected security service (S4).
    [service]
    description    = "The only writer of the security store and log"
    program        = "securityk"        # in /bin
    arguments      = []
    user           = "root"
    needs          = []                 # must be ready before this starts
    after          = []                 # only the order, if both start
    critical       = true               # failed for good: rescue console
    restart        = "always"           # always | on-failure | never
    restart_limit  = 3                  # restarts within restart_window
    restart_window = 60                 # seconds
    ready          = "started"          # started | notify
    start_timeout  = 10                 # seconds to become ready (notify)
    stop_timeout   = 5                  # seconds between SIGTERM and SIGKILL
    protected      = true               # PROCESS_SPAWN_PROTECTED
    role           = ""                 # "" | "session" (section 7)

Rules, all checked when `initk` reads the files (a file that breaks one
is refused with its name and line, and the service is not started):
names are letters, digits, `-` and `_`, at most 31 characters, and must
match the file name; `program` must exist in `/bin`; every name in
`needs` and `after` must be a service; the `needs`/`after` graph must
have no cycle (a cycle is reported with its members and none of them
starts); limits: 64 services, 16 needs per service, timeouts 1-600 s.
`protected` is only honoured for `securityk` (the kernel checks too).
Boot option `service.<name>=off` leaves a service out for this boot,
logged; a service that `needs` it is left out too, logged.

## 5. States and policy

    stopped --start--> starting --ready--> ready --stop--> stopping --> stopped
                          |                  |
                          +-- crash/timeout --+--> waiting to restart --> starting
                                                    (or failed, if over the limit)

- **starting**: spawned; for `ready = started` it is ready at once, for
  `ready = notify` when it sends `INIT_MSG_READY` (section 6) within
  `start_timeout`; otherwise it is stopped and counted as a failed start.
- **ready**: running. Services that `need` it may start now.
- **failed**: over its restart limit, or it can't be started at all
  (program missing). A failed critical service sends the system to the
  rescue console (`INIT_RESCUE`); a failed optional one is logged and the
  boot goes on without it ("degraded").
- **Restarts** (`restart = always`, or `on-failure` after an exit code
  other than 0): after a pause that starts at 0.5 s and doubles up to
  30 s; the pause goes back to 0.5 s once a run stayed ready for a whole
  `restart_window`. More than `restart_limit` restarts within
  `restart_window` makes it failed.
- **Order**: a service starts when all of its `needs` are ready and none
  of its `after` services is still starting; services that don't wait for
  each other start at the same time. At shutdown, the reverse: a service
  stops only after everything that needs it has stopped.
- Every state change is one log line: `initk: <name>: <old> -> <new>
  (<why>)`, so the boot timeline (Boot hardening item 4) is in the log.

## 6. The `init` port

Messages are at most 256 bytes (`PORT_MESSAGE_MAX`), a `struct
init_request` with an operation and a service name; a request that wants
an answer attaches a port to reply on (`struct init_reply`). `initk`
knows who asks from the kernel (`sender_pid`), never from the message.

| Operation | Who may | What |
|---|---|---|
| `INIT_MSG_READY` | a process of the service's group | "I am ready" |
| `INIT_MSG_LIST` | anyone | names and states, a page at a time |
| `INIT_MSG_STATUS` | anyone | one service: state, pid, restarts, since when, last exit |
| `INIT_MSG_START`, `STOP`, `RESTART` | root | change one service |
| `INIT_MSG_POWER` | root or the foreground program | shut down or restart |

The `service` command (`service list`, `service status NAME`, `service
start|stop|restart NAME`) and the System Monitor's Software page use it.

## 7. The session service (`sessionk`, phase C)

The login loop moves out of the kernel into `sessionk`, a service with
`role = "session"`. The kernel keeps what must be enforced whatever a
program does - the password check and its throttle, S10 (no session for
root with the built-in password), private homes, credentials - and
offers it through `SYS_SESSION`, callable only by the process started
with `PROCESS_SPAWN_SESSION_MANAGER`:
`SESSION_LOGIN_SCREEN` (this pid is the login screen: it may use
`LOGIN_TRY`), `SESSION_LOGIN_RESULT` (who logged in at it, after the S10
check), `SESSION_BEGIN` (the person's home and session start; their
credentials for what `sessionk` starts next), `SESSION_DESKTOP` (this pid
is their desktop: it may lock, unlock and say ready), `SESSION_END` (end
everything of theirs, clear the clipboard, empty `/tmp`, close the home),
and `SESSION_CONSOLE` (run the console login and shell when there is no
desktop). Policy - restart limits, the start deadline, falling back to
the console - is `sessionk`'s.

## 8. Tests

- Phase A: kernel tests for each mechanism (handles, groups, spawn
  rules, `WAIT` -1, adoption, the pid 1 refusals).
- Phase B: `initk --selftest` for the file parser, the graph and the
  state machine (time is given to it, so restart pauses and deadlines are
  tested without waiting).
- Phase D: fault-injection boots in QEMU - a service killed, a crash
  loop, a start that hangs, a critical service missing, a broken service
  file, a cycle - each checked against the policy and the log.
