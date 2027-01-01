/*
 * undo.c - the undo of an ended transfer job, as jobs of its own. What
 * and why: undo.h; the behaviour it serves: docs/TRANSFERS.md section 15.
 *
 * Everything here reads only the ended job (its journal read back) and
 * builds new jobs; the engine does the checking when they run (each file
 * compared before it goes or comes back, TJ_UNDO). A hostile journal can
 * make a plan of jobs, but only of the kinds a person could ask for: the
 * paths come from the journal's own sources and names, which tj_replay
 * has checked, and transferk checks every job against its rules again.
 */
#ifdef TRANSFER_HOST
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#else
#include "kovalen.h"
#endif
#include "transfer/undo.h"

/* `src` into `out`: 0, or -ENAMETOOLONG when it doesn't fit (out is then
 * left as it was). */
static int copy_in(char *out, size_t size, const char *src)
{
    size_t n = strlen(src);
    if (n >= size)
        return -ENAMETOOLONG;
    memcpy(out, src, n + 1);
    return 0;
}

/* "a" + "/" + "b" (no double slash after "/"): 0 or -ENAMETOOLONG. */
static int join(char *out, size_t size, const char *a, const char *b)
{
    int n = snprintf(out, size, "%s%s%s", a, strcmp(a, "/") == 0 ? "" : "/", b);
    return n < 0 || (size_t)n >= size ? -ENAMETOOLONG : 0;
}

/* The folder `path` is in ("/" for "/x"). */
static void folder_of(const char *path, char *out, size_t size)
{
    const char *slash = strrchr(path, '/');
    size_t n = slash == NULL || slash == path ? 1 : (size_t)(slash - path);
    if (n >= size)
        n = size - 1;
    memcpy(out, slash == NULL ? "/" : path, n);
    out[n] = '\0';
}

static const char *base_of(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash != NULL ? slash + 1 : path;
}

/* Where item `id` is on its source side: its source's path and the names
 * below it (`dest`: on the destination side, under the job's
 * destination, by the names it got there). */
int tu_item_path(const struct tj_job *j, uint32_t id, bool dest, char *out, size_t size)
{
    if (id >= j->count)
        return -EINVAL;
    /* As deep as the journal lets a job go (TJ_DEPTH_MAX): a deeper
     * chain can't be in an accepted journal (the fresh review: 64 left
     * the deepest files out of checksum lists and put-backs). */
    uint32_t chain[TJ_DEPTH_MAX + 1];
    unsigned n = 0;
    for (uint32_t at = id; at != TJ_NONE; at = j->items[at].parent) {
        if (n == TJ_DEPTH_MAX + 1)
            return -ENAMETOOLONG;
        chain[n++] = at;
    }
    uint32_t top = chain[n - 1];
    int err = dest ? join(out, size, j->dest, tj_dest_name(j, top))
                   : copy_in(out, size, j->sources[j->items[top].top]);
    for (unsigned k = n - 1; err == 0 && k-- > 0;) {
        char next[TJ_PATH_MAX];
        err = join(next, sizeof next, out, dest ? tj_dest_name(j, chain[k]) : tj_name(j, chain[k]));
        if (err == 0)
            err = copy_in(out, size, next);
    }
    return err;
}

/* Each source's top item (TJ_NONE: the walk never reached it). */
static uint32_t *tops_of(const struct tj_job *j)
{
    uint32_t *top = malloc((j->source_count ? j->source_count : 1) * sizeof *top);
    if (top == NULL)
        return NULL;
    for (uint32_t s = 0; s < j->source_count; s++)
        top[s] = TJ_NONE;
    for (uint32_t i = 0; i < j->count; i++)
        if (j->items[i].parent == TJ_NONE && j->items[i].top < j->source_count &&
            top[j->items[i].top] == TJ_NONE)
            top[j->items[i].top] = i;
    return top;
}

