/*
 * engine.h - the transfer engine: carries out a job (user/transfer/
 * journal.h) on the disks, file by file, never waiting in the middle
 * (docs/TRANSFERS.md sections 3, 4 and 10).
 *
 * WHAT IT DOES
 *   - walks the sources once (the journal's `walk`), checking on the way
 *     what would fail later: names the destination can't hold, two names
 *     that are one on a disk that ignores case, files too big for it, a
 *     folder copied into itself, and whether everything fits;
 *   - copies each file to a temporary `.kt-JOB-ITEM.kpart` beside its
 *     place, syncs it, sets its time and permissions, reads it back from
 *     the disk itself to compare checksums (BLAKE2b) when the job
 *     verifies (always for a move), writes a `try` record, then renames it
 *     into place - a rename that never replaces, so a name taken meanwhile
 *     becomes a conflict, never an overwrite;
 *   - a move on one volume is one rename; across volumes it is the copy,
 *     then (C1) the destination folder synced, `done` synced, the source
 *     checked unchanged and deleted, then `moved`;
 *   - sets aside what fails for one file (a conflict, a lasting error, an
 *     error that came back TP_TRIES times) and goes on; pauses the whole
 *     job for what would fail for every file (the destination full or
 *     gone, eight destination failures in a row, a volume that is not the
 *     one the job started on);
 *   - carries out the person's decisions for what was set aside, judged
 *     again against what is at the name now (I5, I6).
 *
 * HOW IT TOUCHES THE DISKS
 * Only through `struct te_fs`: on Kovalen, engine_kovalen.c, with every
 * name opened below a folder handle (SYS_FILE_BENEATH, never followed
 * out); in the host test, an in-memory disk that can fail any call. The
 * engine itself makes no system call, so every rule above is tested on
 * the host, with the sanitizers.
 *
 * THREADS
 * te_run runs on the caller's thread and owns the job (one owner thread,
 * section 10). If the backend offers threads, each file's data goes
 * through a pipeline: a reader thread fills TE_PIPE_SLOTS buffers of
 * TE_PIPE_CHUNK bytes and hashes them while the caller's thread writes
 * the ones before (pipeline.c). te_request_pause and te_request_cancel
 * may be called from any thread.
 */
#ifndef TRANSFER_ENGINE_H
#define TRANSFER_ENGINE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "transfer/journal.h"
#include "transfer/policy.h"

#define TE_PIPE_SLOTS      4
#define TE_PIPE_CHUNK      (1u << 20)
/* Pause after this many destination failures in a row (I3). */
#define TE_BREAKER         8
/* The journal is synced at least this often, or every TE_SYNC_FILES
 * records' files (section 4). `try` and a move's `done` are synced at
 * once. */
#define TE_SYNC_MS         1000u
#define TE_SYNC_FILES      64u
#define TE_HASH_SIZE       64              /* BLAKE2b-512                    */

/* What is at a name (lstat: a link is itself). */
struct te_stat {
    uint8_t  kind;                          /* enum tj_kind; 0 for a device etc. */
    uint64_t size;
    int64_t  mtime;
    uint32_t mtime_ns;
    uint32_t mode;                          /* FILE_MODE_* bits             */
};

/* What a volume is and can hold. */
struct te_volume {
    /* Its identity: "PLACE:TYPE:LABEL:SIZE:SERIAL" on Kovalen (K812). With
     * a serial number (8 hex digits, not 0) PLACE is "*" and is never
     * compared (te_volume_match: a stick may come back as usb1 for usb0,
     * audit 16); without one it is the device ("ram" for none). */
    char     id[TJ_VOLUME_MAX];
    uint64_t free_bytes;
    uint64_t max_file;                      /* the largest file (FAT: 4 GiB - 1) */
    uint32_t time_step;                     /* seconds its times keep (2 on FAT) */
    bool     case_blind;                    /* README and Readme are one name */
    bool     links;                         /* it has symbolic links        */
    bool     modes;                         /* it keeps permissions         */
    bool     fat_names;                     /* FAT's rules for names        */
    bool     read_only;
};

/*
 * The disk side. Every call returns 0 (or a count) or a negative errno.
 * `base` is a folder handle from open_base; `rel` is a path below it,
 * never "", never with "..", and its last part is never followed. A
 * handle is an int the backend gives out.
 */
