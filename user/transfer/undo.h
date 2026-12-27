/*
 * undo.h - the undo of an ended transfer job, as jobs of its own (TR5;
 * docs/TRANSFERS.md section 15).
 *
 * WHY HERE. transferk makes an undo from an ended job's journal: which
 * files go, which come back, which folders stay. That decision is the
 * part that could destroy something the person made, so it is a pure
 * function of the journal, apart from the service: the host tests run it
 * against the engine on the in-memory disk, the fuzzers feed it hostile
 * journals, and transferk only queues what it builds.
 *
 * WHAT IT BUILDS. Every job it builds has TJ_UNDO, so the engine checks
 * each file before it deletes it or moves it back and leaves (`left`) a
 * changed or gone one, or one whose name is taken, never asking:
 *   - a copy: one TJ_DELETE of what it made (its files, links and the
 *     folders it made; FOUND files are its own from before a crash). The
 *     files it replaced come back later (tu_plan_put_back).
 *   - a move: a TJ_MOVE back per folder the sources came from, under the
 *     old names. A folder that was there before the job (merged into)
 *     is `keep`: made again where it goes back to, never removed.
 *   - a Move to Trash: a Restore (TJ_RESTORE) per folder the items came
 *     from, of the items it put in the Trash, under their old names.
 *   - after an undo has ended: a Restore of each file the original
 *     replaced, now that its replacement has gone (tu_plan_put_back).
 * A delete (Empty Trash too) is for good: refused, with the reason. So
 * are an undo, a Restore, a job undone already, and a job that made
 * nothing.
 */
#ifndef TRANSFER_UNDO_H
#define TRANSFER_UNDO_H

#include <stdbool.h>
#include <stdint.h>
#include "transfer/journal.h"

enum tu_kind {
    TU_DELETE = 1,                      /* the undo of a copy               */
    TU_MOVE_BACK,                       /* the undo of a move               */
    TU_RESTORE,                         /* the undo of a Move to Trash      */
    TU_PUT_BACK,                        /* replaced files, after an undo    */
};

/* One job to build: its destination and its members (source indices of
 * the original, or for TU_PUT_BACK item ids of the ended undo). */
struct tu_job {
    char     dest[TJ_PATH_MAX];
    uint32_t first, count;              /* in tu_plan.members               */
};

struct tu_plan {
    uint8_t  kind;                      /* enum tu_kind                     */
    struct tu_job *jobs;
    uint32_t job_count;
    uint32_t *members;
    uint32_t member_count;
};

/* Plan the undo of ended job `done` (read back from its journal). NULL:
 * planned (*err 0; p->job_count jobs, at least one); else the refusal in
 * words, *err the errno (-EINVAL: can't be undone, -ENOMEM). */
const char *tu_plan(const struct tj_job *done, struct tu_plan *p, int *err);
/* Plan the Restores of the files ended undo job `undo` removed or moved
 * back whose originals the first job had replaced (their `old`): 0, and
 * p->job_count may be 0 (nothing to put back); -ENOMEM. */
int  tu_plan_put_back(const struct tj_job *undo, struct tu_plan *p);
void tu_plan_free(struct tu_plan *p);
/* Where item `id` of `j` is: on its source side (its source's path and
 * the names below it), or with `dest` under the job's destination by the
 * names it got there. 0, -EINVAL, -ENAMETOOLONG. */
int  tu_item_path(const struct tj_job *j, uint32_t id, bool dest, char *out, size_t size);
/* Build job `index` of plan `p` made from `from` into `out` (tj_free it):
 * number `id`, asked by account `uid`, the Trash's files folder
 * `trash_files` (TU_RESTORE and TU_PUT_BACK; else unused), recording
 * when `record`. 0 or a negative errno (out freed). */
int  tu_build(const struct tj_job *from, const struct tu_plan *p, uint32_t index, uint64_t id,
              uint32_t uid, const char *trash_files, bool record, struct tj_job *out);

#endif