/* Does the undo of kind `kind` act on item `it` (else it is structure)? */
static bool acts(enum tu_kind kind, const struct tj_item *it)
{
    if (it->state != TJ_DONE)
        return false;
    switch (kind) {
    case TU_DELETE:
        /* What the copy made: CREATED, REPLACED, or FOUND (its own file
         * from before a crash: FOUND needs the job's `try`, policy.c). A
         * folder it merged into was there before. */
        return (it->done & (TJ_DONE_CREATED | TJ_DONE_REPLACED | TJ_DONE_FOUND)) != 0;
    case TU_MOVE_BACK:
        /* What it moved; and a folder it made or merged into, whose
         * moved contents go back through it. */
        if (it->kind == TJ_DIR)
            return (it->done & (TJ_DONE_MOVED | TJ_DONE_MERGED | TJ_DONE_CREATED)) != 0;
        /* K819: and a file it copied across disks but whose source it
         * never deleted (cancelled or stopped in between, or the source
         * couldn't go): the engine removes that copy, checked, when the
         * source is still there as it was copied. */
        if (it->kind == TJ_FILE &&
            (it->done & (TJ_DONE_CREATED | TJ_DONE_REPLACED | TJ_DONE_FOUND)) != 0)
            return true;
        return (it->done & TJ_DONE_MOVED) != 0;
    default:
        return (it->done & TJ_DONE_MOVED) != 0;
    }
}

/* Moves back by what a file or link: is there anything but folders? */
static bool moves_something(enum tu_kind kind, const struct tj_item *it)
{
    return acts(kind, it) && (kind != TU_MOVE_BACK || it->kind != TJ_DIR ||
                              (it->done & TJ_DONE_MOVED));
}

/* Add member `m` (members come grouped by folder): to the last job if
 * it is for the same folder and not full (TJ_SOURCES_MAX), else to a new
 * one. */
static int plan_add(struct tu_plan *p, const char *dest, uint32_t m, uint32_t *job_cap)
{
    struct tu_job *job = p->job_count == 0 ? NULL : &p->jobs[p->job_count - 1];
    if (job == NULL || strcmp(job->dest, dest) != 0 || job->count == TJ_SOURCES_MAX) {
        if (strlen(dest) >= sizeof job->dest)
            return -ENAMETOOLONG;
        if (p->job_count == *job_cap) {
            uint32_t want = *job_cap == 0 ? 4 : *job_cap * 2;
            struct tu_job *bigger = realloc(p->jobs, (size_t)want * sizeof *bigger);
            if (bigger == NULL)
                return -ENOMEM;
            p->jobs = bigger;
            *job_cap = want;
        }
        job = &p->jobs[p->job_count++];
        memset(job, 0, sizeof *job);
        (void)copy_in(job->dest, sizeof job->dest, dest);  /* (length checked above) */
        job->first = p->member_count;
    }
    p->members[p->member_count++] = m;
    job->count++;
    return 0;
}

/* Members grouped by folder: sorted so each folder's members are one run,
 * in the order they came within it (a stable merge sort by key: a
 * put-back may have a million members - the fresh review found the
 * insertion sort here quadratic). */
static int plan_grouped(struct tu_plan *p, char (*keys)[TJ_PATH_MAX], uint32_t *order, uint32_t n)
{
    uint32_t *tmp = malloc((n ? n : 1) * sizeof *tmp);
    if (tmp == NULL)
        return -ENOMEM;
    for (uint32_t width = 1; width < n; width *= 2) {
        for (uint32_t lo = 0; lo < n; lo += 2 * width) {
            uint32_t mid = lo + width < n ? lo + width : n;
            uint32_t hi = lo + 2 * width < n ? lo + 2 * width : n;
            uint32_t a = lo, b = mid, o = lo;
            while (a < mid && b < hi)
                tmp[o++] = strcmp(keys[order[b]], keys[order[a]]) < 0 ? order[b++] : order[a++];
            while (a < mid)
                tmp[o++] = order[a++];
            while (b < hi)
                tmp[o++] = order[b++];
        }
        memcpy(order, tmp, (size_t)n * sizeof *order);
        if (width > n / 2)
            break;
    }
    free(tmp);
    p->members = malloc((n ? n : 1) * sizeof *p->members);
    if (p->members == NULL)
        return -ENOMEM;
    uint32_t job_cap = 0;
    for (uint32_t i = 0; i < n; i++) {
        int err = plan_add(p, keys[order[i]], order[i], &job_cap);
        if (err < 0)
            return err;
    }
    return 0;
}

