/*
 * abi/security.h - SYS_SECURITY (73): execution control, the security
 * event log and the protected security service. Shared by the kernel
 * (src/security/) and programs (the `security` tool, the `securityk`
 * service, the Settings app).
 *
 *     int64_t SYS_SECURITY(uint32_t op, uint64_t a, uint64_t b, uint64_t c)
 *
 * EXECUTION CONTROL (S3)
 * A program may only be started from a TRUSTED PLACE:
 *   - /bin, the read-only boot image - always;
 *   - a place root has allowed (SECURITY_ALLOW). An allowed place is a
 *     folder (or a file) AND the disk it was on when root allowed it, so
 *     another disk mounted at the same path later is not trusted.
 * Anything else - /tmp, a home folder, a USB stick, another disk - is
 * refused at exec time by the kernel with -EUNTRUSTED. A removable disk
 * (USB) can only be allowed with SECURITY_ALLOW_REMOVABLE: it is noexec
 * unless root says, in so many words, that this stick is trusted.
 *
 * THE OPERATIONS
 *   SECURITY_STATUS      (struct security_status *out)          anyone
 *   SECURITY_PLACES      (struct security_place *out, size_t max) anyone
 *                        -> how many places there are (all of them,
 *                        even when more than max)
 *   SECURITY_ALLOW       (const char *path, uint32_t flags)     root
 *   SECURITY_DISALLOW    (const char *path)                     root
 *   SECURITY_CHECK_EXEC  (const char *path)                     anyone
 *                        -> 0 if a program there may run, -EUNTRUSTED
 *                        if not (or the error finding it); for
 *                        programs that want to explain before trying.
 *                        -EAGAIN: asked too often (G8: 32 at once, then
 *                        10 a second per account; root unlimited)
 *   SECURITY_EVENTS      (struct security_event *out, size_t max,
 *                         uint64_t after_seq)                   root
 *                        -> events with seq > after_seq still in the
 *                        kernel's memory, oldest first
 *   SECURITY_REPORT      (const char *text)                     anyone
 *                        append one line to the REPORTS log. The kernel
 *                        records WHO wrote it (account, program, pid,
 *                        agent), so nobody can pass for the kernel.
 *                        Reports are kept apart from the real events
 *                        (their own ring in memory and their own file,
 *                        reports.log; SECURITY_EVENTS still shows them,
 *                        in seq order, kind SECURITY_EVENT_REPORTED), so
 *                        a program filing reports can't push real events
 *                        out of memory or rotate security.log away. A
 *                        budget per account (G8): SECURITY_REPORT_BURST
 *                        at once, then one per SECURITY_REPORT_REFILL_MS;
 *                        and SECURITY_REPORTS_PER_SECOND over all
 *                        accounts. Over either: -EAGAIN, counted, and
 *                        the account's next report says how many
 *
 * INSTALLED APPS (src/security/apps.h: the list, the hash rule, what a
 * power cut leaves; the installer is `install`, user/programs/kondensar)
 *   SECURITY_APP_BEGIN   (const char *name, char *staging_out)  root
 *                        -> 0 and a new hidden folder (FILE_PATH_MAX) in
 *                        /InstalledApps to unpack the app into; -ENODEV:
 *                        no persistent partition (files not kept on the
 *                        stick), -EEXIST: the name of a /bin program
 *                        or one kosh keeps (security/shell_names.h)
 *   SECURITY_APP_COMMIT  (const char *name, const char *staging,
 *                         const char *program)                  root
 *                        -> 0: the folder is the app NAME now (made
 *                        root's and read-only, every file hashed into the
 *                        list, renamed into place in one step); else it
 *                        is gone (-EINVAL: a link or a bad name in it,
 *                        -ENOENT: no such program, -ENOSPC: APPS_MAX)
 *   SECURITY_APP_ABORT   (const char *staging)                  root
 *   SECURITY_APP_REMOVE  (const char *name)                     root
 *                        the app and its list entry go (not its data)
 *   SECURITY_APP_LIST    (struct security_app *out, size_t max) anyone
 *                        -> how many apps are installed; -ENODEV: no
 *                        persistent partition
 *   SECURITY_APP_CHECK   (const char *name, char *out, size_t size) anyone
 *                        -> how many differences there are between the
 *                        app's folder now and its manifest as installed
 *                        (0: exactly as installed: it runs), each a line
 *                        "KIND<TAB>PATH\n" in `out` (whole lines that
 *                        fit, NUL-terminated; at most
 *                        SECURITY_APP_CHECK_MAX bytes are written).
 *                        PATH is inside the app's folder ("." the folder
 *                        itself). KIND: changed, missing, added; link (a
 *                        link or special file), owner (not root's and
 *                        read-only), hardlink (a file with another name),
 *                        deep (folders too deep), badname (a name that
 *                        can't be in an app, in folder PATH), unreadable;
 *                        unknown (it differs, but the record of what was
 *                        installed is missing or old: which file can't
 *                        be told). -ENOENT: no such app; -ENODEV: no
 *                        persistent partition; -EFBIG: more than an app
 *                        may hold (security/apps.c, THE RECORD);
 *                        -EAGAIN: asked too often (G8: 4 at once, then
 *                        one per 2 s per account; root unlimited)
 *   SECURITY_SERVICE_WAIT (struct security_request *out,
 *                          uint64_t timeout_ms)   the protected service only
 *                        -> 1 with a request in *out, 0 = timed out
 *   SECURITY_SERVICE_DONE (uint64_t request_id, int64_t result)  the service only
 *                        result: 0 or -1..-4095 (an error number); anything
 *                        else -EINVAL (K889)
 *
 * THE RANDOM GENERATOR (lib/random.h; what it is built on: HWINFO_RANDOM)
 *   SECURITY_RANDOM_FOLD ()            root, or the person at the computer
 *                        -> 0: the generator's pool - with every keyboard
 *                        and mouse event mixed in so far - is folded into
 *                        a new key NOW (a reseed), so what the person just
 *                        typed and moved is in the next key made, not the
 *                        one after the next periodic reseed (Settings >
 *                        Security, "Add my randomness"). Harmless (more
 *                        mixing never weakens it) but limited: once per
 *                        RANDOM_FOLD_MIN_MS (1 s) over the whole system,
 *                        else -EAGAIN and nothing is done - a fold again
 *                        and again with little new input each time is
 *                        what would let someone who once learnt the state
 *                        keep up with it. Who: root, and programs of the
 *                        logged-in account (nobody logged in: the login
 *                        screen only, K976), as
 *                        for the volume (abi/audio.h); others -EPERM. An
 *                        AGENT may not (docs/AGENTS.md: refused by its
 *                        lot, -EACCES, with a record): it is the person's
 *                        own act, never a loop's. a, b and c must be 0.
 *
 * THE LOGS' ANCHOR (K439; security/store.c, THE KERNEL'S ANCHOR)
 *   SECURITY_LOG_ANCHORS (struct security_log_anchor *out, size_t max)  root
 *                        -> how many records were copied (at most max,
 *                        at most SECURITY_ANCHORS_MAX): one per log
 *                        written in this boot - where its chain ended
 *                        before the boot's first write to it (`start`)
 *                        and after the last (`end`), how many writes and
 *                        rotations - for `security verify` to compare
 *                        the files with. A last record with no name and
 *                        SECURITY_ANCHOR_OVERFLOW: more logs were
 *                        written than the kernel keeps records of (those
 *                        are not anchored). c and d must be 0. Agents may
 *                        not (their lot).
 *
 * Errors: -EINVAL (unknown op, bad flags, bad path), -EFAULT, -EPERM
 * (not root / not the service), -ENOENT (no such place or file),
 * -ENOSPC (SECURITY_PLACES_MAX places already), -EEXIST (already
 * allowed), -EAGAIN (SECURITY_REPORT: too many reports this second).
 */