struct te_fs {
    void *ctx;
    int  (*open_base)(void *ctx, const char *abs_path, int *out);
    int  (*lstat)(void *ctx, int base, const char *rel, struct te_stat *out);
    /* For reading; `from_media`: the disk's bytes, not a cache's (K4). */
    int  (*open_read)(void *ctx, int base, const char *rel, bool from_media, int *out);
    /* The same, from the disk (K4), but only if `rel` is still the very
     * file `same_as` (a handle this backend gave) is open on: -ESTALE if
     * the name now holds another file (K811). */
    int  (*open_read_same)(void *ctx, int base, const char *rel, int same_as, int *out);
    /* A new file for writing (exclusive: -EEXIST if the name is taken),
     * private from its creation (0600 where the volume keeps modes: no
     * other account may open it while it is written, audit 16). */
    int  (*create)(void *ctx, int base, const char *rel, int *out);
    /* A folder, to list it (read_dir) or to sync it. `rel` NULL: `base`. */
    int  (*open_dir)(void *ctx, int base, const char *rel, int *out);
    /* The next name in a folder (not "." or ".."): 1, 0 at the end. */
    int  (*read_dir)(void *ctx, int dir, char name[TJ_NAME_MAX]);
    long (*read)(void *ctx, int handle, uint64_t offset, void *buffer, size_t size);
    long (*write)(void *ctx, int handle, uint64_t offset, const void *data, size_t size);
    int  (*sync)(void *ctx, int handle);
    int  (*fstat)(void *ctx, int handle, struct te_stat *out);
    int  (*set_mtime)(void *ctx, int handle, int64_t seconds, uint32_t ns);
    int  (*close)(void *ctx, int handle);
    int  (*mkdir)(void *ctx, int base, const char *rel);
    /* The same, the folder 0700 from the create on (K1459: SYS_FILE_
     * BENEATH's MKDIR with FILE_PRIVATE); a volume that keeps no modes
     * makes it as mkdir does. What a job's copied folders are made with. */
    int  (*mkdir_private)(void *ctx, int base, const char *rel);
    /* Never replaces: -EEXIST. */
    int  (*rename)(void *ctx, int base, const char *from, const char *to);
    /* Replaces `to` only if it is a file with expect's size and time
     * (-ESTALE otherwise, -ELOOP for a link): SYS_FILE_REPLACE's EXPECT. */
    int  (*replace)(void *ctx, int base, const char *from, const char *to,
                    const struct te_stat *expect);
    int  (*unlink)(void *ctx, int base, const char *rel);
    /* K820: unlink, and rename (never replacing), of a file that must
     * still have expect's size and time, judged with the change itself
     * (the kernel's FILE_BENEATH_UNLINK/RENAME with an expectation):
     * -ESTALE when it changed or is gone, -ELOOP for a link. What an undo
     * and a move's source deletion use, so a file changed after it was
     * checked is never acted on. With expect->kind TJ_LINK, unlink_known
     * removes `rel` only while it is still a link whose target has
     * expect's size (the kernel's FILE_UNLINK_LINK; -ESTALE else): how a
     * link at the destination is replaced (K1453). */
    int  (*unlink_known)(void *ctx, int base, const char *rel, const struct te_stat *expect);
    int  (*rename_known)(void *ctx, int base, const char *from, const char *to,
                         const struct te_stat *expect);
    int  (*rmdir)(void *ctx, int base, const char *rel);
    int  (*symlink)(void *ctx, int base, const char *rel, const char *target);
    /* The target, with its '\0': its length. */
    long (*readlink)(void *ctx, int base, const char *rel, char *out, size_t size);
    int  (*chmod)(void *ctx, int base, const char *rel, uint32_t mode);
    int  (*volume)(void *ctx, int base, struct te_volume *out);
    /* Optional (NULL: a replace is SYS_FILE_REPLACE, the old file gone):
     * put the file at `rel` in the person's Trash, so Replace can be
     * undone (owner, 26 December 2026): named, and noted as coming from,
     * `as_rel` (its real name; `rel` is the job's hidden one). Its name in
     * the Trash goes to `name` (TJ_NAME_MAX bytes: the journal's `old`). */
    int  (*trash)(void *ctx, int base, const char *rel, const char *as_rel, char *name);
    /* The Trash's notes (TJ_TRASH, TJ_RESTORE; docs/TRANSFERS.md section
     * 14), NULL where there is no Trash (then such a job can't open):
     * write `name`'s note - where it came from (`origin`, absolute) and
     * when - whole and durable, over a stale one; remove `name`'s note
     * (0 if there was none); remove every note whose file is gone. */
    int  (*trash_note)(void *ctx, const char *name, const char *origin);
    int  (*trash_unnote)(void *ctx, const char *name);
    int  (*trash_tidy)(void *ctx);
    /* The journal: append, and make what was appended durable. */
    int  (*journal_write)(void *ctx, const char *data, size_t size);
    int  (*journal_sync)(void *ctx);
    /* Start the journal over with `data` (safe saving: the old one stays
     * whole until the new one is): after a walk that a crash cut short. */
    int  (*journal_replace)(void *ctx, const char *data, size_t size);
    uint64_t (*now_ms)(void *ctx);
    /* Wait up to `ms` (woken early by te_request_*: it may return sooner). */
    void (*sleep_ms)(void *ctx, uint64_t ms);
    /* Optional threads (NULL: no pipeline, one thread copies). */
    int  (*thread_start)(void *ctx, int (*fn)(void *), void *arg, void **thread);
    int  (*thread_join)(void *ctx, void *thread);
    /* One lock and one condition the pipeline waits on. */
    void (*lock)(void *ctx);
    void (*unlock)(void *ctx);
    void (*wait)(void *ctx);                /* lock held; may wake spuriously */
    void (*wake_all)(void *ctx);
};

