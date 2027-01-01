/*
 * engine.c - carries out a transfer job on the disks (engine.h has the
 * whole contract; docs/TRANSFERS.md sections 3, 4 and 10 the reasons).
 *
 * The shape of a run:
 *   te_open   folders opened once (every name after is below one), the
 *             volumes read and recorded, or checked on a resume;
 *   walk      every item listed into the journal, with the checks that
 *             can be made before anything is written (section 10's
 *             "pre-checks"), then `walked`;
 *   passes    the items in id order (a folder before what is in it); each
 *             is done, set aside, or left for a later try. A pass that
 *             changes nothing ends the run: everything done, or the rest
 *             waits for the person, or the next retry is slept until;
 *   folders   last, the folders a move emptied (or a delete job's) are
 *             removed, deepest first.
 *
 * Every item ends in exactly one of: done (journal `done`), set aside
 * (`aside`, a reason the person reads), or still waiting with a time to
 * try again. Nothing is ever lost silently: what can't be kept (a time,
 * a permission, a device file) is counted in te_engine and said.
 */
#ifdef TRANSFER_HOST
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#else
#include "kovalen.h"
#endif
#include "lib/blake2b.h"
#include "transfer/engine.h"
#include "transfer/sumlist.h"

#define DEPTH_MAX     128               /* a path of 256 bytes has fewer parts */
#define KEEP_BOTH_MAX 999               /* "x (999)" is the last name tried */

enum step {
    STEP_ON = 0,        /* the item was dealt with (done, aside or later)    */
    STEP_PAUSE,         /* the whole job pauses (e->pause_error)             */
    STEP_CANCEL,        /* a cancel was asked for                            */
    STEP_FAIL,          /* the engine failed (e->error)                      */
    STEP_COPY_INSTEAD,  /* a one-volume move's rename said -EXDEV: copy it   */
};

/* ------------------------------------------------------------ helpers -- */

static void copy_text(char *out, size_t size, const char *in)
{
    size_t n = strlen(in);
    if (n >= size)
        n = size - 1;
    memcpy(out, in, n);
    out[n] = '\0';
}

/* out = a "/" b (either may be ""). -ENAMETOOLONG, never cut off. */
static int join(char *out, size_t size, const char *a, const char *b)
{
    size_t la = strlen(a), lb = strlen(b);
    size_t need = la + (la != 0 && lb != 0 ? 1 : 0) + lb + 1;
    if (need > size)
        return -ENAMETOOLONG;
    memmove(out, a, la);
    size_t at = la;
    if (la != 0 && lb != 0)
        out[at++] = '/';
    memmove(out + at, b, lb);
    out[at + lb] = '\0';
    return 0;
}

/* The last part of an absolute path, and the folder it is in. */
static const char *base_name(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash != NULL ? slash + 1 : path;
}

static void parent_of(const char *path, char *out, size_t size)
{
    const char *slash = strrchr(path, '/');
    size_t n = slash == NULL || slash == path ? 1 : (size_t)(slash - path);
    if (n >= size)
        n = size - 1;
    memcpy(out, slash == NULL ? "/" : path, n);
    out[n] = '\0';
}

/* Is `path` `dir` or below it? (Both absolute and canonical.) */
static bool at_or_below(const char *path, const char *dir)
{
    size_t n = strlen(dir);
    if (strcmp(dir, "/") == 0)
        return true;
    return strncmp(path, dir, n) == 0 && (path[n] == '\0' || path[n] == '/');
}

/* `id`'s path below its base: at the source (below the source's folder)
 * or at the destination (below the destination). */
static int rel_path(const struct tj_job *j, uint32_t id, bool dest, char *out, size_t size)
{
    uint32_t chain[DEPTH_MAX];
    unsigned n = 0;
    for (uint32_t at = id; at != TJ_NONE; at = j->items[at].parent) {
        if (n == DEPTH_MAX)
            return -ENAMETOOLONG;
        chain[n++] = at;
    }
    out[0] = '\0';
    while (n > 0) {
        uint32_t at = chain[--n];
        int err = join(out, size, out, dest ? tj_dest_name(j, at) : tj_name(j, at));
        if (err < 0)
            return err;
    }
    return 0;
}

/* The folder `id` goes into at the destination, below it ("" = itself). */
static int dest_parent_rel(const struct tj_job *j, uint32_t id, char *out, size_t size)
{
    uint32_t p = j->items[id].parent;
    if (p == TJ_NONE) {
        out[0] = '\0';
        return 0;
    }
    return rel_path(j, p, true, out, size);
}

void te_temp_name(uint64_t job_id, uint32_t id, char *out, size_t size)
{
    snprintf(out, size, ".kt-%lu-%u.kpart", (unsigned long)job_id, (unsigned)id);
}

static uint64_t now(const struct te_engine *e)
{
    return e->fs->now_ms(e->fs->ctx);
}

static bool stop_asked(const struct te_engine *e)
{
    return te_stopping(e);
}

void te_request_pause(struct te_engine *e)
{
    __atomic_store_n(&e->pause_request, 1, __ATOMIC_RELEASE);
}

void te_request_cancel(struct te_engine *e)
{
    __atomic_store_n(&e->cancel_request, 1, __ATOMIC_RELEASE);
}

void te_request_stop(struct te_engine *e, uint32_t id, bool skip)
{
    if (id == TJ_NONE)
        return;
    __atomic_store_n(&e->stop_skip, skip ? 1u : 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&e->stop_item, id + 1, __ATOMIC_RELEASE);
}

void te_request_actions(struct te_engine *e)
{
    __atomic_store_n(&e->actions_pending, 1, __ATOMIC_SEQ_CST);
}

uint32_t te_item_now(const struct te_engine *e)
{
    return __atomic_load_n(&e->item_now, __ATOMIC_SEQ_CST);
}

int te_set_later(struct te_engine *e, uint32_t id)
{
    struct tj_job *j = e->job;
    if (j == NULL || id >= j->count || j->items[id].state != TJ_WAITING ||
        j->items[id].kind == TJ_DIR)
        return -EINVAL;
    if (id >= e->later_size) {
        uint32_t want = j->count;
        uint8_t *bigger = realloc(e->later, want);
        if (bigger == NULL)
            return -ENOMEM;
        memset(bigger + e->later_size, 0, want - e->later_size);
        e->later = bigger;
        e->later_size = want;
    }
    /* In the journal too (K816): a restarted transferk keeps the order
     * the person chose. The record goes out with the next flush (at
     * once when the job isn't running: transferk writes and syncs it). */
    int err = tj_set_later(j, id);
    if (err < 0)
        return err;
    if (!e->later[id])
        e->later_count++;
    e->later[id] = 1;
    e->later_any = true;
    return 0;
}

/* Was item `id` asked to stop (and is it still the one worked on)? */
static bool own_stop(const struct te_engine *e, uint32_t id)
{
    return __atomic_load_n(&e->stop_item, __ATOMIC_ACQUIRE) == id + 1 &&
           __atomic_load_n(&e->item_now, __ATOMIC_ACQUIRE) == id;
}

/* The job's item counts into the progress record. The byte reports made
 * while a file is copied (pipeline.c) send the record as it stands, so the
 * counts are set as each item starts too: a job of one big file used to
 * show "0 of 0 items" until that file ended (owner, on the Legion). */
static void count_items(struct te_engine *e)
{
    struct tj_job *j = e->job;
    e->progress.items_total = j->count;
    e->progress.items_done = j->done;
    e->progress.items_aside = j->aside;
}

static void tell(struct te_engine *e)
{
    count_items(e);
    if (e->on_progress != NULL)
        e->on_progress(e->progress_arg, &e->progress);
}

/* ------------------------------------------------------------ journal -- */

/* Write what the job recorded; sync it when asked, or when TE_SYNC_MS or
 * TE_SYNC_FILES says it is time. The records stay in j->out until they
 * are written, so a failed write loses nothing. */
static int flush(struct te_engine *e, bool sync)
{
    struct tj_job *j = e->job;
    if (j->out.failed)
        return -ENOMEM;
    if (j->out.size > 0) {
        int err = e->fs->journal_write(e->fs->ctx, j->out.data, j->out.size);
        if (err < 0)
            return err;
        e->unsynced += j->out.records;
        tj_out_clear(j);
    }
    uint64_t t = now(e);
    if (e->unsynced > 0 &&
        (sync || e->unsynced >= TE_SYNC_FILES || t - e->last_sync_ms >= TE_SYNC_MS)) {
        int err = e->fs->journal_sync(e->fs->ctx);
        if (err < 0)
            return err;
        e->unsynced = 0;
        e->last_sync_ms = t;
    }
    return 0;
}

static enum step pause_for(struct te_engine *e, int error, const char *text)
{
    e->pause_error = error;
    copy_text(e->pause_text, sizeof e->pause_text, text != NULL ? text : tp_pause_text(error));
    return STEP_PAUSE;
}

/* A journal that can't be written pauses the job: going on would do
 * work no record knows of. */
static enum step flush_or_pause(struct te_engine *e, bool sync)
{
    int err = flush(e, sync);
    if (err == -ENOMEM) {
        e->error = ENOMEM;
        return STEP_FAIL;
    }
    if (err < 0)
        return pause_for(e, -err, "The job's record can't be written (its disk is full or "
                                  "gone). The job goes on when it can be.");
    return STEP_ON;
}

/* A change to the job that can only fail on a bug or on memory. */
static enum step journal_ok(struct te_engine *e, int err)
{
    if (err == 0)
        return STEP_ON;
    e->error = -err;
    return STEP_FAIL;
}

/* Records still in memory written, or - when one was lost to memory
 * (j->out.failed) - the whole journal written again from the job by safe
 * saving, so what is on disk never has a hole (K1455). STEP_ON, or a
 * pause (memory still short, the disk full or gone). */
static enum step journal_whole(struct te_engine *e)
{
    struct tj_job *j = e->job;
    if (!j->out.failed)
        return flush_or_pause(e, true);
    int err = tj_write_all(j);
    if (err == 0)
        err = e->fs->journal_replace(e->fs->ctx, j->out.data, j->out.size);
    if (err < 0) {
        tj_out_clear(j);                /* written whole next time */
        j->out.failed = true;
        return pause_for(e, -err, err == -ENOMEM ? NULL
                                  : "The job's record can't be written (its disk is full or "
                                    "gone). The job goes on when it can be.");
    }
    tj_out_clear(j);
    e->unsynced = 0;
    e->last_sync_ms = now(e);
    return STEP_ON;
}

/* ------------------------------------------------------------ volumes -- */

/* Does the id end in a real serial number (after its last ':'): 8 hex
 * digits, not all 0? */
static bool real_serial(const char *id)
{
    const char *colon = strrchr(id, ':');
    if (colon == NULL || strlen(colon + 1) != 8)
        return false;
    bool nonzero = false;
    for (const char *c = colon + 1; *c != '\0'; c++) {
        bool hex = (*c >= '0' && *c <= '9') || (*c >= 'a' && *c <= 'f');
        if (!hex)
            return false;
        nonzero |= *c != '0';
    }
    return nonzero;
}

bool te_volume_match(const char *recorded, const char *now_id)
{
    if (strcmp(recorded, now_id) == 0)
        return true;
    /* Both with a serial number: the place part (before the first ':')
     * isn't compared (audit 16, r3 M5: a stick can come back under
     * another device name, usb1 for usb0). An id recorded before that
     * rule still holds the device name there; one made now holds "*". */
    if (!real_serial(recorded) || !real_serial(now_id))
        return false;
    const char *a = strchr(recorded, ':'), *b = strchr(now_id, ':');
    return a != NULL && b != NULL && strcmp(a, b) == 0;
}

static int volume_check(struct te_engine *e, int base, const char *recorded, struct te_volume *v)
{
    int err = e->fs->volume(e->fs->ctx, base, v);
    if (err < 0)
        return err;
    return recorded[0] != '\0' && !te_volume_match(recorded, v->id) ? -ENODEV : 0;
}

/* A root just opened: its volume, recorded the first time; a different
 * one than recorded means the job waits for the right disk. Only the
 * comparison says "wrong volume": an error from opening a root or asking
 * its volume (-ENODEV included: no disk there) fails te_open, which the
 * caller shows and tries again later. Before, such an -ENODEV was taken
 * for a wrong volume and the job went on with an unopened root and an
 * unset volume name (found by the resume fuzzer). */
static int open_volume(struct te_engine *e, int base, uint32_t index, const char *recorded,
                       struct te_volume *v)
{
    int err = e->fs->volume(e->fs->ctx, base, v);
    if (err < 0)
        return err;
    v->id[TJ_VOLUME_MAX - 1] = '\0';
    if (recorded[0] == '\0')
        return tj_set_volume(e->job, index, v->id);
    if (!te_volume_match(recorded, v->id))
        e->wrong_volume = true;
    return 0;
}

/* After an error: are the job's roots still there, and the same volumes
 * (section 10, I3)? If not, the error is the whole job's. */
static bool roots_gone(struct te_engine *e, uint32_t top)
{
    struct te_volume v;
    if (e->job->op != TJ_DELETE &&
        (volume_check(e, e->dest_base, e->job->dest_volume, &v) < 0 || v.read_only))
        return true;
    if (top != TJ_NONE &&
        volume_check(e, e->src_base[top], e->job->source_volumes[top], &v) < 0)
        return true;
    return false;
}

/* --------------------------------------------------------------- errors -- */

/* Item `id` failed with `err` (negative). Passing errors are tried again
 * later (TP_TRIES times, 1, 4, 16 s apart); lasting ones are set aside;
 * the job's own pause it. */
/* Set an item aside for the person - or, in an undo job (TJ_UNDO), leave
 * it as it is and say why: an undo never waits for anyone (TR5, owner). */
static int set_aside(struct tj_job *j, uint32_t id, enum tj_reason reason, int error,
                     uint64_t seen_size, int64_t seen_mtime)
{
    if (j->flags & TJ_UNDO)
        return tj_set_left(j, id, reason, error);
    return tj_set_aside(j, id, reason, error, seen_size, seen_mtime);
}

/* A conflict's: with what is at the destination (K815: its kind too). */
static int set_aside_seen(struct tj_job *j, uint32_t id, enum tj_reason reason,
                          const struct tp_seen *seen)
{
    if (j->flags & TJ_UNDO)
        return tj_set_left(j, id, reason, 0);
    return tj_set_aside_seen(j, id, reason, 0, seen->size, seen->mtime < 0 ? 0 : seen->mtime,
                             seen->kind);
}

