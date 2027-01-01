/*
 * service.h - transferk's heart, as a library (TR2; docs/TRANSFERS.md
 * section 5; user/transfer/protocol.h is what programs send).
 *
 * WHY A LIBRARY. The queue, the jobs' states, who may ask what, and the
 * handover between the main thread and the jobs' threads are the parts
 * that can go subtly wrong. Here they call the system only through two
 * tables - struct ts_os (ports, shared memory, journals, disks) and each
 * job's struct te_fs - so the host test runs them on the engine test's
 * in-memory disk with fake ports, and a fuzzer feeds them hostile
 * messages. transferk's main.c is the Kovalen side and the message loop.
 *
 * THREADS. The main thread calls ts_message for each request and ts_tick
 * a few times a second. A running job has a thread of its own, which
 * alone touches the job's tj_job and te_engine while it runs. The main
 * thread meets it only under the service's lock, through:
 *   - a snapshot of its progress (te_engine.on_progress),
 *   - a mirror of its waiting files (tj_job.on_change), and
 *   - an inbox of decisions, taken at the start of each pass
 *     (te_engine.at_pass), and pause/cancel (atomic requests).
 * When a job is not running, its tj_job belongs to the main thread.
 *
 * DISKS. Jobs that share a disk (by the device of their destination and
 * sources) run one at a time, in the order they came; jobs on different
 * disks run side by side.
 */
#ifndef TRANSFER_SERVICE_H
#define TRANSFER_SERVICE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "transfer/engine.h"
#include "transfer/journal.h"
#include "transfer/protocol.h"

#define TS_DEVICES_MAX  8               /* disks a job's scheduling counts  */
#define TS_DEVICE_MAX   48

/* Who sent a message, as the kernel recorded it (SYS_PORT_RECEIVE_WHO). */
struct ts_who {
    int64_t  pid;
    uint32_t uid;
    uint32_t agent;
};

/* An agent's folder grant, as the kernel holds it (AGENT_GRANTS, TR6):
 * the folder (resolved when it was granted) and whether it may write. */
#define TS_GRANTS_MAX       16          /* = AGENT_GRANTS_MAX              */
#define TS_ASKING_PER_AGENT 4           /* an agent's jobs waiting for yes */
#define TS_ASKING_MAX       16          /* every agent's together: the rest
                                         * of the table stays the person's */
struct ts_grant {
    char path[TJ_PATH_MAX];
    bool write;
};

/* The system, for the service. Every call returns 0 or a negative errno. */
struct ts_os {
    void *ctx;
    /* Send a message to a program's port; `attach` a handle or -1 (the
     * receiver gets it READ-only). -EPIPE: the program is gone. */
    int  (*send)(void *ctx, int port, const void *msg, size_t size, int attach);
    void (*close)(void *ctx, int handle);
    /* Shared memory holding `size` bytes of `data`; *handle to attach. */
    int  (*share)(void *ctx, const void *data, size_t size, int *handle);
    /* A private copy of a program's shared memory, at most `max` bytes
     * (malloc'd into *out, the caller frees it): the bytes copied. The
     * sender can't change the copy while it is checked. */
    long (*read_shared)(void *ctx, int handle, size_t max, char **out);
    /* Journals, by job number: the ones kept (and whether the person
     * paused each), at most `max`, and the highest number of any journal
     * file there (also past `max`, also a broken one: a new job never
     * takes its number); read one whole, remove one, mark one paused. */
    int  (*journals)(void *ctx, uint64_t *ids, bool *paused, size_t max, size_t *count,
                     uint64_t *highest);
    int  (*journal_read)(void *ctx, uint64_t id, char **data, size_t *size);
    int  (*journal_remove)(void *ctx, uint64_t id);
    int  (*mark_paused)(void *ctx, uint64_t id, bool paused);
    /* The file side of one job: a te_fs whose journal calls write that
     * job's journal. *owner is given back to job_fs_free. */
    int  (*job_fs)(void *ctx, uint64_t id, const struct te_fs **fs, void **owner);
    void (*job_fs_free)(void *ctx, void *owner);
    /* The disk a path is on ("" unknown), for scheduling. */
    int  (*device_of)(void *ctx, const char *path, char *out, size_t size);
    /* Threads and the service's lock (the same contract as te_fs). */
    int  (*thread_start)(void *ctx, int (*fn)(void *), void *arg, void **thread);
    int  (*thread_join)(void *ctx, void *thread);
    void (*lock)(void *ctx);
    void (*unlock)(void *ctx);
    uint64_t (*now_ms)(void *ctx);
    /* Agents (TR6; docs/TRANSFERS.md section 16). NULL: an agent's job
     * is refused. agent_folders: the agent's folder grants, at most
     * `max` (-ESRCH: no such agent of the person's, or not active).
     * beneath: 0 if `path` (`grant` itself, or inside it) is reached
     * from the folder `grant` as the kernel judges a grant: no link on
     * the way (-ELOOP) and no other file system mounted on the way
     * (-EXDEV; another disk inside a granted folder isn't granted,
     * docs/AGENTS.md section 2), and there (-ENOENT). agents_may_ask:
     * the person's [agents] requests setting (false: never). */
    int  (*agent_folders)(void *ctx, uint32_t agent, struct ts_grant *out, size_t max,
                          size_t *count);
    int  (*beneath)(void *ctx, const char *grant, const char *path);
    bool (*agents_may_ask)(void *ctx);
    /* K1433 (may be NULL): an agent's request was refused by an agent
     * rule (TX_RULE_AGENT, TX_RULE_GRANTS): into the agent's action
     * record (AGENT_SERVICE_REFUSED), for the message's agent and pid as
     * the kernel stamped them. */
    void (*agent_refused)(void *ctx, uint32_t agent, int64_t pid, int status, const char *what,
                          const char *rule);
};

