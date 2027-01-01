/*
 * journal.h - a transfer job's list of files and the record of what
 * happened to each, as kept on the disk (docs/TRANSFERS.md, section 4).
 *
 * Pure C: no system calls. The engine (engine.c) does the reading and
 * writing of the file; this part holds the job in memory, turns every
 * change into one line of text (the journal record), and reads a journal
 * back - as hostile input, since the file sits in the person's home and
 * can be anything after a crash, a bad disk or someone's editing. The
 * host test (tests/host/transfer_test.c) and the fuzzer
 * (tools/fuzz/transfer) build it as it is.
 *
 * THE JOB IN MEMORY
 * A job is a list of sources (absolute paths), one destination folder,
 * what to do, and its items: every file, folder and link the job
 * touches, found by walking the sources. Items are kept as a tree - each
 * holds its parent's id and its own name - so a million items with long
 * paths cost tens of megabytes, not hundreds. Ids are dense (0, 1, 2...)
 * and a parent's id is always smaller than its children's: walking the
 * list in id order meets every folder before what is in it.
 *
 * Each item has two names: the one it has at the source and the one it
 * gets at the destination - the same unless "keep both" gave the copy
 * a new name ("photo (2).jpg").
 *
 * THE RECORDS (one per line; fields separated by one space; text fields
 * last or escaped, see below)
 *   KTJ 1                                  first line: what and which version
 *   job OP CONFLICT FLAGS ID DEST          once, second
 *   src PATH                               a source, in order (index 0, 1, ...)
 *   as INDEX NAME                          source INDEX's name at the destination
 *                                          (a Restore: its name before the Trash);
 *                                          after the sources, before the items
 *   item PARENT TOP KIND SIZE MTIME NAME   the next item (its id is the count so
 *                                          far); PARENT 4294967295 = a top item
 *   walked                                 every item is listed
 *   done ID FLAGS                          finished (TJ_DONE_* flags)
 *   who UID AGENT                          who asked for the job (once, third;
 *                                          AGENT 0 = the person themselves)
 *   vol INDEX TEXT                         a volume's identity: INDEX is a
 *                                          source's, 4294967295 the destination's
 *   try ID                                 about to rename this item's file into
 *                                          place: only a name the job tried can
 *                                          be found as its own after a crash
 *   aside ID REASON ERROR SIZE MTIME KIND  set aside for the person; for a
 *                                          conflict, what was at the name then:
 *                                          its size, time and kind (K815: 1 file,
 *                                          2 folder, 3 link; 0 not known - not a
 *                                          conflict, or a journal written before
 *                                          K815, whose 6-field line still reads)
 *   decide ID DECISION                     the person's choice for it
 *   name ID NAME                           its name at the destination changed
 *   moved ID                               a move's item, done earlier: its source
 *                                          is now deleted (docs/TRANSFERS.md C1:
 *                                          done, synced, verified, then the
 *                                          source goes, then this)
 *   end STATE [ERROR]                      the job ended: 1 finished, 2 cancelled,
 *                                          3 failed with errno ERROR (K1455; a
 *                                          journal with `end 3` is refused by
 *                                          code older than K1455, never run)
 *   sum ID HEX                             a file's BLAKE2b-512 (128 hex digits):
 *                                          as the job read it when it placed the
 *                                          file; in an undo job (TJ_UNDO), what
 *                                          the file must still be (TR5)
 *   old ID NAME                            the file this item replaced went to
 *                                          the Trash as NAME (TR5: undo puts it
 *                                          back); in an undo job, given when it
 *                                          is made: put back once the item went
 *   keep ID                                an undo's move back: a folder that
 *                                          was there before the job (TR5)
 *   undoes JOB                             this undo job undoes job JOB (TR5)
 *   undone JOB                             after `end`: job JOB undid this one
 *   later ID                               the person sent this waiting file to
 *                                          the end of the queue (the Transfers
 *                                          window's Last, K816): it runs once
 *                                          nothing else can, also after a restart
 *   unskip ID                              the person took back their Skip of
 *                                          this file (done SKIPPED|BY_YOU, not a
 *                                          folder): it waits again (tj_unskip)
 *   left ID REASON ERROR                   an undo job left this item as it is
 *                                          (changed since, gone, its old name
 *                                          taken, an error): done, skipped, and
 *                                          why; never set aside (TR5, owner)
 *
 * Text (paths and names) is escaped: every byte below '!' (space and
 * control characters, newline included), '%' and DEL becomes %XX. So a
 * name with a newline in it (ext4 allows one) can't break a record.
 *
 * READING ONE BACK (tj_replay). Every rule is checked: the first two
 * lines, numbers in range, ids that exist, parents that are folders of
 * the same source, names that are names (not "", ".", "..", no '/'),
 * paths that are absolute and canonical. A last line without its newline
 * is what a power cut leaves: it is ignored (tj_replay says so). Anything
 * else wrong refuses the whole journal with the line's number - a job
 * is never resumed from a guess.
 */
