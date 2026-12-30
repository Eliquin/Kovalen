/*
 * batch.h - a list of copies, moves or deletes, done through transferk
 * (TR4; docs/TRANSFERS.md section 14).
 *
 * Programs hand transferk work as jobs of at most TJ_SOURCES_MAX sources
 * from at most TX_SOURCE_FOLDERS_MAX folders. What a person selects is
 * any list: a search's results come from many folders, an Undo puts
 * things back into several. tb_run takes such a list, sorts it into
 * groups (one source folder, one destination, one op, rule and flags),
 * runs each group as transferk jobs one after the other, follows each
 * until it ends, waits for the person or pauses, and reads back where
 * every item went (TX_FILTER_TOPS). Files, the desktop and the `transfer`
 * command use it; it is in the app SDK with the client library.
 *
 *     struct tb_item items[2] = {
 *         { .source = "/home/me/a.txt", .dest = "/disk", .op = TJ_COPY,
 *           .conflict = TJ_ASK },
 *         { .source = "/home/me/photos", .dest = "/disk", .op = TJ_COPY,
 *           .conflict = TJ_ASK },
 *     };
 *     struct tb_batch b = { .items = items, .count = 2 };
 *     tb_run(&client, &b);       b.waiting: how many wait for the person
 *
 * Each item's result is its own (done, landed); the batch's sums are in
 * the batch. A refusal or a failed job is told to `note` (if set) with
 * its reason in words, and counted in `failures`; the other groups go
 * on. tb_run stops early only when transferk stops answering, or when
 * `cancelled` says so (the job followed is cancelled first).
 *
 * With `queue_only` each job is handed to transferk and not followed:
 * tb_run returns once all are queued (the `transfer` command without
 * --wait); the items' `done` stays false and only `asked`, `jobs` and
 * on_job say what happened.
 *
 * The caller's thread does all of it (it blocks: a program runs it on a
 * worker). One tc_client per batch; tb_run sets its on_progress while it
 * runs and clears it at the end.
 */
#ifndef TRANSFER_BATCH_H
#define TRANSFER_BATCH_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "transfer/client.h"

struct tb_item {
    /* In. */
    const char *source;                 /* absolute path                    */
    const char *dest;                   /* folder; "" or NULL: a delete, a  */
                                        /* Move to Trash                    */
    const char *name;                   /* its name at dest (NULL or "":    */
                                        /* its own); required with          */
                                        /* TJ_RESTORE                       */
    uint8_t     op, conflict;           /* enum tj_op, enum tj_conflict     */
    uint32_t    flags;                  /* TJ_VERIFY, TJ_TRASH, TJ_RESTORE  */
    /* Out. */
    bool        done;                   /* done completely (not skipped,    */
                                        /* not waiting)                     */
    bool        asked;                  /* transferk was asked (no refusal) */
    char        landed[TJ_NAME_MAX];    /* once done: its name at dest (in  */
                                        /* the Trash, for a Move to Trash)  */
};

struct tb_batch {
    struct tb_item *items;
    size_t          count;
    /* Optional. Progress of the job followed: `before_*` are the earlier
     * jobs' sums, so a caller can show the whole batch. */
    void          (*on_progress)(void *arg, const struct tx_progress *p,
                                 uint64_t before_bytes, uint32_t before_items);
    /* The file or folder transferk works on now, by name, for a copy box:
     * looked up (TX_FILES) when the item changes, at most four times a
     * second; `item` transferk's index (TJ_NONE: none now), `name` "" when
     * it can't be told (the caller then says less, never a guess). */
    void          (*on_current)(void *arg, uint32_t item, const char *name);
    bool          (*cancelled)(void *arg);              /* asked to stop?  */
    void          (*note)(void *arg, const char *what, const char *why);
    /* Each job transferk took, with the items it holds (at[0..n-1]). */
    void          (*on_job)(void *arg, uint64_t job, struct tb_item *const *at, uint32_t n);
    void           *arg;
    bool            queue_only;         /* hand the jobs over, don't follow */

    /* Out: the sums of every job. */
    uint64_t        bytes;              /* copied                           */
    uint32_t        items_done;         /* files and folders, every level   */
    uint32_t        tops_done;          /* items of the list done           */
    uint32_t        renamed;            /* a copy or move landed under      */
                                        /* another name than the one asked  */
                                        /* for (its own, or `name`): taken, */
                                        /* kept both                        */
    uint32_t        waiting;            /* set aside for the person         */
    uint32_t        failures;           /* refusals and failed jobs         */
    bool            paused;             /* a job paused (by itself or by    */
    char            paused_why[TX_TEXT_MAX];    /* the person)             */
    bool            was_cancelled;
    uint64_t        last_job;           /* transferk's id of the last job   */
    uint32_t        jobs;               /* jobs transferk took              */
};

/* Run the batch (see above). 0, -ECANCELED when cancelled, -ENOMEM, or
 * the error that made transferk unreachable (the rest left undone). */
int tb_run(struct tc_client *c, struct tb_batch *b);

/* on_current's lookup: the name of item `want` of job `job` (the item
 * worked on, tx_progress.current), by TX_FILTER_ITEM (K931): whatever
 * comes before it in the list. Into `name` (cut to `size`); "" when it
 * can't be told. */
void tb_current_name(struct tc_client *c, uint64_t job, uint32_t want, char *name,
                     size_t size);

/*
 * The name a copy should have so that nothing waits: in its own folder
 * "x - Copy", "x - Copy (2)" ...; elsewhere `rename`: "x (2)", "x (3)"
 * ... when "x" is taken - a folder too (transferk's keep-both would
 * merge a folder into the one there). Into `out` (TJ_NAME_MAX); false:
 * keep its own name (elsewhere and not `rename`, or no free name found:
 * keep-both still gives a new one).
 */
bool tb_free_name(const char *source, const char *dest, bool rename, char *out);

#endif