static enum step item_failed(struct te_engine *e, uint32_t id, int err, bool at_dest)
{
    struct tj_job *j = e->job;
    struct tj_item *it = &j->items[id];
    int code = err < 0 ? -err : err;
    if (code == EINTR && __atomic_load_n(&e->cancel_request, __ATOMIC_ACQUIRE))
        return STEP_CANCEL;
    if (code == EINTR && own_stop(e, id)) {
        /* The person stopped this file (its partial copy is already gone):
         * set aside, or skipped; the job goes on with the next - or
         * pauses, if that was asked too (both hold). */
        bool skip = __atomic_load_n(&e->stop_skip, __ATOMIC_ACQUIRE) != 0;
        __atomic_store_n(&e->stop_item, 0, __ATOMIC_RELEASE);
        int r = skip ? tj_set_done(j, id, TJ_DONE_SKIPPED | TJ_DONE_BY_YOU)
                     : set_aside(j, id, TJ_REASON_STOPPED, 0, 0, 0);
        enum step s = journal_ok(e, r);
        if (s == STEP_ON)
            s = flush_or_pause(e, false);
        if (s == STEP_ON && __atomic_load_n(&e->pause_request, __ATOMIC_ACQUIRE))
            s = STEP_PAUSE;
        return s;
    }
    if (code == EINTR && __atomic_load_n(&e->pause_request, __ATOMIC_ACQUIRE))
        return STEP_PAUSE;
    /* The breaker counts items, not attempts: a file tried again counts
     * once, so two files with a passing error don't stop the job. */
    if (at_dest && it->tries == 0)
        e->dest_failures++;
    enum tp_class class = tp_classify(code, at_dest);
    if (class == TP_JOB)
        return pause_for(e, code, NULL);
    if (roots_gone(e, it->top))
        return pause_for(e, ENODEV, "A disk of this job is gone, or is not the one the job "
                                    "started on. The job goes on when it is back.");
    if (e->dest_failures >= TE_BREAKER) {
        e->dest_failures = 0;
        return pause_for(e, code, "Writing to the destination failed for 8 items in a row. "
                                  "Check the disk, then resume.");
    }
    if (class == TP_PASSING && it->tries < TP_TRIES) {
        it->tries++;                    /* (tp_retry_delay_ms counts from 1) */
        e->retry_at[id] = now(e) + tp_retry_delay_ms(e->retry_base_ms, it->tries);
        return STEP_ON;
    }
    enum tj_reason reason = class == TP_PASSING ? TJ_REASON_RETRIES
                          : code == ENOENT && !at_dest ? TJ_REASON_GONE
                          : TJ_REASON_ERROR;
    return journal_ok(e, set_aside(j, id, reason, code > 4095 ? EIO : code, 0, 0));
}

static void dest_ok(struct te_engine *e)
{
    e->dest_failures = 0;
}

/* ------------------------------------------------------------- index -- */

static uint32_t folded_hash(const char *s);
static bool same_folded(const char *a, const char *b);

/* Paths below the destination as the destination compares them. */
static uint32_t path_hash(const struct te_engine *e, const char *p)
{
    if (e->dest_vol.case_blind)
        return folded_hash(p);
    uint32_t h = 2166136261u;
    for (; *p != '\0'; p++)
        h = (h ^ (unsigned char)*p) * 16777619u;
    return h;
}

static bool same_path(const struct te_engine *e, const char *a, const char *b)
{
    return e->dest_vol.case_blind ? same_folded(a, b) : strcmp(a, b) == 0;
}

static int index_insert(struct te_engine *e, uint32_t id, uint32_t hash)
{
    if ((e->index_used + 1) * 2 > e->index_size) {
        uint32_t size = e->index_size ? e->index_size * 2 : 64;
        uint32_t *ids = malloc(size * sizeof *ids), *hashes = malloc(size * sizeof *hashes);
        if (ids == NULL || hashes == NULL || size < e->index_size) {
            free(ids);
            free(hashes);
            return -ENOMEM;
        }
        for (uint32_t i = 0; i < size; i++)
            ids[i] = TJ_NONE;
        for (uint32_t i = 0; i < e->index_size; i++) {
            if (e->index_id[i] == TJ_NONE)
                continue;
            uint32_t at = e->index_hash[i] & (size - 1);
            while (ids[at] != TJ_NONE)
                at = (at + 1) & (size - 1);
            ids[at] = e->index_id[i];
            hashes[at] = e->index_hash[i];
        }
        free(e->index_id);
        free(e->index_hash);
        e->index_id = ids;
        e->index_hash = hashes;
        e->index_size = size;
    }
    uint32_t at = hash & (e->index_size - 1);
    while (e->index_id[at] != TJ_NONE)
        at = (at + 1) & (e->index_size - 1);
    e->index_id[at] = id;
    e->index_hash[at] = hash;
    e->index_used++;
    return 0;
}

/* Every item's place, once per run after the walk; an item given a new
 * name (keep both) is added again (its old entry no longer matches). */
static int index_build(struct te_engine *e)
{
    struct tj_job *j = e->job;
    free(e->index_id);
    free(e->index_hash);
    e->index_id = e->index_hash = NULL;
    e->index_size = e->index_used = 0;
    if (j->op == TJ_DELETE || j->op == TJ_CHECK)
        return 0;
    for (uint32_t id = 0; id < j->count; id++) {
        char rel[TJ_PATH_MAX];
        if (rel_path(j, id, true, rel, sizeof rel) < 0)
            continue;
        int err = index_insert(e, id, path_hash(e, rel));
        if (err < 0)
            return err;
    }
    return 0;
}

/* Did another item of this job put what is now at `drel` there? */
static bool made_by_job(struct te_engine *e, uint32_t id, const char *drel)
{
    if (e->index_size == 0)
        return false;
    struct tj_job *j = e->job;
    uint32_t hash = path_hash(e, drel);
    for (uint32_t at = hash & (e->index_size - 1); e->index_id[at] != TJ_NONE;
         at = (at + 1) & (e->index_size - 1)) {
        uint32_t other = e->index_id[at];
        if (e->index_hash[at] != hash || other == id)
            continue;
        const struct tj_item *it = &j->items[other];
        if (it->state != TJ_DONE || (it->done & TJ_DONE_SKIPPED) ||
            !(it->done & (TJ_DONE_CREATED | TJ_DONE_REPLACED | TJ_DONE_FOUND | TJ_DONE_MOVED)))
            continue;
        char rel[TJ_PATH_MAX];
        if (rel_path(j, other, true, rel, sizeof rel) == 0 && same_path(e, rel, drel))
            return true;
    }
    return false;
}

/* ------------------------------------------------------------- names -- */

/* FAT's rules: no : * ? " < > | \ or control characters, no dot or space
 * at the end. */
static bool fat_name_ok(const char *name)
{
    size_t n = strlen(name);
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)name[i];
        if (c < 0x20 || strchr(":*?\"<>|\\", c) != NULL)
            return false;
    }
    return n > 0 && name[n - 1] != '.' && name[n - 1] != ' ';
}

static unsigned char fold(unsigned char c)
{
    return c >= 'A' && c <= 'Z' ? (unsigned char)(c + 32) : c;
}

static uint32_t folded_hash(const char *s)
{
    uint32_t h = 2166136261u;
    for (; *s != '\0'; s++)
        h = (h ^ fold((unsigned char)*s)) * 16777619u;
    return h;
}

static bool same_folded(const char *a, const char *b)
{
    for (; *a != '\0' && fold((unsigned char)*a) == fold((unsigned char)*b); a++, b++) {
    }
    return *a == '\0' && *b == '\0';
}

/* A free name beside item `id` at the destination: "name (2).ext" ...;
 * for the copy of a top item into its own folder "name - Copy.ext",
 * "name - Copy (2).ext" (today's Files names). */
static int free_name(struct te_engine *e, uint32_t id, bool copy_words, char *out)
{
    struct tj_job *j = e->job;
    const char *name = tj_name(j, id);
    const char *dot = j->items[id].kind == TJ_DIR ? NULL : strrchr(name, '.');
    if (dot == name)
        dot = NULL;                     /* ".profile": all name, no extension */
    size_t stem = dot != NULL ? (size_t)(dot - name) : strlen(name);
    const char *ext = dot != NULL ? dot : "";
    char parent[TJ_PATH_MAX], rel[TJ_PATH_MAX];
    int err = dest_parent_rel(j, id, parent, sizeof parent);
    if (err < 0)
        return err;
    for (unsigned n = copy_words ? 1 : 2; n <= KEEP_BOTH_MAX; n++) {
        char suffix[32];
        if (copy_words && n == 1)
            copy_text(suffix, sizeof suffix, " - Copy");
        else if (copy_words)
            snprintf(suffix, sizeof suffix, " - Copy (%u)", n);
        else
            snprintf(suffix, sizeof suffix, " (%u)", n);
        if (stem + strlen(suffix) + strlen(ext) >= TJ_NAME_MAX)
            return -ENAMETOOLONG;
        snprintf(out, TJ_NAME_MAX, "%.*s%s%s", (int)stem, name, suffix, ext);
        if ((err = join(rel, sizeof rel, parent, out)) < 0)
            return err;
        struct te_stat st;
        err = e->fs->lstat(e->fs->ctx, e->dest_base, rel, &st);
        if (err == -ENOENT)
            return 0;
        if (err < 0)
            return err;
    }
    return -EEXIST;
}

/* --------------------------------------------------------------- open -- */

static void close_bases(struct te_engine *e)
{
    const struct te_fs *fs = e->fs;
    uint32_t n = e->job != NULL ? e->job->source_count : 0;
    for (uint32_t i = 0; i < n; i++) {
        if (e->base_owner != NULL && e->base_owner[i] != i)
            continue;                   /* shared: its owner closes them    */
        if (e->src_base != NULL && e->src_base[i] >= 0)
            fs->close(fs->ctx, e->src_base[i]);
        if (e->move_base != NULL && e->move_base[i] >= 0)
            fs->close(fs->ctx, e->move_base[i]);
    }
    if (e->dest_base >= 0)
        fs->close(fs->ctx, e->dest_base);
}

void te_close(struct te_engine *e)
{
    if (e->fs != NULL)
        close_bases(e);
    free(e->src_base);
    free(e->move_base);
    free(e->base_owner);
    free(e->move_from);
    free(e->move_to);
    free(e->same_volume);
    free(e->src_vol);
    free(e->retry_at);
    free(e->buffers);
    free(e->index_id);
    free(e->index_hash);
    free(e->later);
    memset(e, 0, sizeof *e);
    e->dest_base = -1;
    e->item_now = TJ_NONE;
}

/* Make `path` and every folder above it that is missing (a Restore's
 * destination, an undo's move back: K1456). From the deepest folder
 * there, one level at a time; one made meanwhile by someone else is
 * fine. With a recorded `volume`, the folder found must be on it:
 * otherwise nothing is made and the answer is -ENODEV (the disk the
 * folders were on is not there - never make them on another). 0, or the
 * first error. Every mkdir goes through the job's own file access, so it
 * stays inside the same confinement as the job's other writes. */
static int make_folders(const struct te_fs *fs, const char *path, const char *volume)
{
    char at[TJ_PATH_MAX];
    copy_text(at, sizeof at, path);
    int base = -1, err;
    while ((err = fs->open_base(fs->ctx, at, &base)) == -ENOENT) {
        if (strcmp(at, "/") == 0)
            return -ENOENT;
        parent_of(at, at, sizeof at);
    }
    if (err < 0)
        return err;
    if (strcmp(at, path) == 0) {
        fs->close(fs->ctx, base);
        return 0;                       /* there already                    */
    }
    if (volume != NULL && volume[0] != '\0') {
        struct te_volume v;
        err = fs->volume(fs->ctx, base, &v);
        if (err == 0) {
            v.id[TJ_VOLUME_MAX - 1] = '\0';
            if (!te_volume_match(volume, v.id))
                err = -ENODEV;
        }
        if (err < 0) {
            fs->close(fs->ctx, base);
            return err;
        }
    }
    char rel[TJ_PATH_MAX];
    copy_text(rel, sizeof rel, path + (strcmp(at, "/") == 0 ? 1 : strlen(at) + 1));
    for (char *slash = rel;; slash++) {
        bool last = *slash == '\0';
        if (*slash != '/' && !last)
            continue;
        *slash = '\0';
        err = fs->mkdir(fs->ctx, base, rel);
        if (err == -EEXIST) {
            /* There already: a folder (made meanwhile), or a file in
             * the way, which is said as such. */
            struct te_stat st;
            err = fs->lstat(fs->ctx, base, rel, &st);
            if (err == 0 && st.kind != TJ_DIR)
                err = -ENOTDIR;
        }
        if (err < 0 || last)
            break;
        *slash = '/';
    }
    fs->close(fs->ctx, base);
    return err;
}