#ifndef TRANSFER_JOURNAL_H
#define TRANSFER_JOURNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define TJ_PATH_MAX      256            /* FILE_PATH_MAX, with its '\0'     */
#define TJ_NAME_MAX      256            /* FILE_NAME_MAX, with its '\0'     */
#define TJ_SOURCES_MAX   4096
#define TJ_ITEMS_MAX     1000000u       /* a bigger job is refused, in parts */
#define TJ_POOL_MAX      (96u << 20)    /* bytes of names, at most          */
#define TJ_NONE          UINT32_MAX     /* "no parent": a top item          */
#define TJ_WALKED        (UINT32_MAX - 1) /* on_change: every item is listed  */
/* The longest record: "item" and six numbers, then a name of 255 bytes
 * escaped (3 bytes each), with room to spare. */
#define TJ_LINE_MAX      1024

/* TJ_CHECK (TR5): reads each file a checksum list names and compares it
 * with the list; changes nothing. Its one source is the folder checked,
 * its `dest` the list (a file, read whole by the walk: sumlist.h); each
 * file's `sum` is the list's. A file that matches is done FOUND; one that
 * differs or is missing is `left` (DIFFERS, GONE), the job's result. */
enum tj_op { TJ_COPY = 1, TJ_MOVE = 2, TJ_DELETE = 3, TJ_CHECK = 4 };

/* What to do when a name is already taken at the destination. */
enum tj_conflict {
    TJ_ASK = 0,                         /* set it aside for the person      */
    TJ_KEEP_BOTH = 1,                   /* the copy gets a free name "x (2)" */
    TJ_REPLACE_OLDER = 2,               /* replace if the source is newer, else skip */
    TJ_REPLACE = 3,                     /* replace a file (never a folder)  */
    TJ_SKIP = 4,                        /* leave what is there              */
};

/* Job flags. */
#define TJ_VERIFY        (1u << 0)      /* read copies back (TR5)           */
#define TJ_TRASH         (1u << 1)      /* a move: into the Trash, each top
                                         * item's note written first; a
                                         * delete: in the Trash, each top
                                         * item's note removed (TR4)        */
#define TJ_RESTORE       (1u << 2)      /* a move out of the Trash: each top
                                         * item's note removed once moved   */
#define TJ_UNDO          (1u << 3)      /* undoes an ended job (TR5): a delete
                                         * of what a copy made, or a move
                                         * back; each file is compared with
                                         * its `sum` (or size and time) first
                                         * and left, with `left`, if it
                                         * changed; a name taken is left too,
                                         * never set aside                  */
