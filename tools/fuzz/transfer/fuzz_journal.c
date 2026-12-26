/*
 * fuzz_journal.c - a transfer job's journal (user/transfer/journal.c)
 * with hostile bytes. transferk reads a job's journal back after a crash
 * or a restart (docs/TRANSFERS.md section 4); the file sits in the
 * person's own folder, so anything the person's programs can write may
 * be in it.
 *
 * Whatever the bytes, tj_replay stays inside them (they are copied into
 * an exact-size buffer: AddressSanitizer sees one byte past it). When it
 * accepts them, the job it gives obeys every rule the engine relies on:
 * sources and the destination are clean absolute paths; every item's
 * parent comes before it and is a folder of the same source; names are
 * clean single names; kinds, states, reasons, decisions and done flags
 * are known values; the counts match the items; a check (TJ_CHECK) has
 * no options and one folder, and only a check has files that differ. And writing the job out
 * whole and reading that back gives the same job.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include "transfer/journal.h"
#include "transfer/undo.h"

#define MUST(c) do { if (!(c)) abort(); } while (0)

static void check_job(const struct tj_job *j)
{
    MUST(j->op >= TJ_COPY && j->op <= TJ_CHECK);
    /* A check (TR5 step 4): no flags, nothing to decide, one folder, a
     * list that is a file. */
    if (j->op == TJ_CHECK)
        MUST(j->flags == 0 && j->conflict == TJ_ASK && j->source_count <= 1 &&
             j->dest[1] != '\0');
    MUST(j->conflict <= TJ_SKIP);
    MUST((j->flags & ~TJ_FLAGS_KNOWN) == 0);
    MUST(j->op == TJ_DELETE || tj_path_ok(j->dest));
    MUST(j->source_count <= TJ_SOURCES_MAX && j->count <= TJ_ITEMS_MAX);
    for (uint32_t i = 0; i < j->source_count; i++)
        MUST(tj_path_ok(j->sources[i]));
    uint32_t waiting = 0, done = 0, aside = 0;
    for (uint32_t id = 0; id < j->count; id++) {
        const struct tj_item *it = &j->items[id];
        MUST(it->top < j->source_count);
        if (it->parent != TJ_NONE) {
            MUST(it->parent < id);
            MUST(j->items[it->parent].kind == TJ_DIR);
            MUST(j->items[it->parent].top == it->top);
        }
        MUST(it->kind >= TJ_FILE && it->kind <= TJ_LINK);
        MUST(it->name < j->pool_size && it->dest_name < j->pool_size);
        MUST(tj_name_ok(tj_name(j, id)) && tj_name_ok(tj_dest_name(j, id)));
        MUST(it->decision <= TJ_DECIDE_MAX);
        MUST((it->done & ~TJ_DONE_KNOWN) == 0);
        switch (it->state) {
        case TJ_WAITING: waiting++; break;
        case TJ_DONE:    done++; break;
        case TJ_ASIDE:   aside++; MUST(it->reason >= 1 && it->reason <= TJ_REASON_MAX &&
                                       it->reason != TJ_REASON_DIFFERS); break;
        default:         abort();
        }
        if (it->reason == TJ_REASON_DIFFERS)
            MUST(j->op == TJ_CHECK);    /* a check's result alone */
        char path[TJ_PATH_MAX];
        if (tj_source_path(j, id, path, sizeof path) == 0)
            MUST(tj_path_ok(path));
        if (j->op != TJ_DELETE && tj_dest_path(j, id, path, sizeof path) == 0)
            MUST(tj_path_ok(path));
    }
    MUST(waiting == j->waiting && done == j->done && aside == j->aside);
    MUST(j->pool_size == 0 || j->pool[j->pool_size - 1] == '\0');
}