#ifndef ABI_SECURITY_H
#define ABI_SECURITY_H

#include <stdint.h>
#include "abi/file.h"

#define SECURITY_STATUS         0u
#define SECURITY_PLACES         1u
#define SECURITY_ALLOW          2u
#define SECURITY_DISALLOW       3u
#define SECURITY_CHECK_EXEC     4u
#define SECURITY_EVENTS         5u
#define SECURITY_REPORT         6u
#define SECURITY_APP_BEGIN      7u
#define SECURITY_APP_COMMIT     8u
#define SECURITY_APP_ABORT      9u
#define SECURITY_APP_REMOVE     10u
#define SECURITY_APP_LIST       11u
#define SECURITY_APP_CHECK      12u
#define SECURITY_APP_CHECK_MAX  (64u * 1024)    /* bytes of lines, at most */
#define SECURITY_SERVICE_WAIT   16u
#define SECURITY_SERVICE_DONE   17u
#define SECURITY_RANDOM_FOLD    18u     /* the person's randomness, folded in now */
#define SECURITY_LOG_ANCHORS    19u     /* the kernel's record of the logs' chains (K439) */

/* SECURITY_ALLOW flags. */
#define SECURITY_ALLOW_REMOVABLE  (1u << 0)     /* yes, it is a USB stick   */
#define SECURITY_ALLOW_FLAGS      SECURITY_ALLOW_REMOVABLE

