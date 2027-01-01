/*
 * protocol.h - how programs talk to transferk, the person's transfer
 * service (TR2; docs/TRANSFERS.md section 5).
 *
 * FINDING IT. transferk is started by the desktop, as the person, one per
 * session; it hands the desktop a SEND handle to its port
 * (WM_TRANSFER_PORT) and the desktop gives that handle to any program of
 * the session that asks (WM_TRANSFER_CONNECT, answered by
 * WM_EV_TRANSFER_PORT). No port name is published: a name is first come,
 * first served, so a program that took "transfer" first could pose as
 * the service and see every path. The desktop trusts WM_TRANSFER_PORT
 * only from the transferk it started (the pid the kernel stamps on each
 * message; pids are never reused).
 *
 * WHO MAY ASK. transferk reads each request with SYS_PORT_RECEIVE_WHO
 * (K1): the account and agent the kernel recorded when it was sent. Only
 * the account transferk runs as is served; anyone else gets -EPERM. An
 * agent (sender_agent != 0) may read (TX_LIST, TX_ITEMS, TX_PATHS,
 * TX_FILES, TX_SUMS, TX_LEFT, TX_WATCH), ask for a job inside its folder
 * grants (TX_JOB_NEW: it waits for the person's yes, TX_ALLOW / TX_DENY,
 * which are the person's alone), and pause, resume or cancel its own
 * jobs (TR6, docs/TRANSFERS.md section 16; a job the person paused only
 * the person resumes). Deciding, undoing, forgetting and acting on a file
 * are the person's: -EPERM, TX_RULE_AGENT. What an agent may read is
 * narrow (K1452, the owner's rule): the jobs it asked for itself (not
 * one read back after a restart) and those whose every source and
 * destination is inside its folder read grants, looked up as the kernel
 * judges a grant. Other jobs are left out of its TX_LIST and TX_WATCH
 * (and the watch's counts); asked about by number (TX_ITEMS, TX_PATHS,
 * TX_FILES, TX_SUMS, TX_LEFT, a control) they are refused: -EPERM,
 * TX_RULE_GRANTS.
 *
 * THE SHAPE. Every message is at most PORT_MESSAGE_MAX (256) bytes and
 * starts with struct tx_header. A program first sends TX_HELLO with a
 * SEND handle to its own port attached; transferk answers there, and
 * sends there everything that program asks for or watches. Each request
 * carries a number the program chooses; its answer, TX_EV_REPLY, echoes
 * it. Lists and paths (which don't fit 256 bytes) travel in shared
 * memory attached READ-only to the reply. A program's shared memory
 * (TX_JOB_NEW's paths) is copied by transferk before it is read: the
 * sender could change it while it is read.
 *
 * LIMITS. TX_CLIENTS_MAX connections at once, TX_CONNS_PER_PROGRAM of one
 * program (TX_CONNS_PER_AGENT of an agent's, TX_CONNS_AGENT_ALL of all of
 * one agent's programs, TX_CONNS_AGENTS of all agents': a program of the
 * person's that finds the table full takes the oldest agent's place);
 * TX_JOBS_MAX jobs kept (running,
 * waiting, paused and the last finished ones); a job's paths at most
 * TJ_SOURCES_MAX sources. A program whose port is full loses events
 * (never answers: transferk waits for no program); it can ask again.
 */
#ifndef TRANSFER_PROTOCOL_H
#define TRANSFER_PROTOCOL_H

#include <stdint.h>
#include "transfer/journal.h"

#define TX_VERSION          3u      /* 2: tx_header.conn (TR4); 3: seen_kind
                                       in tx_item_record (K815)          */
#define TX_CLIENTS_MAX      32
#define TX_CONNS_PER_PROGRAM 8          /* connections of one program        */
#define TX_CONNS_PER_AGENT  2           /* ... of one agent's program        */
#define TX_CONNS_AGENT_ALL  4           /* ... of all of one agent's programs
                                         * together (audit 16, r3 M6)        */