enum te_result {
    TE_FINISHED = 1,        /* everything done; the job ended               */
    TE_WAITING_FOR_YOU = 2, /* the rest is done; items wait for decisions   */
    TE_PAUSED = 3,          /* the whole job waits (te_engine.pause_error)  */
    TE_CANCELLED = 4,       /* cancelled; the job ended                     */
    TE_FAILED = 5,          /* the engine itself failed (te_engine.error)   */
};

struct te_progress {
    uint64_t bytes_total, bytes_done;
    uint32_t items_total, items_done, items_aside;
    uint32_t current;       /* the item being worked on, or TJ_NONE        */
    /* The current file: its size, and bytes_done when it began (so its
     * own progress is bytes_done - current_base). */
    uint64_t current_size, current_base;
};

struct te_engine {
    struct tj_job *job;
    const struct te_fs *fs;
    /* Folder handles: the destination; each source's parent; for a move,
     * the folder both a source and the destination are below (one rename
     * moves within it), and each source's path below it. */
    int dest_base;
    int *src_base, *move_base;
    /* Sources in one folder share its handles (a program has 128): the
     * first source of each folder owns them, the rest point at it. */
    uint32_t *base_owner;
    char (*move_from)[TJ_PATH_MAX];         /* a source, below move_base    */
    char (*move_to)[TJ_PATH_MAX];           /* the destination, below it ("" = itself) */
    bool *same_volume;                      /* per source: a move is a rename */
    struct te_volume dest_vol;
    struct te_volume *src_vol;
    uint64_t *retry_at;                     /* per item: not before (ms)    */
    uint32_t retry_size;                    /* items retry_at holds         */
    uint8_t *buffers;                       /* TE_PIPE_SLOTS x TE_PIPE_CHUNK */
    /* Control from any thread. */
    volatile uint32_t pause_request, cancel_request;
    /* Why it stopped. */
    int  pause_error;                       /* positive errno, TE_PAUSED    */
    char pause_text[160];
    int  error;                             /* TE_FAILED                    */
    unsigned dest_failures;                 /* in a row (the breaker)       */
    bool wrong_volume;                      /* te_open found another volume */
    /* Where each item lands, by its path below the destination (C5: the
     * job never replaces or merges into what it made itself). */
    bool resumed;                           /* opened on a job with items   */
    uint32_t *index_id, *index_hash;
    uint32_t index_size, index_used;
    uint32_t specials;                      /* devices and such: not copied */
    uint32_t kept_sources;                  /* a move left these sources (changed, or
                                             * their deletion failed)       */
    uint32_t warnings;                      /* times or permissions not kept */
    char     replaced_name[TJ_NAME_MAX];    /* the last Replace's old file, in
                                             * the Trash ("": none) - its `old` */
    bool     undo_known;                    /* K820: an undo's move back by    */
    uint32_t undo_known_id;                 /* rename of this item renames only */
    struct te_stat undo_known_stat;         /* the file checked, as it was     */
    uint64_t last_sync_ms;
    unsigned unsynced;
    uint32_t retry_base_ms;                 /* TP_RETRY_BASE_MS; tests: less */
    struct te_progress progress;
    void (*on_progress)(void *arg, const struct te_progress *p);
    void *progress_arg;
    /* At the start of every pass over the items, and before the next
     * item after te_request_actions, in te_run's thread: the one place
     * where its owner may change the job while it runs (the person's
     * decisions, tj_set_decision; per-file Skip, Undo and Last, TR3).
     * True: it changed something, so another pass follows. NULL:
     * nothing. */
    bool (*at_pass)(void *arg);
    void *pass_arg;
    /* One file, from any thread (TR3, the window's per-file buttons):
     * stop_item is the item asked to stop + 1 (0: none), honoured only
     * while that item is item_now (TJ_NONE between items): its copy ends
     * at the next piece, its partial copy is removed, and it is set aside
     * as TJ_REASON_STOPPED - or skipped (TJ_DONE_SKIPPED | TJ_DONE_BY_YOU)
     * with stop_skip. actions_pending: at_pass is called again before the
     * next item, not only at the next pass. */
    volatile uint32_t item_now, stop_item, stop_skip, actions_pending;
    /* Files the person sent to the end ("Last"): run after every other
     * item that can run. In memory only: after a restart the walk's order
     * holds again. */
    uint8_t *later;
    uint32_t later_size, later_count;       /* later_count: files ever sent */
    bool later_any;
};

