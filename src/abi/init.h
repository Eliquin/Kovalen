/*
 * abi/init.h - the "init" port: how programs talk to initk, process 1
 * (docs/SERVICES.md section 6). Shared by initk, the `service` command,
 * the desktop's power menu, the Task Manager and the System Monitor.
 *
 * A request is one struct init_request message to the port named "init"
 * (only process 1 may publish it: SYS_PORT_PUBLISH refuses everyone else,
 * so whoever answers there IS process 1). A request that wants an answer
 * attaches a port of the asker's (RIGHT_SEND|RIGHT_TRANSFER) to the
 * message; the answer, one struct init_reply, comes back on it. initk
 * learns who asks from the kernel (SYS_PORT_RECEIVE_WHO: the sender's
 * pid, and its account and agent as the kernel stamped them when it
 * sent), never from the message, and checks that asker's account and
 * foreground state itself. Any message size is read (up to
 * PORT_MESSAGE_MAX); one that is not a struct init_request is -EINVAL.
 * An AGENT's program (sender_agent not 0) may only LIST and STATUS:
 * everything else is -EACCES, logged with the rule (audit 16), whoever
 * the agent works for.
 *
 * OPERATIONS
 *   INIT_MSG_READY      "I am ready": from any process of a starting
 *                       `ready = notify` service's group. No answer
 *                       needed (one is sent if a port is attached).
 *   INIT_MSG_ALIVE      "I am still alive": from any process of a ready
 *                       service's group (audit 16). A service with
 *                       `watchdog = N` in its file must send it at least
 *                       every N s once ready, or initk ends it (SIGTERM,
 *                       then SIGKILL) and its restart policy decides, as
 *                       after a crash. Harmless for one without. No
 *                       answer needed.
 *   INIT_MSG_LIST       anyone: the services from index `arg` on, as many
 *                       as fit (reply.count of reply.total).
 *   INIT_MSG_STATUS     anyone: service `name` in detail (state, pid,
 *                       restarts, why, last exit, the account it runs as).
 *   INIT_MSG_START      root: start `name` (a failed one starts afresh).
 *   INIT_MSG_STOP       root: stop `name`; it stays stopped.
 *   INIT_MSG_RESTART    root: stop `name` and start it again.
 *   INIT_MSG_POWER      root, or the program in the foreground (the person
 *                       at the machine): `arg` = POWER_OFF or
 *                       POWER_RESTART. initk answers 0 at once, then stops
 *                       every service in order and switches off (all the
 *                       same after 60 s). -EBUSY: a shutdown is already
 *                       on its way. The kernel alone (sender 0: its power
 *                       policy, its console) may add INIT_POWER_URGENT to
 *                       `arg` (the battery empty, heat): the services then
 *                       get INIT_URGENT_LIMIT_MS in all - also a shutdown
 *                       already on its way, which still answers -EBUSY.
 *                       From anyone else the flag is -EINVAL.
 *   INIT_MSG_LOG        root: service `name`'s last lines (K148), one per
 *                       answer, in `log`: what initk logged about it (its
 *                       state changes, what it printed) and the lines its
 *                       processes wrote with SYS_LOG (abi/log.h). initk
 *                       keeps the last INIT_LOG_KEPT of each service,
 *                       numbered from 0 at boot. `arg` = the number
 *                       wanted; an older one that is gone gives the
 *                       oldest kept. count 1 = log holds it (log.number
 *                       says which), count 0 = there is none so far;
 *                       total = how many the service has had. Ask for 0,
 *                       then log.number + 1, until count is 0.
 *   INIT_MSG_ENABLE     root: service `name` starts at boot again (K148):
 *   INIT_MSG_DISABLE    root: service `name` is not started at boot any
 *                       more. Both change root's list of services turned
 *                       off at boot (/home/root/Settings/services.conf,
 *                       docs/SERVICES.md section 4), from the next boot
 *                       on: nothing starts or stops now. A service the
 *                       system needs (INIT_BOOT_REQUIRED: critical,
 *                       protected, the account or the session service,
 *                       or one they need) can't be turned off: -EPERM.
 *                       An error writing the list is returned as it is
 *                       (-EROFS, -EIO, -ENOSPC...); -EBUSY if another
 *                       program held the list's lock for more than
 *                       0.2 s (initk does not wait longer: try again).
 *                       Whether the change will last: STATUS's
 *                       boot_list. With encrypted homes, root's list is
 *                       read when they open (a boot's first login): then
 *                       initk reads it again and stops what it turns off.
 *
 * reply.result is 0 or a negative error: -EPERM (not allowed), -EACCES (an
 * agent's program, see above), -ENOENT (no
 * such service), -EINVAL (a bad request), -EBUSY (shutting down already),
 * -EALREADY (START of a starting or running service, STOP of a stopped
 * or failed one: nothing changed).
 */
#ifndef ABI_INIT_H
#define ABI_INIT_H

#include <stdint.h>

#define INIT_PORT_NAME          "init"

#define INIT_MSG_READY          1u
#define INIT_MSG_LIST           2u
#define INIT_MSG_STATUS         3u
#define INIT_MSG_START          4u
#define INIT_MSG_STOP           5u
#define INIT_MSG_RESTART        6u
#define INIT_MSG_POWER          7u
#define INIT_MSG_LOG            8u
#define INIT_MSG_ENABLE         9u
#define INIT_MSG_DISABLE        10u
#define INIT_MSG_ALIVE          11u

/* INIT_MSG_POWER's `arg`: or-ed onto POWER_OFF / POWER_RESTART by the
 * kernel for a shutdown that can't wait (shell/power.h, audit 13). */