int te_open(struct te_engine *e, struct tj_job *job, const struct te_fs *fs)
{
    memset(e, 0, sizeof *e);
    e->dest_base = -1;
    e->job = job;
    e->fs = fs;
    e->retry_base_ms = TP_RETRY_BASE_MS;
    e->progress.current = TJ_NONE;
    e->item_now = TJ_NONE;
    uint32_t n = job->source_count;
    if (n == 0 || job->ended != 0)
        return -EINVAL;
    /* A journal read back is hostile (section 7): each source has at most
     * one top item, and it bears the source's own name - so every name
     * the job touches is below what the sources say (the checks made on
     * `sources` hold for the items too). */
    uint8_t *tops = calloc(n, 1);
    if (tops == NULL)
        return -ENOMEM;
    for (uint32_t id = 0; id < job->count; id++) {
        const struct tj_item *it = &job->items[id];
        if (it->parent != TJ_NONE)
            continue;
        if (it->top >= n || tops[it->top]++ != 0 ||
            strcmp(tj_name(job, id), base_name(job->sources[it->top])) != 0) {
            free(tops);
            return -EINVAL;
        }
    }
    free(tops);
    /* The Trash's jobs need its notes. */
    if (((job->flags & TJ_TRASH) && job->op == TJ_MOVE && fs->trash_note == NULL) ||
        ((job->flags & TJ_RESTORE) && fs->trash_unnote == NULL) ||
        ((job->flags & TJ_TRASH) && job->op == TJ_DELETE &&
         (fs->trash_unnote == NULL || fs->trash_tidy == NULL)))
        return -ENOSYS;
    e->resumed = job->count > 0;
    /* A folder never goes into itself, and a move never onto itself
     * (paste_problem's rules). */
    for (uint32_t i = 0; i < n && job->op != TJ_DELETE && job->op != TJ_CHECK; i++) {
        char parent[TJ_PATH_MAX];
        parent_of(job->sources[i], parent, sizeof parent);
        if (at_or_below(job->dest, job->sources[i]) ||
            (job->op == TJ_MOVE && strcmp(parent, job->dest) == 0))
            return -EINVAL;
    }
    e->src_base = malloc(n * sizeof *e->src_base);
    e->move_base = malloc(n * sizeof *e->move_base);
    e->base_owner = malloc(n * sizeof *e->base_owner);
    e->move_from = malloc(n * sizeof *e->move_from);
    e->move_to = malloc(n * sizeof *e->move_to);
    e->same_volume = malloc(n * sizeof *e->same_volume);
    e->src_vol = calloc(n, sizeof *e->src_vol);
    e->buffers = malloc((size_t)TE_PIPE_SLOTS * TE_PIPE_CHUNK);
    int err = 0;
    if (e->src_base == NULL || e->move_base == NULL || e->base_owner == NULL ||
        e->move_from == NULL ||
        e->move_to == NULL || e->same_volume == NULL || e->src_vol == NULL ||
        e->buffers == NULL)
        err = -ENOMEM;
    for (uint32_t i = 0; i < n; i++) {
        if (e->src_base != NULL)
            e->src_base[i] = -1;
        if (e->move_base != NULL)
            e->move_base[i] = -1;
        if (e->base_owner != NULL)
            e->base_owner[i] = i;
        if (e->move_from != NULL)
            e->move_from[i][0] = '\0';
        if (e->move_to != NULL)
            e->move_to[i][0] = '\0';
    }
    /* A Restore goes back where the items came from, even if that
     * folder has gone since: it is made again (docs/TRANSFERS.md 14).
     * So does an undo's move back (K1456): the person asked for the
     * undo (agents can't: agent_may_send), and the folders are made on
     * the volume the items came from or not at all. */
    if (err == 0 && ((job->flags & TJ_RESTORE) ||
                     ((job->flags & TJ_UNDO) && job->op == TJ_MOVE)))
        err = make_folders(fs, job->dest, job->dest_volume);
    if (err == 0 && job->op != TJ_DELETE) {
        /* A check's `dest` is its list: the folder it is in is opened. */
        char at[TJ_PATH_MAX];
        if (job->op == TJ_CHECK)
            parent_of(job->dest, at, sizeof at);
        else
            copy_text(at, sizeof at, job->dest);
        err = fs->open_base(fs->ctx, at, &e->dest_base);
        if (err == 0)
            err = open_volume(e, e->dest_base, TJ_NONE, job->dest_volume, &e->dest_vol);
    }
    /* The owners of the folders seen so far (sources come mostly from
     * one folder: the last one is tried first). */
    uint32_t *owners = err == 0 ? malloc(n * sizeof *owners) : NULL;
    uint32_t owner_count = 0;
    if (err == 0 && owners == NULL)
        err = -ENOMEM;
    for (uint32_t i = 0; err == 0 && i < n; i++) {
        char parent[TJ_PATH_MAX];
        parent_of(job->sources[i], parent, sizeof parent);
        uint32_t k = UINT32_MAX;
        for (uint32_t o = owner_count; o-- > 0;) {
            char other[TJ_PATH_MAX];
            parent_of(job->sources[owners[o]], other, sizeof other);
            if (strcmp(other, parent) == 0) {
                k = owners[o];
                break;
            }
        }
        if (k != UINT32_MAX) {
            /* Its folder's handles, volume and rename plan: the owner's. */
            e->base_owner[i] = k;
            e->src_base[i] = e->src_base[k];
            e->move_base[i] = e->move_base[k];
            e->src_vol[i] = e->src_vol[k];
            e->same_volume[i] = e->same_volume[k];
            memcpy(e->move_from[i], e->move_from[k], TJ_PATH_MAX);
            memcpy(e->move_to[i], e->move_to[k], TJ_PATH_MAX);
            if (job->source_volumes[i][0] == '\0')
                err = tj_set_volume(job, i, e->src_vol[i].id);
            else if (!te_volume_match(job->source_volumes[i], e->src_vol[i].id))
                e->wrong_volume = true;
            continue;
        }
        owners[owner_count++] = i;
        err = fs->open_base(fs->ctx, parent, &e->src_base[i]);
        if (err == 0)
            err = open_volume(e, e->src_base[i], i, job->source_volumes[i], &e->src_vol[i]);
        e->same_volume[i] = false;
        /* A move on one volume: one rename, in the folder above both the
         * source and the destination. */
        if (err == 0 && job->op == TJ_MOVE && strcmp(e->src_vol[i].id, e->dest_vol.id) == 0) {
            char common[TJ_PATH_MAX];
            copy_text(common, sizeof common, parent);
            while (!at_or_below(job->dest, common))
                parent_of(common, common, sizeof common);
            size_t c = strcmp(common, "/") == 0 ? 0 : strlen(common);
            copy_text(e->move_from[i], TJ_PATH_MAX, parent[c] == '/' ? parent + c + 1 : "");
            copy_text(e->move_to[i], TJ_PATH_MAX,
                      job->dest[c] == '/' ? job->dest + c + 1 : "");
            if (fs->open_base(fs->ctx, common, &e->move_base[i]) == 0)
                e->same_volume[i] = true;       /* else: copy and delete  */
        }
    }
    free(owners);
    /* Files the person sent to the end before (the journal's `later`,
     * K816) go there again. */
    for (uint32_t id = 0; err == 0 && id < job->count; id++)
        if (job->items[id].later && job->items[id].state == TJ_WAITING &&
            job->items[id].kind != TJ_DIR)
            err = te_set_later(e, id);
    if (err == 0 && job->cut) {
        /* The last line was cut by a power cut: the journal is written
         * whole, so nothing is ever appended to half a line. */
        err = tj_write_all(job);
        if (err == 0)
            err = fs->journal_replace(fs->ctx, job->out.data, job->out.size);
        if (err == 0) {
            tj_out_clear(job);
            job->cut = false;
        }
    }
    if (err == 0)
        err = flush(e, true);
    if (err < 0) {
        te_close(e);
        return err;
    }
    return 0;
}

/* --------------------------------------------------------------- walk -- */

/* The checks a new item gets before anything is written: names the
 * destination can't hold, too big, a path too long. */
static int precheck(struct te_engine *e, uint32_t id)
{
    struct tj_job *j = e->job;
    if (j->op == TJ_DELETE)
        return 0;
    struct tj_item *it = &j->items[id];
    char rel[TJ_PATH_MAX];
    if (e->dest_vol.fat_names && !fat_name_ok(tj_name(j, id)))
        return set_aside(j, id, TJ_REASON_BAD_NAME, 0, 0, 0);
    if (it->kind == TJ_FILE && e->dest_vol.max_file != 0 && it->size > e->dest_vol.max_file)
        return set_aside(j, id, TJ_REASON_TOO_BIG, 0, 0, 0);
    /* The whole path must fit, and so must the temporary name next to
     * it (.kt-JOB-ITEM.kpart / .old, in the same folder). */
    char temp[48];
    te_temp_name(j->id, id, temp, sizeof temp);
    size_t parent = 0;
    if (rel_path(j, id, true, rel, sizeof rel) == 0) {
        const char *slash = strrchr(rel, '/');
        parent = slash != NULL ? (size_t)(slash - rel) + 1 : 0;
    }
    if (rel_path(j, id, true, rel, sizeof rel) < 0 ||
        strlen(j->dest) + 1 + strlen(rel) >= TJ_PATH_MAX ||
        strlen(j->dest) + 1 + parent + strlen(temp) >= TJ_PATH_MAX)
        return set_aside(j, id, TJ_REASON_ERROR, ENAMETOOLONG, 0, 0);
    return 0;
}

/* The case-blind sibling check (C5): items `first`..count-1 are one
 * folder's children; a later name equal to an earlier one but for case
 * is set aside. A small open-addressed table of their hashes. */
static int same_name_check(struct te_engine *e, uint32_t first)
{
    struct tj_job *j = e->job;
    if (j->op == TJ_DELETE || !e->dest_vol.case_blind || j->count - first < 2)
        return 0;
    uint32_t n = j->count - first, size = 16;
    while (size < n * 2)
        size *= 2;
    uint32_t *slot = malloc(size * sizeof *slot);
    if (slot == NULL)
        return -ENOMEM;
    for (uint32_t i = 0; i < size; i++)
        slot[i] = TJ_NONE;
    int err = 0;
    for (uint32_t id = first; id < j->count && err == 0; id++) {
        const char *name = tj_dest_name(j, id);
        uint32_t at = folded_hash(name) & (size - 1);
        bool clash = false;
        while (slot[at] != TJ_NONE) {
            if (same_folded(tj_dest_name(j, slot[at]), name)) {
                clash = true;
                break;
            }
            at = (at + 1) & (size - 1);
        }
        if (clash) {
            if (j->items[id].state == TJ_WAITING)
                err = set_aside(j, id, TJ_REASON_SAME_NAME, 0, 0, 0);
        } else {
            slot[at] = id;
        }
    }
    free(slot);
    return err;
}

/* lstat, with passing errors tried again on the spot (the walk can't set
 * an item aside before it exists). */
static int walk_lstat(struct te_engine *e, int base, const char *rel, struct te_stat *st)
{
    int err = 0;
    for (unsigned tries = 0;; tries++) {
        err = e->fs->lstat(e->fs->ctx, base, rel, st);
        if (err >= 0 || tries >= TP_TRIES || tp_classify(-err, false) != TP_PASSING)
            return err;
        e->fs->sleep_ms(e->fs->ctx, tp_retry_delay_ms(e->retry_base_ms, tries + 1));
    }
}

static enum step walk_failed(struct te_engine *e, int err)
{
    if (err == -E2BIG)
        return pause_for(e, E2BIG, "This job has more than a million items. Split it into "
                                   "smaller ones.");
    if (err == -ENOMEM) {
        e->error = ENOMEM;
        return STEP_FAIL;
    }
    return pause_for(e, -err, NULL);
}

/* List folder `id` into the job. A folder that can't be listed (or not
 * whole) is set aside as UNREAD: its contents are not in the job. */
static enum step list_folder(struct te_engine *e, uint32_t id)
{
    struct tj_job *j = e->job;
    const struct te_fs *fs = e->fs;
    uint32_t top = j->items[id].top;
    char rel[TJ_PATH_MAX], child[TJ_PATH_MAX], name[TJ_NAME_MAX];
    int err = rel_path(j, id, false, rel, sizeof rel);
    int dir = -1;
    for (unsigned tries = 0; err == 0; tries++) {
        err = fs->open_dir(fs->ctx, e->src_base[top], rel, &dir);
        if (err >= 0 || tries >= TP_TRIES || tp_classify(-err, false) != TP_PASSING)
            break;
        fs->sleep_ms(fs->ctx, tp_retry_delay_ms(e->retry_base_ms, tries + 1));
    }
    if (err < 0) {
        if (tp_classify(-err, false) == TP_JOB || roots_gone(e, top))
            return walk_failed(e, err);
        return journal_ok(e, set_aside(j, id, TJ_REASON_UNREAD, -err, 0, 0));
    }
    uint32_t first = j->count;
    int listed;
    while ((listed = fs->read_dir(fs->ctx, dir, name)) > 0) {
        struct te_stat st;
        if (!tj_name_ok(name) || (err = join(child, sizeof child, rel, name)) < 0) {
            err = -ENAMETOOLONG;
            break;
        }
        err = walk_lstat(e, e->src_base[top], child, &st);
        if (err == -ENOENT)
            continue;                   /* gone since it was listed */
        if (err < 0)
            break;
        if (st.kind < TJ_FILE || st.kind > TJ_LINK) {
            e->specials++;              /* a device: never copied */
            continue;
        }
        uint32_t cid;
        err = tj_add_item(j, id, top, st.kind, st.kind == TJ_FILE ? st.size : 0, st.mtime,
                          name, &cid);
        if (err == 0)
            err = precheck(e, cid);
        if (err < 0) {
            fs->close(fs->ctx, dir);
            return walk_failed(e, err);
        }
        if (j->out.records >= TE_SYNC_FILES) {
            enum step s = flush_or_pause(e, false);
            if (s != STEP_ON) {
                fs->close(fs->ctx, dir);
                return s;
            }
        }
    }
    fs->close(fs->ctx, dir);
    if (listed < 0 && err == 0)
        err = listed;
    int clash = same_name_check(e, first);
    if (clash < 0)
        return walk_failed(e, clash);
    if (err < 0) {
        if (tp_classify(-err, false) == TP_JOB || roots_gone(e, top))
            return walk_failed(e, err);
        if (j->items[id].state == TJ_WAITING)
            return journal_ok(e, set_aside(j, id, TJ_REASON_UNREAD, -err, 0, 0));
    }
    return STEP_ON;
}

/* ------------------------------------------------------ check's walk -- */

/* A check's items come from its list, not from the folder: one folder
 * item for the folder checked, and below it the list's paths, a folder
 * item for each folder on the way (found again by parent and name in
 * the engine's index, rebuilt by te_run after the walk). */
static uint32_t child_hash(uint32_t parent, const char *name)
{
    uint32_t h = 2166136261u ^ parent;
    for (const unsigned char *p = (const unsigned char *)name; *p != '\0'; p++)
        h = (h ^ *p) * 16777619u;
    return h;
}

static uint32_t find_child(const struct te_engine *e, uint32_t parent, const char *name,
                           uint32_t hash)
{
    const struct tj_job *j = e->job;
    if (e->index_size == 0)
        return TJ_NONE;
    for (uint32_t at = hash & (e->index_size - 1); e->index_id[at] != TJ_NONE;
         at = (at + 1) & (e->index_size - 1)) {
        uint32_t id = e->index_id[at];
        if (e->index_hash[at] == hash && j->items[id].parent == parent &&
            strcmp(tj_name(j, id), name) == 0)
            return id;
    }
    return TJ_NONE;
}

static enum step bad_line(struct te_engine *e, uint64_t number, const char *what)
{
    char text[sizeof e->pause_text];
    snprintf(text, sizeof text, "Line %lu of the checksum list %s.", (unsigned long)number, what);
    return pause_for(e, EINVAL, text);
}

/* One line of the list into the job (TJ_CHECK). */
static enum step check_line(struct te_engine *e, uint32_t top, const char *line, size_t len,
                            uint64_t number, uint32_t *files)
{
    struct tj_job *j = e->job;
    uint8_t sum[TJ_SUM_SIZE];
    char path[TJ_PATH_MAX];
    int r = tl_parse(line, len, sum, path);
    if (r == 0)
        return STEP_ON;
    if (r < 0)
        return bad_line(e, number, r == -ENAMETOOLONG
                                       ? "is too long"
                                       : "is not a BLAKE2b-512 line (b2sum's format) for a "
                                         "file in the folder");
    uint32_t parent = top;
    for (char *part = path;;) {
        char *slash = strchr(part, '/');
        if (slash != NULL)
            *slash = '\0';
        bool last = slash == NULL;
        uint32_t hash = child_hash(parent, part);
        uint32_t id = find_child(e, parent, part, hash);
        if (id == TJ_NONE) {
            char rel[TJ_PATH_MAX];
            int err = rel_path(j, parent, false, rel, sizeof rel);
            if (err == 0)
                err = join(rel, sizeof rel, rel, part);
            if (err < 0)
                return bad_line(e, number, "names a path too long for this folder");
            /* Its size for the progress bar; a file missing now is found
             * missing when its turn comes. */
            struct te_stat st = { 0 };
            if (!last || walk_lstat(e, e->src_base[0], rel, &st) < 0 || st.kind != TJ_FILE)
                st.size = 0, st.mtime = 0;
            err = tj_add_item(j, parent, 0, last ? TJ_FILE : TJ_DIR, st.size, st.mtime, part,
                              &id);
            if (err == 0)
                err = index_insert(e, id, hash);
            if (err < 0)
                return walk_failed(e, err);
        } else if (last || j->items[id].kind != TJ_DIR) {
            /* The same line twice is harmless; a file named twice with two
             * checksums, or a name as a file and as a folder, is not a
             * list to trust. */
            if (last && j->items[id].kind == TJ_FILE && j->items[id].sum != TJ_NONE &&
                memcmp(j->sums[j->items[id].sum], sum, TJ_SUM_SIZE) == 0)
                return STEP_ON;
            return bad_line(e, number, "names a file an earlier line names differently");
        }
        if (last) {
            int err = tj_set_sum(j, id, sum);
            if (err < 0)
                return walk_failed(e, err);
            (*files)++;
            return STEP_ON;
        }
        parent = id;
        part = slash + 1;
    }
}