#define SECURITY_PLACES_MAX       16
#define SECURITY_REPORTS_PER_SECOND 10
#define SECURITY_REPORT_BURST     10             /* per account, at once     */
#define SECURITY_REPORT_REFILL_MS 6000           /* then one per 6 s (10/min) */
#define SECURITY_REPORT_MAX       96             /* bytes, with the '\0'    */

/* One allowed place. /bin is not in the list: it is always trusted. */
struct security_place {
    char     path[FILE_PATH_MAX];
    char     device[16];            /* the disk ("sata0p1", "usb0"); ""
                                     * for a file system in memory      */
    uint32_t flags;                 /* SECURITY_ALLOW_*                 */
    uint32_t volume;                /* the volume's serial number (FAT,
                                     * exFAT, NTFS boot sector) when it
                                     * was allowed: another stick in the
                                     * same slot doesn't match. 0: none
                                     * (memory, or a place saved before
                                     * this was kept - matched by name) */
};
_Static_assert(sizeof(struct security_place) == 280, "struct security_place is ABI");

/* SECURITY_APP_LIST: the most apps that can be installed (K224: 32
 * before), so a program asking for the list can hold all of them. */
#define SECURITY_APPS_MAX       128
struct security_app {
    char name[40];                  /* the folder in /InstalledApps     */
    char gen[24];                   /* which install (16 hex digits)    */
    char program[128];              /* its program, inside the folder   */
    char path[FILE_PATH_MAX];       /* "/InstalledApps/NAME"            */
};
_Static_assert(sizeof(struct security_app) == 448, "struct security_app is ABI");

/* SECURITY_STATUS. */
#define SECURITY_STATUS_SERVICE_RUNNING  (1u << 0)  /* securityk is up       */
#define SECURITY_STATUS_SERVICE_FAILED   (1u << 1)  /* it crashed too often:
                                                     * the kernel does its
                                                     * work (fail-safe)    */
#define SECURITY_STATUS_EXEC_OPEN        (1u << 2)  /* booted with
                                                     * execpolicy=off      */
#define SECURITY_STATUS_STORE            (1u << 3)  /* a system disk keeps the
                                                     * accounts, policy, log */
#define SECURITY_STATUS_DEFAULT_ROOT     (1u << 4)  /* root's password is the
                                                     * built-in one - told
                                                     * only to root and the
                                                     * person logged in
                                                     * (K889): never set for
                                                     * an agent or another
                                                     * account's program   */
struct security_status {
    uint32_t flags;
    uint32_t places;                /* allowed places (besides /bin)    */
    int64_t  service_pid;           /* 0: not running                   */
    uint32_t service_restarts;      /* since boot                       */
    uint32_t exec_refused;          /* programs refused since boot      */
    uint64_t last_event;            /* seq of the newest event          */
    char     store[FILE_PATH_MAX];  /* "/disk/Kovalen/System", or ""    */
};
_Static_assert(sizeof(struct security_status) == 288, "struct security_status is ABI");