struct ts_job;

struct ts_client {
    bool     used;
    int64_t  pid;
    uint32_t conn;                      /* its connection (tx_header.conn) */
    int      port;                      /* SEND to the program's port      */
    uint8_t  watching;                  /* enum tx_watch_mode               */
    uint32_t agent;                     /* the agent it runs for (0: none)  */
    uint64_t since;                     /* when it said hello (an order)    */
};

struct ts_service {
    const struct ts_os *os;
    /* The message ts_message is handling (K1433: whose refusal to
     * record); pid 0 and agent 0 between messages. */
    struct ts_who asking;
    uint16_t asking_type;
    uint32_t uid;                       /* the person: the only one served */
    struct ts_job *jobs[TX_JOBS_MAX];
    uint32_t job_count;
    uint64_t next_id;
    struct ts_client clients[TX_CLIENTS_MAX];
    uint64_t last_tick_ms;
    uint64_t last_resume_ms;            /* resume_when_back last looked   */
    uint64_t hellos;                    /* hellos so far (ts_client.since) */
    /* Counters, for the self-test and `transfer status`. */
    uint64_t refused, served;
    /* The person's Trash: its files folder and the folder above (TR4). */
    char     trash_files[TJ_PATH_MAX], trash_root[TJ_PATH_MAX];
    /* TX_SUMS reads an ended job's journal back once, for all its pages
     * (TR5): the last one read, by number (0: none). */
    uint64_t sums_job;
    struct tj_job sums;
    /* K1452: what an agent may see. `round` counts messages and ticks;
     * the grants of agent `sight_agent` read in round `sight_round`
     * (`sight_ok` false: it isn't running), with their fingerprint. */
    uint64_t round, sight_round;
    uint32_t sight_agent;
    bool     sight_ok;
    size_t   sight_count;
    uint64_t sight_print;
    struct ts_grant sight[TS_GRANTS_MAX];
};

/* Ready the service for account `uid`, whose Trash keeps its items in
 * `trash_files` (NULL or "": no Trash; the Trash jobs are refused): reads
 * the kept journals, resumes the jobs that hadn't ended (those the person
 * paused stay paused). -EINVAL: `trash_files` isn't a clean path. */
int  ts_init(struct ts_service *s, const struct ts_os *os, uint32_t uid, const char *trash_files);
/* One message from a program, `attach` its attached handle or -1 (the
 * service closes it). */
void ts_message(struct ts_service *s, const void *msg, size_t size, const struct ts_who *who,
                int attach);
/* The Trash's auto-delete: one journaled Empty-Trash job of `names`
 * (plain names of items directly in the person's Trash), made by
 * transferk's own sweep. 0 (*job its number, may be NULL); -EINVAL (no
 * names, too many, or one isn't a plain name); -ENOENT (no Trash);
 * -EBUSY (another Trash job is waiting or running, or the job list is
 * full: the next sweep tries again); else why it couldn't be saved. */
int  ts_trash_expire(struct ts_service *s, const char *const *names, uint32_t count,
                     uint64_t *job);
/* A few times a second: jobs that stopped are taken back, queued ones
 * started, watchers told of progress. */
void ts_tick(struct ts_service *s);
/* Is any job's thread running? */
bool ts_busy(struct ts_service *s);
/* Stop: every running job is paused and waited for, then everything is
 * freed (journals stay: the next start resumes them). */
void ts_stop(struct ts_service *s);

#endif