/* A pause, a cancel, or a stop of the file being worked on: the copy
 * loops end at the next piece with -EINTR. */
static inline bool te_stopping(const struct te_engine *e)
{
    uint32_t s = __atomic_load_n(&e->stop_item, __ATOMIC_ACQUIRE);
    return __atomic_load_n(&e->pause_request, __ATOMIC_ACQUIRE) != 0 ||
           __atomic_load_n(&e->cancel_request, __ATOMIC_ACQUIRE) != 0 ||
           (s != 0 && s - 1 == __atomic_load_n(&e->item_now, __ATOMIC_ACQUIRE));
}

/* Ready an engine for `job` (made with tj_init, with its sources, or read
 * back with tj_replay) on `fs`: opens the folders, reads the volumes,
 * records them (or, on a resume, checks they are the same: a different
 * volume pauses the job). 0, or a negative errno with nothing kept. */
int  te_open(struct te_engine *e, struct tj_job *job, const struct te_fs *fs);
/* Run until the job is finished, waits for decisions, pauses, is
 * cancelled, or fails. May be called again after a pause or after
 * decisions (tj_set_decision) to go on. */
enum te_result te_run(struct te_engine *e);
void te_close(struct te_engine *e);

/* From any thread: stop at the next safe point (between pieces of a
 * file). te_run then returns TE_PAUSED (pause_error 0) or TE_CANCELLED. */
void te_request_pause(struct te_engine *e);
void te_request_cancel(struct te_engine *e);
/* From any thread: stop item `id` if it is the one being worked on
 * (skip: skip it rather than set it aside). Ignored if it isn't, or
 * when it has ended by the time the copy looks. */
void te_request_stop(struct te_engine *e, uint32_t id, bool skip);
/* From any thread: call at_pass before the next item (and once more
 * after an item becomes current, before its work begins). */
void te_request_actions(struct te_engine *e);
/* From any thread: the item being worked on, or TJ_NONE. Read it AFTER
 * te_request_actions: if it is the item the actions were about, they may
 * come too late for it (te_request_stop it). */
uint32_t te_item_now(const struct te_engine *e);
/* In te_run's thread (from at_pass) or while it doesn't run: send a
 * waiting file to the end of the queue, and record it in the journal
 * (tj_set_later, K816: te_open sends it there again after a restart).
 * 0, -EINVAL (no such waiting file or link), -ENOMEM. */
int  te_set_later(struct te_engine *e, uint32_t id);

/* Is the volume a job recorded (`recorded`) the one seen now (`now_id`)?
 * The same id; or, when both end in a real serial number, the same after
 * the first ':' (the place part, which a returning stick may not get back,
 * and which ids recorded before audit 16 still hold). */
bool te_volume_match(const char *recorded, const char *now_id);

/* The temporary name of item `id` of job `job_id` (".kt-JOB-ITEM.kpart"). */
void te_temp_name(uint64_t job_id, uint32_t id, char *out, size_t size);

/* pipeline.c: copy `size` bytes from `in` to `out` (both handles of
 * e->fs), hashing what was read into `hash` (NULL: no hash). Uses the
 * reader thread when the backend has threads. 0, or the first error (a
 * short or long read: -EAGAIN - the file changed while it was read;
 * a pause or cancel asked for: -EINTR), with *at_dest saying whether it
 * came from writing. */
struct blake2b;
int  te_copy_data(struct te_engine *e, int in, int out, uint64_t size, struct blake2b *hash,
                  bool *at_dest);

#endif
