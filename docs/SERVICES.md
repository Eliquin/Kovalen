# System services and process 1 (`initk`)

This is the design of Kovalen's service manager: Foundation 2 item 1 in
PLAN.md, the "Init / service manager" row of THE_BIG_PICTURE.md section I,
and Boot hardening items 4 and 10 (and part of 8). It is the contract that
the code and the tests are written against. When the code and this file
disagree, one of them is a bug.

## 1. Why

Before this work the kernel itself ran the end of the boot. A kernel thread was
the session manager (`src/session/session.c`), starting the login screen
and the desktop; another kernel thread kept `securityk` running. Policy -
what to start, in which order, what to do when it fails - lived in the
kernel, against layer rule 7 ("the kernel provides mechanisms, services
provide policy").

Now the kernel starts exactly one program, `initk`, as process 1.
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
5. **Only it switches the machine off.** `SYS_POWER` is refused
   (`-EPERM`) to every program while a process 1 runs; `power()` in the
   user library asks `initk` instead. The desktop (or `shutdown` in a terminal) asks
   `initk` over its port (section 6); `initk` decides whether the asker
   may (root, or the program in the foreground: the person at the
   machine), stops the services in order and then calls `SYS_POWER`; the
   kernel does the last part (K140: the remaining programs, the disks,
   Wi-Fi). The kernel's own shell (the console and the rescue console)
   and its power policy (the battery empty, the lid, heat) ask the same
   way, as sender 0, read the answer, and switch the machine off
   themselves if `initk` refused, does not answer within 5 s, or has not
   switched off within 75 s. A shutdown that can't wait (the battery
   empty, heat) is asked for with `INIT_POWER_URGENT`, which only the
   kernel may add: the services then get 5 s in all, and the kernel waits
   8 s - also for a shutdown already on its way, which becomes urgent.
   One shutdown runs at a time (docs/POWER.md, "Shutting down").
6. **Its port.** The port name `init` is reserved: only process 1 may
   publish it.
7. **Its log.** `INIT_LOG` puts process 1's lines into the kernel log: its
   own decisions and every line its services print. Every program,
   services included, can also log for itself with `SYS_LOG`
   (`abi/log.h`, K144: tagged with its name, pid and account by the
   kernel, rate-limited per process); `LOG_READ` gives root the last of
   those lines with the writer's group, which is how `initk` knows which
   service wrote one.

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
session manager only), `PROCESS_SPAWN_SESSION_MANAGER` (process 1
only: marks the session service, section 7) and
`PROCESS_SPAWN_BACKGROUND` (anyone; a shell's background job, kosh's
`prog &`: it and what it starts are not in their console's foreground
though the shell is - no console reads, no keyboard grab, none of the
foreground's rights; K1066). It returns the pid and a
process handle at once, so there is no moment where the process exists
but can't be watched.

**`SYS_WAIT` with pid -1**: collects any ended child (adopted orphans
included); `-ECHILD` when there is none, `-EAGAIN` with `WAIT_NO_HANG`
when none has ended yet.

**`SYS_INIT`** (process 1 only, `-EPERM` for everyone else):
`INIT_LOG` (a level and a line for the kernel log), `INIT_POWER` (what
`SYS_POWER` was), `INIT_BOOT_OPTIONS` (the kernel command line, for
`service.<name>=off`) and `INIT_RESCUE` (a critical service failed for
good: the kernel takes the screen and the keyboard back from whatever had
them and opens the rescue console with the reason - at most 200
characters, control characters shown as `?` - while process 1 keeps
running).

**Status (phase A, done).** All of the above is in the kernel:
`src/proc/syscall_process.c`, the process 1 rules in `src/proc/process.c`
(`process_is_init`, `process_unstoppable`), checked by
`src/proc/service_test.c` and `user/programs/servicetest.c`. On a boot
without a process 1 (`initk=off`, see section 9) orphans are released as
before and `SYS_POWER` keeps its old rule (the foreground program).

**Services, as the kernel sees them.** A process is a *service* when its
parent was process 1, or a service that is not the session manager. A
logout ends every process of the person's session but no service, no
unstoppable process and not the session manager.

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
    critical       = false              # true: failed for good -> rescue console
    restart        = "always"           # always | on-failure | never
    restart_limit  = 2                  # restarts within restart_window
    restart_window = 60                 # seconds
    ready          = "started"          # started | notify
    start_timeout  = 10                 # seconds to become ready (notify)
    stop_timeout   = 5                  # seconds between SIGTERM and SIGKILL
    protected      = true               # PROCESS_SPAWN_PROTECTED
    role           = ""                 # "" | "session" (section 7)
    watchdog       = 0                  # 0: none; N: say INIT_MSG_ALIVE every N s
    memory_max_mib = 0                  # 0: none; its group's memory limit (K1430)
    processes_max  = 0                  # 0: none; processes at once
    files_max      = 0                  # 0: none; handles per process (3-128)
    cpu_max_permille = 0                # 0: none; a CPU cap (holds it back only)

Rules, all checked when `initk` reads the files (a file that breaks one
is refused with its name and line, and the service is not started):
names are letters, digits, `-` and `_`, at most 31 characters, and must
match the file name; `program` must exist in `/bin`; every name in
`needs` and `after` must be a service; the `needs`/`after` graph must
have no cycle (a cycle is reported with its members and none of them
starts); limits: 64 services, 16 needs per service, timeouts 1-600 s.

**A service's limits (K1430, owner's decision).** A service with any of
`memory_max_mib` (1 to 1048576), `processes_max` (1 to 4096), `files_max`
(the handles each of its processes may hold - open files, pipes, ports -
3 to 128, the kernel's table) or `cpu_max_permille` (1 to 1000 of the
whole machine) runs in a resource group of its own (sched/rgroup.h):
`initk` makes it (`PROCESS_RGROUP_CREATE`, named after the service),
sets the limits (`PROCESS_RGROUP_MORE_LIMITS` with
`PROCESS_RGROUP_END_ON_LIMIT`, root's alone) and starts the service in
it (`PROCESS_RGROUP_SPAWN`); children stay in it. When the memory,
process or files limit refuses any of its processes, the kernel ends the
whole group (every process killed on its way back to user mode, nothing
new started in it), and `initk`, seeing the service end, asks the group
which limit it was (`PROCESS_RGROUP_PASSED`) and says so instead of the
kill: `netk: ready -> waiting to restart (ended (passed its memory limit
(64 MiB)); ...)`. It is a failure whatever the exit code: the restart
rules decide, counted in the window. The CPU cap only holds the service
back (it is never ended for it). Only refusals the service's own
processes cause count: a handle another program attaches to a message
the service receives, refused at its files limit, is dropped (the
message arrives with `NO_HANDLE`) and never ends it (review of K1430,
M1). The kernel never kills `securityk` or `accountk`, so their group
can't take END ON LIMIT (`-EBUSY`; review of K1430, L4): their limits
are plain refusals, the error only. A holder of the group's write right
can loosen it (turn END ON LIMIT off, raise or lift a limit), as with the
memory and CPU limits; today only `initk` holds service groups (L3). A
service whose group can't be made is
not started without its limits (a failed start). No shipped service has
limits yet: each needs a measured figure on the Legion first. KTESTs
`rgroup_limits_of_processes_and_handles_and_ending_on_a_limit` and
`initk_restarts_a_service_that_passes_its_limits`; `initk --selftest`
`test_limits`.
`protected` is only honoured for `securityk` (the kernel checks too).
Boot option `service.<name>=off` leaves a service out for this boot,
logged; a service that `needs` it is left out too, logged.

**Turned off at boot (K148).** The files are read-only, so root's
choices live in a list of their own: `/home/root/Settings/services.conf`
(root's private home, like `disks.conf`; `DIR/settings/services.conf`
under `initk --test DIR`):

    [boot]
    netk = false          # not started at boot; true (or no line): it is

`initk` reads it after the files and the boot options. A service turned
off there is left out as a boot option leaves it out - stopped, not
failed, with every service that `needs` it - and the log says why
("turned off at boot by root ('service enable NAME' turns it on
again)"). What the system needs can never be turned off: a critical or
protected service, the account and session services (`role`), and
everything those need, over and over. Such a line is a warning, and the
service starts all the same, so logging in and the rescue console keep
working. The list must never stop a boot: a missing one is no problem;
every bad line - not a setting, above `[boot]`, another section, no such
service, a value other than `true`/`false` - is a warning with its line
number and is skipped (the good lines still count; the last line about a
service wins); a file that is not text at all is ignored with a warning.
`initk --check` shows which services can't be turned off and why. Root
changes the list with `INIT_MSG_ENABLE`/`DISABLE` (section 6), which
write it with the settings library (atomic, merged with a hand edit) and
count from the next boot on; by hand works too. `initk` waits at most
0.2 s for another program's lock on the list, then answers `-EBUSY`
("being saved by another program; try again") rather than stall every
service.

**Where the list is, and when it counts.** It lives where root's home
does, and that decides when it is read:

- *a FAT32 system disk*: there from the start of the boot - a service
  turned off never starts;
- *encrypted homes*: locked until a boot's first login opens them (the
  security store `Kovalen/System` is inside them too, so no other place
  would be readable earlier). So with encrypted homes **"disabled at boot"
  takes effect at the first login, not before**: the service starts with
  the boot and is stopped when the homes open;
- *homes in memory* (no disk): forgotten at shutdown - a change lasts
  this boot only.

`initk` looks once a second whether the list came into reach (the volume
of root's home changed, or the file appeared; its own writes don't
count), until the list is where it stays for the boot - on a disk, or
on the opened encrypted homes: then it stops looking, and an idle initk
sleeps until something happens (K1431). Then it reads the list again, with the same rules and warnings,
and stops each service it turns off now - and whatever needs one,
dependants first: a service is stopped only once every service that
needs it has ended (K1432) - logging `initk: NAME: stopped: disabled at
boot in services.conf`. A
service the system needs, or anything one needs, is never stopped this
way, and nothing is started again. STATUS's `boot_list`
(`INIT_BOOT_LIST_DISK`, `ENCRYPTED`, `MEMORY`, or `LOCKED` when root's
home is not open yet and a change would be lost) says which case holds;
`service enable|disable` and `service status`, and the Task Manager,
say it plainly when a change won't last past this boot or only counts
once the encrypted homes open.

## 5. States and policy

    stopped --start--> starting --ready--> ready --stop--> stopping --> stopped
                          |                  |
                          +-- crash/timeout --+--> waiting to restart --> starting
                                                    (or failed, if over the limit)