void tu_plan_free(struct tu_plan *p)
{
    free(p->jobs);
    free(p->members);
    memset(p, 0, sizeof *p);
}

const char *tu_plan(const struct tj_job *done, struct tu_plan *p, int *err)
{
    memset(p, 0, sizeof *p);
    *err = -EINVAL;
    if (done->ended == 0)
        return "The job hasn't ended yet.";
    if (done->flags & TJ_UNDO)
        return "An undo can't be undone.";
    if (done->undone_by != 0)
        return "This job was undone already.";
    if (done->op == TJ_CHECK)
        return "A check changes nothing: there is nothing to undo.";
    if (done->op == TJ_DELETE)
        return (done->flags & TJ_TRASH)
                   ? "Emptying the Trash is for good: it can't be undone."
                   : "A delete is for good: it can't be undone.";
    if (done->flags & TJ_RESTORE)
        return "A Restore is undone by moving the items to the Trash again.";
    p->kind = done->op == TJ_COPY ? TU_DELETE : (done->flags & TJ_TRASH) ? TU_RESTORE
                                                                        : TU_MOVE_BACK;
    uint32_t *top = tops_of(done);
    char (*keys)[TJ_PATH_MAX] = malloc((done->source_count ? done->source_count : 1) *
                                       sizeof *keys);
    uint32_t *order = malloc((done->source_count ? done->source_count : 1) * sizeof *order);
    bool *busy = calloc(done->source_count ? done->source_count : 1, sizeof *busy);
    if (top == NULL || keys == NULL || order == NULL || busy == NULL) {
        free(top);
        free(keys);
        free(order);
        free(busy);
        *err = -ENOMEM;
        return "Out of memory.";
    }
    /* Which sources have anything to undo. */
    for (uint32_t i = 0; i < done->count; i++) {
        const struct tj_item *it = &done->items[i];
        if (it->top >= done->source_count || top[it->top] == TJ_NONE)
            continue;
        if (p->kind == TU_RESTORE ? i == top[it->top] && moves_something(p->kind, it)
                                  : moves_something(p->kind, it))
            busy[it->top] = true;
    }
    uint32_t n = 0;
    for (uint32_t s = 0; s < done->source_count; s++) {
        if (!busy[s])
            continue;
        if (p->kind == TU_DELETE)
            (void)copy_in(keys[s], TJ_PATH_MAX, "/");   /* one delete: its sources' folders vary */
        else
            folder_of(done->sources[s], keys[s], TJ_PATH_MAX);
        order[n++] = s;
    }
    int e = n == 0 ? 0 : plan_grouped(p, keys, order, n);
    free(top);
    free(keys);
    free(order);
    free(busy);
    if (e < 0) {
        tu_plan_free(p);
        *err = e;
        return e == -ENOMEM ? "Out of memory." : "The undo can't be planned.";
    }
    if (p->job_count == 0) {
        tu_plan_free(p);
        return p->kind == TU_DELETE || done->op == TJ_COPY
                   ? "Nothing to undo: the job made nothing."
                   : "Nothing to undo: the job moved nothing.";
    }
    *err = 0;
    return NULL;
}