#define TX_CONNS_AGENTS     8           /* ... of every agent together: the
                                         * rest of the table is the person's
                                         * programs', and a program of the
                                         * person's that finds it full takes
                                         * the oldest agent's place          */
#define TX_JOBS_MAX         64
#define TX_ITEMS_PER_CALL   1024        /* TX_ITEMS: records per answer     */
#define TX_TEXT_MAX         96          /* a short sentence (why paused)    */
#define TX_NAME_MAX         64          /* a job's title in TX_EV_PROGRESS  */

/* Program -> transferk. */
enum tx_request {
    TX_HELLO = 1,       /* attach: SEND to the program's port. Answer:
                           TX_EV_REPLY, status 0, count = TX_VERSION     */
    TX_JOB_NEW,         /* struct tx_job_new; attach: shm (struct
                           tx_paths). Answer: status 0 and `job`         */
    TX_LIST,            /* a bare header. Answer: count jobs, attach: shm
                           of struct tx_job_record[count]                */
    TX_ITEMS,           /* struct tx_job_ref (job, from). Answer: count
                           waiting files from `from` on, `next` the index
                           to ask next (0: no more), attach: shm of
                           struct tx_item_record[count]                  */
    TX_PATHS,           /* struct tx_job_ref. Answer: attach: shm (struct
                           tx_paths) with the job's destination and sources */
    TX_DECIDE,          /* struct tx_decide: one waiting file            */
    TX_DECIDE_ALL,      /* struct tx_decide, item ignored: every waiting
                           file of the job with this reason (0: any) for
                           which the decision is allowed; count = how many */
    TX_PAUSE,           /* struct tx_job_ref                            */
    TX_RESUME,          /* struct tx_job_ref                            */
    TX_CANCEL,          /* struct tx_job_ref: keeps what is done        */
    TX_FORGET,          /* struct tx_job_ref: a job that ended leaves the
                           list (its journal is removed)                 */
    TX_WATCH,           /* struct tx_watch: TX_EV_PROGRESS for every job's
                           change, at most TX_PROGRESS_HZ a second a job
                           (or its state changes only); on: every job's
                           progress once first (an agent: only the jobs
                           in its sight, K1452)                         */
    TX_GOODBYE,         /* struct tx_header: the program is done; its
                           place goes at once. No answer.               */
    TX_FILES,           /* struct tx_files (job, from, filter): the job's
                           files and folders that pass the filter, from
                           the `from`th of them (a row of the window's
                           list: it asks for the rows in sight). Answer:
                           count, `next` the row to ask from next (0: no
                           more), attach: shm of
                           struct tx_files_head and tx_file_record[count].
                           A job that has ended keeps only its summary:
                           -EINVAL, TX_RULE_NOT_NOW (TR3)               */
    TX_FILE_ACT,        /* struct tx_file_act: the person's per-file
                           button (enum tx_file_action) (TR3)           */
    TX_UNDO,            /* struct tx_job_ref: undo an ended job (TR5;
                           docs/TRANSFERS.md 15): jobs of their own,
                           queued. Answer: count jobs made, `job` the
                           first. Refused with TX_RULE_UNDO and the
                           reason (a delete, an undo, undone already,
                           nothing to undo)                             */
    TX_CANCEL_REMOVE,   /* struct tx_job_ref: cancel, then undo what the
                           job made (an ended job: undo). Answer: 0; the
                           undo's jobs appear in the list (TR5)         */
    TX_SUMS,            /* struct tx_job_ref (job, from): an ended job's
                           files' checksums, from item `from` on.
                           Answer: count, `next` the item to ask from
                           next (0: no more), attach:
                           shm of struct tx_sum_record[count] (TR5)     */
    TX_LEFT,            /* struct tx_job_ref (job, from): what an ended
                           undo left as it was (changed, gone, a name
                           taken), from item `from` on. Answer: count,
                           `next` as TX_SUMS, attach: shm of struct
                           tx_item_record[count] (path: where it is)   */
    TX_ALLOW,           /* struct tx_job_ref: the person's yes to a job
                           an agent asked for (TX_ASKING, TR6): its
                           paths and the agent's grants are checked
                           again, its journal written, and it is queued.
                           Only the person; an agent gets TX_RULE_AGENT */
    TX_DENY,            /* struct tx_job_ref: the person's no: the job
                           ends cancelled ("You said no."), nothing done */
    TX_REQUEST_LAST = TX_DENY,
};