static enum step walk_check(struct te_engine *e)
{
    struct tj_job *j = e->job;
    const struct te_fs *fs = e->fs;
    const char *name = base_name(j->sources[0]);
    struct te_stat st;
    int err = walk_lstat(e, e->src_base[0], name, &st);
    if (err == -ENOENT)
        return pause_for(e, ENOENT, "The folder to check is not there.");
    if (err < 0)
        return walk_failed(e, err);
    if (st.kind != TJ_DIR)
        return pause_for(e, ENOTDIR, "Only a folder can be checked against a list.");
    uint32_t top;
    if ((err = tj_add_item(j, TJ_NONE, 0, TJ_DIR, 0, st.mtime, name, &top)) < 0)
        return walk_failed(e, err);
    free(e->index_id);
    free(e->index_hash);
    e->index_id = e->index_hash = NULL;
    e->index_size = e->index_used = 0;
    int h;
    err = fs->open_read(fs->ctx, e->dest_base, base_name(j->dest), false, &h);
    if (err < 0)
        return pause_for(e, -err, err == -ENOENT ? "The checksum list is not there."
                                                 : "The checksum list can't be read.");
    /* Read in chunks, line by line; a line too long is refused whole. */
    char *chunk = (char *)e->buffers;
    char line[TL_READ_MAX + 1];
    size_t len = 0;
    uint64_t at = 0, number = 0;
    uint32_t files = 0;
    enum step s = STEP_ON;
    for (bool end = false; s == STEP_ON && !end;) {
        if (stop_asked(e)) {
            s = __atomic_load_n(&e->cancel_request, __ATOMIC_ACQUIRE) ? STEP_CANCEL : STEP_PAUSE;
            break;
        }
        long n = fs->read(fs->ctx, h, at, chunk, TE_PIPE_CHUNK);
        if (n < 0) {
            s = pause_for(e, (int)-n, "The checksum list can't be read.");
            break;
        }
        at += (uint64_t)n;
        end = n == 0;
        for (long i = 0; s == STEP_ON && i < (end ? 1 : n); i++) {
            if (!end && chunk[i] != '\n') {
                if (len <= TL_READ_MAX)
                    line[len] = chunk[i];
                len++;
                continue;
            }
            if (end && len == 0)
                break;                  /* (the last line had its "\n") */
            number++;
            s = check_line(e, top, line, len > TL_READ_MAX ? TL_READ_MAX + 1 : len, number,
                           &files);
            len = 0;
        }
    }
    fs->close(fs->ctx, h);
    if (s != STEP_ON)
        return s;
    if (files == 0)
        return pause_for(e, EINVAL, "The checksum list names no files.");
    err = tj_set_walked(j);
    if (err < 0)
        return journal_ok(e, err);
    return flush_or_pause(e, true);
}

static enum step walk(struct te_engine *e)
{
    struct tj_job *j = e->job;
    if (j->count > 0) {
        /* A walk a crash cut short is done again: the journal is written
         * whole first, without the old items, so a crash during the new
         * walk never leaves the two mixed. */
        tj_clear_items(j);
        int err = tj_write_all(j);
        if (err == 0)
            err = e->fs->journal_replace(e->fs->ctx, j->out.data, j->out.size);
        if (err < 0)
            return pause_for(e, -err, "The job's record can't be written.");
        tj_out_clear(j);
    }
    if (j->op == TJ_CHECK)
        return walk_check(e);
    for (uint32_t i = 0; i < j->source_count; i++) {
        struct te_stat st;
        const char *name = base_name(j->sources[i]);
        int err = walk_lstat(e, e->src_base[i], name, &st);
        if (err == -ENOENT) {
            /* Gone before the job began: that one waits ("no longer
             * there"), the rest goes on. */
            uint32_t id;
            err = tj_add_item(j, TJ_NONE, i, TJ_FILE, 0, 0, name, &id);
            if (err == 0)
                err = set_aside(j, id, TJ_REASON_GONE, ENOENT, 0, 0);
            if (err < 0)
                return walk_failed(e, err);
            continue;
        }
        if (err < 0)
            return walk_failed(e, err);
        if (st.kind < TJ_FILE || st.kind > TJ_LINK) {
            e->specials++;
            continue;
        }
        uint32_t id;
        err = tj_add_item(j, TJ_NONE, i, st.kind, st.kind == TJ_FILE ? st.size : 0, st.mtime,
                          name, &id);
        if (err < 0)
            return walk_failed(e, err);
        /* Its own name at the destination (a Restore: the name it had
         * before the Trash). */
        if (j->op != TJ_DELETE && j->source_as[i][0] != '\0' &&
            (err = tj_set_dest_name(j, id, j->source_as[i])) < 0)
            return walk_failed(e, err);
        /* A copy into the folder it is in: "name - Copy" (C5). */
        char parent[TJ_PATH_MAX];
        parent_of(j->sources[i], parent, sizeof parent);
        if (j->op == TJ_COPY && strcmp(parent, j->dest) == 0) {
            char fresh[TJ_NAME_MAX];
            err = free_name(e, id, true, fresh);
            if (err == 0)
                err = tj_set_dest_name(j, id, fresh);
            if (err < 0 && err != -ENOMEM)
                err = set_aside(j, id, TJ_REASON_ERROR, -err, 0, 0);
            if (err < 0)
                return walk_failed(e, err);
        }
        if ((err = precheck(e, id)) < 0)
            return walk_failed(e, err);
    }
    int clash = same_name_check(e, 0);
    if (clash < 0)
        return walk_failed(e, clash);
    for (uint32_t id = 0; id < j->count; id++) {
        if (stop_asked(e))
            return __atomic_load_n(&e->cancel_request, __ATOMIC_ACQUIRE) ? STEP_CANCEL
                                                                         : STEP_PAUSE;
        if (j->items[id].kind != TJ_DIR || j->items[id].state != TJ_WAITING)
            continue;
        /* A folder moved by one rename takes its contents along: they
         * need no items. */
        enum step s = list_folder(e, id);
        if (s != STEP_ON)
            return s;
    }
    int err = tj_set_walked(j);
    if (err < 0)
        return journal_ok(e, err);
    return flush_or_pause(e, true);
}

/* ----------------------------------------------------------- hashing -- */

static int hash_open(struct te_engine *e, int h, uint8_t out[TE_HASH_SIZE], uint64_t *size);

/* Read a whole file and hash it; its size goes to *size. */
static int hash_file(struct te_engine *e, int base, const char *rel, bool from_media,
                     uint8_t out[TE_HASH_SIZE], uint64_t *size)
{
    const struct te_fs *fs = e->fs;
    int h;
    int err = fs->open_read(fs->ctx, base, rel, from_media, &h);
    if (err < 0)
        return err;
    return hash_open(e, h, out, size);
}

/* The same for the copy just written, from the disk, and only if its name
 * still holds the file `written` is open on (K811). */
static int hash_written(struct te_engine *e, int base, const char *rel, int written,
                        uint8_t out[TE_HASH_SIZE], uint64_t *size)
{
    const struct te_fs *fs = e->fs;
    int h;
    int err = fs->open_read_same(fs->ctx, base, rel, written, &h);
    if (err < 0)
        return err;
    return hash_open(e, h, out, size);
}

/* Hash the open file `h` to its end, and close it. */
static int hash_open(struct te_engine *e, int h, uint8_t out[TE_HASH_SIZE], uint64_t *size)
{
    const struct te_fs *fs = e->fs;
    int err = 0;
    struct blake2b b;
    blake2b_init(&b);
    uint64_t at = 0;
    for (;;) {
        if (stop_asked(e)) {
            err = -EINTR;
            break;
        }
        long n = fs->read(fs->ctx, h, at, e->buffers, TE_PIPE_CHUNK);
        if (n < 0) {
            err = (int)n;
            break;
        }
        if (n == 0)
            break;
        blake2b_update(&b, e->buffers, (size_t)n);
        at += (uint64_t)n;
        if (e->job->op == TJ_CHECK) {
            /* A check's only reading: its progress. */
            e->progress.bytes_done += (uint64_t)n;
            if (e->on_progress != NULL)
                e->on_progress(e->progress_arg, &e->progress);
        }
    }
    fs->close(fs->ctx, h);
    if (err == 0) {
        blake2b_final(&b, out);
        *size = at;
    }
    return err;
}

/* ---------------------------------------------------- copy and place -- */

/* Put the file at temp `trel` into `drel`'s place. `action` TP_REPLACE
 * replaces only the file the decision was made on (`seen`): through the
 * Trash when the backend has one, else SYS_FILE_REPLACE with EXPECT. The
 * job's `try` record is synced first (C2). Returns 0, -EEXIST / -ESTALE
 * (the name is not as decided: a conflict again), or an error. */
/*
 * Replace, the old file to the Trash. The old file is first renamed, by
 * the confined call, to the job's own hidden name in its folder
 * (.kt-JOB-ITEM.old), and checked there to be the very file decided on;
 * only that name goes to the Trash (which works by path), so whatever
 * happens to the folders meanwhile, the Trash only ever takes a file
 * this job named - after the new file took the name (K1451), so a failed
 * rename never leaves the old file in the Trash unrecorded. A Trash on
 * another volume (-EXDEV) is not used: the old file is removed after the
 * new one is in place, as a plain Replace. A power cut in the middle
 * leaves the old file under the hidden name, never lost.
 */
static int replace_to_trash(struct te_engine *e, uint32_t id, int base, const char *trel,
                            const char *brel, const char *drel, const struct te_stat *was)
{
    const struct te_fs *fs = e->fs;
    struct tj_job *j = e->job;
    char dparent[TJ_PATH_MAX], hidden[TJ_PATH_MAX], name[48];
    snprintf(name, sizeof name, ".kt-%lu-%u.old", (unsigned long)j->id, (unsigned)id);
    int err = dest_parent_rel(j, id, dparent, sizeof dparent);
    if (err == 0)
        err = join(hidden, sizeof hidden, dparent, name);
    if (err < 0)
        return err;
    err = fs->rename(fs->ctx, e->dest_base, drel, hidden);
    if (err == -EEXIST) {
        /* The old file of an earlier try a crash cut short: it goes to
         * the Trash first (it is someone's data, never just removed). */
        char stale[TJ_NAME_MAX];
        err = fs->trash(fs->ctx, e->dest_base, hidden, drel, stale);
        if (err == 0)
            err = fs->rename(fs->ctx, e->dest_base, drel, hidden);
    }
    if (err < 0)
        return err == -ENOENT ? -ESTALE : err;
    struct te_stat st;
    err = fs->lstat(fs->ctx, e->dest_base, hidden, &st);
    if (err < 0 || st.kind != TJ_FILE || st.size != was->size || st.mtime != was->mtime ||
        st.mtime_ns != was->mtime_ns) {
        /* Not the file decided on (changed in the instant between): put
         * back, and asked again. */
        if (fs->rename(fs->ctx, e->dest_base, hidden, drel) < 0)
            e->warnings++;
        return err < 0 ? err : -ESTALE;
    }
    /* The new file takes the name before the old one goes to the Trash
     * (K1451): a failed rename then only puts the old file back, and
     * nothing is in the Trash without the `old` record that undo and
     * put-back need (history() writes it once the item is done). */
    err = fs->rename(fs->ctx, base, trel, brel);
    if (err < 0) {
        if (fs->rename(fs->ctx, e->dest_base, hidden, drel) < 0)
            e->warnings++;
        return err;
    }
    err = fs->trash(fs->ctx, e->dest_base, hidden, drel, e->replaced_name);
    if (err == 0)
        return 0;
    e->replaced_name[0] = '\0';
    if (err == -EXDEV || err == -ENOSYS) {
        /* No Trash on this volume: a plain Replace. */
        if (fs->unlink(fs->ctx, e->dest_base, hidden) < 0)
            e->warnings++;
        return 0;
    }
    /* The Trash refused: everything back as it was - the new file to its
     * temp name, the old one to its own (either failing leaves the old
     * file under the hidden name, never lost; counted). */
    if (fs->rename(fs->ctx, base, brel, trel) < 0 ||
        fs->rename(fs->ctx, e->dest_base, hidden, drel) < 0)
        e->warnings++;
    return err;
}

/* `trel` and `brel` are relative to `base` (the destination base for a
 * copy; a same-volume move's common folder); `drel` is the same target
 * relative to the destination base, for the checks and the Trash. */
static int place(struct te_engine *e, uint32_t id, int base, const char *trel, const char *brel,
                 const char *drel, enum tp_action action)
{
    const struct te_fs *fs = e->fs;
    struct tj_job *j = e->job;
    struct te_stat now_there = { 0 };
    e->replaced_name[0] = '\0';
    if (action == TP_REPLACE) {
        int err = fs->lstat(fs->ctx, e->dest_base, drel, &now_there);
        if (err < 0)
            return err == -ENOENT ? -ESTALE : err;
        struct tj_item *it = &j->items[id];
        if (now_there.kind == TJ_DIR)
            return -ESTALE;
        /* Still what it was when decided (the seen size and time; the
         * time at the destination's precision). A person's decision is
         * always checked; a rule's has nothing seen to check against. */
        if (it->decision != TJ_DECIDE_NONE || it->seen_size != 0 || it->seen_mtime != 0) {
            if (now_there.size != it->seen_size ||
                !tp_same_time(now_there.mtime, it->seen_mtime, e->dest_vol.time_step))
                return -ESTALE;
        }
    }
    int err = tj_set_tried(j, id);
    if (err < 0)
        return err;
    enum step s = flush_or_pause(e, true);
    if (s != STEP_ON)
        return -EIO;                    /* (the pause is set) */
    if (action == TP_REPLACE) {
        if (fs->trash != NULL && now_there.kind == TJ_FILE)
            return replace_to_trash(e, id, base, trel, brel, drel, &now_there);
        if (now_there.kind == TJ_LINK) {
            /* A link is never replaced through (I5): removed, then the
             * new file renamed into its place (never replacing: a name
             * taken in between is -EEXIST). Removed only while it is
             * still the link looked at, judged with the removal (K1453;
             * audit 16, r3 L2): a file someone who writes the folder
             * swapped in after the look is never removed (-ESTALE). */
            err = fs->unlink_known(fs->ctx, e->dest_base, drel, &now_there);
            return err < 0 ? err : fs->rename(fs->ctx, base, trel, brel);
        }
        return fs->replace(fs->ctx, base, trel, brel, &now_there);
    }
    return fs->rename(fs->ctx, base, trel, brel);
}

/* What is at `rel` at the destination, for tp_conflict. */
static int seen_at(struct te_engine *e, const char *rel, struct tp_seen *seen)
{
    struct te_stat st;
    int err = e->fs->lstat(e->fs->ctx, e->dest_base, rel, &st);
    if (err == -ENOENT) {
        *seen = (struct tp_seen){ 0 };
        return 0;
    }
    if (err < 0)
        return err;
    *seen = (struct tp_seen){ st.kind != 0 ? st.kind : TJ_FILE, st.size, st.mtime };
    return 0;
}