int tu_plan_put_back(const struct tj_job *undo, struct tu_plan *p)
{
    memset(p, 0, sizeof *p);
    p->kind = TU_PUT_BACK;
    uint32_t n = 0;
    for (uint32_t i = 0; i < undo->count; i++)
        if (tj_old_name(undo, i) != NULL && undo->items[i].state == TJ_DONE &&
            (undo->items[i].done & (TJ_DONE_DELETED | TJ_DONE_MOVED)))
            n++;
    if (n == 0)
        return 0;
    /* One key per member, not per item (the fresh review: a million
     * items' keys for one replaced file was 256 MiB). */
    char (*keys)[TJ_PATH_MAX] = malloc((size_t)n * sizeof *keys);
    uint32_t *order = malloc((size_t)n * sizeof *order);
    uint32_t *item_of = malloc((size_t)n * sizeof *item_of);
    if (keys == NULL || order == NULL || item_of == NULL) {
        free(keys);
        free(order);
        free(item_of);
        return -ENOMEM;
    }
    uint32_t k = 0;
    int err = 0;
    for (uint32_t i = 0; i < undo->count && err == 0; i++) {
        if (tj_old_name(undo, i) == NULL || undo->items[i].state != TJ_DONE ||
            !(undo->items[i].done & (TJ_DONE_DELETED | TJ_DONE_MOVED)))
            continue;
        char path[TJ_PATH_MAX];
        err = tu_item_path(undo, i, false, path, sizeof path);  /* (the job used it) */
        if (err == 0) {
            folder_of(path, keys[k], TJ_PATH_MAX);
            order[k] = k;
            item_of[k++] = i;
        }
    }
    if (err == 0)
        err = plan_grouped(p, keys, order, k);
    for (uint32_t m = 0; err == 0 && m < p->member_count; m++)
        p->members[m] = item_of[p->members[m]];
    free(keys);
    free(order);
    free(item_of);
    if (err < 0)
        tu_plan_free(p);
    return err;
}

/* The undo of a copy or a move: the original's items of the planned
 * sources, where they are now, back to where they were. */
static int build_items(const struct tj_job *done, const struct tu_plan *p, const struct tu_job *job,
                       struct tj_job *out)
{
    uint32_t *top = tops_of(done);
    uint32_t *map = malloc((done->count ? done->count : 1) * sizeof *map);
    uint32_t *new_top = malloc((done->source_count ? done->source_count : 1) * sizeof *new_top);
    int err = top == NULL || map == NULL || new_top == NULL ? -ENOMEM : 0;
    for (uint32_t s = 0; err == 0 && s < done->source_count; s++)
        new_top[s] = TJ_NONE;
    for (uint32_t k = 0; err == 0 && k < job->count; k++) {
        uint32_t s = p->members[job->first + k];
        char path[TJ_PATH_MAX];
        err = join(path, sizeof path, done->dest, tj_dest_name(done, top[s]));
        if (err == 0)
            err = tj_add_source(out, path);
        new_top[s] = k;
    }
    /* A move back goes to the volume the items came from (K1456): its
     * folder may have to be made again, and never on another disk. All
     * members came from one folder, so one recorded volume says it. */
    for (uint32_t k = 0; err == 0 && p->kind == TU_MOVE_BACK && k < job->count; k++) {
        uint32_t s = p->members[job->first + k];
        if (done->source_volumes[s][0] != '\0') {
            err = tj_set_volume(out, TJ_NONE, done->source_volumes[s]);
            break;
        }
    }
    /* A move back: each top goes back under its old name. */
    for (uint32_t k = 0; err == 0 && p->kind == TU_MOVE_BACK && k < job->count; k++) {
        uint32_t s = p->members[job->first + k];
        if (strcmp(tj_name(done, top[s]), tj_dest_name(done, top[s])) != 0)
            err = tj_set_source_name(out, k, tj_name(done, top[s]));
    }
    for (uint32_t i = 0; err == 0 && i < done->count; i++) {
        const struct tj_item *it = &done->items[i];
        map[i] = TJ_NONE;
        if (it->top >= done->source_count || new_top[it->top] == TJ_NONE)
            continue;
        uint32_t parent = it->parent == TJ_NONE ? TJ_NONE : map[it->parent];
        if (it->parent != TJ_NONE && parent == TJ_NONE)
            continue;                   /* (a parent not taken: nor this)   */
        if (it->parent == TJ_NONE && i != top[it->top])
            continue;                   /* (a second top for one source)    */
        err = tj_add_item(out, parent, new_top[it->top], (enum tj_kind)it->kind, it->size,
                          it->mtime, tj_dest_name(done, i), &map[i]);
        if (err == 0 && p->kind == TU_MOVE_BACK &&
            strcmp(tj_name(done, i), tj_dest_name(done, i)) != 0)
            err = tj_set_dest_name(out, map[i], tj_name(done, i));
        if (err == 0 && tj_sum(done, i) != NULL && it->kind == TJ_FILE)
            err = tj_set_sum(out, map[i], tj_sum(done, i));
        if (err == 0 && tj_old_name(done, i) != NULL && it->kind != TJ_DIR)
            err = tj_set_old(out, map[i], tj_old_name(done, i));
        if (err == 0 && p->kind == TU_MOVE_BACK && it->kind == TJ_DIR &&
            it->state == TJ_DONE && (it->done & TJ_DONE_MERGED))
            err = tj_set_keep(out, map[i]);
    }
    if (err == 0)
        err = tj_set_walked(out);
    if (err == 0)
        err = tj_set_undoes(out, done->id);
    /* What the undo doesn't act on is structure: done, skipped. */
    for (uint32_t i = 0; err == 0 && i < done->count; i++)
        if (map[i] != TJ_NONE && !acts((enum tu_kind)p->kind, &done->items[i]))
            err = tj_set_done(out, map[i], TJ_DONE_SKIPPED);
    free(top);
    free(map);
    free(new_top);
    return err;
}