/* transferk -> program. */
enum tx_event {
    TX_EV_REPLY = 100,  /* struct tx_reply                              */
    TX_EV_PROGRESS,     /* struct tx_progress                           */
    TX_EV_ALIVE,        /* struct tx_header: "still there?", sent when
                           the program table is full (a send to a program
                           that has ended fails, and its place goes).
                           Programs ignore it.                          */
};

#define TX_PROGRESS_HZ  4

/* Every version keeps type, version and request as its first 8 bytes, so
 * a hello of another version (even one with a shorter header) is
 * answered EPROTO, "Another protocol version.", not left to time out. */
struct tx_header {
    uint16_t type;                  /* enum tx_request / tx_event        */
    uint16_t version;               /* TX_VERSION                        */
    uint32_t request;               /* chosen by the program; echoed     */
    uint32_t conn;                  /* the program's connection: one     */
                                    /* program may have several (TR4);   */
                                    /* chosen by it, the same in every   */
                                    /* request after its TX_HELLO        */
    uint32_t reserved;              /* 0                                 */
};

struct tx_job_new {
    struct tx_header header;
    uint8_t  op;                    /* enum tj_op. TJ_CHECK (TR5): the   */
                                    /* destination is a b2sum list, the  */
                                    /* one source the folder it checks;  */
                                    /* flags 0, conflict TJ_ASK, not     */
                                    /* named                             */
    uint8_t  conflict;              /* enum tj_conflict (the rule)       */
    uint8_t  named;                 /* 1: names follow the sources (TR4) */
    uint8_t  reserved;
    uint32_t flags;                 /* TJ_VERIFY, TJ_TRASH, TJ_RESTORE   */
};

/* Paths in shared memory: `count` sources after the destination, each a
 * NUL-ended absolute path (TJ_PATH_MAX at most with its NUL), `bytes`
 * bytes of text in all, straight after this header. For a delete the
 * destination is "". With `named` (a copy or move; a Restore must), `count`
 * names follow: each source's name at the destination, "" its own (an
 * Undo puts things back under their old names; TR4).
 *
 * The Trash (TR4; docs/TRANSFERS.md 14), only ever the person's own:
 *   TJ_TRASH on a move: the destination is "" (transferk puts the items
 *     in the person's Trash, a note for each); the sources aren't in it.
 *   TJ_RESTORE on a move: every source is directly in the Trash; it is
 *     `named` (each one's old name). A destination that has gone is made
 *     again.
 *   TJ_TRASH on a delete: every source is directly in the Trash (Empty
 *     Trash); the notes go with them.
 * Anything else: -EINVAL, TX_RULE_TRASH; no Trash at all: -ENOENT,
 * TX_RULE_TRASH. */
struct tx_paths {
    uint32_t count;                 /* sources                           */
    uint32_t bytes;                 /* text after the header             */
};
/* A job's sources come from at most this many folders: each folder holds
 * open handles while the job runs, and a program has 128 (struct
 * te_engine's base_owner). Files and the desktop give one folder's
 * selection; the client library splits a longer list by folder. */
#define TX_SOURCE_FOLDERS_MAX  8
#define TX_PATHS_MAX_BYTES  (sizeof(struct tx_paths) + (TJ_SOURCES_MAX + 1u) * TJ_PATH_MAX + \
                             TJ_SOURCES_MAX * TJ_NAME_MAX)