static enum step set_aside_conflict(struct te_engine *e, uint32_t id, const char *drel)
{
    struct tp_seen seen;
    int err = seen_at(e, drel, &seen);
    if (err < 0)
        return item_failed(e, id, err, true);
    if (seen.kind == 0) {
        /* Gone again meanwhile: try again soon - a few times; a name
         * that is taken but can't be seen is an error to show. */
        struct tj_item *it = &e->job->items[id];
        if (it->tries >= TP_TRIES)
            return journal_ok(e, set_aside(e->job, id, TJ_REASON_ERROR, EEXIST, 0, 0));
        it->tries++;
        e->retry_at[id] = now(e) + tp_retry_delay_ms(e->retry_base_ms, it->tries);
        return STEP_ON;
    }
    return journal_ok(e, set_aside_seen(e->job, id, TJ_REASON_CONFLICT, &seen));
}

/* After a file is in place in a move across volumes (C1): the folder
 * synced, `done` synced, the source checked unchanged, then deleted, then
 * `moved`. A source that changed, or can't be deleted, is kept (counted:
 * the person is told). */
/* The copy is done but its source couldn't be removed yet: a passing
 * error is tried again later in this run (finish_unmoved), anything else
 * keeps the source, counted (the person sees it). A gone disk pauses. */
static enum step move_kept(struct te_engine *e, uint32_t id, int err)
{
    struct tj_item *it = &e->job->items[id];
    int code = err < 0 ? -err : err;
    /* (Only the job's cancel or pause end it here: a stop of this one
     * file comes too late, the copy is whole, and must not pause the job.) */
    if (code == EINTR && __atomic_load_n(&e->cancel_request, __ATOMIC_ACQUIRE))
        return STEP_CANCEL;
    if (code == EINTR && __atomic_load_n(&e->pause_request, __ATOMIC_ACQUIRE))
        return STEP_PAUSE;
    enum tp_class class = tp_classify(code, true);
    if (class == TP_JOB || roots_gone(e, it->top))
        return pause_for(e, class == TP_JOB ? code : ENODEV, NULL);
    if (class == TP_PASSING && it->tries < TP_TRIES) {
        it->tries++;
        e->retry_at[id] = now(e) + tp_retry_delay_ms(e->retry_base_ms, it->tries);
        return STEP_ON;
    }
    e->kept_sources++;
    e->retry_at[id] = UINT64_MAX;       /* not tried again in this run */
    return STEP_ON;
}

static enum step finish_move(struct te_engine *e, uint32_t id, const struct te_stat *before)
{
    const struct te_fs *fs = e->fs;
    struct tj_job *j = e->job;
    struct tj_item *it = &j->items[id];
    char srel[TJ_PATH_MAX], dparent[TJ_PATH_MAX];
    if (rel_path(j, id, false, srel, sizeof srel) < 0 ||
        dest_parent_rel(j, id, dparent, sizeof dparent) < 0)
        return STEP_ON;
    int dir;
    int err = fs->open_dir(fs->ctx, e->dest_base, dparent[0] != '\0' ? dparent : NULL, &dir);
    if (err == 0) {
        err = fs->sync(fs->ctx, dir);
        fs->close(fs->ctx, dir);
    }
    if (err < 0)
        return move_kept(e, id, err);
    enum step s = flush_or_pause(e, true);
    if (s != STEP_ON)
        return s;
    struct te_stat st;
    err = fs->lstat(fs->ctx, e->src_base[it->top], srel, &st);
    if (err == -ENOENT) {
        return journal_ok(e, tj_set_moved(j, id));      /* someone else did */
    }
    if (err == 0 && before != NULL &&
        (st.kind != before->kind || st.size != before->size || st.mtime != before->mtime ||
         st.mtime_ns != before->mtime_ns)) {
        e->kept_sources++;              /* changed since the copy: kept */
        e->retry_at[id] = UINT64_MAX;
        return STEP_ON;
    }
    /* K820: a file goes only while it is still what was copied, judged
     * with the deletion itself (a write after the look above is caught). */
    if (err == 0)
        err = before != NULL && before->kind == TJ_FILE
                  ? fs->unlink_known(fs->ctx, e->src_base[it->top], srel, before)
                  : fs->unlink(fs->ctx, e->src_base[it->top], srel);
    if (err == -ESTALE) {
        e->kept_sources++;              /* changed just now: kept */
        e->retry_at[id] = UINT64_MAX;
        return STEP_ON;
    }
    if (err < 0)
        return move_kept(e, id, err);
    if ((err = tj_set_moved(j, id)) < 0)
        return journal_ok(e, err);
    return flush_or_pause(e, false);
}

static enum step take_request(struct te_engine *e);

/*
 * A move's items placed but not recorded as moved: a crash came between
 * `done` and `moved` (the source may be deleted or not), or the source
 * couldn't be deleted in an earlier run. Nothing is known about the
 * source since, so it is deleted only if it is the same as the copy:
 * the same checksum for a file (the copy read from the disk), the same
 * target for a link. A source that differs is kept, and counted.
 */
static enum step finish_unmoved(struct te_engine *e, uint64_t *next, bool *changed)
{
    const struct te_fs *fs = e->fs;
    struct tj_job *j = e->job;
    for (uint32_t id = 0; id < j->count; id++) {
        struct tj_item *it = &j->items[id];
        if (it->state != TJ_DONE || it->kind == TJ_DIR || (it->done & TJ_DONE_MOVED) ||
            (it->done & TJ_DONE_SKIPPED) ||
            !(it->done & (TJ_DONE_CREATED | TJ_DONE_REPLACED | TJ_DONE_FOUND)) ||
            e->retry_at[id] == UINT64_MAX)
            continue;
        if (e->retry_at[id] > now(e)) {
            if (e->retry_at[id] < *next)
                *next = e->retry_at[id];
            continue;
        }
        uint64_t was_retry = e->retry_at[id];
        uint32_t was_kept = e->kept_sources;

        enum step s = take_request(e);
        if (s != STEP_ON)
            return s;
        char srel[TJ_PATH_MAX], drel[TJ_PATH_MAX];
        if (rel_path(j, id, false, srel, sizeof srel) < 0 ||
            rel_path(j, id, true, drel, sizeof drel) < 0)
            continue;
        struct te_stat st;
        int err = fs->lstat(fs->ctx, e->src_base[it->top], srel, &st);
        if (err == -ENOENT) {
            if ((s = journal_ok(e, tj_set_moved(j, id))) != STEP_ON)
                return s;
            *changed = true;
            continue;
        }
        bool same = false;
        if (err == 0 && it->kind == TJ_FILE && st.kind == TJ_FILE) {
            uint8_t a[TE_HASH_SIZE], b[TE_HASH_SIZE];
            uint64_t sa = 0, sb = 0;
            err = hash_file(e, e->src_base[it->top], srel, false, a, &sa);
            if (err == 0)
                err = hash_file(e, e->dest_base, drel, true, b, &sb);
            same = err == 0 && sa == sb && memcmp(a, b, sizeof a) == 0;
        } else if (err == 0 && it->kind == TJ_LINK && st.kind == TJ_LINK) {
            char a[TJ_PATH_MAX], b[TJ_PATH_MAX];
            long la = fs->readlink(fs->ctx, e->src_base[it->top], srel, a, sizeof a);
            long lb = fs->readlink(fs->ctx, e->dest_base, drel, b, sizeof b);
            same = la >= 0 && lb >= 0 && strcmp(a, b) == 0;
        }
        if (err == -EINTR && __atomic_load_n(&e->cancel_request, __ATOMIC_ACQUIRE))
            return STEP_CANCEL;
        if (err == -EINTR && __atomic_load_n(&e->pause_request, __ATOMIC_ACQUIRE))
            return STEP_PAUSE;
        if (!same) {
            if (err < 0 && err != -EINTR) {
                if ((s = move_kept(e, id, err)) != STEP_ON)
                    return s;
            } else {
                e->kept_sources++;      /* not the same as the copy: kept */
                e->retry_at[id] = UINT64_MAX;
            }
            *changed = true;
            continue;
        }
        /* (finish_move checks the source is still what was compared.) */
        if ((s = finish_move(e, id, &st)) != STEP_ON)
            return s;
        if ((it->done & TJ_DONE_MOVED) || e->retry_at[id] != was_retry ||
            e->kept_sources != was_kept)
            *changed = true;
    }
    return STEP_ON;
}

/* What a placed item leaves for its history (TR5): the file's checksum
 * as it was read (NULL: none - a move by rename doesn't read it), and,
 * for a Replace, the old file's name in the Trash. After its `done`. */
static int history(struct te_engine *e, uint32_t id, const uint8_t *sum)
{
    struct tj_job *j = e->job;
    int err = 0;
    if (sum != NULL && j->items[id].kind == TJ_FILE && tj_sum(j, id) == NULL)
        err = tj_set_sum(j, id, sum);
    if (err == 0 && e->replaced_name[0] != '\0' && (j->items[id].done & TJ_DONE_REPLACED))
        err = tj_set_old(j, id, e->replaced_name);
    e->replaced_name[0] = '\0';
    return err;
}

/* An undo (TJ_UNDO): is the file at `rel` still what the job made? Its
 * checksum read from the disk itself, when the job kept one; else its
 * kind, size and time (a move by rename never read it). 0 yes, 1 it
 * changed, or a negative errno (-ENOENT: gone). *checked: what was seen
 * before the file was read - the undo acts with it as the expectation
 * (K820), so a write during or after the check is caught. */
static int undo_unchanged(struct te_engine *e, int base, const char *rel, uint32_t id,
                          struct te_stat *checked)
{
    const struct tj_job *j = e->job;
    const struct tj_item *it = &j->items[id];
    struct te_stat st;
    int err = e->fs->lstat(e->fs->ctx, base, rel, &st);
    if (err == 0)
        *checked = st;
    if (err < 0)
        return err;
    if (st.kind != it->kind)
        return 1;
    if (it->kind != TJ_FILE)
        return 0;                       /* a link or folder: as it is       */
    const uint8_t *sum = tj_sum(j, id);
    if (sum == NULL)
        return st.size == it->size && st.mtime == it->mtime ? 0 : 1;
    if (st.size != it->size)
        return 1;
    uint8_t got[TE_HASH_SIZE];
    uint64_t size = 0;
    err = hash_file(e, base, rel, true, got, &size);
    if (err < 0)
        return err;
    return size == it->size && memcmp(got, sum, TE_HASH_SIZE) == 0 ? 0 : 1;
}

/* The undo check's answer, for an item: on (0), or what was done with it.
 * *checked as undo_unchanged's, when *go. */
static enum step undo_check(struct te_engine *e, uint32_t id, int base, const char *rel,
                            bool *go, struct te_stat *checked)
{
    *go = false;
    int r = undo_unchanged(e, base, rel, id, checked);
    if (r == 0) {
        *go = true;
        return STEP_ON;
    }
    if (r == 1)
        return journal_ok(e, tj_set_left(e->job, id, TJ_REASON_CHANGED, 0));
    if (r == -ENOENT)
        return journal_ok(e, tj_set_left(e->job, id, TJ_REASON_GONE, 0));
    return item_failed(e, id, r, false);
}

/* A file copied whole and placed (section 4): see the file's comment. */
static enum step copy_file(struct te_engine *e, uint32_t id, enum tp_action action)
{
    const struct te_fs *fs = e->fs;
    struct tj_job *j = e->job;
    struct tj_item *it = &j->items[id];
    char srel[TJ_PATH_MAX], drel[TJ_PATH_MAX], dparent[TJ_PATH_MAX], trel[TJ_PATH_MAX];
    char temp[48];
    int err = rel_path(j, id, false, srel, sizeof srel);
    if (err == 0)
        err = rel_path(j, id, true, drel, sizeof drel);
    if (err == 0)
        err = dest_parent_rel(j, id, dparent, sizeof dparent);
    te_temp_name(j->id, id, temp, sizeof temp);
    if (err == 0)
        err = join(trel, sizeof trel, dparent, temp);
    if (err < 0)
        return journal_ok(e, set_aside(j, id, TJ_REASON_ERROR, ENAMETOOLONG, 0, 0));
    int in = -1, out = -1;
    err = fs->open_read(fs->ctx, e->src_base[it->top], srel, false, &in);
    if (err < 0)
        return item_failed(e, id, err, false);
    struct te_stat before, after;
    err = fs->fstat(fs->ctx, in, &before);
    if (err == 0 && before.kind != TJ_FILE)
        err = -EINVAL;          /* swapped for a device or folder since the walk */
    if (err < 0) {
        fs->close(fs->ctx, in);
        return item_failed(e, id, err, false);
    }
    err = fs->create(fs->ctx, e->dest_base, trel, &out);
    if (err == -EEXIST) {
        /* Our own temporary name, left by a crash: this job's alone. */
        fs->unlink(fs->ctx, e->dest_base, trel);
        err = fs->create(fs->ctx, e->dest_base, trel, &out);
    }
    if (err < 0) {
        fs->close(fs->ctx, in);
        return item_failed(e, id, err, true);
    }
    bool verify = (j->flags & TJ_VERIFY) || j->op == TJ_MOVE;
    struct blake2b hash;
    blake2b_init(&hash);
    bool at_dest = false;
    uint64_t bytes_before = e->progress.bytes_done;
    /* Always hashed (the reader thread does it, no extra pass): the sum is
     * kept for undo and checksum lists (TR5); verify also reads it back. */
    err = te_copy_data(e, in, out, before.size, &hash, &at_dest);
    if (err == 0) {
        at_dest = true;
        err = fs->sync(fs->ctx, out);
    }
    if (err == 0 && fs->set_mtime(fs->ctx, out, before.mtime, before.mtime_ns) < 0)
        e->warnings++;                  /* a time that can't be kept (I2) */
    /* `out` stays open until the verify (K811): it names the file this
     * copy wrote, whatever its temporary name holds by then. */
    if (err == 0) {
        at_dest = false;
        err = fs->fstat(fs->ctx, in, &after);
        if (err == 0 && (after.size != before.size || after.mtime != before.mtime ||
                         after.mtime_ns != before.mtime_ns))
            err = -EAGAIN;              /* it changed while it was copied (I7) */
    }
    fs->close(fs->ctx, in);
    /* The source's mode - where its volume keeps one: from FAT, exFAT or
     * NTFS every file says 0755 or 0444 from where it is, and the copy
     * gets the ordinary 0644 instead (audit 16). Until this, private. */
    uint32_t mode = e->src_vol[it->top].modes ? before.mode : 0644u;
    if (err == 0 && e->dest_vol.modes && fs->chmod(fs->ctx, e->dest_base, trel, mode) < 0)
        e->warnings++;
    uint8_t want[TE_HASH_SIZE];
    if (err == 0)
        blake2b_final(&hash, want);
    /* An undo's move back: the file must still be what the job made. */
    const uint8_t *expect = (j->flags & TJ_UNDO) ? tj_sum(j, id) : NULL;
    if (err == 0 && expect != NULL &&
        (before.size != j->items[id].size || memcmp(expect, want, TE_HASH_SIZE) != 0)) {
        fs->close(fs->ctx, out);
        fs->unlink(fs->ctx, e->dest_base, trel);
        e->progress.bytes_done = bytes_before;
        return journal_ok(e, tj_set_left(j, id, TJ_REASON_CHANGED, 0));
    }
    /* Without a sum, by size and time as undo_check judged it - on the
     * very file copied (K820: a change between that check and this open
     * is caught; one after it, by finish_move's deletion). */
    if (err == 0 && (j->flags & TJ_UNDO) && expect == NULL &&
        (before.size != j->items[id].size || before.mtime != j->items[id].mtime)) {
        fs->close(fs->ctx, out);
        fs->unlink(fs->ctx, e->dest_base, trel);
        e->progress.bytes_done = bytes_before;
        return journal_ok(e, tj_set_left(j, id, TJ_REASON_CHANGED, 0));
    }
    if (err == 0 && verify) {
        /* The copy as the disk holds it (K4), compared with what was read;
         * and the very file written, not one swapped in under its
         * temporary name (K811: -ESTALE, the item fails, nothing placed). */
        uint8_t got[TE_HASH_SIZE];
        uint64_t size = 0;
        at_dest = true;
        err = hash_written(e, e->dest_base, trel, out, got, &size);
        if (err == 0 && (size != before.size || memcmp(want, got, sizeof want) != 0))
            err = -EIO;
    }
    int closed = fs->close(fs->ctx, out);
    if (err == 0 && closed < 0) {
        at_dest = true;
        err = closed;
    }
    if (err < 0) {
        fs->unlink(fs->ctx, e->dest_base, trel);
        e->progress.bytes_done = bytes_before;
        return item_failed(e, id, err, at_dest);
    }
    err = place(e, id, e->dest_base, trel, drel, drel, action);
    if (e->pause_error != 0 || e->error != 0) {
        fs->unlink(fs->ctx, e->dest_base, trel);
        return e->error != 0 ? STEP_FAIL : STEP_PAUSE;
    }
    if (err == -EEXIST || err == -ESTALE || err == -ELOOP) {
        fs->unlink(fs->ctx, e->dest_base, trel);
        e->progress.bytes_done = bytes_before;
        return set_aside_conflict(e, id, drel);
    }
    if (err < 0) {
        fs->unlink(fs->ctx, e->dest_base, trel);
        e->progress.bytes_done = bytes_before;
        return item_failed(e, id, err, true);
    }
    dest_ok(e);
    err = tj_set_done(j, id, action == TP_REPLACE ? TJ_DONE_REPLACED : TJ_DONE_CREATED);
    if (err == 0)
        err = history(e, id, want);
    if (err < 0)
        return journal_ok(e, err);
    if (j->op == TJ_MOVE)
        return finish_move(e, id, &before);
    return flush_or_pause(e, false);
}

