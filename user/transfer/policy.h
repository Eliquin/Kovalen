/*
 * policy.h - the transfer engine's decisions that need no disk: what an
 * error means for the job, when to try again, and what to do when a name
 * is taken (docs/TRANSFERS.md, section 3). Pure C, so the host test runs
 * every case and the engine (engine.c) only carries them out.
 */
#ifndef TRANSFER_POLICY_H
#define TRANSFER_POLICY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "transfer/journal.h"

/* What an error means. */
enum tp_class {
    TP_PASSING = 1,         /* may pass by itself: try the file again later  */
    TP_LASTING = 2,         /* won't pass by itself: set the file aside      */
    TP_JOB = 3,             /* every later file would fail too: pause the job */
};

/* `error` is positive (EIO, not -EIO). `at_destination`: it came from
 * writing (creating, writing, syncing, renaming at the destination),
 * not from reading the source - a full source disk means nothing. */
enum tp_class tp_classify(int error, bool at_destination);

/* A passing error is tried again TP_TRIES times, after base, 4 x base
 * and 16 x base milliseconds (1, 4 and 16 s with the default base). */
#define TP_TRIES          3
#define TP_RETRY_BASE_MS  1000u
uint64_t tp_retry_delay_ms(uint32_t base_ms, unsigned tries_so_far);

/* What is at the destination name, as lstat saw it. */
struct tp_seen {
    uint8_t  kind;          /* enum tj_kind; 0: nothing there               */
    uint64_t size;
    int64_t  mtime;
};

enum tp_action {
    TP_GO = 1,              /* the name is free: make it                     */
    TP_MERGE,               /* a folder onto a folder: go inside             */
    TP_KEEP_BOTH,           /* make it under a free name ("x (2)")           */
    TP_REPLACE,             /* put the new file in the old one's place       */
    TP_SKIP,                /* leave what is there; the item is done         */
    TP_FOUND,               /* this job made it already (a resume): done     */
    TP_ASIDE,               /* set it aside for the person                   */
};

/* What to do with item `kind` (size, mtime as the walk saw them) given
 * what is at its destination name, the job's rule and the person's
 * decision for this item (TJ_DECIDE_NONE if none).
 *
 *   tried        the job wrote a `try` record for this very name before a
 *                crash: a file there with the same size and time is the
 *                one it made (TP_FOUND). Only then - a file of the same
 *                size and time that the job never tried is someone else's
 *                (docs/TRANSFERS.md section 10, C2).
 *   made_by_job  what is there was made by this job (two of its items get
 *                one name on a disk that ignores case): never replaced,
 *                never merged into blindly - set aside (C5).
 *   time_step    the destination's time precision in seconds (1; 2 on
 *                FAT): times are compared after rounding down to it (I2).
 *
 * Never destructive beyond what was asked: a folder is never replaced,
 * nor anything by a folder; "replace older" replaces only a file older
 * than the source; a link is replaced only on an explicit decision. */
enum tp_action tp_conflict(uint8_t kind, uint64_t size, int64_t mtime,
                           const struct tp_seen *seen, enum tj_conflict rule,
                           enum tj_decision decision, bool tried, bool made_by_job,
                           uint32_t time_step);

/* Are times a and b the same at the precision `step` (seconds)? Is a
 * newer than b at that precision? */
bool tp_same_time(int64_t a, int64_t b, uint32_t step);
bool tp_newer(int64_t a, int64_t b, uint32_t step);

/* May the person choose `decision` for an item set aside for `reason`,
 * of `kind`, with `seen_kind` at its destination (for a conflict)? The
 * window offers only these. */
bool tp_decision_allowed(enum tj_reason reason, uint8_t kind, uint8_t seen_kind,
                         enum tj_decision decision);
/* The seen kind to judge by (K815): the journal's, or - not known (a
 * journal from before K815, a program built before it) - the item's own,
 * as before; the engine still refuses a file over a folder at placing. */
static inline uint8_t tp_seen_kind(uint8_t seen_kind, uint8_t kind)
{
    return seen_kind != 0 ? seen_kind : kind;
}

/* Are two items set aside "similar" - one choice may be applied to both
 * ("Replace all 12")? Same reason, same kind, and the same error. */
bool tp_similar(const struct tj_item *a, const struct tj_item *b);

/* A sentence for the person: why the item was set aside ("A file with
 * this name is already there.", "It can't be read: permission
 * denied."). `error_words` turns an errno into words (error_name on
 * Kovalen; the host test passes its own). */
void tp_reason_text(enum tj_reason reason, int error, const char *(*error_words)(int),
                    char *out, size_t size);

/* A sentence for why a job paused (TP_JOB errors): "The destination is
 * full." ... */
const char *tp_pause_text(int error);

#endif