struct tx_job_ref {
    struct tx_header header;
    uint64_t job;
    uint32_t from;                  /* TX_ITEMS: the first index (0)     */
    uint32_t reserved;
};

struct tx_decide {
    struct tx_header header;
    uint64_t job;
    uint32_t item;
    uint8_t  decision;              /* enum tj_decision                  */
    uint8_t  reason;                /* TX_DECIDE_ALL: enum tj_reason, 0 any */
    uint16_t reserved;
};

/* TX_WATCH's modes. Turning it on first sends every job's progress once
 * (then the answer), so a watcher starts from what is, not from nothing;
 * TX_WATCH_STATES only the jobs that haven't ended. The answer's `count`
 * is how many were sent and `next` how many there were to send: a
 * watcher whose port was full lost some (count < next), and must not take
 * a job it didn't hear of for gone. */
enum tx_watch_mode {
    TX_WATCH_OFF = 0,
    TX_WATCH_ALL = 1,               /* every change, TX_PROGRESS_HZ a job */
    TX_WATCH_STATES = 2,            /* a job's state changes only (the
                                       desktop's panel: no wake-ups per
                                       progress step)                    */
    TX_WATCH_MODE_MAX = TX_WATCH_STATES,
};

struct tx_watch {
    struct tx_header header;
    uint32_t on;                    /* enum tx_watch_mode                */
    uint32_t reserved;
};

struct tx_reply {
    struct tx_header header;        /* type TX_EV_REPLY, request echoed  */
    int32_t  status;                /* 0 or a negative errno             */
    uint32_t count;
    uint64_t job;
    uint32_t next;
    uint32_t rule;                  /* which rule refused (TX_RULE_*), 0 */
    char     text[TX_TEXT_MAX];     /* the refusal in words, or ""       */
};

/* Why a request was refused, as a number a program (or an agent) can
 * act on; `text` says it in words. */
enum tx_rule {
    TX_RULE_NONE = 0,
    TX_RULE_NOT_YOURS,              /* another account's request         */
    TX_RULE_AGENT,                  /* not for an agent: the person's own
                                       (allow, decide, undo; the Trash;
                                       another's job; or the person's
                                       setting says agents may not ask) */
    TX_RULE_BAD_MESSAGE,            /* wrong size, version or values     */
    TX_RULE_BAD_PATH,               /* a path that isn't clean and absolute */
    TX_RULE_INTO_ITSELF,            /* a folder into itself              */
    TX_RULE_TOO_MANY,               /* jobs or programs: the limit       */
    TX_RULE_NO_JOB,                 /* no such job                       */
    TX_RULE_NOT_NOW,                /* not in this state (e.g. resume a
                                       running job)                      */
    TX_RULE_NOT_ALLOWED,            /* that decision isn't offered for
                                       this file                         */
    TX_RULE_NO_HELLO,               /* TX_HELLO first                    */
    TX_RULE_TRASH,                  /* the Trash: only the person's own,
                                       as struct tx_paths says (TR4)     */
    TX_RULE_FOLDERS,                /* sources from more than
                                       TX_SOURCE_FOLDERS_MAX folders: one
                                       job per folder (TR4)              */
    TX_RULE_UNDO,                   /* that job can't be undone, `text`
                                       says why; only transferk makes
                                       undo jobs (TR5)                   */
    TX_RULE_GRANTS,                 /* an agent's job outside its folder
                                       grants, or a path through a link
                                       (TR6; docs/AGENTS.md section 2);
                                       a job outside an agent's sight
                                       (K1452)                          */
    TX_RULE_LAST = TX_RULE_GRANTS,
};

/* A job's state, as transferk shows it. */
enum tx_state {
    TX_QUEUED = 1,                  /* waits for its disk (another job uses it) */
    TX_RUNNING,
    TX_PAUSED,                      /* by the person, or the job's own
                                       pause (a full disk, a gone disk) */
    TX_WAITING,                     /* done but for files that wait for you */
    TX_FINISHED,
    TX_CANCELLED,
    TX_FAILED,
    TX_ASKING,                      /* an agent asked for it; it waits for
                                       the person's yes (TX_ALLOW) or no
                                       (TX_DENY), held in memory only
                                       (TR6)                            */
};