/* A link, copied as a link (never followed). */
static enum step copy_link(struct te_engine *e, uint32_t id, enum tp_action action)
{
    const struct te_fs *fs = e->fs;
    struct tj_job *j = e->job;
    struct tj_item *it = &j->items[id];
    char srel[TJ_PATH_MAX], drel[TJ_PATH_MAX], dparent[TJ_PATH_MAX], trel[TJ_PATH_MAX];
    char target[TJ_PATH_MAX], temp[48];
    int err = rel_path(j, id, false, srel, sizeof srel);
    if (err == 0)
        err = rel_path(j, id, true, drel, sizeof drel);
    if (err == 0)
        err = dest_parent_rel(j, id, dparent, sizeof dparent);
    te_temp_name(j->id, id, temp, sizeof temp);
    if (err == 0)
        err = join(trel, sizeof trel, dparent, temp);
    if (err < 0)
        return journal_ok(e, set_aside(j, id, TJ_REASON_ERROR, ENAMETOOLONG, 0, 0));
    if (!e->dest_vol.links)
        return journal_ok(e, set_aside(j, id, TJ_REASON_ERROR, EPERM, 0, 0));
    struct te_stat before;
    err = fs->lstat(fs->ctx, e->src_base[it->top], srel, &before);
    if (err == 0 && before.kind != TJ_LINK)
        err = -EINVAL;
    long n = err < 0 ? err : fs->readlink(fs->ctx, e->src_base[it->top], srel, target,
                                          sizeof target);
    if (n < 0)
        return item_failed(e, id, (int)n, false);
    /* As a file: made under the job's own temporary name, then put in
     * place by place() - which never replaces without the person's (or
     * the rule's) say, and checks what it replaces (I5). */
    err = fs->symlink(fs->ctx, e->dest_base, trel, target);
    if (err == -EEXIST) {
        fs->unlink(fs->ctx, e->dest_base, trel);        /* ours, from a crash */
        err = fs->symlink(fs->ctx, e->dest_base, trel, target);
    }
    if (err < 0)
        return item_failed(e, id, err, true);
    err = place(e, id, e->dest_base, trel, drel, drel, action);
    if (err < 0)
        fs->unlink(fs->ctx, e->dest_base, trel);
    if (e->pause_error != 0 || e->error != 0)
        return e->error != 0 ? STEP_FAIL : STEP_PAUSE;
    if (err == -EEXIST || err == -ESTALE || err == -ELOOP)
        return set_aside_conflict(e, id, drel);
    if (err < 0)
        return item_failed(e, id, err, true);
    dest_ok(e);
    err = tj_set_done(j, id, action == TP_REPLACE ? TJ_DONE_REPLACED : TJ_DONE_CREATED);
    if (err == 0)
        err = history(e, id, NULL);     /* (a link: its old file, if any) */
    if (err < 0)
        return journal_ok(e, err);
    if (j->op == TJ_MOVE)
        return finish_move(e, id, &before);     /* C1, as for a file */
    return flush_or_pause(e, false);
}

/* A move on one volume: one rename (a folder takes its contents along). */
static enum step move_rename(struct te_engine *e, uint32_t id, enum tp_action action)
{
    const struct te_fs *fs = e->fs;
    struct tj_job *j = e->job;
    struct tj_item *it = &j->items[id];
    char srel[TJ_PATH_MAX], drel[TJ_PATH_MAX], from[TJ_PATH_MAX], to[TJ_PATH_MAX];
    int err = rel_path(j, id, false, srel, sizeof srel);
    if (err == 0)
        err = rel_path(j, id, true, drel, sizeof drel);
    if (err == 0)
        err = join(from, sizeof from, e->move_from[it->top], srel);
    if (err == 0)
        err = join(to, sizeof to, e->move_to[it->top], drel);
    /* What undo_check saw of this item, if it is an undo's file. */
    bool known = e->undo_known && e->undo_known_id == id && action != TP_REPLACE;
    struct te_stat checked = e->undo_known_stat;
    e->undo_known = false;
    if (err < 0)
        return journal_ok(e, set_aside(j, id, TJ_REASON_ERROR, ENAMETOOLONG, 0, 0));
    if (action == TP_REPLACE) {
        err = place(e, id, e->move_base[it->top], from, to, drel, TP_REPLACE);
    } else {
        /* `try` first, synced (C2): after a crash the name is known as
         * this job's, and the move as done. */
        if ((err = tj_set_tried(j, id)) < 0)
            return journal_ok(e, err);
        enum step s = flush_or_pause(e, true);
        if (s != STEP_ON)
            return s;
        /* K820: an undo moves back only the file it checked. */
        if (known)
            err = fs->rename_known(fs->ctx, e->move_base[it->top], from, to, &checked);
        else
            err = fs->rename(fs->ctx, e->move_base[it->top], from, to);
    }
    if (e->pause_error != 0 || e->error != 0)
        return e->error != 0 ? STEP_FAIL : STEP_PAUSE;
    if (known && err == -ESTALE)        /* changed since the check: left */
        return journal_ok(e, tj_set_left(j, id, TJ_REASON_CHANGED, 0));
    if (err == -EEXIST || err == -ESTALE || err == -ELOOP)
        return set_aside_conflict(e, id, drel);
    if (err == -EXDEV)
        return STEP_COPY_INSTEAD;       /* not one volume after all: copy */
    if (err < 0)
        return item_failed(e, id, err, true);
    dest_ok(e);
    err = tj_set_done(j, id, TJ_DONE_MOVED | (action == TP_REPLACE ? TJ_DONE_REPLACED : 0));
    if (err == 0)
        err = history(e, id, NULL);     /* (not read: no sum)               */
    if (err < 0)
        return journal_ok(e, err);
    e->progress.bytes_done += it->kind == TJ_FILE ? it->size : 0;
    return flush_or_pause(e, false);
}

/* K819: an undo of a move across disks finds the file's original place
 * taken by a file. If that file is byte for byte what the move copied
 * (its sum), the move never deleted its source - it was cancelled or
 * stopped between the copy and the deletion, or the source couldn't go -
 * and what the undo holds is a copy. That copy is removed, if it is
 * still what the move made (undo_check), and the original stays. True
 * with the step in *step; false: not such a file (the usual conflict). */
static bool left_copy(struct te_engine *e, uint32_t id, const char *drel, enum step *step)
{
    struct tj_job *j = e->job;
    struct tj_item *it = &j->items[id];
    struct te_stat original;
    int err = e->fs->lstat(e->fs->ctx, e->dest_base, drel, &original);
    if (err < 0 || original.kind != TJ_FILE)
        return false;
    uint8_t got[TE_HASH_SIZE];
    uint64_t size = 0;
    err = hash_file(e, e->dest_base, drel, true, got, &size);
    if (err == -EINTR) {
        *step = item_failed(e, id, err, false);
        return true;
    }
    if (err < 0 || size != it->size || memcmp(got, tj_sum(j, id), TE_HASH_SIZE) != 0)
        return false;                   /* someone else's file: a conflict */
    char srel[TJ_PATH_MAX];
    if (rel_path(j, id, false, srel, sizeof srel) < 0) {
        *step = journal_ok(e, set_aside(j, id, TJ_REASON_ERROR, ENAMETOOLONG, 0, 0));
        return true;
    }
    bool go;
    struct te_stat before;
    /* `before`: the copy as undo_check saw it before hashing it, so
     * finish_move deletes it only while it is still that (K820). */
    *step = undo_check(e, id, e->src_base[it->top], srel, &go, &before);
    if (!go)
        return true;
    /* The original once more, just before its copy goes: still the file
     * that was hashed (the fresh review: changed or deleted meanwhile,
     * the copy may be the only one left). Not: the copy stays, left. */
    struct te_stat now;
    err = e->fs->lstat(e->fs->ctx, e->dest_base, drel, &now);
    if (err < 0 || now.kind != TJ_FILE || now.size != original.size ||
        now.mtime != original.mtime || now.mtime_ns != original.mtime_ns) {
        *step = journal_ok(e, tj_set_left(j, id, TJ_REASON_CHANGED, 0));
        return true;
    }
    /* Found (the original, whole), then the copy goes as a move's source
     * does: finish_move syncs, checks it is unchanged, deletes it and
     * records `moved` - or keeps it and says so. */
    if ((err = tj_set_done(j, id, TJ_DONE_FOUND)) < 0) {
        *step = journal_ok(e, err);
        return true;
    }
    e->progress.bytes_done += it->size;
    *step = finish_move(e, id, &before);
    return true;
}