#define TJ_SWEEP         (1u << 4)      /* transferk's own auto-delete of
                                         * old Trash items (a delete with
                                         * TJ_TRASH; never a program's): a
                                         * restart drops it unfinished - the
                                         * next sweep looks at the dates
                                         * again (docs/TRANSFERS.md 17)     */
#define TJ_FLAGS_KNOWN   (TJ_VERIFY | TJ_TRASH | TJ_RESTORE | TJ_UNDO | TJ_SWEEP)
#define TJ_SUM_SIZE      64             /* BLAKE2b-512                      */

enum tj_kind { TJ_FILE = 1, TJ_DIR = 2, TJ_LINK = 3 };

enum tj_state {
    TJ_WAITING = 0,                     /* to do (again, after a decision)  */
    TJ_DONE = 1,                        /* finished: see its TJ_DONE_* flags */
    TJ_ASIDE = 2,                       /* waits for the person             */
};

/* How an item was finished (several may be set). */
#define TJ_DONE_CREATED   (1u << 0)     /* the job made it new              */
#define TJ_DONE_REPLACED  (1u << 1)     /* it replaced a file that was there */
#define TJ_DONE_SKIPPED   (1u << 2)     /* left alone (a rule or a decision) */
#define TJ_DONE_MERGED    (1u << 3)     /* a folder that was there already  */
#define TJ_DONE_MOVED     (1u << 4)     /* a move: the source is gone       */
#define TJ_DONE_FOUND     (1u << 5)     /* already there whole (a resume)   */
#define TJ_DONE_DELETED   (1u << 6)     /* a delete job removed it          */
#define TJ_DONE_BY_YOU    (1u << 7)     /* with SKIPPED: the person skipped this
                                         * one file in the window (TR3); a file
                                         * so skipped may be taken back
                                         * (tj_unskip) while the job runs  */
#define TJ_DONE_KNOWN     0xFFu

/* Why an item was set aside. */
enum tj_reason {
    TJ_REASON_NONE = 0,
    TJ_REASON_CONFLICT = 1,             /* the name is taken at the destination */
    TJ_REASON_ERROR = 2,                /* an error that won't pass by itself */
    TJ_REASON_RETRIES = 3,              /* an error that came back 3 times  */
    TJ_REASON_TOO_BIG = 4,              /* more than the destination can hold in one file */
    TJ_REASON_GONE = 5,                 /* the source is no longer there    */
    TJ_REASON_SAME_NAME = 6,            /* two items of the job get one name
                                         * on this disk (Readme / README on a
                                         * disk that ignores case)          */
    TJ_REASON_BAD_NAME = 7,             /* the destination can't hold the name */
    TJ_REASON_UNREAD = 8,               /* a folder the walk couldn't list: its
                                         * contents are not in the job, so it
                                         * can only be skipped (run the job
                                         * again for them)                  */
    TJ_REASON_STOPPED = 9,              /* the person stopped this file while it
                                         * was copied (TR3): its partial copy
                                         * is gone; Retry or Skip           */
    TJ_REASON_CHANGED = 10,             /* an undo: the file changed since the
                                         * job (it is left as it is)        */
    TJ_REASON_NOT_EMPTY = 11,           /* an undo: the folder the job made
                                         * holds things it didn't make      */
    TJ_REASON_DIFFERS = 12,             /* a check: the file is not as the
                                         * list says (left, never aside)    */
    TJ_REASON_MAX = 12,
};

/* The person's choice for an item set aside. */
enum tj_decision {
    TJ_DECIDE_NONE = 0,
    TJ_DECIDE_RETRY = 1,
    TJ_DECIDE_REPLACE = 2,
    TJ_DECIDE_KEEP_BOTH = 3,
    TJ_DECIDE_SKIP = 4,
    TJ_DECIDE_REPLACE_OLDER = 5,        /* replace only if older (judged then) */
    TJ_DECIDE_MAX = 5,
};

enum tj_end { TJ_END_FINISHED = 1, TJ_END_CANCELLED = 2, TJ_END_FAILED = 3 };

struct tj_item {
    uint32_t parent;                    /* TJ_NONE for a top item           */
    uint32_t top;                       /* which source it came from        */
    uint32_t name;                      /* in the pool: at the source       */
    uint32_t dest_name;                 /* in the pool: at the destination  */
    uint64_t size;                      /* bytes (files), as the walk saw it */
    int64_t  mtime;                     /* seconds, as the walk saw it      */
    uint8_t  kind;                      /* enum tj_kind                     */
    uint8_t  state;                     /* enum tj_state                    */
    uint8_t  reason;                    /* enum tj_reason, while aside      */
    uint8_t  decision;                  /* enum tj_decision, pending        */
    uint8_t  done;                      /* TJ_DONE_* flags                  */
    uint8_t  tries;                     /* passing errors so far (not kept) */
    bool     tried;                     /* a `try` record: its rename was
                                         * about to happen                  */
    int16_t  error;                     /* the error (positive errno)       */
    /* For a conflict: what was at the destination name when the item was
     * set aside. A decision is carried out only if it is still that
     * (docs/TRANSFERS.md section 10, I5): else the person is asked again. */
    uint64_t seen_size;
    int64_t  seen_mtime;
    uint8_t  seen_kind;                 /* enum tj_kind there, 0 not known (K815) */
    uint32_t sum;                       /* its slot in j->sums, TJ_NONE      */
    bool     keep;                      /* an undo's move back: a folder that
                                         * was there before the job - made
                                         * again where it goes back to, never
                                         * removed from where it is (TR5)   */
    bool     has_old;                   /* an `old` record names it          */
    bool     later;                     /* the person sent it to the end of
                                         * the queue (`later`, K816)        */
};

/* A replaced file's name in the Trash (`old`). */
struct tj_old {
    uint32_t id;
    uint32_t name;                      /* in the pool                      */
};

#define TJ_DEPTH_MAX  128               /* levels below a source ("/x" each
                                         * in a 256-byte path)              */
#define TJ_VOLUME_MAX 96                /* a volume's identity text, with '\0' */

/* Records waiting to be written: the engine appends them to the file. */
struct tj_out {
    char   *data;
    size_t  size, capacity;
    unsigned records;                   /* lines in `data`                  */
    bool    failed;                     /* out of memory: a record was lost */
};