struct tx_progress {
    struct tx_header header;        /* type TX_EV_PROGRESS, request 0    */
    uint64_t job;
    uint8_t  op, state;             /* enum tj_op, enum tx_state         */
    uint16_t history;               /* TX_HISTORY_* (TR5)                */
    int32_t  pause_error;           /* why it paused itself (errno), 0   */
    uint32_t items_total, items_done, items_aside;
    uint32_t agent;                 /* the agent that asked (0: the person) */
    uint64_t bytes_total, bytes_done;
    uint64_t bytes_per_s;           /* over the last seconds             */
    char     title[TX_NAME_MAX];    /* "photos", "photos and 3 more"     */
    /* The item worked on (TJ_NONE: none), its size and bytes done (TR3). */
    uint32_t current;
    uint32_t reserved2;
    uint64_t current_size, current_done;
};

/* A job's place in the history (TR5): */
#define TX_HISTORY_UNDONE    1u     /* an undo was made for it           */
#define TX_HISTORY_UNDO      2u     /* it is an undo (of `undoes`)       */
#define TX_HISTORY_UNDOABLE  4u     /* ended, of a kind that can be undone
                                       (a copy or move, not undone yet);
                                       TX_UNDO says for sure             */
#define TX_HISTORY_REMOVE    8u     /* cancel-and-remove: its undo follows
                                       when it has stopped               */

/* TX_LIST's records: a job, whole. */
struct tx_job_record {
    uint64_t job;
    uint8_t  op, state, conflict;
    uint8_t  history;               /* TX_HISTORY_* (TR5)                */
    uint32_t flags;
    int32_t  pause_error;
    uint32_t items_total, items_done, items_aside;
    uint32_t source_count;
    uint32_t agent;
    uint32_t kept_sources, warnings, specials;
    uint64_t bytes_total, bytes_done, bytes_per_s;
    char     title[TX_NAME_MAX];
    char     text[TX_TEXT_MAX];     /* why it paused or failed, or ""    */
    char     dest[TJ_PATH_MAX];
    uint32_t current;               /* as in struct tx_progress (TR3)    */
    uint32_t items_left;            /* an ended undo: items it left as they
                                     * were (TR5; TX_LEFT lists them)    */
    uint64_t current_size, current_done;
    uint64_t undoes;                /* an undo: the job it undoes (TR5)  */
    uint64_t undone_by;             /* undone: its (first) undo job      */
};

/* TX_SUMS' records (TR5): a file's BLAKE2b-512 as the job read it, and
 * where it is now, under the job's destination (a b2sum list's path). */
#define TX_SUMS_PER_CALL    32
struct tx_sum_record {
    uint32_t item;
    uint32_t reserved;
    uint8_t  sum[TJ_SUM_SIZE];
    char     path[TJ_PATH_MAX];     /* relative to the job's destination */
};

/* TX_ITEMS' records: one waiting file. */
struct tx_item_record {
    uint32_t item;
    uint8_t  reason;                /* enum tj_reason                    */
    uint8_t  kind;                  /* enum tj_kind                      */
    int16_t  error;                 /* positive errno, 0                 */
    uint64_t size;
    int64_t  mtime;
    uint64_t seen_size;             /* a conflict: what is there         */
    int64_t  seen_mtime;
    uint8_t  seen_kind;             /* ... its kind; 0 not known (K815)  */
    uint8_t  reserved[7];           /* 0                                 */
    char     path[TJ_PATH_MAX];     /* where it is (its source path)     */
};