#define INIT_POWER_URGENT       (1u << 8)
#define INIT_URGENT_LIMIT_MS    5000    /* the services' time, in all      */

#define INIT_SERVICE_NAME_SIZE  32      /* 31 characters and the '\0'          */

struct init_request {
    uint32_t op;                        /* INIT_MSG_*                         */
    uint32_t arg;                       /* LIST: first index; POWER: POWER_*;
                                           LOG: the line's number             */
    char     name[INIT_SERVICE_NAME_SIZE];
};
_Static_assert(sizeof(struct init_request) == 40, "struct init_request is ABI");

/* A service's state (initk's states, docs/SERVICES.md section 5). */
#define INIT_STATE_STOPPED      0u
#define INIT_STATE_STARTING     1u
#define INIT_STATE_READY        2u
#define INIT_STATE_STOPPING     3u
#define INIT_STATE_WAITING      4u      /* waiting to restart                 */
#define INIT_STATE_FAILED       5u

/* init_service_brief.flags and init_service_status.flags. */
#define INIT_SERVICE_CRITICAL   (1u << 0)
#define INIT_SERVICE_PROTECTED  (1u << 1)
#define INIT_SERVICE_SESSION    (1u << 2)   /* role = "session"               */
#define INIT_SERVICE_LEFT_OUT   (1u << 3)   /* not part of this boot (why says why) */
#define INIT_SERVICE_WANTED     (1u << 4)   /* should be running              */
#define INIT_SERVICE_EXITED     (1u << 5)   /* last_exit is valid             */
#define INIT_SERVICE_NET        (1u << 6)   /* role = "net"                   */
#define INIT_SERVICE_ACCOUNTS   (1u << 7)   /* role = "accounts"              */

/* init_service_brief.boot and init_service_status.boot (K148): whether it
 * starts at the next boot. (0 from an initk before K148: "enabled".) */
#define INIT_BOOT_ENABLED       0u      /* it starts at boot                  */
#define INIT_BOOT_DISABLED      1u      /* root turned it off at boot         */
#define INIT_BOOT_REQUIRED      2u      /* the system needs it: can't be off  */

/* init_service_status.boot_list (K148): where root's list of services
 * turned off at boot is kept now, so whether a change to it will last. */
#define INIT_BOOT_LIST_DISK      0u     /* on a disk: from the next boot on   */
#define INIT_BOOT_LIST_ENCRYPTED 1u     /* in the encrypted homes: from the
                                         * next boot's first login on (they
                                         * open then; until then it starts) */
#define INIT_BOOT_LIST_MEMORY    2u     /* homes in memory: forgotten at
                                         * shutdown - this boot only        */
#define INIT_BOOT_LIST_LOCKED    3u     /* root's home is not open yet (the
                                         * encrypted homes are locked): a
                                         * change now is lost when it opens */

/* One line of a LIST answer. */
struct init_service_brief {
    char     name[INIT_SERVICE_NAME_SIZE];
    uint8_t  state;                     /* INIT_STATE_*                       */
    uint8_t  flags;                     /* INIT_SERVICE_*                     */
    uint8_t  boot;                      /* INIT_BOOT_*                        */
    uint8_t  reserved;
    uint32_t restarts;
};
_Static_assert(sizeof(struct init_service_brief) == 40, "struct init_service_brief is ABI");

/* A STATUS answer. */
struct init_service_status {
    char     name[INIT_SERVICE_NAME_SIZE];
    char     description[64];           /* cut to fit                         */
    char     why[64];                   /* why it is in this state, cut       */
    int64_t  pid;                       /* its first process; 0 none          */
    uint64_t since_ms;                  /* uptime when it entered the state   */
    uint32_t restarts;
    int32_t  last_exit;                 /* INIT_SERVICE_EXITED: as SYS_WAIT gives it */
    uint8_t  state;
    uint8_t  flags;
    uint8_t  boot;                      /* INIT_BOOT_*                        */
    uint8_t  boot_list;                 /* INIT_BOOT_LIST_*                   */
    uint32_t reserved2;
    char     user[INIT_SERVICE_NAME_SIZE];  /* the account it runs as ("netk") */
};
_Static_assert(sizeof(struct init_service_status) == 224, "struct init_service_status is ABI");

#define INIT_LIST_PAGE          6       /* briefs in one LIST answer          */

/* One line of a LOG answer. */
#define INIT_LOG_KEPT           16      /* lines kept per service             */
#define INIT_LOG_TEXT_SIZE      224
#define INIT_LOG_FROM_INITK     0u      /* initk's line about the service      */
#define INIT_LOG_FROM_SERVICE   1u      /* one of its processes wrote it (SYS_LOG) */
struct init_log_line {
    uint64_t time_ms;                   /* uptime when it was logged          */
    uint32_t number;                    /* the service's lines, from 0        */
    uint8_t  level;                     /* INIT_LOG_* (abi/process.h)         */
    uint8_t  from;                      /* INIT_LOG_FROM_*                    */
    uint16_t reserved;
    char     text[INIT_LOG_TEXT_SIZE];  /* '\0'-terminated, cut to fit        */
};
_Static_assert(sizeof(struct init_log_line) == 240, "struct init_log_line is ABI");

struct init_reply {
    int32_t  result;                    /* 0 or a negative error              */
    uint32_t op;                        /* the request's                      */
    uint32_t count;                     /* LIST: briefs in this answer; LOG: 0/1 */
    uint32_t total;                     /* LIST: services in all; LOG: lines in all */
    union {
        struct init_service_brief  list[INIT_LIST_PAGE];
        struct init_service_status status;
        struct init_log_line       log;
    };
};
_Static_assert(sizeof(struct init_reply) <= 256, "an init_reply fits one port message");

#endif