struct tj_job {
    uint8_t  op, conflict;
    uint32_t flags;
    uint64_t id;                        /* the job's number (its file name) */
    uint32_t who_uid, who_agent;        /* who asked (agent 0: the person)  */
    bool     who_set;
    char     dest_volume[TJ_VOLUME_MAX];
    char   (*source_volumes)[TJ_VOLUME_MAX];   /* one per source, "" unknown */
    char     dest[TJ_PATH_MAX];
    char   (*sources)[TJ_PATH_MAX];
    char   (*source_as)[TJ_NAME_MAX];   /* per source, "" = its own name    */
    uint32_t source_count, source_capacity;
    struct tj_item *items;
    uint32_t count, capacity;
    char    *pool;                      /* names, each with its '\0'        */
    uint32_t pool_size, pool_capacity;
    bool     walked;
    uint8_t  ended;                     /* enum tj_end, or 0                */
    int16_t  end_error;                 /* TJ_END_FAILED: the errno (K1455) */
    bool     recording;                 /* changes go to `out` as records   */
    bool     cut;                       /* tj_replay: the last line was cut
                                         * (a power cut): write it whole
                                         * before appending again           */
    struct tj_out out;
    /* The files' checksums (`sum`; an item's slot is its `sum`) and the
     * replaced files' names in the Trash (`old`; few, in record order). */
    uint8_t (*sums)[TJ_SUM_SIZE];
    uint32_t sum_count, sum_capacity;
    struct tj_old *olds;
    uint32_t old_count, old_capacity;
    bool     olds_unsorted;             /* not by id (tj_old_name scans)    */
    uint64_t undoes;                    /* an undo: the job it undoes (0)   */
    uint64_t undone_by;                 /* ended: the undo made for it (0)  */
    /* Counts kept up to date by every change. */
    uint32_t waiting, done, aside;
    /* Told of each item whose state changed (set aside, decided, done),
     * after the change, in the thread that made it; TJ_NONE: every item
     * went (tj_clear_items); TJ_WALKED: every item is listed now
     * (tj_set_walked; ids are below TJ_ITEMS_MAX, so neither is an item).
     * transferk keeps its list of waiting files by it without reading the
     * job from another thread. NULL: nobody; not called while tj_replay
     * reads a journal. */
    void (*on_change)(void *arg, uint32_t id);
    void *change_arg;
};

/* A new, empty job: no sources, no items. Records its first two lines
 * (when `record`). 0 or -EINVAL (an unknown op, rule or flag; `dest` not
 * absolute and canonical) / -ENOMEM. */
int  tj_init(struct tj_job *j, enum tj_op op, enum tj_conflict conflict, uint32_t flags,
             uint64_t id, const char *dest, bool record);
void tj_free(struct tj_job *j);

/* Changes; each records itself when the job records. -EINVAL for an id
 * out of range, a parent that isn't a folder of the same source, a name
 * that isn't one, a state change that makes no sense (done twice);
 * -E2BIG past TJ_SOURCES_MAX / TJ_ITEMS_MAX / TJ_POOL_MAX; -ENOMEM. */
int  tj_add_source(struct tj_job *j, const char *path);
int  tj_add_item(struct tj_job *j, uint32_t parent, uint32_t top, enum tj_kind kind,
                 uint64_t size, int64_t mtime, const char *name, uint32_t *id_out);
int  tj_set_walked(struct tj_job *j);
int  tj_set_done(struct tj_job *j, uint32_t id, uint32_t flags);
/* A move's item that is done (not moved by one rename) has lost its
 * source: TJ_DONE_MOVED is added. -EINVAL if the job isn't a move, the
 * item isn't done, or it is moved already. */
int  tj_set_moved(struct tj_job *j, uint32_t id);
int  tj_set_who(struct tj_job *j, uint32_t uid, uint32_t agent);
/* `index` a source's, or TJ_NONE for the destination; `text` printable,
 * shorter than TJ_VOLUME_MAX. */
int  tj_set_volume(struct tj_job *j, uint32_t index, const char *text);
int  tj_set_tried(struct tj_job *j, uint32_t id);
int  tj_set_aside(struct tj_job *j, uint32_t id, enum tj_reason reason, int error,
                  uint64_t seen_size, int64_t seen_mtime);
/* The same, with the kind of what is at the destination (K815; 0 not
 * known): the window then offers only the choices that can work there. */
int  tj_set_aside_seen(struct tj_job *j, uint32_t id, enum tj_reason reason, int error,
                       uint64_t seen_size, int64_t seen_mtime, uint8_t seen_kind);