/* One item of a copy or move. */
static enum step transfer_item(struct te_engine *e, uint32_t id)
{
    struct tj_job *j = e->job;
    struct tj_item *it = &j->items[id];
    e->undo_known = false;              /* (set below, for this item only) */
    /* Skip, decided: whatever the reason was (a folder that couldn't be
     * listed, an error, a name), and whatever is there now. */
    if (it->decision == TJ_DECIDE_SKIP)
        return journal_ok(e, tj_set_done(j, id, TJ_DONE_SKIPPED));
    char drel[TJ_PATH_MAX];
    if (rel_path(j, id, true, drel, sizeof drel) < 0)
        return journal_ok(e, set_aside(j, id, TJ_REASON_ERROR, ENAMETOOLONG, 0, 0));
    struct tp_seen seen;
    int err = seen_at(e, drel, &seen);
    if (err < 0)
        return item_failed(e, id, err, true);
    if ((j->flags & TJ_UNDO) && j->op == TJ_MOVE && it->kind == TJ_FILE &&
        seen.kind == TJ_FILE && !e->same_volume[it->top] && tj_sum(j, id) != NULL) {
        enum step s;
        if (left_copy(e, id, drel, &s))
            return s;
    }
    /* A link the job tried, there with the same target: its own (C2;
     * a new link's time is its own, so tp_conflict can't tell). Its
     * source gone counts only for a move on one volume, whose rename took
     * it (K1454): for a copy, or a move across volumes (which removes the
     * source only after `done`), a gone source means someone else's link
     * may hold the name - nothing to compare it with, so the item goes on
     * as usual (a name taken: the person is asked). */
    if (it->kind == TJ_LINK && it->tried && seen.kind == TJ_LINK) {
        char srel[TJ_PATH_MAX], a[TJ_PATH_MAX], b[TJ_PATH_MAX];
        long la = rel_path(j, id, false, srel, sizeof srel) == 0
                      ? e->fs->readlink(e->fs->ctx, e->src_base[it->top], srel, a, sizeof a) : -1;
        long lb = e->fs->readlink(e->fs->ctx, e->dest_base, drel, b, sizeof b);
        bool renamed = la == -ENOENT && j->op == TJ_MOVE && e->same_volume[it->top];
        if (lb >= 0 && (renamed || (la >= 0 && strcmp(a, b) == 0))) {
            if ((err = tj_set_done(j, id, TJ_DONE_FOUND)) < 0)
                return journal_ok(e, err);
            if (j->op == TJ_MOVE) {
                if (la >= 0 && e->fs->unlink(e->fs->ctx, e->src_base[it->top], srel) < 0) {
                    e->kept_sources++;
                    return flush_or_pause(e, false);
                }
                if ((err = tj_set_moved(j, id)) < 0)
                    return journal_ok(e, err);
            }
            return flush_or_pause(e, false);
        }
    }
    /* A move on one volume the job renamed before a crash took its
     * `done` (C2): the job tried that name, the source is gone, and the
     * same kind of thing is there - moved already. */
    if (j->op == TJ_MOVE && e->same_volume[it->top] && it->tried && seen.kind == it->kind) {
        char srel[TJ_PATH_MAX];
        struct te_stat src;
        if (rel_path(j, id, false, srel, sizeof srel) == 0 &&
            e->fs->lstat(e->fs->ctx, e->src_base[it->top], srel, &src) == -ENOENT) {
            if (it->kind == TJ_FILE)
                e->progress.bytes_done += it->size;
            return journal_ok(e, tj_set_done(j, id, TJ_DONE_MOVED));
        }
    }
    /* What another item of this job put there is never replaced, merged
     * into as a file, or taken as found (C5). */
    bool ours = seen.kind != 0 && made_by_job(e, id, drel);
    enum tj_decision decision = it->decision;
    enum tp_action action = tp_conflict(it->kind, it->size, it->mtime, &seen, j->conflict,
                                        decision, it->tried, ours,
                                        e->dest_vol.time_step ? e->dest_vol.time_step : 1);
    if (ours && action == TP_ASIDE)
        return journal_ok(e, set_aside_seen(j, id, TJ_REASON_SAME_NAME, &seen));
    if (action == TP_KEEP_BOTH) {
        char fresh[TJ_NAME_MAX];
        err = free_name(e, id, false, fresh);
        if (err == -ENOMEM) {
            e->error = ENOMEM;
            return STEP_FAIL;
        }
        if (err < 0)
            return item_failed(e, id, err, true);
        if ((err = tj_set_dest_name(j, id, fresh)) < 0)
            return journal_ok(e, err);
        if (rel_path(j, id, true, drel, sizeof drel) < 0)
            return journal_ok(e, set_aside(j, id, TJ_REASON_ERROR, ENAMETOOLONG, 0, 0));
        if (e->index_size != 0 && index_insert(e, id, path_hash(e, drel)) < 0) {
            e->error = ENOMEM;
            return STEP_FAIL;
        }
        action = TP_GO;
    }
    switch (action) {
    case TP_SKIP:
        return journal_ok(e, tj_set_done(j, id, TJ_DONE_SKIPPED));
    case TP_FOUND:
        if (it->kind == TJ_FILE) {
            /* A move never deletes a source on a found file without
             * comparing the two (C2). */
            char srel[TJ_PATH_MAX];
            uint8_t a[TE_HASH_SIZE], b[TE_HASH_SIZE];
            uint64_t sa = 0, sb = 0;
            err = rel_path(j, id, false, srel, sizeof srel);
            if (err == 0)
                err = hash_file(e, e->src_base[it->top], srel, false, a, &sa);
            if (err == -ENOENT && j->op == TJ_MOVE) {
                /* Placed, then the source deleted, before a crash took
                 * the records: moved already. */
                if ((err = tj_set_done(j, id, TJ_DONE_FOUND)) < 0)
                    return journal_ok(e, err);
                return journal_ok(e, tj_set_moved(j, id));
            }
            if (err == 0)
                err = hash_file(e, e->dest_base, drel, true, b, &sb);
            if (err < 0)
                return item_failed(e, id, err, false);
            /* (Same size and time is not enough: someone else's file of
             * that size and time may have taken the name.) */
            if (sa != sb || memcmp(a, b, sizeof a) != 0)
                return set_aside_conflict(e, id, drel);
            if ((err = tj_set_done(j, id, TJ_DONE_FOUND)) == 0)
                err = history(e, id, b);
            if (err < 0)
                return journal_ok(e, err);
            if (j->op != TJ_MOVE)
                return flush_or_pause(e, false);
            return finish_move(e, id, NULL);
        }
        return journal_ok(e, tj_set_done(j, id, TJ_DONE_FOUND));
    case TP_ASIDE:
        return journal_ok(e, set_aside_seen(j, id, TJ_REASON_CONFLICT, &seen));
    case TP_MERGE:
        return journal_ok(e, tj_set_done(j, id, TJ_DONE_MERGED));
    case TP_GO:
    case TP_REPLACE:
    case TP_KEEP_BOTH:
        break;
    }
    /* Into the Trash: the note first, whole and durable, so nothing is
     * ever in the Trash without one (a note a failure leaves is stale and
     * harmless: its name is free in the Trash). */
    if ((j->flags & TJ_TRASH) && j->op == TJ_MOVE && it->parent == TJ_NONE) {
        err = e->fs->trash_note(e->fs->ctx, tj_dest_name(j, id), j->sources[it->top]);
        if (err < 0)
            return item_failed(e, id, err, true);
    }
    if ((j->flags & TJ_UNDO) && it->kind == TJ_FILE && j->op == TJ_MOVE &&
        (e->same_volume[it->top] || tj_sum(j, id) == NULL)) {
        /* Moving back by rename: only a file that is still what the job
         * moved. (A copy back across volumes compares what it reads as it
         * copies: copy_file, without reading the file twice - when there
         * is a sum to compare with; without one, by size and time here,
         * the fresh review's finding 6.) */
        char srel[TJ_PATH_MAX];
        if (rel_path(j, id, false, srel, sizeof srel) < 0)
            return journal_ok(e, set_aside(j, id, TJ_REASON_ERROR, ENAMETOOLONG, 0, 0));
        bool go;
        struct te_stat checked;
        enum step s = undo_check(e, id, e->src_base[it->top], srel, &go, &checked);
        if (!go)
            return s;
        /* By rename, the rename itself checks it once more (K820). */
        e->undo_known = true;
        e->undo_known_id = id;
        e->undo_known_stat = checked;
    }
    /* (A folder an undo keeps was there before the job: it is made again
     * here and its contents go back one by one; renamed away whole, it
     * would leave the place it was in before the job.) */
    /* Nor does an undo move a folder back whole (the fresh review,
     * finding 2): files changed or put in it since would go along
     * unchecked. It is made, its files go back one by one, each checked,
     * and what is left keeps the folder where it is (a kept source). */
    if (j->op == TJ_MOVE && e->same_volume[it->top] && !it->keep &&
        !((j->flags & TJ_UNDO) && it->kind == TJ_DIR)) {
        enum step s = move_rename(e, id, action);
        if (s != STEP_COPY_INSTEAD)
            return s;
    }
    if (it->kind == TJ_DIR) {
        /* Private while it fills (audit 16, r3 L3): its contents' names
         * are no one else's to list before the source folder's own mode
         * is given to it, after them (settle_folder). 0700 from the create
         * on, in the same call (K1459: a chmod after it left a moment at
         * the default mode, in which a program could open the folder and
         * list the names put in it later). */
        err = e->fs->mkdir_private(e->fs->ctx, e->dest_base, drel);
        if (err == -EEXIST)
            return set_aside_conflict(e, id, drel);
        if (err < 0)
            return item_failed(e, id, err, true);
        dest_ok(e);
        return journal_ok(e, tj_set_done(j, id, TJ_DONE_CREATED));
    }
    if (it->kind == TJ_LINK)
        return copy_link(e, id, action);
    return copy_file(e, id, action);
}

/* A delete job's file or link (folders come last, emptied). */
/* A check's item: a file read from the disk (K4) and compared with its
 * line of the list. A folder only groups the files below it. */
static enum step check_item(struct te_engine *e, uint32_t id)
{
    struct tj_job *j = e->job;
    const struct tj_item *it = &j->items[id];
    enum step s;
    if (it->kind != TJ_FILE) {
        s = journal_ok(e, tj_set_done(j, id, TJ_DONE_FOUND));
        return s == STEP_ON ? flush_or_pause(e, false) : s;
    }
    char rel[TJ_PATH_MAX];
    uint8_t got[TE_HASH_SIZE];
    uint64_t size = 0, before = e->progress.bytes_done;
    int err = rel_path(j, id, false, rel, sizeof rel);
    if (err == 0)
        err = hash_file(e, e->src_base[it->top], rel, true, got, &size);
    if (err == -ENOENT || err == -ENOTDIR) {
        s = journal_ok(e, tj_set_left(j, id, TJ_REASON_GONE, -err));
    } else if (err == -EISDIR) {
        s = journal_ok(e, tj_set_left(j, id, TJ_REASON_DIFFERS, EISDIR));   /* a folder now */
    } else if (err < 0) {
        e->progress.bytes_done = before;
        return item_failed(e, id, err, false);
    } else {
        bool same = it->sum != TJ_NONE && memcmp(j->sums[it->sum], got, TE_HASH_SIZE) == 0;
        s = journal_ok(e, same ? tj_set_done(j, id, TJ_DONE_FOUND)
                               : tj_set_left(j, id, TJ_REASON_DIFFERS, 0));
    }
    /* The progress bar counts the size the walk saw, whatever was read. */
    e->progress.bytes_done = before + it->size;
    return s == STEP_ON ? flush_or_pause(e, false) : s;
}

static enum step delete_item(struct te_engine *e, uint32_t id)
{
    struct tj_job *j = e->job;
    if (j->items[id].decision == TJ_DECIDE_SKIP)
        return journal_ok(e, tj_set_done(j, id, TJ_DONE_SKIPPED));
    char rel[TJ_PATH_MAX];
    int err = rel_path(j, id, false, rel, sizeof rel);
    if (err < 0)
        return journal_ok(e, set_aside(j, id, TJ_REASON_ERROR, ENAMETOOLONG, 0, 0));
    if (j->flags & TJ_UNDO) {
        /* Undoing a copy: only what is still the job's own copy goes. */
        bool go;
        struct te_stat checked;
        enum step s = undo_check(e, id, e->src_base[j->items[id].top], rel, &go, &checked);
        if (!go)
            return s;
        /* K820: removed only while it is still the file checked, judged
         * with the removal itself. */
        if (checked.kind == TJ_FILE) {
            err = e->fs->unlink_known(e->fs->ctx, e->src_base[j->items[id].top], rel, &checked);
            if (err == -ESTALE)
                return journal_ok(e, tj_set_left(j, id, TJ_REASON_CHANGED, 0));
            if (err < 0 && err != -ENOENT)
                return item_failed(e, id, err, true);
            dest_ok(e);
            return journal_ok(e, tj_set_done(j, id, TJ_DONE_DELETED));
        }
    }
    err = e->fs->unlink(e->fs->ctx, e->src_base[j->items[id].top], rel);
    if (err < 0 && err != -ENOENT)
        return item_failed(e, id, err, true);
    dest_ok(e);
    return journal_ok(e, tj_set_done(j, id, TJ_DONE_DELETED));
}

/* Can item `id` be worked on now? Its folder must be done first (a copy
 * or move). A folder skipped takes its contents along as skipped; a
 * folder moved by one rename takes them along as moved. */
enum ready { READY, NOT_YET, DONE_WITH_PARENT };

static enum ready parent_ready(struct te_engine *e, uint32_t id, uint32_t *flags)
{
    struct tj_job *j = e->job;
    uint32_t p = j->items[id].parent;
    if (j->op == TJ_DELETE || j->op == TJ_CHECK || p == TJ_NONE)
        return READY;
    const struct tj_item *parent = &j->items[p];
    if (parent->state != TJ_DONE)
        return NOT_YET;
    if (parent->done & TJ_DONE_SKIPPED) {
        *flags = TJ_DONE_SKIPPED;
        return DONE_WITH_PARENT;
    }
    if ((parent->done & TJ_DONE_MOVED) &&
        !(parent->done & (TJ_DONE_MERGED | TJ_DONE_CREATED | TJ_DONE_FOUND))) {
        *flags = TJ_DONE_MOVED;
        return DONE_WITH_PARENT;
    }
    return READY;
}

/* Waiting items not sent to the end that can run (a folder's contents
 * wait for it; a delete's folders go last anyway: neither keeps the
 * files sent to the end back). */
static uint32_t count_not_later(struct te_engine *e)
{
    const struct tj_job *j = e->job;
    uint32_t others = 0;
    for (uint32_t id = 0; id < j->count; id++) {
        const struct tj_item *it = &j->items[id];
        uint32_t f = 0;
        if (it->state == TJ_WAITING && !(id < e->later_size && e->later[id]) &&
            !(j->op == TJ_DELETE && it->kind == TJ_DIR) &&
            parent_ready(e, id, &f) != NOT_YET)
            others++;
    }
    return others;
}

/* ------------------------------------------------------------ folders -- */

/* A folder this job made (TJ_DONE_CREATED, not merged into one that was
 * there) gets its source folder's mode, now that its contents are in
 * (audit 16, r3 L3: it was left at the default, so a 0700 folder's names
 * could be listed by every account). Only where the destination keeps
 * modes. A source folder gone already (a move that removed it in an
 * earlier run) leaves the copy private (0700): never wider. A failure is
 * a warning, the folder staying private. */
static void settle_folder(struct te_engine *e, uint32_t id)
{
    const struct tj_job *j = e->job;
    const struct tj_item *it = &j->items[id];
    if (!e->dest_vol.modes || it->kind != TJ_DIR || it->state != TJ_DONE ||
        !(it->done & TJ_DONE_CREATED) || e->src_base[it->top] < 0)
        return;
    char srel[TJ_PATH_MAX], drel[TJ_PATH_MAX];
    struct te_stat st;
    if (rel_path(j, id, false, srel, sizeof srel) < 0 ||
        rel_path(j, id, true, drel, sizeof drel) < 0)
        return;
    int err = e->fs->lstat(e->fs->ctx, e->src_base[it->top], srel, &st);
    if (err == -ENOENT)
        return;
    if (err == 0 && st.kind != TJ_DIR)
        return;                         /* replaced since: nothing to copy */
    if (err == 0)
        err = e->fs->chmod(e->fs->ctx, e->dest_base, drel,
                           e->src_vol[it->top].modes ? st.mode : 0755u);
    if (err < 0)
        e->warnings++;
}

/* Every folder the job made and still has its source: settle_folder, at
 * the end of each run (the deepest first; a move's folders whose source
 * went were settled just before it went). */
static void settle_folders(struct te_engine *e)
{
    const struct tj_job *j = e->job;
    if (j->op != TJ_COPY && j->op != TJ_MOVE)
        return;
    for (uint32_t id = j->count; id-- > 0;)
        if (!(j->items[id].done & TJ_DONE_MOVED))
            settle_folder(e, id);
}

/* Last: the source folders a move emptied, and a delete job's folders,
 * deepest first. A folder with anything left in it stays. */