/* TX_FILES (TR3). The filters: */
enum tx_filter {
    TX_FILTER_ALL = 0,              /* every file and folder             */
    TX_FILTER_LEFT = 1,             /* still to do (TJ_WAITING)          */
    TX_FILTER_ASIDE = 2,            /* set aside: waiting for you, or
                                       skipped by you (Undo takes it back) */
    TX_FILTER_TOPS = 3,             /* the items the job was given, each
                                       `name` its name at the destination
                                       (a kept-both name too) and `top`
                                       its source; also after the job has
                                       ended (Undo, TR4). The head counts
                                       only these.                       */
    TX_FILTER_ITEM = 4,             /* one item by its number: `from` is
                                       the item (tx_progress.current, for
                                       one), the answer that one record,
                                       or none if the job has no such
                                       item; the head counts as for ALL.
                                       Added 30 December 2026 (K931): the
                                       copy box names the item worked on
                                       whatever comes before it in the
                                       list. A transferk without it
                                       refuses it as an unknown filter  */
    TX_FILTER_MAX = 4,
};
#define TX_FILES_PER_CALL   256

struct tx_files {
    struct tx_header header;
    uint64_t job;
    uint32_t from;                  /* the first row (0): its index among
                                       the items that pass the filter   */
    uint8_t  filter;                /* enum tx_filter                    */
    uint8_t  reserved[3];
};

/* At the start of TX_FILES' shared memory: how many pass each filter. */
struct tx_files_head {
    uint32_t count;                 /* records after this head           */
    uint32_t all, left, aside;
};

struct tx_file_record {
    uint32_t item;
    uint32_t parent;                /* its folder's item, TJ_NONE at the top */
    uint32_t top;                   /* the source it came from (its index) */
    uint8_t  state;                 /* enum tj_state                     */
    uint8_t  kind;                  /* enum tj_kind                      */
    uint8_t  done;                  /* TJ_DONE_* (state TJ_DONE)         */
    uint8_t  reason;                /* enum tj_reason (state TJ_ASIDE)   */
    int16_t  error;                 /* positive errno, 0                 */
    uint8_t  later;                 /* sent to the end of the queue      */
    uint8_t  current;               /* the one worked on now             */
    uint8_t  seen_kind;             /* set aside for a conflict: the kind
                                       at the destination, 0 not known (K815) */
    uint8_t  reserved[3];           /* 0                                 */
    uint64_t size;
    char     name[TJ_NAME_MAX];
};

/* The person's per-file buttons. Each acts on one file (not a folder)
 * while the other files go on:
 *   STOP  the file being copied: its partial copy goes, it is set aside
 *         as "stopped by you" (Retry or Skip it with TX_DECIDE).
 *   SKIP  the file being copied, or one still to do: never copied.
 *   LAST  one still to do: to the end of the queue (in the journal:
 *         after a restart too, K816).
 *   UNDO  a file skipped by you, while the job runs or waits: to do again.
 * A file that waits for you is decided with TX_DECIDE instead. */
enum tx_file_action {
    TX_FILE_STOP = 1,
    TX_FILE_SKIP,
    TX_FILE_LAST,
    TX_FILE_UNDO,
    TX_FILE_ACTION_MAX = TX_FILE_UNDO,
};

struct tx_file_act {
    struct tx_header header;
    uint64_t job;
    uint32_t item;
    uint8_t  action;                /* enum tx_file_action               */
    uint8_t  reserved[3];
};

_Static_assert(sizeof(struct tx_progress) <= 256, "a message");
_Static_assert(sizeof(struct tx_files) <= 256, "a message");
/* transferk finds the job of both by the same place (after the header). */
_Static_assert(__builtin_offsetof(struct tx_files, job) == sizeof(struct tx_header), "job");
_Static_assert(__builtin_offsetof(struct tx_file_act, job) == sizeof(struct tx_header), "job");
_Static_assert(sizeof(struct tx_file_act) <= 256, "a message");
_Static_assert(sizeof(struct tx_reply) <= 256, "a message");
_Static_assert(sizeof(struct tx_job_new) <= 256, "a message");

#endif