int tu_build(const struct tj_job *from, const struct tu_plan *p, uint32_t index, uint64_t id,
             uint32_t uid, const char *trash_files, bool record, struct tj_job *out)
{
    memset(out, 0, sizeof *out);
    if (index >= p->job_count)
        return -EINVAL;
    const struct tu_job *job = &p->jobs[index];
    bool restores = p->kind == TU_RESTORE || p->kind == TU_PUT_BACK;
    if (restores && (trash_files == NULL || trash_files[0] == '\0'))
        return -ENOENT;
    enum tj_op op = p->kind == TU_DELETE ? TJ_DELETE : TJ_MOVE;
    uint32_t flags = TJ_UNDO | (restores ? TJ_RESTORE : 0);
    int err = tj_init(out, op, TJ_ASK, flags, id, p->kind == TU_DELETE ? "/" : job->dest, record);
    if (err < 0)
        return err;
    err = tj_set_who(out, uid, 0);
    if (err == 0 && !restores) {
        err = build_items(from, p, job, out);
    } else if (err == 0) {
        /* A Restore: the items in the Trash, each under its old name;
         * the engine walks them (nothing in the Trash is anyone's work). */
        uint32_t *top = p->kind == TU_RESTORE ? tops_of(from) : NULL;
        if (p->kind == TU_RESTORE && top == NULL)
            err = -ENOMEM;
        for (uint32_t k = 0; err == 0 && k < job->count; k++) {
            uint32_t m = p->members[job->first + k];
            char path[TJ_PATH_MAX];
            err = join(path, sizeof path, trash_files,
                       p->kind == TU_RESTORE ? tj_dest_name(from, top[m]) : tj_old_name(from, m));
            if (err == 0)
                err = tj_add_source(out, path);
        }
        for (uint32_t k = 0; err == 0 && k < job->count; k++) {
            uint32_t m = p->members[job->first + k];
            char path[TJ_PATH_MAX];
            if (p->kind == TU_RESTORE)
                err = tj_set_source_name(out, k, base_of(from->sources[m]));
            else if ((err = tu_item_path(from, m, false, path, sizeof path)) == 0)
                err = tj_set_source_name(out, k, base_of(path));
        }
        free(top);
        if (err == 0)
            err = tj_set_undoes(out, from->id);
    }
    if (err < 0)
        tj_free(out);
    return err;
}