static enum step remove_folders(struct te_engine *e, uint64_t *next)
{
    struct tj_job *j = e->job;
    if (j->op == TJ_COPY)
        return STEP_ON;
    uint32_t *left = calloc(j->count ? j->count : 1, sizeof *left);
    if (left == NULL) {
        e->error = ENOMEM;
        return STEP_FAIL;
    }
    uint32_t *open = calloc(j->count ? j->count : 1, sizeof *open);
    if (open == NULL) {
        free(left);
        e->error = ENOMEM;
        return STEP_FAIL;
    }
    uint32_t gone = j->op == TJ_MOVE ? TJ_DONE_MOVED : TJ_DONE_DELETED;
    for (uint32_t id = 0; id < j->count; id++) {
        const struct tj_item *it = &j->items[id];
        bool removed = it->state == TJ_DONE && (it->done & gone);
        if (!removed && it->parent != TJ_NONE)
            left[it->parent]++;
        /* (and still to be done or decided: the folder waits for it) */
        if (it->state != TJ_DONE && it->parent != TJ_NONE)
            open[it->parent]++;
    }
    enum step s = STEP_ON;
    for (uint32_t id = j->count; id-- > 0 && s == STEP_ON;) {
        struct tj_item *it = &j->items[id];
        if (it->kind != TJ_DIR)
            continue;
        /* (An undo's items it doesn't act on are structure: most aren't
         * there at all - files the job never reached. So an undo tries
         * the folder once nothing in it is still to do, and rmdir says
         * whether anything is in it.) */
        bool undo = j->flags & TJ_UNDO;
        if (undo && open[id] != 0 && j->op == TJ_DELETE)
            continue;
        if (left[id] != 0 && !undo) {
            /* A delete job's folder that keeps something the person
             * skipped (or that couldn't be removed) is kept: done. */
            if (j->op == TJ_DELETE && it->state == TJ_WAITING && open[id] == 0) {
                s = journal_ok(e, tj_set_done(j, id, TJ_DONE_SKIPPED));
                if (s == STEP_ON && it->parent != TJ_NONE)
                    open[it->parent]--;
            }
            continue;
        }
        bool want = j->op == TJ_MOVE ? it->state == TJ_DONE && !(it->done & TJ_DONE_MOVED) &&
                                           !(it->done & TJ_DONE_SKIPPED) && !it->keep &&
                                           e->retry_at[id] != UINT64_MAX
                                     : it->state == TJ_WAITING && e->retry_at[id] <= now(e);
        if (!want) {
            /* A delete's folder that failed with a passing error waits for
             * its retry time: the run must wake for it (audit 16, r3 M3:
             * without this the job ended "waiting for you" with nothing to
             * decide, for ever). */
            if (j->op == TJ_DELETE && it->state == TJ_WAITING && e->retry_at[id] > now(e) &&
                e->retry_at[id] < *next)
                *next = e->retry_at[id];
            continue;
        }
        /* A move: the folder made at the destination gets this one's mode
         * before this one goes (its mode is read from here). */
        if (j->op == TJ_MOVE)
            settle_folder(e, id);
        char rel[TJ_PATH_MAX];
        int err = rel_path(j, id, false, rel, sizeof rel);
        if (err == 0)
            err = e->fs->rmdir(e->fs->ctx, e->src_base[it->top], rel);
        if (err == 0 || err == -ENOENT) {
            err = j->op == TJ_MOVE ? tj_set_moved(j, id) : tj_set_done(j, id, TJ_DONE_DELETED);
            s = journal_ok(e, err);
            if (s == STEP_ON && it->parent != TJ_NONE) {
                left[it->parent]--;
                if (j->op == TJ_DELETE)
                    open[it->parent]--;
            }
        } else if (j->op == TJ_DELETE && (j->flags & TJ_UNDO) &&
                   (err == -ENOTEMPTY || err == -EEXIST)) {
            /* An undo: something it didn't make is in the folder. */
            s = journal_ok(e, tj_set_left(j, id, TJ_REASON_NOT_EMPTY, 0));
            if (s == STEP_ON && it->parent != TJ_NONE)
                open[it->parent]--;
        } else if (j->op == TJ_DELETE) {
            s = item_failed(e, id, err, true);
            /* Tried again later (a passing error): wake for it. */
            if (s == STEP_ON && it->state == TJ_WAITING && e->retry_at[id] < *next)
                *next = e->retry_at[id];
        } else {
            e->kept_sources++;          /* something new is in it: kept, */
            e->retry_at[id] = UINT64_MAX;       /* and counted once */
        }
    }
    free(open);
    free(left);
    if (s == STEP_ON)
        s = flush_or_pause(e, false);
    return s;
}

/* ---------------------------------------------------------------- run -- */

/* A Restore, or a delete in the Trash, as it ends (finished or
 * cancelled): the note of every source that is gone from the Trash goes
 * too, and a delete sweeps notes whose files are gone. Only what is gone
 * loses its note - a folder whose move kept its source keeps it. A
 * failure leaves a stale note, which is harmless (the Trash lists its
 * files, and Empty Trash sweeps notes). */
static void trash_notes_after(struct te_engine *e)
{
    const struct tj_job *j = e->job;
    bool restore = (j->flags & TJ_RESTORE) != 0;
    bool erase = (j->flags & TJ_TRASH) && j->op == TJ_DELETE;
    if (!restore && !erase)
        return;
    for (uint32_t i = 0; i < j->source_count; i++) {
        struct te_stat st;
        const char *name = base_name(j->sources[i]);
        if (e->src_base[i] >= 0 && e->fs->lstat(e->fs->ctx, e->src_base[i], name, &st) == -ENOENT)
            e->fs->trash_unnote(e->fs->ctx, name);
    }
    if (erase)
        e->fs->trash_tidy(e->fs->ctx);
}

static enum te_result end_result(const struct tj_job *j)
{
    return j->ended == TJ_END_FINISHED ? TE_FINISHED
         : j->ended == TJ_END_CANCELLED ? TE_CANCELLED : TE_FAILED;
}

static enum te_result stopped(struct te_engine *e, enum step s)
{
    int flushed = flush(e, true);
    tell(e);
    /* The job had ended and only its last records were short of a write
     * (memory, a full disk): written now, it is the end it reached. */
    if (e->job->ended != 0 && s != STEP_CANCEL && flushed == 0) {
        e->error = 0;
        e->pause_error = 0;
        e->pause_text[0] = '\0';
        return end_result(e->job);
    }
    if (s == STEP_CANCEL) {
        trash_notes_after(e);
        tj_set_end(e->job, TJ_END_CANCELLED);
        flush(e, true);
        return TE_CANCELLED;
    }
    if (s == STEP_FAIL && e->error == ENOMEM) {
        /* Memory short is passing (K1455): a pause the person (or the
         * next start) resumes, never a job ended for good. A record lost
         * on the way (j->out.failed) is made good on resume, when the
         * journal is written whole (journal_whole). */
        e->error = 0;
        s = pause_for(e, ENOMEM, NULL);
    } else if (s == STEP_FAIL) {
        /* The end, recorded (K1455): without it the job would come back
         * at the next start as if it had never stopped. A journal that
         * can't take it leaves the job to come back - never worse than
         * before. */
        int error = e->error > 0 && e->error <= 4095 ? e->error : EIO;
        if (e->job->ended == 0 && tj_set_failed(e->job, error) == 0)
            flush(e, true);
        return TE_FAILED;
    }
    /* A pause asked for, met in the middle of a file (-EINTR): taken. */
    __atomic_store_n(&e->pause_request, 0, __ATOMIC_RELEASE);
    if (e->pause_text[0] == '\0')
        copy_text(e->pause_text, sizeof e->pause_text, "Paused.");
    return TE_PAUSED;
}

static enum step take_request(struct te_engine *e)
{
    if (__atomic_load_n(&e->cancel_request, __ATOMIC_ACQUIRE))
        return STEP_CANCEL;
    if (__atomic_load_n(&e->pause_request, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&e->pause_request, 0, __ATOMIC_RELEASE);
        e->pause_error = 0;
        copy_text(e->pause_text, sizeof e->pause_text, "Paused.");
        return STEP_PAUSE;
    }
    return STEP_ON;
}

/* Every item in the retry table; it grows with the walk (and a run can
 * stop between the walk and the passes, so each run checks). Times kept
 * for items already there. */
static int ensure_retry(struct te_engine *e)
{
    uint32_t want = e->job->count ? e->job->count : 1;
    if (e->retry_at != NULL && e->retry_size >= want)
        return 0;
    uint64_t *bigger = realloc(e->retry_at, (size_t)want * sizeof *bigger);
    if (bigger == NULL)
        return -ENOMEM;
    memset(bigger + e->retry_size, 0, (size_t)(want - e->retry_size) * sizeof *bigger);
    e->retry_at = bigger;
    e->retry_size = want;
    return 0;
}

enum te_result te_run(struct te_engine *e)
{
    struct tj_job *j = e->job;
    e->pause_error = 0;
    e->pause_text[0] = '\0';
    e->error = 0;
    if (j->ended != 0) {
        /* Its `end` written at last (a pause met the flush after the end
         * was set): the result it ended with. Else an ended job stays
         * ended. */
        if (j->out.size > 0 || j->out.failed || e->unsynced > 0) {
            enum step w = journal_whole(e);
            if (w != STEP_ON)
                return stopped(e, w);
            return end_result(j);
        }
        e->error = EINVAL;
        return TE_FAILED;
    }
    if (e->wrong_volume)
        return stopped(e, pause_for(e, ENODEV, "A disk of this job is not the one the job "
                                               "started on. Put the right one in."));
    enum step s = take_request(e);
    if (s != STEP_ON)
        return stopped(e, s);
    /* A record lost to memory before a pause (K1455): the whole journal
     * written again from the job, so nothing goes on past a hole. */
    if (j->out.failed && (s = journal_whole(e)) != STEP_ON)
        return stopped(e, s);
    if (ensure_retry(e) < 0) {
        e->error = ENOMEM;
        return stopped(e, STEP_FAIL);
    }
    if (!j->walked) {
        s = walk(e);
        if (s != STEP_ON)
            return stopped(e, s);
        if (ensure_retry(e) < 0) {
            e->error = ENOMEM;
            return stopped(e, STEP_FAIL);
        }
    }
    if (index_build(e) < 0) {
        e->error = ENOMEM;
        return stopped(e, STEP_FAIL);
    }
    /* Everything still to copy must fit (section 10, pre-checks). */
    if (j->op != TJ_DELETE) {
        uint64_t need = 0, total = 0;
        for (uint32_t id = 0; id < j->count; id++) {
            const struct tj_item *it = &j->items[id];
            if (it->kind != TJ_FILE)
                continue;
            total = total + it->size < total ? UINT64_MAX : total + it->size;
            if (it->state == TJ_WAITING && !(j->op == TJ_MOVE && e->same_volume[it->top]))
                need = need + it->size < need ? UINT64_MAX : need + it->size;
        }
        e->progress.bytes_total = total;
        struct te_volume v;
        if (j->op != TJ_CHECK && e->fs->volume(e->fs->ctx, e->dest_base, &v) == 0 &&
            need > v.free_bytes) {
            char text[160];
            uint64_t more = need - v.free_bytes;
            snprintf(text, sizeof text, "The destination is %lu MB too small for what is "
                                        "left. Free some space: the job goes on then.",
                     (unsigned long)((more + 999999) / 1000000));
            return stopped(e, pause_for(e, ENOSPC, text));
        }
    }
    for (;;) {
        bool changed = false;
        uint64_t next = UINT64_MAX;
        if (e->at_pass != NULL && e->at_pass(e->pass_arg))
            changed = true;
        if (j->op == TJ_MOVE) {
            s = finish_unmoved(e, &next, &changed);
            if (s != STEP_ON)
                return stopped(e, s);
        }
        /* Files sent to the end run once nothing else that can run is
         * left: counted at the pass's start, and again when the person
         * sends another file to the end during it. */
        uint32_t others = e->later_any ? count_not_later(e) : 0;
        uint32_t later_seen = e->later_count;
        for (uint32_t id = 0; id < j->count; id++) {
            if ((s = take_request(e)) != STEP_ON)
                return stopped(e, s);
            /* The person's per-file choices, between files (TR3). */
            if (__atomic_exchange_n(&e->actions_pending, 0, __ATOMIC_SEQ_CST) &&
                e->at_pass != NULL && e->at_pass(e->pass_arg))
                changed = true;
            struct tj_item *it = &j->items[id];
            if (it->state != TJ_WAITING)
                continue;
            if (j->op == TJ_DELETE && it->kind == TJ_DIR)
                continue;               /* removed last, when empty */
            if (id < e->later_size && e->later[id]) {
                if (later_seen != e->later_count) {
                    others = count_not_later(e);
                    later_seen = e->later_count;
                }
                if (others > 0)
                    continue;           /* sent to the end */
            }
            uint64_t t = now(e);
            if (e->retry_at[id] > t) {
                if (e->retry_at[id] < next)
                    next = e->retry_at[id];
                continue;
            }
            uint32_t flags = 0;
            enum ready r = parent_ready(e, id, &flags);
            if (r == NOT_YET)
                continue;
            uint32_t was_done = j->done, was_aside = j->aside;
            uint64_t was_retry = e->retry_at[id];
            /* This item is the one worked on from here; then a last look
             * at the person's choices. With te_request_actions' order
             * (actions_pending, then item_now) one of the two sides sees
             * the other: a Skip asked as this file begins is either taken
             * here, or its asker sees the file is current and stops it.
             * A stop left from before (asked as this file last ended, or
             * for a Skip taken here last time) is dropped first: no stop
             * for it can be meant until it is seen as current again. */
            __atomic_store_n(&e->stop_item, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&e->item_now, id, __ATOMIC_SEQ_CST);
            if (__atomic_exchange_n(&e->actions_pending, 0, __ATOMIC_SEQ_CST) &&
                e->at_pass != NULL && e->at_pass(e->pass_arg))
                changed = true;
            it = &j->items[id];
            if (it->state != TJ_WAITING) {
                __atomic_store_n(&e->item_now, TJ_NONE, __ATOMIC_SEQ_CST);
                uint32_t stale = id + 1;
                __atomic_compare_exchange_n(&e->stop_item, &stale, 0, false, __ATOMIC_ACQ_REL,
                                            __ATOMIC_ACQUIRE);
                continue;
            }
            e->progress.current = id;
            e->progress.current_size = it->kind == TJ_FILE ? it->size : 0;
            e->progress.current_base = e->progress.bytes_done;
            count_items(e);
            if (r == DONE_WITH_PARENT) {
                if ((flags & TJ_DONE_MOVED) && it->kind == TJ_FILE)
                    e->progress.bytes_done += it->size;     /* went with its folder */
                s = journal_ok(e, tj_set_done(j, id, flags));
                if (s == STEP_ON)
                    s = flush_or_pause(e, false);
            } else {
                s = j->op == TJ_DELETE  ? delete_item(e, id)
                  : j->op == TJ_CHECK ? check_item(e, id)
                                      : transfer_item(e, id);
            }
            __atomic_store_n(&e->item_now, TJ_NONE, __ATOMIC_SEQ_CST);
            /* A stop asked as the file ended: nothing left to stop. */
            uint32_t want = id + 1;
            __atomic_compare_exchange_n(&e->stop_item, &want, 0, false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE);
            if (s != STEP_ON)
                return stopped(e, s);
            if (j->done != was_done || j->aside != was_aside || e->retry_at[id] != was_retry)
                changed = true;
            tell(e);
        }
        if (j->op == TJ_MOVE || j->op == TJ_DELETE) {
            uint32_t was_done = j->done, was_aside = j->aside;
            s = remove_folders(e, &next);
            if (s != STEP_ON)
                return stopped(e, s);
            if (j->done != was_done || j->aside != was_aside)
                changed = true;
        }
        if (changed)
            continue;
        if (next != UINT64_MAX) {
            uint64_t t = now(e);
            if (next > t)
                e->fs->sleep_ms(e->fs->ctx, next - t);
            continue;
        }
        break;
    }
    e->progress.current = TJ_NONE;
    e->progress.current_size = e->progress.current_base = 0;
    settle_folders(e);
    s = flush_or_pause(e, true);
    if (s != STEP_ON)
        return stopped(e, s);
    tell(e);
    if (j->waiting > 0 || j->aside > 0)
        return TE_WAITING_FOR_YOU;
    /* A resumed job: temporary files a crash left for items that ended
     * another way (skipped, gone, a conflict decided) are removed - they
     * only ever held the job's own partial copies (C1). */
    if (e->resumed && (j->op == TJ_COPY || j->op == TJ_MOVE)) {
        for (uint32_t id = 0; id < j->count; id++) {
            char dparent[TJ_PATH_MAX], trel[TJ_PATH_MAX], temp[48];
            if (j->items[id].kind == TJ_DIR || dest_parent_rel(j, id, dparent, sizeof dparent) < 0)
                continue;
            te_temp_name(j->id, id, temp, sizeof temp);
            if (join(trel, sizeof trel, dparent, temp) == 0)
                e->fs->unlink(e->fs->ctx, e->dest_base, trel);
        }
    }
    trash_notes_after(e);
    int err = tj_set_end(j, TJ_END_FINISHED);
    if (err < 0) {
        e->error = -err;
        return TE_FAILED;
    }
    s = flush_or_pause(e, true);
    return s == STEP_ON ? TE_FINISHED : stopped(e, s);
}