static void same_job(const struct tj_job *a, const struct tj_job *b)
{
    MUST(a->op == b->op && a->conflict == b->conflict && a->flags == b->flags);
    MUST(a->id == b->id && a->walked == b->walked && a->ended == b->ended);
    MUST(a->undoes == b->undoes && a->undone_by == b->undone_by);
    MUST(a->who_set == b->who_set && a->who_uid == b->who_uid && a->who_agent == b->who_agent);
    MUST(strcmp(a->dest, b->dest) == 0 && strcmp(a->dest_volume, b->dest_volume) == 0);
    MUST(a->source_count == b->source_count && a->count == b->count);
    for (uint32_t i = 0; i < a->source_count; i++) {
        MUST(strcmp(a->sources[i], b->sources[i]) == 0);
        MUST(strcmp(a->source_volumes[i], b->source_volumes[i]) == 0);
    }
    for (uint32_t id = 0; id < a->count; id++) {
        const struct tj_item *x = &a->items[id], *y = &b->items[id];
        MUST(x->parent == y->parent && x->top == y->top && x->kind == y->kind);
        MUST(x->size == y->size && x->mtime == y->mtime);
        MUST(x->state == y->state && x->done == y->done && x->decision == y->decision);
        MUST(x->tried == y->tried && x->keep == y->keep);
        const uint8_t *sa = tj_sum(a, id), *sb = tj_sum(b, id);
        MUST((sa == NULL) == (sb == NULL) && (sa == NULL || memcmp(sa, sb, TJ_SUM_SIZE) == 0));
        const char *oa = tj_old_name(a, id), *ob = tj_old_name(b, id);
        MUST((oa == NULL) == (ob == NULL) && (oa == NULL || strcmp(oa, ob) == 0));
        MUST(strcmp(tj_name(a, id), tj_name(b, id)) == 0);
        MUST(strcmp(tj_dest_name(a, id), tj_dest_name(b, id)) == 0);
        if (x->state == TJ_ASIDE) {
            MUST(x->reason == y->reason && x->error == y->error);
            MUST(x->seen_size == y->seen_size && x->seen_mtime == y->seen_mtime);
        }
    }
}

/* TR5: the undo of a hostile journal (user/transfer/undo.c) is only
 * jobs that obey the journal's rules, each an undo, each written out and
 * read back the same; a path too long for a job is the one failure. */
static void check_plan(const struct tj_job *from, const struct tu_plan *p)
{
    for (uint32_t k = 0; k < p->job_count; k++) {
        MUST(p->jobs[k].first + p->jobs[k].count <= p->member_count);
        MUST(p->jobs[k].count >= 1 && p->jobs[k].count <= TJ_SOURCES_MAX);
        struct tj_job u;
        int err = tu_build(from, p, k, from->id + 1 + k, 1000, "/t", true, &u);
        if (err == -ENAMETOOLONG)
            continue;
        MUST(err == 0);
        MUST((u.flags & TJ_UNDO) && u.who_set && u.source_count == p->jobs[k].count);
        MUST(u.undoes == from->id);
        check_job(&u);
        struct tj_job back;
        bool truncated;
        uint32_t bad;
        MUST(tj_replay(&back, u.out.data, u.out.size, &truncated, &bad) == 0 && !truncated);
        same_job(&u, &back);
        tj_free(&back);
        tj_free(&u);
    }
}

static void check_undo(const struct tj_job *j)
{
    struct tu_plan p;
    int err;
    if (tu_plan(j, &p, &err) == NULL) {
        MUST(err == 0 && p.job_count >= 1);
        check_plan(j, &p);
        tu_plan_free(&p);
    } else {
        MUST(err < 0 && p.job_count == 0 && p.jobs == NULL);
    }
    if (tu_plan_put_back(j, &p) == 0) {
        check_plan(j, &p);
        tu_plan_free(&p);
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    char *copy = malloc(size > 0 ? size : 1);
    MUST(copy != NULL);
    memcpy(copy, data, size);
    struct tj_job j;
    bool truncated = false;
    uint32_t bad = 0;
    int r = tj_replay(&j, copy, size, &truncated, &bad);
    free(copy);
    if (r < 0)
        return 0;                       /* refused: nothing to free (its contract) */
    MUST(j.cut == truncated);
    check_job(&j);
    MUST(tj_write_all(&j) == 0);
    struct tj_job back;
    MUST(tj_replay(&back, j.out.data, j.out.size, &truncated, &bad) == 0);
    MUST(!truncated);
    check_job(&back);
    same_job(&j, &back);
    tj_free(&back);
    check_undo(&j);
    tj_free(&j);
    return 0;
}
