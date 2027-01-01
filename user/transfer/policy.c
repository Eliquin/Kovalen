/*
 * policy.c - what an error means, when to try again, what to do with a
 * name that is taken. What and why: policy.h; the behaviour it serves:
 * docs/TRANSFERS.md, section 3.
 */
#ifdef TRANSFER_HOST
#include <errno.h>
#include <stdio.h>
#include <string.h>
#else
#include "kovalen.h"
#endif
#include "transfer/policy.h"

enum tp_class tp_classify(int error, bool at_destination)
{
    switch (error) {
    /* The destination as a whole can't take more: every later file would
     * fail the same way, so the job pauses and says what it needs. */
    case ENOSPC:
    case EROFS:                         /* (a disk Kovalen made read-only after errors) */
    case ENODEV:                        /* the disk is gone                 */
        return at_destination ? TP_JOB : TP_LASTING;
    /* Errors that pass: a disk that dropped and came back, a busy file,
     * a slow device. */
    case EIO:
    case EAGAIN:
    case EBUSY:
    case ETIMEDOUT:
    case ENOMEM:                        /* (memory may come back)           */
    case ESTALE:
        return TP_PASSING;
    default:
        /* Permission, a bad name, a missing file, a file too big for the
         * destination, a link a file system can't hold...: the person
         * has to decide. */
        return TP_LASTING;
    }
}

uint64_t tp_retry_delay_ms(uint32_t base_ms, unsigned tries_so_far)
{
    if (base_ms == 0)
        base_ms = TP_RETRY_BASE_MS;
    uint64_t delay = base_ms;
    for (unsigned i = 1; i < tries_so_far && i < TP_TRIES; i++)
        delay *= 4;
    return delay;
}

/* Rounded down to a multiple of `step` (also below zero). */
static int64_t step_down(int64_t t, uint32_t step)
{
    if (step <= 1)
        return t;
    int64_t q = t / (int64_t)step;
    if (t % (int64_t)step != 0 && t < 0)
        q--;
    return q;
}

bool tp_same_time(int64_t a, int64_t b, uint32_t step)
{
    return step_down(a, step) == step_down(b, step);
}

bool tp_newer(int64_t a, int64_t b, uint32_t step)
{
    return step_down(a, step) > step_down(b, step);
}

enum tp_action tp_conflict(uint8_t kind, uint64_t size, int64_t mtime,
                           const struct tp_seen *seen, enum tj_conflict rule,
                           enum tj_decision decision, bool tried, bool made_by_job,
                           uint32_t time_step)
{
    if (seen->kind == 0)
        return TP_GO;
    /* A folder onto a folder: what is inside is decided one by one (also
     * a folder this job made: its contents meet the job's own files, and
     * each of those is set aside below). */
    if (kind == TJ_DIR && seen->kind == TJ_DIR)
        return TP_MERGE;
    /* The job's own work is never replaced, whatever the rule. */
    if (made_by_job)
        return decision == TJ_DECIDE_KEEP_BOTH ? TP_KEEP_BOTH
             : decision == TJ_DECIDE_SKIP      ? TP_SKIP
                                               : TP_ASIDE;
    /* After a crash, the file this job was renaming into this very name
     * (its `try` record) with the same size and time is its own. */
    if (tried && decision == TJ_DECIDE_NONE && kind == TJ_FILE && seen->kind == TJ_FILE &&
        seen->size == size && tp_same_time(seen->mtime, mtime, time_step))
        return TP_FOUND;
    /* Replacing is for a file or link in the place of a file or link;
     * never for a folder on either side. */
    bool replaceable = kind != TJ_DIR && seen->kind != TJ_DIR;
    switch (decision) {
    case TJ_DECIDE_REPLACE:
        return replaceable ? TP_REPLACE : TP_ASIDE;
    case TJ_DECIDE_KEEP_BOTH:
        return TP_KEEP_BOTH;
    case TJ_DECIDE_SKIP:
        return TP_SKIP;
    case TJ_DECIDE_REPLACE_OLDER:       /* judged now, file by file (I6)    */
        if (kind != TJ_FILE || seen->kind != TJ_FILE)
            return TP_ASIDE;
        return tp_newer(mtime, seen->mtime, time_step) ? TP_REPLACE : TP_SKIP;
    case TJ_DECIDE_RETRY:               /* (look again: a conflict stays one) */
    case TJ_DECIDE_NONE:
        break;
    }
    switch (rule) {
    case TJ_KEEP_BOTH:
        return TP_KEEP_BOTH;
    case TJ_SKIP:
        return TP_SKIP;
    case TJ_REPLACE:
        return kind == TJ_FILE && seen->kind == TJ_FILE ? TP_REPLACE : TP_ASIDE;
    case TJ_REPLACE_OLDER:
        if (kind != TJ_FILE || seen->kind != TJ_FILE)
            return TP_ASIDE;
        return tp_newer(mtime, seen->mtime, time_step) ? TP_REPLACE : TP_SKIP;
    case TJ_ASK:
        break;
    }
    return TP_ASIDE;
}