/* The security log (SECURITY_EVENTS; /disk/Kovalen/System/security.log). */
enum security_event_kind {
    SECURITY_EVENT_LOGIN_OK = 1,        /* someone logged in               */
    SECURITY_EVENT_LOGIN_FAILED,        /* a wrong password                */
    SECURITY_EVENT_LOGIN_DELAYED,       /* a try during the wait after one */
    SECURITY_EVENT_PASSWORD_CHANGED,
    SECURITY_EVENT_EXEC_REFUSED,        /* execution control said no       */
    SECURITY_EVENT_POLICY_CHANGED,      /* a place allowed or disallowed   */
    SECURITY_EVENT_STORE_REFUSED,       /* someone tried to change the
                                         * account store or the policy     */
    SECURITY_EVENT_SERVICE,             /* securityk started, crashed...   */
    SECURITY_EVENT_RECOVERY,            /* a recovery boot option was used */
    SECURITY_EVENT_REPORTED,            /* SECURITY_REPORT from a program  */
    SECURITY_EVENT_ACCOUNT,             /* an account created or deleted   */
    SECURITY_EVENT_NETWORK_REFUSED,     /* an app saying `network = no` asked
                                         * for a socket (net/netaccess.h)  */
    SECURITY_EVENT_NETWORK_BLOCKED,     /* the guard blocked a scanning or
                                         * flooding source, or root lifted
                                         * a block (net/fwguard.h)         */
    SECURITY_EVENT_NETWORK_CAPPED,      /* an app reached its network cap,
                                         * or root set one (net/netlog.h)  */
    SECURITY_EVENT_FIREWALL,            /* the firewall changed: a rule, an
                                         * option, a network, the profile
                                         * (net/firewall.h, AUDIT)         */
    SECURITY_EVENT_FIREWALL_REFUSED,    /* the firewall refused: an app's
                                         * connection, packets a block rule
                                         * stopped, a change by non-root   */
    SECURITY_EVENT_AGENT,               /* an agent made, started, paused,
                                         * stopped, removed; a grant given,
                                         * taken back or ended (abi/agent.h;
                                         * its refusals go to its own log) */
    SECURITY_EVENT_ROOT_DIALOG,         /* the root dialog started a program
                                         * as root, or root's password was
                                         * wrong there (abi/syscall.h
                                         * LOGIN_ROOT_RUN)                 */
    SECURITY_EVENT_RUN_AS,              /* a program started as another
                                         * account after its password (su,
                                         * sudo), or refused there
                                         * (abi/process.h PROCESS_SPAWN_AS) */
    SECURITY_EVENT_MICROPHONE,          /* the microphone was un-muted, or
                                         * a remembered answer forgotten or
                                         * denied (abi/audio.h)            */
    SECURITY_EVENT_CAMERA,              /* the camera switch was turned on,
                                         * or a remembered answer forgotten
                                         * or denied (abi/camera.h)        */
    SECURITY_EVENT_ADMIN,               /* root changed the system (audit
                                         * 13): the clock or the time zone,
                                         * a disk (format, partitions,
                                         * repair: a disk job), the
                                         * encrypted homes; at the console
                                         * su, sudo (the command line),
                                         * kill of another's program       */
};

struct security_event {
    uint64_t seq;                   /* 1, 2, 3 ... since boot           */
    int64_t  time;                  /* unix seconds (0: clock unknown)  */
    uint32_t kind;                  /* enum security_event_kind         */
    uint32_t uid;                   /* who did it (or tried)            */
    int64_t  pid;                   /* the program, 0 for the kernel    */
    char     subject[32];           /* account or program name          */
    char     detail[92];            /* what happened; '\0'-ended         */
    /* K889: the agent that acted (0: none) - the event happened in a
     * program running as that agent. These 4 bytes were detail's last;
     * detail always ended before them, so an older reader still reads a
     * whole string there. */
    uint32_t agent;
};
_Static_assert(sizeof(struct security_event) == 160, "struct security_event is ABI");
_Static_assert(__builtin_offsetof(struct security_event, agent) == 156,
               "agent takes detail's last 4 bytes");