- **starting**: spawned; for `ready = started` it is ready at once, for
  `ready = notify` when it sends `INIT_MSG_READY` (section 6) within
  `start_timeout`; otherwise it is stopped and counted as a failed start.
- **ready**: running. Services that `need` it may start now. With
  `watchdog = N` (1-600; audit 16) it must send `INIT_MSG_ALIVE` (any
  process of its group) at least every N s; silent past that it is
  stopped (SIGTERM, then SIGKILL after `stop_timeout`) with the reason
  "did not say it is alive within N s (watchdog)", and its restart
  policy decides as after a crash, counted in the window. No shipped
  service uses it yet (K1430). KTEST
  `initk_restarts_a_service_that_goes_silent_past_its_watchdog`.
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
  stops only after everything that needs it, or starts after it, has
  stopped (so `sessionk` ends before `securityk`). Stopping one service
  on request waits only for those that need it.
- **The protected service** (`securityk`): nobody may stop or restart it
  through `initk`, root included (`-EPERM`); only the shutdown stops it.
  The kernel lets process 1's signals reach it and nobody else's.
- Every state change is one log line: `initk: <name>: <old> -> <new>
  (<why>)`, so the boot timeline (Boot hardening item 4) is in the log.

## 6. The `init` port

Messages are at most 256 bytes (`PORT_MESSAGE_MAX`), a `struct
init_request` with an operation and a service name; a request that wants
an answer attaches a port to reply on (`struct init_reply`). `initk`
knows who asks from the kernel (`SYS_PORT_RECEIVE_WHO`: the sender's
pid, and its account and agent as the kernel stamped them when it sent),
never from the message, and never takes the account from the pid (a pid
can be reused once its program has ended). It reads every message into a
`PORT_MESSAGE_MAX` buffer: one of any other size than a request is
answered `-EINVAL` and dropped, so no message can block the queue (audit
16: one oversized message used to stay at the queue's front for good,
with process 1 spinning on it). **An agent's program** (`sender_agent`
not 0, even one working for root) may only `LIST` and `STATUS`;
everything else is `-EACCES` and a log line naming the rule ("services
are the person's; no agent grant covers them"), at most one a second.
`START` of a starting or running service and `STOP` of a stopped or
failed one change nothing and answer `-EALREADY`.

| Operation | Who may | What |
|---|---|---|
| `INIT_MSG_READY` | a process of the service's group | "I am ready" |
| `INIT_MSG_ALIVE` | a process of the service's group | "I am still alive", for its `watchdog` (section 5) |
| `INIT_MSG_LIST` | anyone | names and states, a page at a time, and whether each starts at boot |
| `INIT_MSG_STATUS` | anyone | one service: state, pid, restarts, since when, last exit, the account it runs as, whether it starts at boot (`INIT_BOOT_ENABLED`, `DISABLED` or `REQUIRED`: it can't be disabled) |
| `INIT_MSG_START`, `STOP`, `RESTART` | root | change one service |
| `INIT_MSG_ENABLE`, `DISABLE` | root | start it at boot or not, from the next boot on (section 4); `DISABLE` of a service the system needs is refused, root included (`-EPERM`) |
| `INIT_MSG_POWER` | root or the foreground program | shut down or restart; `-EBUSY` while one is on its way; `INIT_POWER_URGENT` (the kernel only, else `-EINVAL`): the services get 5 s |
| `INIT_MSG_LOG` | root | one service's last 16 lines, one per answer: `initk`'s lines about it and what its group's processes wrote with `SYS_LOG` |

The `service` command (`service list`, `service status NAME`, `service
start|stop|restart NAME`, `service enable|disable NAME`, `service log
NAME`), the System Monitor's Software page and the
Task Manager's Services page use it. The Task Manager asks from a thread
of its own every 2 s while the page is shown, so a slow `initk` never
freezes its window; it has an "At boot" column (Enabled, Disabled,
Required), an "Enable/Disable at boot" button and the same actions on a
row's right-click menu; it greys out the ones the rules above would
refuse (and says why), and shows `initk`'s own error if it refuses
anyway - the check is `initk`'s, never the Task Manager's. `taskmgr
--services` and `taskmgr --service start|stop|restart|enable|disable
NAME` do the same from a shell and always ask `initk` (exit 0 done, 1
refused or failed, 2 bad command line).

**Floods.** Every service can reach this port, so a broken one must not
be able to bury it. The kernel lets one process fill at most half of
process 1's port (`PORT_SENDER_SHARE`, 32 of `PORT_QUEUE_MAX` 64): past
that its sends fail with `-EAGAIN` while everyone else still gets in, and
the kernel's own messages (the console's power request, sender 0) have
`PORT_KERNEL_EXTRA` (8) places beyond a full queue. Other ports keep the
plain limit, since a desktop client may send a burst. `initk` itself does
a bounded amount per pass: at most 16 chunks of one service's output and
16 messages from its port before it looks at deadlines, exits and the
other services again, so a service that writes or sends without pause
can't starve the rest (KTEST `initk_keeps_up_while_services_flood_it`).

The process list (`SYS_PROCESS_LIST`) marks process 1
(`PROCESS_ENTRY_INIT`) and every process started for a service
(`PROCESS_ENTRY_SERVICE`), so a task manager can tell Kovalen's own
processes from people's without guessing from names. The kernel's own
threads have no process; `SYS_STATS` `STATS_THREADS` (K145,
`abi/stats.h`) lists them - name, state, CPU and CPU time, to anyone but
root rounded down to 100 ms - and the Task Manager shows one row each
under its Kernel line.

## 7. The session service (`sessionk`, phase C)

The login loop moved out of the kernel into `sessionk`
(`user/programs/sessionk/`), a service with `role = "session"`. The
kernel keeps what must be enforced whatever a program does - the password
check and its throttle, S10 (no session for root with the built-in
password), private homes, credentials, the screen and keyboard - and
offers it through `SYS_SESSION` (`src/abi/session.h`), callable only by
the process started with `PROCESS_SPAWN_SESSION_MANAGER` (`-EPERM` for
everyone else, root included):

| Operation | What the kernel does |
|---|---|
| `SESSION_INFO` | how things are: logged in or not, who, the login screen's and the desktop's pids, ready or not, a logout asked for, the console running, the rescue console |
| `SESSION_LOGIN_SCREEN` | starts `/bin/login` as a child of `sessionk`, in the foreground, held until `sessionk` has its process handle |
| `SESSION_LOGIN_RESULT` | after the login screen ended: who logged in at it (S10 checked again here); begins their session (home, credentials) |
| `SESSION_DESKTOP` | starts the person's desktop with their credentials, the same way |
| `SESSION_LOGOUT` | ends everything of theirs (not the services), clears the clipboard, closes the home |
| `SESSION_CONSOLE` | asks the kernel's console thread for the console login and shell (`LOGIN`), the shell of the person already logged in (`CONTINUE`) or just waits for it (`WAIT`); returns "logged out" or "the desktop was asked for" |

Every session object - the login, the desktop, the console - belongs to
the kernel, so `sessionk` can crash and be restarted without anyone
noticing: the new one asks `SESSION_INFO` and picks up the login screen,
the desktop or the console where they are.

Policy is `sessionk`'s (`policy.c`, pure functions, checked by `sessionk
--selftest`): the desktop is restarted after a crash, a kill from a task
manager or an end by the kernel for lack of memory (`EXIT_OUT_OF_MEMORY`,
which the kernel's out-of-memory path now gives the program it ends,
never `EXIT_KILLED`: audit 16, it used to read as the person leaving and
log them out), at most 3 times in 60 s, then the session goes on at the console
with the reason on the screen; a desktop that has not said ready within
its start deadline (30 s) is stopped and counted as a failed start; the
login screen is restarted the same way, and if it keeps failing the login
is at the console from then on. The login screen has the same 30 s
deadline for its first frame (the kernel sees it and reports
`SESSION_LOGIN_SHOWN` in `SESSION_INFO`): one that hangs before it shows
anything is ended and counted as broken, so a blank screen can't last.
Once shown it may wait for a person as long as it takes. Each decision is one log line
(`sessionk: the desktop (process N) crashed: ...; restarting it`).
While the desktop or a shown login screen runs, `sessionk` waits on its
handle with no time-out: no wake-ups at all (KTEST
`sessionk_sleeps_while_the_desktop_runs`).

**Startup apps.** `SYS_LOGIN LOGIN_READY` answers `LOGIN_READY_FIRST`
to the first desktop of a login that says ready (0 to a desktop
restarted after a crash). On that answer the desktop starts the
person's startup apps (`user/lib/startup.c`): the `[app.ID]` sections
of `/config/startup.conf` (`name`, `program`, `arguments`, `enabled`;
the desktop writes back `last_start`, `last_result`, `last_ok`,
`last_pid`). They are started by the desktop, so with the person's own
credentials and never more; never in root's session; only plain
absolute paths (or a name in `/bin`), never Kovalen's own programs
(`desktop`, `login`, the services), and only from a trusted place
(`security_check_exec` first; the kernel checks again at the spawn). A
program that is missing, untrusted or fails is one line in the log and
its result in the file - the login goes on. `desktop --run-startup`
runs the list once (the tests use it). The Task Manager's Startup apps
page edits the file.

## 8. Tests

- Phase A: kernel tests for each mechanism (handles, groups, spawn
  rules, `WAIT` -1, adoption, the pid 1 refusals):
  `src/proc/service_test.c`.
- Phase B: `initk --selftest` for the file parser, the graph and the
  state machine (time is given to it, so restart pauses and deadlines are
  tested without waiting); `src/proc/service_cli_test.c` for the
  `service` command and the `init` port's permission rules.
- Phase C: `sessionk --selftest` (its policy) and `sessionk --check-calls` (SYS_SESSION's refusals as the session manager, K462), `securityk` replaced by
  `initk` after a hang or a crash
  (`security_service_that_hangs_or_crashes_is_stopped_and_replaced`),
  and `src/session/session_test.c`: only the session manager may use
  `SYS_SESSION`, and four runs of the real `sessionk` against a desktop
  that crash-loops, fails to start, never says ready, or is ended from a
  task manager three times - each must end at the console with the right
  reason.
- Phase D, fault injection: `src/proc/initk_run_test.c` runs the real
  `initk` as process 1 (`initk --test DIR`: service files from a test
  folder; it exits once every service has stopped instead of switching
  the machine off) against services that crash in a loop, never say
  ready, have a broken service file or a dependency cycle, and a critical
  service that crash-loops or whose program is missing (the rescue
  console must open with the reason); the order of start and the reverse
  order of stop are checked from the log. `tests/hw-matrix.sh` boots the
  whole system on 50-odd virtual machines and fails a case if a service
  fails or the rescue console opens; its `rescue-initk-off` case boots
  with `initk=off` and checks the rescue console and its login prompt.
- The Task Manager: `task_manager_lists_and_controls_services_only_as_initk_allows`
  (in `initk_run_test.c`: a person's restart and root's stop of a
  protected service are refused, root's restart works),
  `startup_apps_start_as_the_person_and_skip_what_cannot_run` and
  `startup_apps_get_an_impact_rating_from_their_first_seconds`
  (`src/proc/startup_apps_test.c`), and
  `kernel_threads_are_listed_one_row_each_with_names`
  (`src/proc/taskman_test.c`); `taskmgr --selftest` checks the
  process groups, the kernel's thread rows, the service list, what the
  buttons offer, the startup file and the impact thresholds.
- Turned off at boot (K148):
  `initk_leaves_out_services_root_turned_off_at_boot_and_never_core_ones`
  runs `initk` three times on the same test folder - root disables a
  service (a person, and a disable of a critical one, are refused);
  the next start leaves it out and starts the critical one, with broken
  lines around the good one, each logged; root enables it again; a list
  that is not text is ignored and everything starts. `initk --selftest`
  checks the required set, each refusal and broken line by number.

## 9. The rescue console

When there is no working service manager the kernel's own console takes
over, as root's login prompt on the screen and the serial line, with the
reason above it. It opens when:

- the boot menu's entry *Kovalen (rescue console)* was chosen (`rescue`
  on its command line), or it said `initk=off` (no services this boot:
  for repairs);
- `/bin/initk` is missing or can't start;
- `initk` sends `INIT_RESCUE`, because a critical service failed for
  good (`sessionk`, for one);
- `initk` sends `INIT_RESCUE` at boot because nobody could log in: the
  service folder can't be read or is empty, or there is no account
  service or no session service that will start - no file with that
  role, its file refused, or turned off with `service.<name>=off`
  (`initk_core_missing`; `initk --test` folders are not checked). A
  release stick also lists `accountk.conf`, `securityk.conf` and
  `sessionk.conf` among the files it can't boot without
  (`boot_policy_required`), and the build refuses to make a stick that
  lacks any of them, or any `res/services/*.conf` of the tree
  (`tools/secureboot/check_required.sh`).

The kernel takes the screen and the keyboard back from the program that
had them, so a hung desktop can't hide it. Process 1 keeps running and
keeps the other services; `service` and `shutdown` work from the rescue
console as from a terminal.

From it root can read `log problems`, check a disk with `fsck /disk`,
give any account a new password with `passwd NAME`, and run `bootcheck`:
the boot's verdict on the boot files (build, policy, counts, the first
file left out) and then every module in memory hashed again against the
list - a changed file now means overwritten memory, since the stick is
not read again. `tests/recovery-test.sh` (`make test-recovery`) boots
the menu entry on the development and the release stick and types these
commands through the QEMU monitor.

## 10. Status

Phases A-D are done: the kernel starts `initk` as process 1, and `initk`
starts and keeps `securityk` and `sessionk`; the kernel's keeper thread
and its session thread are gone. Kept for later: socket activation,
timers, resource limits per service, services from the disk (they come
from the boot image only, so the hash check covers them).

## 11. Before process 1: the kernel's boot stages

Process 1 times every service; the kernel's own start, before it, is cut
into stages the same way (`src/boot/boot_stage.h`): early, memory, boot
files, handover, scheduler, processors, core drivers, devices, storage,
network, file systems, security. Each is logged when it ends, timed from
the kernel's first instruction (the CPU's time-stamp counter, so even
the stages before the timer runs get times):

```
Boot stage: storage - 9 ms (from 790 to 799 ms)
Boot complete in 854 ms from the kernel's first instruction (timer: 294 ms); slowest: core drivers 310 ms, boot files 205 ms, devices 96 ms
```

Each has a deadline, far above what a working machine takes, and a
class that is the answer when it fails - as the services' classes:

| Class | Stages | When it fails |
|---|---|---|
| fatal | early, memory, handover, scheduler | a kernel crash report naming the stage |
| recoverable | boot files, file systems, security | no services: the rescue console, with the stage's reason |
| optional | processors, core drivers, devices, storage, network | logged, the boot goes on |

The watchdog starts as soon as the scheduler and the timer can carry it -
right after interrupts are on, before the other processors and the
drivers - so a stage still running past its deadline is reported while
it runs, with what the boot thread waits for (`Watchdog: boot stage
'storage' late: 30.4s, deadline 30s; main waits for 'ahci'`), and a
driver that hangs while it starts is seen, not just a frozen progress
bar. A stage that ends late is logged as late.

Two optional stages are **contained**: storage and network start their
controllers in **worker threads, side by side** - one per disk
controller driver (`ahci`, `nvme`), one per network adapter (`net0
00:03.0`, `net1 ...`; past eight adapters some share one) - and the boot
waits for each only until its deadline (`boot_stage_run_workers`),
counted from the stage's start, so the waits end by the stage's own
deadline. A controller that never answers then costs the boot that
deadline, not the boot, and not the other controllers: they start next
to it and what they found is kept. `Boot stage: storage: its worker
'ahci' did not finish within its deadline of 30000 ms; its devices may
still appear later`, then, once, `Boot stage: storage had a problem -
did not finish within its deadline of 30000 ms (ahci). The boot goes on
(an optional stage)`. Such a stage stopped at its deadline and is logged
`stopped waiting at its deadline`, not "over its deadline" (that only if
its own work before the waits took longer; K448). The worker is left to finish on its
own; if it does, `Boot stage: storage: worker 'ahci' finished late, ...;
what it started is kept` (its disks appear then). If it finishes after
the DMA lockdown, its device is blocked already - the safe side. What
the workers share is locked: PCI configuration space, the IOMMU, the
interrupt vectors, the driver list, the block layer's device list (which
keeps SATA disks before NVMe ones, so the system disk and the `/diskN`
names don't depend on which controller answered first), the network
adapter list and the Wi-Fi attach. Each disk driver names its own disks
in its own worker (`sata0`, `nvme0`), as before; a network adapter's
number is its place by PCI address among the cards of its kind that a
driver claims (K447), so `eth0`/`eth1` don't depend on which start
finished first, and a card that failed to start leaves its number free.

A **hung** stage - any other, still running at its deadline plus 15 s -
is acted on in a release build (a development build only reports it, so
it can be looked at; `bootstage.hang=act` acts there too, for the tests).
A fatal stage, or any stage before the file system is up, ends with a
crash report naming the stage and what the boot thread waits for; a
later one opens the rescue console in a thread of its own, with that
reason, and no services start. The chipset's hardware watchdog, for a
hang the watchdog thread can't see, is K371 (G6).

The watchdog thread's own rounds never wait on a device (K1049): its
look at the NVMe disks' health copies a snapshot that each disk's
`nvmeN health` thread keeps (at most once a second, a 5 s limit per
query, a 5 minute pause after one goes unanswered, never a controller
reset), so a stalled disk cannot make the HPET NMI watchdog judge the
watchdog thread stalled and restart the machine. When that watchdog does
restart a release kernel, it uses the same chain as `power restart`
(K1052, `drivers/platform_reset.c`): the FADT's reset register, then the
keyboard controller, then port 0xCF9, then a triple fault - no locks, so
it works from the NMI.

When the kernel's part ends, one line says where the time went:
`Boot complete in 854 ms from the kernel's first instruction (timer:
294 ms); slowest: core drivers 310 ms, ...` (the three slowest stages).

**The boot report.** Every stage's start and end, its deadline and its
outcome - in time, overran its deadline, abandoned (a worker was left
running), finished late (every worker left running finished after all),
recovery (the hang answer acted) - and every worker's, with its name,
are a machine-readable, versioned record: `SYS_HWINFO`'s
`HWINFO_BOOT_STAGES` (`src/abi/hwinfo.h`; anyone may read it, the
problem sentences only root). The shell's `boot` (`sysmon --print boot`)
shows it under "Boot stages", a worker under its stage:

```
Boot stages (ms since the kernel started):
  storage       790 -> 30801 ms    deadline 30000 ms  finished LATE (after the boot went on)
                problem: did not finish within its deadline of 30000 ms (ahci); ...
    worker ahci          790 -> 33802 ms    deadline 30000 ms  finished LATE (after the boot went on)
    worker nvme          790 -> 812 ms      deadline 30000 ms  in time
```

`bootstage.fail=<stage>` and `bootstage.stall=<stage>` (the words are the
names without spaces: `filesystems`, `coredrivers`, ...) make a stage
fail or overrun its deadline (in its workers, for a contained one; long
enough to be acted on with `bootstage.hang=act`), to test the answers;
`bootstage.stall=<worker>` (`ahci`, `nvme`, `net0`, ...) stalls one
worker past its deadline and lets it finish 3 s later. A release build
ignores them all. `make test-boot-stages` (`tests/boot-stage-test.sh`)
boots each answer (`stall-ahci`: an AHCI worker hangs while the NVMe disk
starts beside it; `stall-net0`: one adapter's while another registers);
the KTESTs in `src/boot/boot_stage_test.c` check the table, the
arithmetic, workers side by side, a hung worker holding up no other and
finishing late, the outcomes, this boot's stages and workers, and the
report's record.

## 12. The network service (`netk`, Foundation 2 item 2)

The two network protocols that read what strangers send - DHCP (any
machine on the network can answer) and the WPA2 handshake (any radio in
range can send EAPOL frames) - move out of the kernel into `netk`
(`user/programs/netk/`), a service with `role = "net"`. A malformed
answer or frame then crashes a service that `initk` starts again, not
the kernel.

**The line.** The kernel keeps the mechanisms: the drivers, the 802.11
station (scanning, authentication, association, CCMP, the saved
networks and their keys), the adapters' addresses, sockets, the
firewall. `netk` keeps the protocols: when to ask for an address and
whether an answer makes sense, and the 4-way and group key handshakes
(nonces, the PTK, MICs, unwrapping the group key). Between them is one
channel, `SYS_NET`'s `NET_SVC_*` operations (`src/abi/netservice.h`),
which only the process started with `PROCESS_SPAWN_NET_SERVICE` may use
(`-EPERM` for everyone else, root included; only process 1 can give the
flag, and only one such process is attached at a time):

| Operation | What the kernel does |
|---|---|
| `NET_SVC_ATTACH` | makes the caller the network service; queues the state of every adapter (and a Wi-Fi connection or handshake in progress), so a restarted `netk` picks up where the last one was |
| `NET_SVC_WAIT` | the next event, or none within the timeout `netk` gives (its own timers) |
| `NET_SVC_DHCP_SEND` | sends a DHCP message from port 68 to port 67, broadcast, from 0.0.0.0 or the adapter's own address - nothing else can be sent this way |
| `NET_SVC_ADDRESS` | sets or releases an adapter's address, netmask, gateway, name servers, domain and lease; checks they make sense as a mechanism must (a host address, a contiguous netmask no wider than /8, the gateway on the network) |
| `NET_SVC_EAPOL_SEND` | sends an EAPOL frame to the access point of the current handshake |
| `NET_SVC_KEYS` | installs the pairwise keys (and keeps the KCK and KEK only to hand them to a restarted `netk`) and/or a group key with its receive counter. Checked again here, as `netk` may be wrong: once keys are in, the replay counter must have moved on; the key in use installed again keeps its packet numbers (no key reinstallation, KRACK, for the pairwise or the group key) |
| `NET_SVC_HANDSHAKE_FAILED` | ends the connection attempt with `netk`'s reason (a wrong password, a changed security element) |

Events: an adapter's state (link, MAC, its address), a DHCP message
received (UDP 67 -> 68 for that adapter), a handshake begun (the PMK, the
two addresses, both RSN elements, a handshake number), an EAPOL frame
for it, a handshake ended. Every handshake has a number; frames and
answers for an older one are dropped, so a slow `netk` can't install
keys into a newer connection. The frames wait in a queue of 16; DHCP
messages fill at most 12 of it, so a flood of DHCP broadcasts from
anyone on the network can't push a handshake's EAPOL frames out, and a
full queue gives up its oldest DHCP message first (K1071; the event's
`dropped` counts what went).

**When `netk` isn't running.** Addresses already given keep working:
the kernel drops one itself when its lease ends or the link goes down.
Whenever an adapter's address goes or changes, the kernel ends the TCP
connections that use it (K1071; net/ip.c "ADDRESSES THAT WENT"). Replaced
by another address (`netk` setting a different one): at once, the
programs get `-EADDRNOTAVAIL`. Released (the link down, a lease ended,
the network switched off): only if the address is still not ours 60 s
later, then `-ENETDOWN` - so a short Wi-Fi drop, a roam, a beacon-loss
reconnect or a moved cable, after which DHCP gives the same lease back,
leaves downloads and sessions running, as TCP's retransmissions carry
them across the gap; a network that is really gone is still reported in
a minute instead of minutes of retransmissions. No reset is sent from an
address that is no longer ours; listeners and TIME_WAIT stay.
A Wi-Fi connection stays up (the keys are installed; a group key change
in that time is missed, and the access point then sends us away and the
station connects again). A new connection's handshake waits until its
deadline, then fails with "the network service (netk) is not running".
If `netk` ends after it answered message 1, the handshake is a time-out
("cut short"), retried - never "wrong password", which would stop the
station trying: the kernel tells by a number that moves on whenever a
service attaches or ends (`net_service_generation`).
Nor is a handshake that ends after `netk` answered message 1 - the access
point's silence, or a deauthentication - "wrong password" on its own
(K1065): anyone in radio range can forge a deauthentication, and an
impostor access point with the network's name never sends message 3. It
is `NET_WIFI_FAIL_HANDSHAKE`, tried again, and that access point is
passed over for a minute when the network has another in range; only
two such failures in a row on the same access point (its silence, or a
reason that means the handshake failed: 14, 15, 23) are "wrong password".
A network this connection already worked on is tried again even then.
While joined, a beacon that names our access point must match it -
sent by that BSSID, on our channel, with our network's name (or none)
and the security and RSN element we joined with - or it changes
nothing: not the scan list, not the signal, not the beacon-loss clock
(K1071: anyone in radio range can send beacons). A full scan list never
gives up the joined access point's entry to make room.
A lost connection is tried 5 times - the first after 1 s, the rest 3
minutes apart (owner, 30 December 2026) - and then given up as a
Disconnect is: auto-connect pauses until the person connects again or
switches Wi-Fi off and on, so a network that is gone or whose password
changed costs no more radio time or battery.
A restarted `netk` attaches, hears every adapter's state and asks for
addresses again where there are none.

**When the network is switched off** (`net off`, `NET_OFF`; G7,
`src/net/netaccess.h`): the kernel gives up every DHCP address itself and
reports every adapter to `netk` as having no link, so `netk` stops asking;
`NET_SVC_ADDRESS` and `NET_SVC_DHCP_SEND` are refused (`-ENETDOWN`) while
it lasts. `net on` reports the links again, and `netk` asks for addresses
from the start, as after a cable was plugged in. The switch is kept across
a restart (K409, `netaccess.h`): read with the firewall's file, so a
machine left off is switched off again once root's home is there.
The firewall's scan and flood guard (G7b, `src/net/fwguard.h`) lives in
the kernel, not in `netk`: a block outlasts a `netk` crash or restart and
the network-off switch, so neither is a way to clear it.

**As whom.** `netk` runs as the service account `netk` (uid 100,
section 13; debt K141): it needs nothing of root's - its channel comes
from the spawn flag - so a bug in its DHCP or EAPOL parsing hands out
no more than netk's own rights.

**Tests.** `netk --selftest` (46 checks, run by the KTEST
`netk_passes_its_selftest`) feeds its DHCP client and handshake the
answers and frames an attacker would send (forged NAKs, nonsense
netmasks, options that run off the end, a forged message 1 between the
real 1 and 3, a wrong MIC, a changed RSN element, a replayed counter,
thousands of mutated answers and frames). The kernel's network KTESTs
(QEMU's DHCP server, the end-to-end tests, the simulated access point)
start `/bin/netk` as the network service for their run
(`KTEST_WITH_NETK`, `src/net/netk_ktest.h`) and stop it after, as
process 1 isn't running yet. `src/net/netk_test.c` checks that only the
process started as the network service may attach (a hand-started netk
gets -EPERM, a second one -EBUSY), and kills netk while it holds an
address: the address stays, and a new netk attaches and takes it over.
`wifi_sim_ap_netk_ending_mid_handshake_is_not_a_wrong_password` kills it
after message 2: a time-out, then connected once netk is back.
`wifi_sim_ap_netk_killed_while_connected_and_renewing` kills it again
and again while Wi-Fi is connected, every other time also in the middle
of a DHCP renewal (the request held unanswered): traffic flows with the
kernel's keys while no netk runs, each new netk renews the same address
and answers a group key handshake with the kept KCK and KEK, and the
kernel's pages and heap objects come back exactly (nothing per netk
leaks). The lease arithmetic saturates (`service_check.c`, KTEST
`net_service_address_lease_end_saturates`).
`servicetest` checks that an ordinary program gets -EPERM from every
`NET_SVC_*` operation and from the spawn flag. The host fuzzers
(`make fuzz-net`, `tools/fuzz/net`) run netk's own `dhcp.c`, `wpa.c`,
`eapol.c` and `wpa_keys.c` unchanged: `dhcp` answers its client through
the kernel's IPv4 and UDP code and gives the addresses it asks for to
the kernel's checks; `eapol` drives the whole handshake against an
access point the fuzzer steers, checking that keys are handed over only
for frames made with them; `netsvc` sends the kernel the address
requests a hostile netk could (`net_service_check_address`,
`src/net/service_check.c`).

## 13. The account service (`accountk`, Foundation 2 item 3)

The account store, password checks and the wait after wrong passwords
move out of the kernel into `accountk` (`user/programs/accountk/`), a
protected, critical service with `role = "accounts"`. The kernel keeps
credentials, private homes, permission checks and the one thing that
must stay a mechanism: changing a process's identity - which it does
only on an answer from `accountk` to a question the kernel itself asked.

**The line.**

| `accountk` | the kernel |
|---|---|
| the accounts file: reading it strictly, writing it whole | reading and replacing the file's bytes in the security store (as for any store file: `securityk` writes, the kernel if it is down) |
| PBKDF2 hashes, checking a password, the built-in root password and when it must be changed | asking, and waiting for the answer (a deadline of 10 s) |
| the wait after wrong passwords (S10: one record per name, never locked out) | - |
| creating and deleting accounts, setting and changing passwords, the rules for names and passwords | who may ask: root, or the account itself for its own password (as today) |
| the service accounts (below) | - |
| security log lines for logins and account changes | the log itself, stamped with who asked (uid, pid) |
| - | the **directory**: every account's name, uid, gid and flags, without hashes, as `accountk` last published it; names in `ls`, `id`, private homes, `chown`, `SYS_ACCOUNT_LIST` are read from it |
| - | credentials, the session's account, private homes, the permission checks |

**The channel.** `SYS_SECURITY` operations `ACCOUNT_SVC_*`
(`src/abi/accountservice.h`), only for the one process started with
`PROCESS_SPAWN_ACCOUNT_SERVICE` (process 1 gives it; the kernel itself,
for the rescue console). `-EPERM` for everyone else, root included.

| Operation | What the kernel does |
|---|---|
| `ACCOUNT_SVC_ATTACH` | makes the caller the account service; answers with the boot's facts it needs (test mode, `reset-root-password`, the store's state) |
| `ACCOUNT_SVC_WAIT` | the next request: a number, its kind, who asked (uid, pid), a name, up to two passwords (copied in, wiped from the kernel at once) |
| `ACCOUNT_SVC_ANSWER` | the result of request N, and for a password check the account's uid and gid; the kernel wakes the thread that asked. An answer to a request no one waits for is dropped |
| `ACCOUNT_SVC_PUBLISH` | replaces the directory, after checking it as from any program: valid names, no repeats, `root` with uid 0, service accounts 100-999, people 1000-65533, gid = uid |
| `ACCOUNT_SVC_STORE_READ` / `_REPLACE` | the accounts file's bytes (`-ESTALE`: none, but a damaged one kept aside), and a new whole file (through `securityk`, as today) |
| `ACCOUNT_SVC_STORE_SET_ASIDE` | G8: the damaged accounts file renamed to `accounts.damaged-N` in the store (N 1-16), never written over |
| `ACCOUNT_SVC_STORE_SETTLE` | K426: accountk's verdict on what `STORE_READ` gave, if that was `accounts.new` without `accounts` (a first save cut before its rename): whole (it parses and ends with `# end of the accounts`) it becomes `accounts`; short, it is kept aside as `accounts.damaged-N` and the accounts are DAMAGED: root locked until a recovery, which keeps the whole lines (K498, the owner's decision, 27 December 2026: fail closed; until then the store was read again as before that save - none, root with `toor`). 1 if it settled one, 0 if `accounts` itself was read |
| `ACCOUNT_SVC_STORE_READ_ASIDE` | K427: the newest damaged file kept aside (`accounts.damaged-N`, the highest N) back, at most `ACCOUNT_SVC_FILE_MAX` bytes: after a restart of accountk or of the computer, accountk keeps its whole lines (each checked as on a read; a name or number twice: neither) for the next `RECOVER`, and says how many it keeps and how many it can't. -ENOENT if none |
| `ACCOUNT_SVC_EVENT` | a line for the security log (login failed, account created ...), with the asking uid and pid of the request it is about |

Requests: `CHECK` (name, password -> yes with uid and gid, no, or wait),
`WAIT_MS` (how long a name must still wait), `CHANGE` (name, old, new),
`SET` (root, or the console's recovery), `CREATE`, `DELETE`, `RELOAD`
(the store came or went: a system disk was found or removed), `RECOVER`
(G8, below).

**FAIL CLOSED (G8, the owner's decision, 15 December 2026).** Until G8
an accounts file that could not be read or parsed left the accounts in
memory - at a start, root alone with `toor` - and the next change wrote
that over the file: whoever came next had root, and every account was
lost. Now a **damaged** file (it breaks a rule, is too big, is not a
file) is kept aside as `accounts.damaged-N` (`STORE_SET_ASIDE`) and
never written over; an **unreadable** one (the disk's error, after a few
tries 100-400 ms apart for errors that may pass) is not touched and is
read again at the next `RELOAD` and at a login try at most every 5 s. In
both, accountk holds root alone, LOCKED: no password opens it, `toor`
neither; nobody else can log in; every change is refused (`-EROFS`);
`reset-root-password` does nothing. The directory says it (root's
`ACCOUNT_ENTRY_STORE_DAMAGED` / `_UNREADABLE`), so `LOGIN_INFO` gives
`LOGIN_FLAG_ACCOUNTS_DAMAGED` / `_UNREADABLE` and the login screen shows
under the field "The accounts file is damaged: recover with the recovery
key (log in as root with it) or the rescue console"; the console says
the same before `login:`. A restart of accountk or of the computer
changes nothing: with the file aside and none in its place the kernel
answers `-ESTALE`, not "no file" (which still means a new system disk).
No system disk, or one that comes later, is not damage.

The way back is `RECOVER` (root's new password), which only the kernel
sends, once it knows who asks: the encrypted homes' **recovery key**
typed as root's password (at the login screen or the console: the
volume's own check, with its wait after wrong tries; it becomes root's
password, as when the key opens a locked volume), or the **rescue
console** of a computer *without* encrypted homes - root, an empty
password, then the new one twice: there whoever holds the computer
could take the disk out and delete the file anyway (README.md). With
encrypted homes the accounts are inside the volume, and only the key
gets root back. "Without encrypted homes" is decided fail closed
(K1186): a vault found now, or the system disk's note that homes moved
into one (`Kovalen/ENCRYPTED`, written when they moved) on a disk whose
vault is missing or can't be read, both count as encrypted homes - the
console then says the homes' disk is missing and refuses the reset, so
taking the vault's disk out does not open root. A damaged note is not
taken for "no note" either. If the encrypted homes are gone for good,
the note is deleted from another computer. The people whose lines in the damaged file were whole
come back with their own passwords (a name or number twice: neither);
after a restart that list is gone (the lines are still in the file
aside, which root can read). The new file is never written over the
damaged one: if that can't be moved aside, or the new file can't be
written, the recovery holds in memory only until the restart (root can
repair the disk) and says so. The
kernel functions keep their names (`account_check_password` ...), so
the console, the session's `SYS_LOGIN` and the shell's `su`, `sudo`,
`passwd` and `users` do not change: they now wait for `accountk`.

**The root dialog and a person's own password (TK5c).** Two more
`SYS_LOGIN` operations use the same checks. `LOGIN_ROOT_RUN` (9) is
the system's root dialog's (session/rootrun.c): only `/bin/portalk`
whose parent is the session's desktop, running as the logged-in person,
never an agent, and named by that desktop for this dialog with
`LOGIN_ROOT_DIALOG` (11) right after it started it (K488: a file
chooser's or a question's portalk is refused); root's password asked
for on the kernel's secure screen, never in the dialog (K1400; section
14 "Root's password"), and checked by `accountk` (its waits apply;
root's built-in password gives -ENOKEY before any screen); then one job
from a fixed list started as root (`settings --install-app`,
`--uninstall-app`, `--create-account`, `--delete-account`, each with
its own argument rules), its standard handles the caller's pipes. A
request that still carries a password is refused (-EPERM); a new
account's password comes from the secure screen through the kernel,
never from the caller (K1401). Every
refusal, wrong password and start is a "root dialog" event in the
security log.
`LOGIN_PASSWORD` (10) changes the caller's own password: the old one,
then the new one (the rule for new passwords, K1435: at least 8
characters, not a most common one; not the built-in one),
`account_change_password`'s checks and waits; agents can't.

**Identity.** The kernel gives an identity only for a `CHECK` it sent
itself, matched by number, and only the uid and gid the *directory* has
for that name: an `accountk` that answered "yes, uid 0" for `alice`
would be refused. What no kernel check can stop is a compromised
`accountk` saying yes to a wrong password - which is why it is
protected (no program, root's included, can end it, read or write its
memory) and checked by the boot policy as critical.

**Service accounts (debt K141).** `accountk` adds built-in accounts
that are not in the file and can't log in: no password, no home. The
first is `netk` (uid 100); `res/services/netk.conf` runs netk as it, so
a bug in its DHCP or EAPOL parsing no longer hands out root. Their
numbers are 100-999; the names are reserved for people.

**When `accountk` isn't running.** The directory stays as it was last
published (at boot, before the first: `root` and the service accounts); every check fails
with "the account service is not running" (`-EHOSTDOWN`). The login
screen says so. `initk` restarts it (3 times a minute); since it is
critical, if it keeps failing the rescue console opens.

**The rescue console** (owner's decision, December 2026, made stricter
with K142). If no account service is attached, the kernel starts
`/bin/accountk` itself for the console and checks root's password
through it. If that fails - `accountk` missing, broken, or not attached
within 5 s - the console stays locked, in every build: it says why on
the screen, in the log and in the security log, and tries again every
30 s. It never opens without a password: a missing or changed
`accountk` is exactly what someone who changed the stick would arrange.
The repair is writing the stick again. The same holds when a release
stick's list of hashes is missing, damaged or not the kernel's own: no
boot file can be trusted then, `accountk` with them
(`tests/boot-policy-test.sh` checks those three sticks stay locked;
`tests/recovery-test.sh`'s `dev-no-accountk` that a development stick
without `accountk` does too). Until December 2026 a development build
opened as root without a password here.

**As whom (K142).** `accountk` runs as the service account `accountk`
(uid 101), `securityk` as `securityk` (uid 102); neither needs anything
of root's. accountk reaches the store only through the kernel
(`ACCOUNT_SVC_STORE_*`). securityk writes the files of `Kovalen/System`,
which on the system disk belongs to `securityk`, mode 0700 (fat.c's
owners follow the place; the store guard takes a marked folder owned
by root or by `securityk`). Both are protected, so neither root nor
their own account can stop or signal them. The service accounts -
`netk` 100, `accountk` 101, `securityk` 102 - are fixed in
`abi/accountservice.h`: the kernel's directory has them from the first
moment of the boot (initk must find `securityk` before accountk has
published anything), and `PUBLISH` must carry exactly them, so accountk
can't add one, drop one or move one to another number.

What it does not change: accountk still decides whose password is
right, and securityk still writes the accounts file. A takeover of
either is still a way to root - through the channel the kernel checks
and logs, not through root's files and processes. What the move buys is
everything else: a bug in either can't read a private home, start a
program as root, or change a file outside the store.

**The waits survive a restart.** accountk hands its waits after wrong
passwords (the key, the entries, the buckets: about 10 KB) to the
kernel after every change, before it answers (`ACCOUNT_SVC_KEEP`), and
the next accountk of the same boot takes them back
(`ACCOUNT_SVC_RECALL`). The kernel holds the bytes unread. Crashing
accountk to clear a wait gains nothing; and no one, root included, can
stop or restart it (`service restart accountk` is refused). A new boot
starts without waits: restarting the machine takes longer than the
longest wait (30 s).

**Boot options that weaken security.** A release kernel ignores
`reset-root-password`, `test-keep-default-password`,
`execpolicy=off`, `service.securityk=off` (and the old names
`securityk=off`, `securityd=off`, which initk no longer takes since
K1432: still left out, so an old boot entry stays harmless), `iommu=off`, `iommu=lax` and `intremap=off`
(`boot_weakening_option`, the list `boot_policy_weakening`; said in the
log, once each): typed at the boot menu by whoever holds the laptop,
each would be root, a way around the execution control, or a protection
switched off, without any password. initk and the System Monitor are
shown the boot options without them (`boot_options_in_effect`), so on a
release stick initk never turns securityk off. A development kernel
takes them as before. The disk gates `nvme=rw`, `sata=rw` and `usbdisk=rw` are not
on the list.

**Starting order.** `accountk.conf` says `ready = "notify"`: accountk
tells `initk` once the directory is published. `netk.conf` has
`user = "netk"` and `needs`/`after` accountk, so it starts once its
account exists; `sessionk` starts after it (not `needs`: without
accountk the login screen still comes up and says the service is not
running). `initk` takes a `user` it doesn't find when it reads the
files as a warning when no account service is configured to publish
it, and checks again at the start.

**The hashes.** PBKDF2-HMAC-SHA256 with a 16-byte random salt and the
round count stored on each line. New hashes get `ACCOUNTK_ITERATIONS`,
200 000 since audit 16 (30 000 before): about 0.18 s per check on a
2.1 GHz x86-64 core, under 0.5 s on the Legion even at the slowest rate
its vault's 600 000 rounds showed. An older hash still opens its account
and is made again with today's rounds, a fresh salt and the same
password at the account's next right `CHECK`; if that can't be saved,
the old hash stays and the login goes on. Root set back to `toor` with
`SET` is stored as the built-in password (`default`), so it must be
changed again. A change the store refuses because the system disk went
away (`-ENODEV`) is refused, never kept in memory only; memory-only
accounts are for boots that never had a system disk.

**The rule for new passwords** (K1435, decided 31 December 2026): every
new password - `CHANGE`, `CREATE`, `SET` and `RECOVER` alike, in the
kernel (`account_new_password_acceptable`) and in accountk
(`accounts_new_password_acceptable`), one header for both
(src/lib/password_rule.h) - has at least `PASSWORD_MIN_CHARACTERS` (8)
characters (the app interface's `LOGIN_NEW_PASSWORD_MIN` is frozen at 4
by v1.lock, so the rule has its own number), counted as characters (UTF-8), not bytes, and is not one of
a short list of the most common passwords (password, 12345678,
123456789, qwertyuiop, 11111111, 00000000, iloveyou, kovalen1 and a few
more of that kind), compared with a-z case ignored; nor root's built-in
`toor`. A refusal is -EINVAL, and the shells' and Settings' messages
name the rule. Passwords already in the file stay valid until their next
change. The one exception: root given `toor` back with `SET` (a test, a
person) is stored as the built-in password and must be changed at the
next login.

**Tests.** `accountk --selftest`: the file parser against damaged files,
FAIL CLOSED (damaged, unreadable, an error that passes, kept aside or
not, a restart, the recovery and what it keeps),
PBKDF2 test vectors, the wait rules (S10, from `security_test.c`), the
built-in root password, names and passwords. The kernel tests run with
`accountk` started for the whole run, as the accounts are needed
throughout; `src/proc/accounts_test.c` checks the channel (only the
service may attach, answers to unknown requests dropped, a directory
that gives `alice` uid 0 refused, a request with no service is
`-EHOSTDOWN`, killing `accountk` mid-check fails that check and the next
one works once it is back); `src/proc/accounts_store_test.c` FAIL CLOSED
with the real accountk on a FAT32 RAM disk (a damaged file, an
unreadable one by fault injection, a restart, both recoveries, a power
cut after every write of an account change: never locked after it).
`servicetest` checks `-EPERM` for an ordinary program. A host fuzzer
runs `accountk`'s file parser, its salvage of whole lines, and checks
that every refused file fails closed.
`tests/recovery-test.sh` adds a stick without `/bin/accountk`: the
rescue console opens without a password and says why.

## 14. The secure screen (Boot hardening item 9)

**The problem.** The lock screen used to be drawn by the desktop: an
ordinary program, which any other program of the session talks to and
could imitate - a full-screen window that looks like the lock screen
gets the password typed into it. And a hung or replaced desktop decided
alone whether the screen was locked.

**The answer, as Windows has had it since NT: a key only the kernel
sees, and a screen only the kernel can call up.**

- **Ctrl+Alt+Del is the secure attention key.** `src/input/input.c`
  catches it like Ctrl+Alt+Backspace: it is never delivered to any
  program. It wakes the session's secure-screen thread
  (`src/session/secure.c`).
- **The secure screen** is `/bin/login --secure`, started by the kernel
  itself (not by `sessionk`, not by the desktop) as `nobody`. It is the
  only process that may open the display and the input with
  `DISPLAY_OPEN_SECURE` / `INPUT_OPEN_SECURE`: they don't fail with
  `-EBUSY` because the desktop has them - they go *on top*. While the
  secure screen has them, the desktop's frames are accepted and
  dropped (it keeps running, it just can't be seen) and it gets no input
  at all. When the secure screen ends, the desktop has them back and gets
  one `INPUT_EVENT_EXPOSE`: draw everything again.
- **Two reasons to show it** (`LOGIN_SECURE_INFO` tells it which):
  - *attention* - Ctrl+Alt+Del in a desktop session: **Lock**, **Sign
    out**, **Cancel** (Esc). It says it comes from Kovalen itself.
  - *locked* - the screen is locked: a curtain and "Press Ctrl+Alt+Del
    to unlock", then the person's name and the password field. The
    curtain (owner, 31 December 2026; `user/programs/login/face.c`) is the
    blurred desktop picture with the day of the week in big, widely
    spaced capitals (Inter Display Medium), the clock under it (Inter
    Display Light, hours and minutes only - no seconds, owner), the full
    date beneath, and the month's calendar beside it ("Mo Tu We"
    initials, today in an accent circle, weekends dimmer). It follows the
    locked person's week start, date order, 12- or 24-hour clock and high
    contrast: the desktop gives them to the kernel (`LOGIN_LOCK_LOOK`),
    which checks and keeps them for the secure screen (`LOGIN_SECURE_LOOK`)
    - the screen runs as nobody and can't read the person's settings, and
    it learns nothing else about them. A small screen leaves the calendar
    out first, then takes the smaller faces. The login screen's first
    stage shows the same face on the same blurred picture, in the
    system's defaults (Monday, day first, 24-hour). The curtain is drawn
    again only when a minute turns (the clock's box alone) or the day or
    the look changes. Only Ctrl+Alt+Del lifts the curtain (the kernel tells
    the secure screen with `INPUT_EVENT_ATTENTION`, which no other
    program can receive). So the habit is: **always Ctrl+Alt+Del before
    a password.** On a fake lock screen that key brings up the real one,
    and the fake never sees what is typed.
- **The lock is the kernel's.** `LOGIN_LOCK` (the session's desktop:
  Super+L, the power menu, the idle timer; or the secure screen's Lock)
  sets the session's `locked` state and starts the secure screen in
  *locked*. `LOGIN_UNLOCK` (the password) is answered **only to the
  secure screen**, about the person logged in, with the same wait after
  wrong passwords as everywhere (S10). A right one clears `locked`; the
  secure screen exits and the desktop is uncovered.
- **Fail closed.** While locked, nothing uncovers the desktop but a right
  password: if the secure screen crashes or is ended, the kernel starts
  it again. Ctrl+Alt+Backspace does nothing while the secure screen is
  up or the session is locked (it would take the input from the covered
  desktop, ending a locked person's session for anyone at the keyboard);
  the rescue console still takes everything. If the secure
  screen can't start or crashes 3 times within a minute while locked,
  the session is ended (as a logout: the programs are ended, nothing is
  shown) and the login screen comes - safe, and the owner is not locked
  out of the computer.
- **Root's password (audit 15 r3 F1, owner 31 December 2026, K1400).**
  The system's root dialog (portalk, section 9 of docs/TOOLKIT.md) never
  takes root's password: a full-screen program could draw a perfect copy
  of it. Its `LOGIN_ROOT_RUN` (with a `struct login_root_ask` and an
  empty password field) makes the request wait (-EINPROGRESS) and wakes
  this thread, which starts the secure screen in mode
  `LOGIN_SECURE_ROOT` (3) - the input held from that moment, as after
  Ctrl+Alt+Del. The screen reads the request with
  `LOGIN_SECURE_ROOT_INFO` (12): who asks, by the kernel's own name for
  the asking program's pid (a system program by its name, any other by
  its full path, an agent's program marked; the window title in brackets
  only if the kernel's rule for shown text passes), what for (the
  kernel's words for the request) and the person's look; and answers
  with `LOGIN_SECURE_ROOT_ANSWER` (13): root's password (checked by
  accountk with its waits; a wrong one is said there and the request
  goes on), or NULL for Cancel/Esc. A right password grants exactly one
  job: the request's SHA-256, the dialog, the desktop and the asking
  program must be the same when the dialog calls again (every 100 ms),
  and the job starts in the dialog's call as before. The request ends
  refused after 2 minutes (`LOGIN_ROOT_ASK_WAIT_MS`), when the asking
  program, the dialog or the desktop ends, on a lock, a logout or the
  rescue console; the thread then ends a screen still showing it. One
  request at a time (-EBUSY). session/rootprompt.c keeps it. After its
  fresh review (K1400 review): each secure screen is bound to the one
  request it was started for - INFO gives the request's number, ANSWER
  must pass it back, and a screen whose request ended never takes the
  next one (the thread ends it); the asking program's path goes through
  the shown-text rule (a byte it refuses is shown, and logged, as
  `\xNN`; one that doesn't fit is refused, -E2BIG); no request begins
  while the session is locked or the rescue console runs (-ECANCELED);
  a lock, the asker ending or the desktop changing drop even a grant
  not yet used; a job longer than `LOGIN_SECURE_ROOT_WHAT_ROWS` rows is
  refused (-E2BIG), and a card that still doesn't fit the screen offers
  Cancel only; no key or click counts until `LOGIN_ROOT_ARM_MS` (0.7 s)
  after the card shows, and a key held from before only once pressed
  anew. The prompt's test doors are not in a release kernel.
  **Ctrl+Alt+Del first** (owner, 31 December 2026: "Require Ctrl Alt
  Del"; review F1): root's password field stays locked, and says "Press
  Ctrl+Alt+Del to type root's password", until the person presses
  Ctrl+Alt+Del on that screen. The key is seen only by the kernel's
  keyboard path (input.c calls this thread's handler, which notes it on
  the request: `LOGIN_SECURE_ROOT_ATTENDED` in what INFO returns); no
  program receives it, so a program's copy of the prompt can never open
  its field. A press counts only `LOGIN_SECURE_ROOT_ARM_MS` (0.7 s)
  after the screen's first frame with the request is on the display
  (the display tells the prompt, `rootprompt_presented`; second review
  N2: a press on a program's copy while the real screen was still
  starting doesn't count) - a press from before it showed
  doesn't - and each request needs its own. A password sent before it
  is refused unchecked (-ENOTREADY: no wrong try counted against root);
  Cancel and Esc need no press. What Ctrl+Alt+Del does: on the root
  prompt it opens the field and nothing else; anywhere else (a
  program's copy of the prompt included) it brings up the real secure
  screen with Lock, Sign out and Cancel, over whatever was drawn - a
  waiting root request then comes after that screen closes. So the rule
  the person learns is: press Ctrl+Alt+Del before typing root's
  password; if the prompt goes away, it was not the real one.
  **A new account's password there too** (owner, 31 December 2026: "On
  the secure screen"; K1401): a create request (flag
  `LOGIN_SECURE_ROOT_NEW_ACCOUNT`) shows the new account's password,
  twice, above root's, behind the same press. The screen checks the
  rules first (at least `LOGIN_NEW_PASSWORD_MIN` characters, the same twice, a
  clear message, the second field emptied) and answers with a `struct
  login_root_new_password` in `LOGIN_SECURE_ROOT_ANSWER`; the kernel
  checks it again before root's password (-EINVAL ended and the same,
  -ERANGE fewer than 8 characters or a most common one (K1435), a
  control byte or root's built-in
  password - accountk's own rule, so the job never fails on it - neither
  counted against root), refuses a create
  answer without it and any other answer with it (-EINVAL), keeps it
  with the grant, wipes it on every end (a grant dropped by a lock
  included, at once), and gives it to `settings
  --create-account` as its standard input on a pipe the kernel makes and
  closes (session/rootrun.c `give_new_password`). The request must ask
  for the job's input to be inherited (`PIPE_SPAWN_INHERIT`, else
  -EINVAL): the dialog never holds a handle that could carry it, and
  neither it nor the asking program ever sees the password.
- **Who may do what.**

| | who |
|---|---|
| `DISPLAY_OPEN_SECURE`, `INPUT_OPEN_SECURE` | the secure screen the kernel started, only while it runs |
| `LOGIN_LOCK` | the session's desktop, the secure screen |
| `LOGIN_UNLOCK` | the secure screen only (it was the desktop) |
| `LOGIN_SECURE_INFO` | the secure screen only |
| `LOGIN_LOCK_LOOK` | the session's desktop only, never an agent: `struct login_lock_look` (version 1; flags 24-hour and high contrast; week start 1, 6 or 7; date order 0-2; reserved 0), anything else `-EINVAL`; forgotten at logout |
| `LOGIN_SECURE_LOOK` | the secure screen only: the look the desktop gave, or the defaults (24-hour, Monday, day first) |
| `LOGIN_SECURE_ROOT_INFO`, `LOGIN_SECURE_ROOT_ANSWER` | the secure screen only, and only for the one root request it was started for, by number (K1400); never an agent (also checked by the prompt's own gate) |
| `LOGIN_LOGOUT` | the person, root - and the secure screen's Sign out |
| `LOGIN_WAIT` | the login screen, the secure screen (no longer the desktop) |

- **The keys under a password (G8b).** While the secure screen has the
  keyboard or the session is locked, nobody changes what the keys do:
  SYS_INPUT_CONFIG's SET and SET_LAYOUT get `-EBUSY` (a layout switched
  under a password field would make the typed password another one).
  Whoever gets the input next starts clean: keys still held from the
  password field send no repeats or releases to the desktop, and an
  accent typed but not yet used is forgotten; the desktop's one EXPOSE
  means "draw everything again and forget what you believed about the
  keys" (abi/input.h).
- **The layout at the login screen (K770, owner, 25 December 2026).**
  With nobody logged in only root changes the keyboard and mouse - except
  SET_LAYOUT for the session's own login screen: the program sessionk
  started as the login screen (`session_is_login_screen`), running as
  `nobody`, in the foreground, until it has logged someone in. So the
  person can pick the layout their password is typed in (the login
  screen's Keyboard layout menu). Any other `nobody` program, the login
  screen once someone is logged in, and the pointer and key repeat
  (INPUT_CONFIG_SET) stay refused; the secure screen's and the lock's
  `-EBUSY` comes first, as before. When someone logs in at the login
  screen, the kernel puts the layout back as it was when the first login
  screen of that round started, and the desktop then sets the person's
  own. `INPUT_EXPLAIN_SET_LAYOUT` answers for this rule.
- **Ctrl+Alt+Backspace sticks (G8b).** Outside the secure screen, the
  emergency key takes the input from whoever grabbed it AND bars that
  program and its children from taking it again (`-EPERM` from
  SYS_INPUT_OPEN) until the person hands the foreground over: the shell
  taking it back when the program ends or starting another one, or a
  new session's desktop. A hung desktop whose grab was taken can't have
  one of its own apps take the keyboard in its place. Meanwhile the
  console's Ctrl+C interrupts whatever mode the barred program set, so
  the shell's third Ctrl+C can still end it. `INPUT_CONFIG_GET_OWNER`
  says who has the keyboard and who is barred (`inputtest state`, the
  shell's `input`).
- **Why a call was refused (K436).** SYS_INPUT_OPEN and SYS_INPUT_CONFIG's
  SET and SET_LAYOUT return only `-EPERM` or `-EBUSY`;
  `INPUT_CONFIG_EXPLAIN` answers which rule refused the calling program,
  as `firewall explain` does for the network: a stable number
  (`INPUT_REASON_*`: not the foreground, barred, not the secure screen,
  taken, secure screen or lock, nobody logged in, another account) and
  the same in words. The answer comes from the very checks the calls
  make. `keymap`, Settings > Keyboard, the desktop and `inputtest` print
  the kernel's words on a refusal (abi/input.h).
- **Ctrl+Alt+Pause** (G8b), like Ctrl+Alt+Del, is never delivered to any
  program, the secure screen included: it pauses every agent
  (docs/AGENTS.md section 5).
- **Where it doesn't apply.** At the login screen after the boot nobody
  is logged in and only the system's own programs run: Ctrl+Alt+Del does
  nothing there. At the text console and in the rescue console it does
  nothing either. Under VMware on a Windows computer, Windows keeps
  Ctrl+Alt+Del for itself: use VMware's Ctrl+Alt+Insert, which sends it
  to the virtual machine.

**Tests.** KTESTs (`src/session/secure_test.c`): Ctrl+Alt+Del reaches no
program, only the session's handler; the secure screen's input goes over
the desktop's grab, which gets nothing and then one EXPOSE;
Ctrl+Alt+Backspace takes nothing while it is up or the session is
locked; between two secure screens a locked session's input goes to
nobody; the rescue console takes everything; only the secure screen may
unlock or ask why it runs; a locked session whose secure screen crashes
at once gets a new one twice, then is ended - covered all the while.
`syscalltest` checks that an ordinary program can't open the screen or
the input with the secure flags, lock, unlock or ask; `agenttest` that
an agent can't read or answer a root request. Root's password
(`src/session/rootprompt_test.c`, K1400): the ask's checks, the
kernel's words for each job, a password in a request refused, one job
per right password for the same bytes, a wrong one keeps asking,
changed bytes, Cancel, -ENOKEY, the deadline, the asker or the dialog
ending, -EBUSY, and only the secure screen reading or answering; after
the review also who asks (another account's or an ended program
refused, an agent's marked, a path with a new line or a right-to-left
mark escaped), no request while locked, grants dropped by a lock, the
asker or the desktop, a lock while shown, a job too long to show, and a
screen answering only its own request (never one begun after its own,
never an agent's program posing as it);
`desktop_rootdialog_test.c` drives it on a real desktop (the secure
screen is the cover, Esc, a wrong and the right password, the asker
killed).
`tests/secure-screen-test.sh` (`make test-secure-screen`, part of `make
test`) drives a real boot: log in, Ctrl+Alt+Del → Cancel, Ctrl+Alt+Del →
Lock, Ctrl+Alt+Backspace (nothing), typing on the curtain (nothing),
Ctrl+Alt+Del, a wrong and the right password, Ctrl+Alt+Del → Sign out;
it saves the screens in `build/secure-screen-test/`.

**Where the code is.** `src/session/secure.c` (the lock, the thread),
`src/input/input.c` (the key, the secure grab, the hold),
`src/proc/syscall_display.c` (the cover, the hold),
`user/programs/login/secure.c` (the secure screen), `user/wm/wm.c`
(`wm_set_secure`), `user/programs/desktop/lock.c` (the desktop only asks
to lock, and redraws on EXPOSE).

## 15. The disk service (`diskk`, Foundation 2 item 4)

Which volumes are mounted, and where, moves out of the kernel into
`diskk` (`user/programs/diskk/`), a service with `role = "disks"`, run
as the service account `diskk` (uid 103). It also brings what the owner
asked for with it: **rules per volume**, kept by root - always mount
this stick at `/backup`, mount that one read-only, never mount another
by itself.

**The line.**

| `diskk` | the kernel |
|---|---|
| which volume to mount, when, and where: its rule's folder, or the next `/diskN` | the file systems, mounting and unmounting, the folders it makes for them |
| the rules: reading them strictly, and what a volume without one gets | reading root's rules file's bytes for it (`DISK_SVC_RULES`) |
| skipping volumes that were ejected | the ejected mark itself: set by an eject, kept until the stick is plugged in again or mounted by a person - a mount `diskk` asks for is refused while it's set |
| | **the system disk**: at boot the kernel itself mounts a writable FAT32 volume on the disk Kovalen proved it started from at `/disk` (below) and puts the security store, `/home` and `/config` on it, before process 1 starts |
| | eject, "in use" (`-EBUSY` while files are open), the volume list, mounts by hand (the Files app, the shell's `mount`) |
| | unplugging: everything on the stick is unmounted at once - except a stick in use that only dropped off the bus (a controller reset): it waits up to 30 s to come back and, checked to be the same stick, carries on as it was (K710, drivers/usb/msc.c) |

The system disk stays the kernel's on purpose: the accounts, the
security store and `/home` must never depend on a service's choice. A
bug in `diskk`, or a rule, can't make an attacker's stick the system
disk, can't mount anything over `/bin`, `/home` or `/config`, and can't
mount a volume someone ejected. As before, the system disk can still
come later in a boot that found none (a writable FAT32 volume the rule
below allows, mounted at a `/diskN` folder, only between sessions): what
changes is that the volume is mounted by `diskk`, and the choice of it
as the system disk is still the kernel's (`homes.c`).

**Which disk may be the system disk (K1410).** Never the first one
found: a stick that enumerates before the boot stick, or one an
attacker plugs in, would otherwise get `/disk` and the system's files
(with `usbdisk=rw` it would receive them). The bootloader says what
Kovalen started from (`block/bootdisk.h`, `bootdisk_origin`), and
`storage_system_disk_allowed` (`fs/storage.c`, "THE SYSTEM DISK")
decides from that alone:

| Started from | May hold the system disk |
|---|---|
| a disk, known by its MBR id or GPT disk GUID | only that disk (the one `bootdisk.c` marks), and only while no other disk carries the same id (two sticks from one ISO: neither) |
| a CD or DVD (or an ISO a VM gives as one: the tests) | only a disk inside the computer - SATA, NVMe (RAM disks, which only tests make) - never a USB disk or a stacked device |
| the network, or not said | none: `[FAILED] System disk: ... nothing is mounted at /disk and the accounts stay in memory` |

Three more guards (the K1410 review):

- *Twins, for the whole boot.* A real disk is checked for the boot id
  before it goes on the device list (`bootdisk_premark`), so it is never
  seen registered but unchecked. Once two present disks carry the id in
  one boot, no disk is the system disk for the rest of that boot, even
  after one is pulled (`[FAILED] usbN: a second disk carries the id ...
  Remove the other Kovalen stick and restart`); homes already on the boot
  stick leave it at the next point nobody is logged in, and account
  changes are refused as unsaved.
- *The pin.* The first volume taken for the system disk in a boot is
  remembered by the disk's size and model, the volume's place and size and
  its FAT32 serial number; from then on only a match is the system disk.
  The real stick pulled and put back is taken again; another stick with
  the same id put in its place is not (nor a SATA disk plugged in later
  after a CD/DVD boot). A clone made from the real stick matches.
- *Late boot sticks.* A USB stick can come after the boot's mounting step
  (on the Legion about 2 s after it). Its automatic mount (`diskk`'s, or
  the fallback's) takes `/disk` when `/disk` is free and the volume is a
  writable FAT32 one the rule allows; the homes then move onto it between
  sessions. Only FAT32 can be at `/disk`.

Every other volume is mounted at `/disk1`, `/disk2`, ... however early it
turns up: `/disk` is never "the next free name". A writable FAT32 volume
the rule refuses is logged (`usb1p1: a writable FAT32 volume, but never
the system disk: it is not on the disk Kovalen started from`); a mount
at `/disk` by hand of such a volume is refused (`-EPERM`), and the homes
never choose it at a `/diskN` folder either; only the system disk's
`Kovalen/ENCRYPTED` note counts for `vault_known`. The encrypted homes'
volume is found by its own header, not by this rule (K1411).

What doesn't move: the file systems themselves. A stick's FAT32, NTFS
or exFAT is still read by kernel code, as today. `diskk` makes the
*choices* replaceable and testable; it doesn't take the parsing of a
hostile stick out of the kernel (that would be the file systems as
services - not planned).

**Before and after `diskk`.** The kernel mounts only the system disk at
boot; `diskk` mounts the rest a moment later, once `initk` started it,
and every stick plugged in after that. Without a disk service - a boot
with `initk=off`, and the kernel's test boots, where process 1 doesn't
run - the kernel mounts every volume at boot and on plug-in as it does
today (`storage_automount`, now only this fallback). While `diskk` is
stopped or restarting, plugged sticks wait unmounted; mounting by hand
still works. A restarted `diskk` attaches, hears about every volume and
mounts the ones that wait. A change: `/disk` is now always the system
disk. Before, it was the first volume found, so a computer whose
Windows NTFS disk was found first had it at `/disk` and its own disk at
`/disk1`. Since K1410 `/disk` stays empty when there is no system disk
(before, `diskk`'s first volume took the free name - a second stick's
FAT32 among them).

**The channel.** `SYS_VOLUME`'s `DISK_SVC_*` operations
(`src/abi/diskservice.h`), only for the process started with
`PROCESS_SPAWN_DISK_SERVICE` (only process 1 may give it, only to
`/bin/diskk`, one attached at a time; `-EPERM` for everyone else, root
too):

| Operation | What the kernel does |
|---|---|
| `DISK_SVC_ATTACH` | makes the caller the disk service (`-EBUSY` while another one is attached) |
| `DISK_SVC_WAIT` | 1 as soon as a volume appeared, changed or went since the service last asked, 0 if nothing did within the timeout. There is no queue to overflow: `diskk` then reads the whole list (`VOLUME_LIST`, which gives every volume's kind, label, serial number, read-only and ejected marks, where it is mounted, and its *plug* - a number new at every plug-in, so a stick pulled and put back is a new volume) and looks once at every plug it hasn't seen |
| `DISK_SVC_MOUNT` | mounts a volume (by device name and plug) at the next free `/diskN` or at the folder `diskk` names, read-only if asked. Refused: a plug that is not the device's now (`-ESTALE`: the stick was swapped), a volume already mounted (`-EBUSY`), ejected (`-EACCES`), or being changed by the Disks app; a folder that is not one new name directly under `/` (letters, digits, `-`, `_`; at most 32), that already exists (`-EEXIST`), that is `/disk` or `/diskN`, or that is one of the system's (`/bin`, `/boot`, `/config`, `/dev`, `/home`, `/res`, `/tmp`, ..., in any case; `-EINVAL`). `diskk` then mounts it at the next `/diskN` instead and logs why. The kernel makes the folder as root and removes it when the volume is unmounted. Read-only is a mark on the device: it holds for mounts by hand too, until the stick is plugged in again |
| `DISK_SVC_RULES` | the bytes of root's `/home/root/Settings/disks.conf` (at most 8 KiB; `-ENOENT` if there is none). `diskk` can't read root's home itself, and shouldn't be able to |
| `DISK_SVC_IDENTITY` | the identity of a volume's disk (K1436), for the device name and plug `diskk` saw (`-ESTALE` otherwise): the USB vendor and product ids and the disk's USB serial number exactly as sent; none (flags 0 or no serial) for a disk that isn't on USB or has no serial number |

A volume mounted by a person after it was ejected goes back to the
folder it last had, if that is free (the kernel remembers it for the
device until the stick is unplugged), so a stick with a rule keeps its
place.

**The rules.** `/res/defaults/disks.conf` (what Kovalen comes with,
explained) and root's own `disks.conf`, in the settings format;
`config set disks ...` as root changes it. One section per volume, by
its serial number as Windows shows it (`vol` in a Command Prompt; the
Files app's Properties window and the shell's `disks` list show it too):

```
[all]
mount = "auto"              # auto: volumes without a rule are mounted; never: they wait for a person

[volume-1A2B-3C4D]
name = "backup stick"       # for people; diskk only logs it
place = "/backup"           # where; "" = the next /diskN
access = "read-only"        # or "normal"
mount = "auto"              # or "never"
```

A volume's rule by its serial alone only chooses a place or takes rights away (audit 16): it
mounts nothing `[all]` says waits (`mount = "never"`), and a volume
`[all]` makes read-only stays read-only whatever its rule says. What a
rule leaves out is `mount = "auto"`, `access = "normal"`, `place = ""`,
each then narrowed by `[all]`. A rule in root's file replaces the same
volume's rule in the defaults.

**Rules bound to a disk (K1436, owner's decision).** A rule may also name
its USB disk's whole identity: `usb_vendor` and `usb_product` (four hex
digits each) and `usb_serial`, all three or the section is left out.
`diskk` asks the kernel for a volume's identity (`DISK_SVC_IDENTITY`: the
USB ids and the iSerialNumber string's code units exactly as the device
sent them, for the device name and plug `VOLUME_LIST` gave; `-ESTALE`
when the stick changed) and logs it for every USB volume it looks at, in
the rule's words (`usb0p1: its disk, for a rule: usb_vendor = "0781",
usb_product = "5567", usb_serial = "..."`), to copy into `disks.conf`. The
serial's text is its characters when each is printable ASCII other than
`"` and `\` (and it doesn't itself start `hex:`), otherwise `hex:` and
the bytes in lower-case hex, so no two serials share a text. A bound rule is its disk's alone: on its
disk it decides alone (it may mount a volume `[all]` leaves waiting, or
make one writable that `[all]` makes read-only - the person named the
very disk), but only by saying so: what it leaves out, `access` or
`mount`, is `[all]`'s, so a rule written only to choose a `place` widens
nothing (review of K1430, L2; `diskk --selftest`); on any other disk - one that copied the volume's serial, or
one without a USB serial - it is not applied, the log says so, and the
volume is one without a rule. The old form (the 32-bit serial only) is
read as before. The kernel's own gates (`usbdisk=rw`, a write-protected
stick) hold whatever a rule says. A device built to copy another's ids
and serial still passes: the identity is a much stronger name than a
volume serial anyone can write into a boot sector, not proof.

A rule only applies when a volume appears (at boot or plugged in): a
mounted volume isn't moved. `diskk` reads the rules again for every
volume that appears, so a change counts from the next stick. A rule
with a mistake (an unknown key or value, a folder the kernel would
refuse) is logged and left out - that volume is treated like one
without a rule - never half applied. A mount refused for a passing
reason (no memory now, the device busy for a moment, an interrupted
call) is tried again every second, at most 5 times in all, then left
for a person with a line in the log; a lasting refusal is not tried
again until the next plug-in. `VOLUME_LIST` fills at most
`VOLUME_LIST_MAX` (512) entries a call and always returns the whole
count; `diskk` sizes its list from that count (K1434; it was 32), and
past 512 it says so in its log and the others are mounted by hand (the
kernel's mount table holds 32 mounts anyway). A serial number is not
proof of which stick it is (two copies of one image share it), so a
rule by the serial alone can choose a place or take rights away
(read-only, never), but never give any.

**As whom.** `diskk` runs as `diskk` (uid 103): the channel comes from
the spawn flag, the rules from `DISK_SVC_RULES`, so it needs nothing of
root's. A crash in it mounts nothing wrong; it is restarted always, at
most 5 times a minute, and it is not critical.

**Tests.** `diskk --selftest` (the rules parser: every key, wrong
values, duplicates, unknown keys, long lines; and the decisions: rule,
no rule, `[all] mount = "never"`, ejected, already mounted, read-only).
KTESTs with `diskk` running (`KTEST_WITH_DISKK`, as for netk): only the
disk service may attach (a hand-started one `-EPERM`, a second `-EBUSY`);
every folder the kernel must refuse; an ejected volume is refused;
read-only holds for a later mount by hand; a RAM disk "plugged in"
reaches `diskk` and is mounted by its rule; `diskk` killed: mounted
volumes stay, a new stick waits, the restarted `diskk` mounts it;
a rule bound to a disk's identity mounts that disk past `[all]`'s never
and read-only while two sticks with the same volume serial (another USB
serial, none) wait (`diskk_admits_only_the_disk_a_rule_names_by_identity`);
70 volumes, past the old caps of 32 listed and 64 walked, and the last
is mounted by its rule (`diskk_looks_at_volumes_past_the_old_list_caps`).
`servicetest`: an ordinary program gets `-EPERM` from every
`DISK_SVC_*` operation and from the spawn flag.
`tests/hw-fault-test.sh` still pulls a stick mounted by `diskk`.

## 16. The security service's logs (G8)

`securityk` appends to more than one log now; the kernel hands it each
batch with the file's name (`security_logs_pending`, `src/security/
events.c`), and the kernel's own writer does the same while it is down:

| File in `Kovalen/System` | What | Rotated |
|---|---|---|
| `security.log` | the security events (logins, refusals, policy, agents' changes) | at 256 KiB, 4 old copies |
| `reports.log` | `SECURITY_REPORT`s from programs, kept apart (a budget per account) | the same, on its own |
| `agent-UID-NAME.log` | one agent's action records (docs/AGENTS.md section 3) | the same, on its own |

Old copies are `NAME.old` (the newest, as before G8), `NAME.old.2`,
`.old.3`, `.old.4`: each step one rename, so a power cut loses no line.
One log's flood can't rotate another away.