int  tj_set_decision(struct tj_job *j, uint32_t id, enum tj_decision decision);
int  tj_set_dest_name(struct tj_job *j, uint32_t id, const char *name);
/* The person takes back their Skip of one file (TJ_DONE_SKIPPED |
 * TJ_DONE_BY_YOU, not a folder) while the job hasn't ended: it waits
 * again. -EINVAL otherwise. */
int  tj_unskip(struct tj_job *j, uint32_t id);
/* The person's Last (K816): a waiting file (not a folder) of a job that
 * hasn't ended goes to the end of the queue; recorded once (a file sent
 * again is 0, no record). -EINVAL otherwise. The engine (te_set_later)
 * calls it; te_open sends every such file to the end again. */
int  tj_set_later(struct tj_job *j, uint32_t id);
int  tj_set_end(struct tj_job *j, enum tj_end end);
/* The job failed with errno `error` (1..4095): it ends (K1455), so a
 * restart lists it as failed instead of running it again. -EINVAL if it
 * has ended already or the error is out of range. */
int  tj_set_failed(struct tj_job *j, int error);
/* A file's checksum (TR5): once per item, a file only. */
int  tj_set_sum(struct tj_job *j, uint32_t id, const uint8_t sum[TJ_SUM_SIZE]);
/* Its checksum, or NULL. */
const uint8_t *tj_sum(const struct tj_job *j, uint32_t id);
/* The Trash name of the file item `id` replaced: once, a done item with
 * TJ_DONE_REPLACED; in an undo job, any item but a folder (the file to
 * restore once the item is gone). */
int  tj_set_old(struct tj_job *j, uint32_t id, const char *name);
/* Its Trash name, or NULL. */
const char *tj_old_name(const struct tj_job *j, uint32_t id);
/* An undo job (TJ_UNDO) leaves a waiting item as it is: done, skipped,
 * with the reason (TJ_REASON_CONFLICT a name taken, TJ_REASON_GONE,
 * TJ_REASON_CHANGED, TJ_REASON_ERROR with `error`). */
int  tj_set_left(struct tj_job *j, uint32_t id, enum tj_reason reason, int error);
/* An undo's move back (TJ_UNDO, TJ_MOVE): folder `id` was there before
 * the job, so it is made again (or merged into) where it goes back to,
 * never moved by one rename, and never removed. Once. */
int  tj_set_keep(struct tj_job *j, uint32_t id);
/* An undo job's original (once, before its end); an ended job's undo
 * (once, after its end). Not 0, not the job itself. */
int  tj_set_undoes(struct tj_job *j, uint64_t job);
int  tj_set_undone(struct tj_job *j, uint64_t by);
/* Source `index`'s name at the destination (`as`): once each, after the
 * sources and before any item, not for a delete. */
int  tj_set_source_name(struct tj_job *j, uint32_t index, const char *name);
/* Forget every item (a walk that was cut short is done again). Not a
 * record: the journal is written whole afterwards (tj_write_all). */
void tj_clear_items(struct tj_job *j);

/* An item's names. */
const char *tj_name(const struct tj_job *j, uint32_t id);
const char *tj_dest_name(const struct tj_job *j, uint32_t id);

/* The item's full path at the source (its source's folder, then the
 * source names) or at the destination (the destination folder, then the
 * destination names). 0 or -ENAMETOOLONG (never a cut-off path) /
 * -EINVAL (no such item). */
int  tj_source_path(const struct tj_job *j, uint32_t id, char *out, size_t size);
int  tj_dest_path(const struct tj_job *j, uint32_t id, char *out, size_t size);

/* Read a journal's bytes into `j` (which tj_replay sets up itself: no
 * tj_init before it). 0, with *truncated set when a last line without its
 * newline was ignored; -EINVAL with *bad_line (1 = the first) for
 * anything else wrong; -E2BIG, -ENOMEM. On failure `j` holds nothing (no
 * tj_free needed). The job does not record afterwards until the caller
 * sets `recording`. */
int  tj_replay(struct tj_job *j, const char *data, size_t size, bool *truncated,
               uint32_t *bad_line);

/* The whole job as records, from its first line on, into j->out
 * (emptied first): what a journal is rewritten with when it is made
 * smaller, or when a resumed job starts a new one. 0 or -ENOMEM. */
int  tj_write_all(struct tj_job *j);

/* Empty j->out (after its records were written). */
void tj_out_clear(struct tj_job *j);

/* Is `name` one name a file can have ("" "." ".." and '/' are not;
 * shorter than TJ_NAME_MAX)? Is `path` absolute and canonical? */
bool tj_name_ok(const char *name);
bool tj_path_ok(const char *path);

#endif