/*
 * What the kernel asks the security service to do (SECURITY_SERVICE_WAIT).
 * The service writes the file and answers with SECURITY_SERVICE_DONE:
 * 0, or the negative error.
 *   REPLACE  write `data` to `path` atomically: all of it to path.new,
 *            then that renamed over path - never half a file
 *   APPEND   add `data` to the end of `path` (a log); when the file
 *            has grown past SECURITY_LOG_ROTATE bytes, it is first
 *            ROTATED: path.old.(KEEP-1) becomes path.old.KEEP (the
 *            oldest copy goes), ... path.old.2 -> .old.3, path.old ->
 *            path.old.2, path -> path.old. SECURITY_LOG_KEEP old copies
 *            (G8: one before; the newest keeps the name .old, so
 *            readers of the one old copy still find it). A power cut
 *            in the middle loses no line: each step is one rename.
 * The logs in the store: security.log (the events), reports.log
 * (SECURITY_REPORT's), agent-UID-NAME.log (an agent's action records,
 * abi/agent.h) - each rotated on its own, so one can't push another away.
 * G8c: the writer gives every appended line its link in the log's
 * SHA-256 chain (" chain=" and 64 hex digits at its end, lib/
 * log_chain.h), continuing from where the file - or its newest old copy
 * - ends, and attests what an interrupted write left there first when
 * the kernel says one can have been cut (SECURITY_REQUEST_ATTEST).
 * `security verify` checks the chains.
 */
#define SECURITY_REQUEST_REPLACE   1u
#define SECURITY_REQUEST_APPEND    2u
/* Or'd into an APPEND's kind (K440): the bytes after the log's last
 * linked line may be what an interrupted write left (the computer did not
 * stop cleanly, or a write to it failed): attest them. Without it they
 * are left as they are - lines added by hand then break the chain. */
#define SECURITY_REQUEST_ATTEST    0x10000u
#define SECURITY_REQUEST_DATA_MAX  65536   /* the largest store file: the apps
                                           * list of SECURITY_APPS_MAX apps
                                           * (G8; 16384 before K224) */
#define SECURITY_LOG_ROTATE        (256u * 1024u)
#define SECURITY_LOG_KEEP          4u
/* SECURITY_LOG_ANCHORS: one log's record for this boot. */
#define SECURITY_ANCHORS_MAX        65      /* 64 logs and the overflow record */
#define SECURITY_ANCHOR_START_KNOWN (1u << 0)   /* the log had a chain before this
                                                 * boot's first write: `start` is
                                                 * its last link then */
#define SECURITY_ANCHOR_END_KNOWN   (1u << 1)   /* `end` is a link (else: no
                                                 * linked line after the last write) */
#define SECURITY_ANCHOR_LOST        (1u << 2)   /* a read of the log's end failed:
                                                 * the record proves nothing */
#define SECURITY_ANCHOR_OVERFLOW    (1u << 3)   /* (no name) logs past the table */
#define SECURITY_ANCHOR_CHANGED     (1u << 4)   /* before a write, its end was not
                                                 * where the last write left it */
#define SECURITY_ANCHOR_BUSY        (1u << 5)   /* a write has begun and its end is
                                                 * not read back yet: the files may
                                                 * hold more than `end` (check again) */
#define SECURITY_ANCHOR_START_OLD   (1u << 6)   /* `start` was read from the newest
                                                 * old copy (the log itself missing or
                                                 * empty then): one copy further on, so
                                                 * SECURITY_LOG_KEEP - 1 rotations may
                                                 * drop it */
struct security_log_anchor {
    char     name[64];              /* the log's file name ("security.log") */
    uint8_t  start[32];             /* SHA-256 links (lib/log_chain.h)      */
    uint8_t  end[32];
    uint32_t flags;                 /* SECURITY_ANCHOR_*                    */
    uint32_t rotations;             /* new files begun in this boot         */
    uint64_t writes;                /* writes to it in this boot            */
};
_Static_assert(sizeof(struct security_log_anchor) == 144, "security_log_anchor is ABI");

struct security_request {
    uint64_t id;
    uint32_t kind;                  /* SECURITY_REQUEST_*               */
    uint32_t size;                  /* bytes of data                    */
    char     path[FILE_PATH_MAX];
    uint8_t  data[SECURITY_REQUEST_DATA_MAX];
};

/* Sizes fixed (K889: these had no size check; a field added or a
 * padding change must be a deliberate interface change). */
_Static_assert(sizeof(struct security_request) == 65808, "ABI");

#endif