bool tp_decision_allowed(enum tj_reason reason, uint8_t kind, uint8_t seen_kind,
                         enum tj_decision decision)
{
    switch (reason) {
    case TJ_REASON_CONFLICT:
        if (decision == TJ_DECIDE_REPLACE)
            return kind != TJ_DIR && seen_kind != TJ_DIR;
        if (decision == TJ_DECIDE_REPLACE_OLDER)
            return kind == TJ_FILE && seen_kind == TJ_FILE;
        return decision == TJ_DECIDE_KEEP_BOTH || decision == TJ_DECIDE_SKIP ||
               decision == TJ_DECIDE_RETRY;
    case TJ_REASON_ERROR:
    case TJ_REASON_RETRIES:
    case TJ_REASON_GONE:
        return decision == TJ_DECIDE_RETRY || decision == TJ_DECIDE_SKIP;
    case TJ_REASON_SAME_NAME:
        return decision == TJ_DECIDE_KEEP_BOTH || decision == TJ_DECIDE_SKIP;
    case TJ_REASON_TOO_BIG:
    case TJ_REASON_BAD_NAME:
    case TJ_REASON_UNREAD:
        return decision == TJ_DECIDE_SKIP;
    case TJ_REASON_STOPPED:
        return decision == TJ_DECIDE_RETRY || decision == TJ_DECIDE_SKIP;
    case TJ_REASON_CHANGED:             /* an undo's: left, never decided   */
    case TJ_REASON_NOT_EMPTY:
    case TJ_REASON_DIFFERS:             /* a check's result: likewise       */
    case TJ_REASON_NONE:
        break;
    }
    return false;
}

bool tp_similar(const struct tj_item *a, const struct tj_item *b)
{
    return a->state == TJ_ASIDE && b->state == TJ_ASIDE && a->reason == b->reason &&
           a->kind == b->kind && a->error == b->error;
}

void tp_reason_text(enum tj_reason reason, int error, const char *(*error_words)(int),
                    char *out, size_t size)
{
    const char *words = error != 0 && error_words != NULL ? error_words(error) : "";
    switch (reason) {
    case TJ_REASON_CONFLICT:
        snprintf(out, size, "Something with this name is already there.");
        return;
    case TJ_REASON_ERROR:
        snprintf(out, size, "It couldn't be done: %s.", words);
        return;
    case TJ_REASON_RETRIES:
        snprintf(out, size, "It failed %d times: %s.", TP_TRIES + 1, words);
        return;
    case TJ_REASON_TOO_BIG:
        snprintf(out, size, "It is too big for the destination's file system "
                            "(FAT32 holds files up to 4 GiB).");
        return;
    case TJ_REASON_SAME_NAME:
        snprintf(out, size, "Another item of this job gets the same name on this disk, "
                            "which doesn't tell capital letters from small ones.");
        return;
    case TJ_REASON_BAD_NAME:
        snprintf(out, size, "The destination's file system can't hold this name "
                            "(characters such as : * ? \" < > | or a dot or space at the end).");
        return;
    case TJ_REASON_GONE:
        snprintf(out, size, "It is no longer there.");
        return;
    case TJ_REASON_UNREAD:
        snprintf(out, size, "This folder couldn't be read (%s), so what is in it was not "
                            "copied. Skip it, or copy it again later.", words);
        return;
    case TJ_REASON_STOPPED:
        snprintf(out, size, "You stopped this file while it was copied. Retry it, or skip it.");
        return;
    case TJ_REASON_CHANGED:
        snprintf(out, size, "It changed after the job, so undo left it as it is.");
        return;
    case TJ_REASON_NOT_EMPTY:
        snprintf(out, size, "Undo left this folder: it holds things the job didn't make.");
        return;
    case TJ_REASON_DIFFERS:
        snprintf(out, size, "It is not as the list says: its checksum differs.");
        return;
    case TJ_REASON_NONE:
        break;
    }
    snprintf(out, size, "It waits for you.");
}

const char *tp_pause_text(int error)
{
    switch (error) {
    case ENOSPC:
        return "The destination is full. Free some space, then the job goes on.";
    case EROFS:
        return "The destination can't be written any more (read-only). "
               "Check the disk, then press Resume.";
    case ENODEV:
        return "The destination's disk is gone. Plug it in again and the job goes on.";
    case ENOMEM:
        return "Out of memory. Close some programs, then press Resume.";
    default:
        return "The job is paused.";
    }
}
